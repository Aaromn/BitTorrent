#include "messages.hpp"
#include "log.hpp"
#include "strategy.hpp"
#include "storage.hpp"

#include <arpa/inet.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <optional>
#include <poll.h>
#include <random>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>
#include <unistd.h>

using Clock = std::chrono::steady_clock;

size_t allPeersIndex = 0;//Index to keep track of the next peer to replace when removing a peer
size_t MAX_ACTIVE_PEERS = 40; // limit when connecting to peers from the tracker
constexpr size_t MAX_PEERS = 50;//total limit, including incoming peers
int TIMEOUT_SECONDS = 120;
int SEED_SECONDS = 5 * 60;//how long to keep seeding after we have everything
constexpr int INTERVAL_MS = 10000;
constexpr int CONNECT_TIMEOUT_MS = 3000;//give up on a peer that doesn't answer our connect in time
constexpr int STORAGE_ERROR = -2;//saving to disk failed, not the peer's fault
constexpr int BAD_PIECE_PENALTY = 5;//extra goodBoy lost when a peer sends a piece that fails its hash
uint64_t MAX_MESSAGE_LEN = (1 << 18);
uint32_t handShakeFourByte = 0x13426974;//'19', 'B', 'i', 't': checks if a message is a handshake

Torrent torrent;
AnnounceResponse announceResponse;
AnnounceRequest announceRequest;
Peer me;
std::vector<Peer> activePeers;

// Numbers we report to the tracker
int64_t totalDownloaded = 0;  // Num bytes of pieces we verified and saved
int64_t totalUploaded = 0;  // Num bytes of blocks we sent to peers
std::map<std::string, uint64_t> uploadedByPeer;  // "ip:port" -> bytes we sent them, kept after they disconnect
constexpr int REANNOUNCE_RETRY_SECONDS = 60;  // Shortest gap between announces
Clock::time_point lastAnnounce{};

static std::string peerName(const Peer& peer){
    return peer.ip + ':' + std::to_string(peer.port);
}

//bytes as a short human readable string, like "3.25 MB"
static std::string formatBytes(uint64_t bytes){
    const char* units[] = {"B", "KB", "MB", "GB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024 && unit + 1 < sizeof(units) / sizeof(units[0])) {
        value /= 1024;
        unit++;
    }
    char text[32];
    std::snprintf(text, sizeof(text), unit == 0 ? "%.0f %s" : "%.2f %s", value, units[unit]);
    return text;
}

// Set by Ctrl+C so the main loop can exit normally and send "stopped"
volatile std::sig_atomic_t stopRequested = 0;

static void onStopSignal(int) {
    stopRequested = 1;
}

// Catch the first Ctrl+C, SA_RESETHAND makes a second one kill the client right away
static void installStopHandler(){
    struct sigaction action{};
    action.sa_handler = onStopSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESETHAND;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
}

//listen on the port we gave the tracker, and close it when messageMain ends
class Listener {
public:
    int fd = -1;

    explicit Listener(uint16_t port){
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if(fd < 0)
            throw std::system_error(errno, std::generic_category(), "listener socket");

        int reuse = 1;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        address.sin_port = htons(port);
        //don't let accept block after we've taken all the waiting connections
        int flags = fcntl(fd, F_GETFL, 0);
        if(flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
           setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
           bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
           listen(fd, MAX_PEERS) < 0){
            int error = errno;
            close(fd);
            throw std::system_error(error, std::generic_category(), "starting peer listener");
        }
    }

    ~Listener(){
        if(fd >= 0)
            close(fd);
    }

    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
};

//wraps the send() function so that everything gets sent
static int sendBytes(Peer& peer, const void* data, size_t length){
    const auto* bytes = static_cast<const char*>(data);
    while(length != 0){
        //send can write only part of the message, so keep going until it's all sent
        ssize_t sent = send(peer.socket_fd, bytes, length, MSG_NOSIGNAL);
        if(sent < 0 && errno == EINTR){
            continue;
        }
        if(sent <= 0){
            std::cerr << "send failed to " << peer.ip << ':' << peer.port
                      << ": " << (sent < 0 ? std::strerror(errno) : "connection closed") << '\n';
            return -1;
        }

        bytes += sent;
        length -= static_cast<size_t>(sent);
    }

    //outgoing traffic resets our keepalive timer
    peer.last_sent = Clock::now();
    return 0;
}

HandshakeMessage::HandshakeMessage(){

    //fill the 68-byte handshake in protocol order
    msg[0] = 19;
    std::memcpy(msg + 1, "BitTorrent protocol", 19);
    std::memset(msg + 20, 0, 8);
    std::memcpy(msg + 28, announceRequest.info_hash.data(), 20);
    std::memcpy(msg + 48, me.peer_id.data(), 20);
}

std::vector<uint8_t> initBitfield() {
    size_t bitfield_size = (torrent.pieces.size() + 7) / 8;
    std::vector<uint8_t> bitfield(bitfield_size, 0);
    return bitfield;
}

//chekc ur bitfield to see if we have the piece
bool iHave(size_t piece_index) {
    if (piece_index >= torrent.pieces.size()){
        throw std::out_of_range("piece index out of range");
    }

    size_t byte_index = piece_index / 8;
    size_t bit_index = piece_index % 8;
    return (me.bitfield[byte_index] & (1 << (7 - bit_index))) != 0;
}

int addToBitfield(Peer *peer, size_t piece_index) {
    if (piece_index >= torrent.pieces.size()){
        throw std::out_of_range("piece index out of range");
        return -1;
    }

    size_t byte_index = piece_index / 8;
    size_t bit_index = piece_index % 8;
    peer->bitfield[byte_index] |= (1 << (7 - bit_index));
    return 0;
}

//peer returned from tracker -> peer with state info
Peer initPeer(PeerAddr pros_peer){
    Peer peer;

    peer.ip = pros_peer.ip;
    peer.port = pros_peer.port;
    peer.peer_id = pros_peer.peer_id;

    peer.am_choking = true;
    peer.am_interested = false;
    peer.peer_choking = true;
    peer.peer_interested = false;

    peer.timeout_deadline = Clock::now() + std::chrono::seconds(TIMEOUT_SECONDS);
    peer.last_sent = Clock::now();
    peer.bitfield = initBitfield();

    if(peer.messageBuffer.size() > 0){
        peer.messageBuffer.clear();
    }
    return peer;
}

//give state info to peer from passive connect
void initPeer(Peer &peer){

    peer.am_choking = true;
    peer.am_interested = false;
    peer.peer_choking = true;
    peer.peer_interested = false;

    peer.timeout_deadline = Clock::now() + std::chrono::seconds(TIMEOUT_SECONDS);
    peer.last_sent = Clock::now();
    peer.bitfield = initBitfield();

    if(peer.messageBuffer.size() > 0){
        peer.messageBuffer.clear();
    }
}

//go through peers ur talking to and check if peer_id is in there
int findPeer(const std::string& peer_id) {
    for (size_t i = 0; i < activePeers.size(); ++i) {
        if (activePeers[i].peer_id == peer_id) {
            return i;
        }
    }
    return -1;
}

int findPeer(int sockfd) {
    for (size_t i = 0; i < activePeers.size(); ++i) {
        if (activePeers[i].socket_fd == sockfd) {
            return i;
        }
    }
    return -1;
}

//outgoing connections whose TCP connect hasn't finished yet
//they stay out of activePeers until they connect, so nothing else tries to talk to them
struct PendingConnection {
    Peer peer;
    Clock::time_point deadline;//give up on the connect after this
};
std::vector<PendingConnection> connecting;

//"ip:port" -> don't try connecting to this peer again before this time
std::map<std::string, Clock::time_point> retryAfter;
constexpr int RETRY_FAILED_SECONDS = 60;//connect failed or timed out
constexpr int RETRY_DISCONNECTED_SECONDS = 30;//peer disconnected normally
constexpr int RETRY_MISBEHAVED_SECONDS = 300;//peer sent something we couldn't handle

static void backOff(const std::string& name, int seconds){
    retryAfter[name] = Clock::now() + std::chrono::seconds(seconds);
}

//remove a peer from peers ur talking to
//the main loop replaces them, so removing a peer never waits on the network
int removePeer(int sockfd, bool skipReconnect = false) {
    int index = findPeer(sockfd);
    if (index != -1) {
        //don't reconnect right away, and wait longer for peers that misbehaved
        backOff(peerName(activePeers[index]), skipReconnect ? RETRY_MISBEHAVED_SECONDS : RETRY_DISCONNECTED_SECONDS);
        releasePiece(activePeers[index]);
        activePeers.erase(activePeers.begin() + index);
        return 0;
    }
    return -1;
}

//open a non-blocking socket and start connecting, poll tells us when it finishes
static int startConnect(Peer& peer) {
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if(sockfd < 0){
        return -1;
    }

    struct sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(peer.port);
    int flags = fcntl(sockfd, F_GETFL, 0);
    if (inet_pton(AF_INET, peer.ip.c_str(), &server_addr.sin_addr) != 1) {
        close(sockfd);
        errno = EINVAL;
        return -1;
    }
    if (flags < 0 || fcntl(sockfd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        (connect(sockfd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0 && errno != EINPROGRESS)) {
        int error = errno;
        close(sockfd);
        errno = error;
        return -1;
    }

    peer.socket_fd = sockfd;
    return 0;
}

//the socket became writable: check if the connect worked, then send our handshake
static int finishConnect(Peer& peer) {
    int so_error = 0;
    socklen_t len = sizeof(so_error);
    if (getsockopt(peer.socket_fd, SOL_SOCKET, SO_ERROR, &so_error, &len) < 0)
        return -1;
    if (so_error != 0) {
        errno = so_error;
        return -1;
    }

    //go back to blocking mode, the rest of the client expects it
    int flags = fcntl(peer.socket_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(peer.socket_fd, F_SETFL, flags & ~O_NONBLOCK) < 0)
        return -1;

    HandshakeMessage handshake;
    if (sendBytes(peer, handshake.msg, handshake.length) < 0)
        return -1;
    VLOG << "Handshake sent to " << peerName(peer) << '\n';
    return 0;
}

//start connecting to peers from the tracker list until we have enough, without waiting for any of them
//u can avoid one peer (like one u just removed), returns how many connects were started
int sendHandshakes(const std::vector<PeerAddr>& peers, const PeerAddr* skip) {
    int started = 0;
    auto now = Clock::now();
    if (allPeersIndex >= peers.size())
        allPeersIndex = 0;

    //look at each peer at most once, starting where the last call stopped
    for (size_t tried = 0; tried < peers.size() && activePeers.size() + connecting.size() < MAX_ACTIVE_PEERS; ++tried) {
        const auto& pros_peer = peers[allPeersIndex];
        allPeersIndex = (allPeersIndex + 1) % peers.size();
        std::string name = pros_peer.ip + ':' + std::to_string(pros_peer.port);

        //check if ur skipping them
        if(skip && ((skip->ip == pros_peer.ip && skip->port == pros_peer.port) ||
                    (!skip->peer_id.empty() && skip->peer_id == pros_peer.peer_id))){
            continue;
        }

        //disallow private IP addresses (RFC 1918) (they dont respond for some reason)
        in_addr address{};
        inet_pton(AF_INET, pros_peer.ip.c_str(), &address);
        uint32_t ip = ntohl(address.s_addr);
        if ((ip >> 24) == 10 || (ip & 0xfff00000) == 0xac100000 ||
            (ip & 0xffff0000) == 0xc0a80000) {
            continue;
        }

        //wait out the back off for peers that failed or left recently
        auto retry = retryAfter.find(name);
        if (retry != retryAfter.end() && now < retry->second)
            continue;

        //check addrs to see if were already connected or connecting to this peer
        auto samePeer = [&](const Peer& peer) {
            return (peer.ip == pros_peer.ip && peer.port == pros_peer.port) ||
                   (!pros_peer.peer_id.empty() && peer.peer_id == pros_peer.peer_id);
        };
        if (std::any_of(activePeers.begin(), activePeers.end(), samePeer) ||
            std::any_of(connecting.begin(), connecting.end(),
                        [&](const PendingConnection& pending){ return samePeer(pending.peer); })){
            continue;
        }

        Peer peer = initPeer(pros_peer);
        if (startConnect(peer) < 0) {
            VLOG << "Could not connect to peer " << name << ": " << std::strerror(errno) << '\n';
            backOff(name, RETRY_FAILED_SECONDS);
            continue;
        }
        VLOG << "Connecting to peer " << name << "...\n";
        connecting.push_back({peer, now + std::chrono::milliseconds(CONNECT_TIMEOUT_MS)});
        started++;
    }
    return started;
}

//handle poll results for pending connects: move finished ones into activePeers, drop failed or timed out ones
//poll_fds[first + k] belongs to connecting[k] for k < count
static void finishConnections(const std::vector<pollfd>& poll_fds, size_t first, size_t count) {
    auto now = Clock::now();
    for (size_t k = count; k > 0; --k) {
        PendingConnection& pending = connecting[k - 1];
        short events = poll_fds[first + k - 1].revents;
        bool timedOut = events == 0 && now >= pending.deadline;
        if (events == 0 && !timedOut)
            continue;

        std::string name = peerName(pending.peer);
        if (!timedOut && finishConnect(pending.peer) == 0) {
            std::cout << "Connected to peer " << name << '\n';
            activePeers.push_back(pending.peer);
        } else {
            int error = timedOut ? ETIMEDOUT : errno;
            VLOG << "Could not connect to peer " << name << ": " << std::strerror(error) << '\n';
            close(pending.peer.socket_fd);
            backOff(name, RETRY_FAILED_SECONDS);
        }
        connecting.erase(connecting.begin() + (k - 1));
    }
}

//handle a handshake message
//for a passive connection not in activePeers yet, only ip, port, and socket_fd are filled in
int recieveHandshake(char *message, Peer *peer){
    
    char hs_pstrlen = message[0];
    char hs_pstr[20];
    std::memcpy(hs_pstr, message + 1, 19);
    char hs_reserved[8];
    std::memcpy(hs_reserved, message + 20, 8);
    char hs_info_hash[20];
    std::memcpy(hs_info_hash, message + 28, 20);
    char hs_peer_id[20];
    std::memcpy(hs_peer_id, message + 48, 20);

    //check protocol string
    if(hs_pstrlen != 19 || std::string(hs_pstr, 19) != "BitTorrent protocol"){
        std::cerr << "invalid peer handshake\n";
        return -1;
    }

    //check if the info hash matches
    if(std::memcmp(hs_info_hash, announceRequest.info_hash.data(), 20) != 0){
        std::cerr << "peer handshake has incorrect info hash\n";
        return -1;
    }

    int i = findPeer(peer->socket_fd);//do not find with peer_id, it isn't added yet
    VLOG << "Find index i = " << i << '\n';
    if(i != -1){
        //incoming peers are already in activePeers so we can buffer a fragmented handshake
        if(activePeers[i].incoming){
            std::string incomingId(hs_peer_id, 20);

            //check for duplicate peer id
            if(incomingId == me.peer_id ||
               std::any_of(activePeers.begin(), activePeers.end(), [&](const Peer& active){
                   return active.socket_fd != peer->socket_fd && active.peer_id == incomingId;
               })){
                std::cerr << "duplicate or self peer id in incoming handshake\n";
                return -1;
            }

            //if not duplicate, send ur handshake
            HandshakeMessage handshake;
            if(sendBytes(activePeers[i], handshake.msg, handshake.length) < 0)
                return -1;
        }
        activePeers[i].peer_id = std::string(hs_peer_id, 20);
        VLOG << "Handshake sent from peer we already know, copying ID\n";
        //wait until their handshake is valid before sending a bitfield either way
        if(!activePeers[i].bitfieldSent){
            if(sendBitfield(&activePeers[i]) < 0)
                return -1;
            activePeers[i].bitfieldSent = true;
        }
        return 0;
    }
    //---only incoming connections now:

    //not accepting too many connections
    if(activePeers.size() >= MAX_PEERS){
        close(peer->socket_fd);
        return -1;
    }
    //not accepting connections without unique peer id
    if(std::string(hs_peer_id, 20) == me.peer_id || findPeer(std::string(hs_peer_id, 20)) != -1){
        close(peer->socket_fd);
        return -1;
    }

    VLOG << "Handshake sent from valid new peer, adding to list\n";

    //intialize the new peer and add them to the active list
    struct Peer newPeer;
    newPeer.ip = peer->ip;
    newPeer.port = peer->port;
    newPeer.peer_id = std::string(hs_peer_id, 20);
    newPeer.socket_fd = peer->socket_fd;
    initPeer(newPeer);
    newPeer.handshake_complete = true;

    //for passive connection, send them ur handshake and bitfield
    HandshakeMessage handshake;
    if(sendBytes(newPeer, handshake.msg, handshake.length) < 0 || sendBitfield(&newPeer) < 0)
        return -1;
    newPeer.bitfieldSent = true;
    activePeers.push_back(newPeer);

    return 0;
}

//for non-main recieve functions, assume the message is already read and parsed, and that peer is valid

int sendKeepAlive(Peer *peer) {
    uint32_t length = htonl(0);
    if(sendBytes(*peer, &length, sizeof(length)) < 0){
        return -1;
    }

    VLOG << "Sent keep-alive to peer: " << peer->ip << ':' << peer->port << '\n';
    return 0;
}

int recieveKeepAlive(char *message, Peer *peer){
    (void)message;
    (void)peer;
    //keepalives don't need a reply, handleMessage already refreshed the timeout
    return 0;
}

int sendChoke(Peer *peer) {
    
    //contruct
    uint32_t length = htonl(1);
    uint8_t message_id = 0;

    //send it
    if (sendBytes(*peer, &length, sizeof(length)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0)
        return -1;

    //update status
    peer->am_choking = true;
    return 0;
}

int recieveChoke(char *, Peer *peer){
    peer->peer_choking = true;
    peer->goodBoy-=1;
    //let another peer pick the piece, but remember requests that could still arrive late
    releasePiece(*peer);
    return 0;
}

int sendUnchoke(Peer *peer) {
    //construct
    uint32_t length = htonl(1);
    uint8_t message_id = 1;

    //send it
    if (sendBytes(*peer, &length, sizeof(length)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0)
        return -1;

    //update status
    peer->am_choking = false;
    return 0;
}

int recieveUnchoke(char *, Peer *peer){
    peer->peer_choking = false;
    peer->goodBoy+=1;
    return updateDownload(*peer);
}

int sendInterested(Peer *peer){
    //construct
    uint32_t length = htonl(1);
    uint8_t message_id = 2;

    //send it
    if (sendBytes(*peer, &length, sizeof(length)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0)
        return -1;

    //update status
    peer->am_interested = true;
    return 0;
}

int recieveInterested(char *, Peer *peer){
    peer->peer_interested = true;

    return 0;
}

int sendNotInterested(Peer *peer){
    //construct
    uint32_t length = htonl(1);
    uint8_t message_id = 3;

    //send it
    if (sendBytes(*peer, &length, sizeof(length)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0)
        return -1;

    //update status
    peer->am_interested = false;
    return 0;
}

int recieveNotInterested(char *, Peer *peer){
    peer->peer_interested = false;
    return 0;
}

int sendHave(Peer *peer, uint32_t piece_index){

    //construct
    uint32_t length = htonl(5);
    uint8_t message_id = 4;
    uint32_t piece_index_n = htonl(piece_index);

    //send it
    if (sendBytes(*peer, &length, sizeof(length)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0 ||
        sendBytes(*peer, &piece_index_n, sizeof(piece_index_n)) < 0)
        return -1;

    return 0;
}

//update their bitfield and download if needed
int recieveHave(char *message, Peer *peer){
    uint32_t piece_index_n;
    std::memcpy(&piece_index_n, message + 5, sizeof(piece_index_n));
    uint32_t piece_index = ntohl(piece_index_n);

    if (piece_index >= torrent.num_pieces())
        return -1;
    addToBitfield(peer, piece_index);
    return updateDownload(*peer);
}

int sendBitfield(Peer *peer){
    //construct
    uint32_t length = htonl(1 + me.bitfield.size());
    uint8_t message_id = 5;

    //send it
    if (sendBytes(*peer, &length, sizeof(length)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0 ||
        sendBytes(*peer, me.bitfield.data(), me.bitfield.size()) < 0)
        return -1;

    VLOG << "Sent bitfield to peer: " << peer->ip << ':' << peer->port << '\n';
    return 0;
}

//assume the message length was checked before this is called
int recieveBitfield(char *message, Peer *peer){
    uint32_t length_n;
    std::memcpy(&length_n, message, sizeof(length_n));
    size_t bitfield_size = ntohl(length_n) - 1;
    //extra bits at the end don't represent pieces and have to be 0
    if (bitfield_size != initBitfield().size() ||
        (torrent.num_pieces() % 8 && bitfield_size &&
         (static_cast<uint8_t>(message[4 + bitfield_size]) &
          ((1u << (8 - torrent.num_pieces() % 8)) - 1))))
        return -1;
    std::vector<uint8_t> bitfield(message + 5, message + 5 + bitfield_size);
    peer->bitfield = bitfield;

    if(!peer->bitfieldSent){
        if (sendBitfield(peer) < 0)
            return -1;
        peer->bitfieldSent = true;
    }

    return updateDownload(*peer);
}

int sendRequest(Peer *peer, uint32_t piece_index, uint32_t begin, uint32_t length){
    //construct
    uint32_t length_n = htonl(13);
    uint8_t message_id = 6;
    uint32_t piece_index_n = htonl(piece_index);
    uint32_t begin_n = htonl(begin);
    uint32_t length_field_n = htonl(length);

    //send it
    if (sendBytes(*peer, &length_n, sizeof(length_n)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0 ||
        sendBytes(*peer, &piece_index_n, sizeof(piece_index_n)) < 0 ||
        sendBytes(*peer, &begin_n, sizeof(begin_n)) < 0 ||
        sendBytes(*peer, &length_field_n, sizeof(length_field_n)) < 0)
        return -1;
    return 0;
}

int recieveRequest(char *message, Peer *peer){
    uint32_t piece_index_n;
    uint32_t begin_n;
    uint32_t length_field_n;
    std::memcpy(&piece_index_n, message + 5, sizeof(piece_index_n));
    std::memcpy(&begin_n, message + 9, sizeof(begin_n));
    std::memcpy(&length_field_n, message + 13, sizeof(length_field_n));
    uint32_t piece_index = ntohl(piece_index_n);
    uint32_t begin = ntohl(begin_n);
    uint32_t length_field = ntohl(length_field_n);

    //check valid request index
    if (piece_index >= torrent.num_pieces() || length_field == 0 ||
        length_field > BLOCK_SIZE ||
        static_cast<uint64_t>(begin) + length_field > static_cast<uint64_t>(torrent.piece_size(piece_index))) {
        std::cerr << "invalid block request from " << peer->ip << '\n';
        return -1;
    }
    //check my list, and im checking it twice, santa will know if you're naughty or nice
    if(!peer->am_choking && peer->goodBoy <= 0){
        VLOG << "Ignoring request from uncooperative peer: " << peer->ip << ':' << peer->port << '\n';
        return 0;
    }
    //grab the block and send it
    if (!peer->am_choking && peer->goodBoy > 0 && iHave(piece_index)){
        if (piece_index > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
            begin > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
            length_field > static_cast<uint32_t>(std::numeric_limits<int>::max())){
            std::cerr << "block request exceeds storage limits\n";
            return STORAGE_ERROR;
        }
        std::vector<uint8_t> block = readBlockFromFile(
            static_cast<int>(piece_index), static_cast<int>(begin), static_cast<int>(length_field));
        if(block.size() != length_field){
            std::cerr << "Could not read requested block for peer: " << peer->ip << ':' << peer->port << '\n';
            return STORAGE_ERROR;
        }
        return sendPiece(peer, piece_index, begin, block);
    }
    return 0;
}

//send a piece (actually a block)
int sendPiece(Peer *peer, uint32_t piece_index, uint32_t begin, const std::vector<uint8_t>& block){
    //construct
    uint32_t length_n = htonl(9 + block.size());
    uint8_t message_id = 7;
    uint32_t piece_index_n = htonl(piece_index);
    uint32_t begin_n = htonl(begin);

    //send it
    if (sendBytes(*peer, &length_n, sizeof(length_n)) < 0 ||
        sendBytes(*peer, &message_id, sizeof(message_id)) < 0 ||
        sendBytes(*peer, &piece_index_n, sizeof(piece_index_n)) < 0 ||
        sendBytes(*peer, &begin_n, sizeof(begin_n)) < 0 ||
        sendBytes(*peer, block.data(), block.size()) < 0)
        return -1;

    totalUploaded += static_cast<int64_t>(block.size());
    uploadedByPeer[peerName(*peer)] += block.size();
    peer->uploaded_since_progress += block.size();
    VLOG << "Uploaded piece " << piece_index << ", offset " << begin << ", length " << block.size()
         << " to peer: " << peerName(*peer) << "\n\n\n\n";
    std::cout << "IT WORKEDDDD!!!!!\n\n\n\n";
    return 0;
}

//gimme that file lil bro awooga awooga mmmmmmmmfgh
int recieveBlock(char *message, Peer *peer){

    //read the piece index, offset and block length from the message
    uint32_t length_n, piece_index_n, begin_n;
    std::memcpy(&length_n, message, sizeof(length_n));
    std::memcpy(&piece_index_n, message + 5, sizeof(piece_index_n));
    std::memcpy(&begin_n, message + 9, sizeof(begin_n));
    uint32_t piece_index = ntohl(piece_index_n);
    uint32_t begin = ntohl(begin_n);
    uint32_t block_length = ntohl(length_n) - 9;

    //responses can arrive in any order, but must match an outstanding request
    //(b/c we request a few blocks at a time)
    auto matchesBlock = [&](const BlockRequest& request){
        return request.piece_index == piece_index && request.offset == begin && request.length == block_length;
    };
    auto request = std::find_if(peer->block_requests.begin(), peer->block_requests.end(), matchesBlock);
    if(request == peer->block_requests.end()){
        //a block might already be on its way when the peer chokes us
        auto now = Clock::now();
        peer->canceled_requests.erase(
            std::remove_if(peer->canceled_requests.begin(), peer->canceled_requests.end(),
                           [now](const BlockRequest& canceled){ return canceled.deadline <= now; }),
            peer->canceled_requests.end());
        if(std::any_of(peer->canceled_requests.begin(), peer->canceled_requests.end(), matchesBlock)){
            VLOG << "Ignoring late block from choked peer: " << peer->ip << ':' << peer->port << '\n';
            return 0;
        }
        std::cerr << "unexpected piece block from " << peer->ip << '\n';
        return -1;
    }

    peer->piece_blocks.emplace(begin, std::vector<char>(message, message + 13 + block_length));
    peer->received_bytes += block_length;
    peer->block_requests.erase(request);
    peer->goodBoy++;
    peer->downloaded_interval += block_length;

    VLOG << "Received block for piece " << piece_index << ", offset " << begin << ", length " << block_length << " from peer: " << peer->ip << ':' << peer->port << '\n';

    if(peer->received_bytes == static_cast<uint64_t>(torrent.piece_size(piece_index))){
        //give storage blocks in order, even if the peer sent them out of order
        //the storage hook is supposed to verify and save the piece before accepting its last block
        for(auto &block : peer->piece_blocks){
            int stored = writeBlockToFile(block.second.data());
            if(stored == HASH_MISMATCH){
                //the peer sent bad data: take back the credit it got for these blocks plus a penalty,
                //and put the piece back in the queue so someone else can send it
                peer->goodBoy -= static_cast<int>(peer->piece_blocks.size()) + BAD_PIECE_PENALTY;
                std::cerr << "Piece " << piece_index << " from peer " << peer->ip << ':' << peer->port
                          << " failed verification, goodBoy now " << peer->goodBoy << '\n';
                releasePiece(*peer);
                if(peer->goodBoy <= 0){
                    std::cerr << "Dropping peer that keeps sending bad pieces: "
                              << peer->ip << ':' << peer->port << '\n';
                    return -1;
                }
                return updateDownload(*peer);
            }
            if(stored < 0){
                std::cerr << "Could not store piece " << piece_index << '\n';
                return STORAGE_ERROR;
            }
        }

        //only tell other peers we have it after storage succeeds
        addToBitfield(&me, piece_index);
        totalDownloaded += torrent.piece_size(piece_index);
        completePiece(*peer);
        for(auto &activePeer : activePeers){
            if(activePeer.handshake_complete && activePeer.socket_fd != peer->socket_fd &&
               sendHave(&activePeer, piece_index) < 0){
                std::cerr << "Could not announce piece to peer: "
                          << activePeer.ip << ':' << activePeer.port << '\n';
                shutdown(activePeer.socket_fd, SHUT_RDWR);
            }
        }
    }

    //refill our requests, or pick another piece if this one is done
    return updateDownload(*peer);
}

int sendCancel(Peer *peer, uint32_t piece_index, uint32_t begin, uint32_t length){
    //construct
    uint32_t length_n = htonl(13);
    uint8_t message_id = 8;
    uint32_t piece_index_n = htonl(piece_index);
    uint32_t begin_n = htonl(begin);
    uint32_t length_field_n = htonl(length);

    //send it
    send(peer->socket_fd, &length_n, sizeof(length_n), 0);
    send(peer->socket_fd, &message_id, sizeof(message_id), 0);
    send(peer->socket_fd, &piece_index_n, sizeof(piece_index_n), 0);
    send(peer->socket_fd, &begin_n, sizeof(begin_n), 0);
    send(peer->socket_fd, &length_field_n, sizeof(length_field_n), 0);

    return 0;
}

int recieveCancel(char *message, Peer *peer){
    (void)message;
    (void)peer;
    //uploads are sent synchronously, so there is no queued request to cancel
    return 0;
}

//Not doing port messages, just assume there's a tracker

//handle a message from a peer, knowing it isn't a fragmment
int handleFullMessage(char *message, Peer *peer){
    uint32_t length_n;
    std::memcpy(&length_n, message, sizeof(length_n));
    uint32_t length = ntohl(length_n);

    if(length == 0){
        VLOG << "Handling keep alive.\n";
        return recieveKeepAlive(message, peer);
    }
    //check fixed message lengths before reading their fields
    uint8_t message_id = message[4];
    if ((message_id <= 3 && length != 1) ||
        (message_id == 4 && length != 5) ||
        ((message_id == 6 || message_id == 8) && length != 13) ||
        (message_id == 7 && (length <= 9 || length > 9 + BLOCK_SIZE))) {
        std::cerr << "invalid peer message length\n";
        return -1;
    }

    switch(message_id){
        case 0:
            VLOG << "Handling choke.\n";
            return recieveChoke(message, peer);
        case 1:
            VLOG << "Handling unchoke.\n";
            return recieveUnchoke(message, peer);
        case 2:
            VLOG << "Handling interested (˵`3`˵).\n";
            return recieveInterested(message, peer);
        case 3:
            VLOG << "Handling not interested. :(\n";
            return recieveNotInterested(message, peer);
        case 4:
            VLOG << "Handling have.\n";
            return recieveHave(message, peer);
        case 5:
            VLOG << "Handling bit field.\n";
            return recieveBitfield(message, peer);
        case 6:
            VLOG << "Handling request.\n";
            return recieveRequest(message, peer);
        case 7:
            VLOG << "Handling piece.\n";
            return recieveBlock(message, peer);
        case 8:
            VLOG << "Handling cancel.\n";
            return recieveCancel(message, peer);
        default:
            std::cerr << "Unknown message id: " << static_cast<int>(message_id) << std::endl;
            return -1;
    }
    return 0;
}

//handle a message from a peer
//could be just a fragment, so handles Peer buffer as well
int handleMessage(char *message, size_t length, Peer *peer){

    int peer_index = findPeer(peer->socket_fd);

    //old passive path for a peer that wasn't added to activePeers yet
    if(peer_index == -1){

        if(length == 68){
            //this path has no buffer, unlike peers accepted by the listener
            VLOG << "Handling passive connection handshake.\n";
            return recieveHandshake(message, peer);
        }
        else{
            std::cerr << "invalid passive handshake\n";
            return -1;
        }
    }

    //---------- Only active connections with peers you already know now----------------

    //refresh their timeout deadline and repeat keepalive var
    peer->timeout_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(TIMEOUT_SECONDS);
    peer->sentKeepAlive = false;

    if(length > MAX_MESSAGE_LEN){
        std::cerr << "peer message fragment too large\n";
        return -1;
    }

    //append new message to buffer
    peer->messageBuffer.insert(peer->messageBuffer.end(), message, message + length);

    //check if we have a message length byte
    while(peer->messageBuffer.size() >= 4){

        //if they havent sent a handshake yet, check for it
        if(!peer->handshake_complete){
            const char handshakePrefix[] = "\x13" "BitTorrent protocol";
            size_t prefixLength = std::min(peer->messageBuffer.size(), sizeof(handshakePrefix) - 1);
            if(std::memcmp(peer->messageBuffer.data(), handshakePrefix, prefixLength) != 0){
                std::cerr << "invalid peer handshake\n";
                return -1;
            }
            if(peer->messageBuffer.size() < 68){
                break;
            }
            if(recieveHandshake(peer->messageBuffer.data(), peer) < 0){
                return -1;
            }
            peer->handshake_complete = true;
            peer->messageBuffer.erase(peer->messageBuffer.begin(), peer->messageBuffer.begin() + 68);
            continue;
        }

        //for non-handhakes, read the length and call handleFullMessage when we have the full message
        uint32_t length_n;
        std::memcpy(&length_n, peer->messageBuffer.data(), sizeof(length_n));
        uint32_t length = ntohl(length_n);

        if (length > MAX_MESSAGE_LEN) {
            std::cerr << "peer message too large\n";
            return -1;
        }

        //check if we have a full message
        if(peer->messageBuffer.size() >= 4 + length){
            VLOG << "Processing full message of length: " << length << "\n";
            int result = handleFullMessage(peer->messageBuffer.data(), peer);
            if (result < 0)
                return result;
            //remove the handled message from the buffer
            peer->messageBuffer.erase(peer->messageBuffer.begin(), peer->messageBuffer.begin() + 4 + length);
        }
        else{
            break; //don't have a full message yet, wait for more data
        }
    }
    return 0;
}

//remove old peers that we havent talked to within their timeout deadline
int clearPeersPastDealine(){
    int removed = 0;
    auto now = std::chrono::steady_clock::now();
    for(size_t i = activePeers.size(); i > 0; --i){
        if(activePeers[i - 1].timeout_deadline < now){
            int fd = activePeers[i - 1].socket_fd;
            close(fd);
            removePeer(fd);
            removed++;
        }
    }
    return removed;
}

// Compress log to one status line per interval
static Clock::time_point downloadStart;  // Set when messageMain starts
static void printProgress(){
    static int64_t lastDownloaded = 0;
    static int64_t lastUploaded = 0;
    static Clock::time_point lastTime = downloadStart;

    auto now = Clock::now();
    double seconds = std::chrono::duration<double>(now - lastTime).count();
    if (seconds <= 0)
        seconds = 1;

    double downRate = (totalDownloaded - lastDownloaded) / seconds / (1024 * 1024);
    double upRate = (totalUploaded - lastUploaded) / seconds / (1024 * 1024);
    lastDownloaded = totalDownloaded;
    lastUploaded = totalUploaded;
    lastTime = now;

    size_t have = 0;
    for (size_t i = 0; i < torrent.num_pieces(); ++i) {
        if (iHave(i))
            have++;
    }

    size_t peers = std::count_if(activePeers.begin(), activePeers.end(), [](const Peer& peer){ return peer.handshake_complete; });
    double percent = torrent.num_pieces() ? 100.0 * have / torrent.num_pieces() : 100.0;

    char line[160];
    std::snprintf(line, sizeof(line), "Progress: %zu/%zu pieces (%.1f%%) | down %.2f MB/s | up %.2f MB/s | %zu peers\n", have, torrent.num_pieces(), percent, downRate, upRate, peers);
    std::cout << line;

    //one line per connected peer we sent data to since the last progress line, busiest first
    std::vector<Peer*> uploading;
    for (auto& peer : activePeers) {
        if (peer.uploaded_since_progress > 0)
            uploading.push_back(&peer);
    }
    std::sort(uploading.begin(), uploading.end(), [](const Peer* a, const Peer* b){
        return a->uploaded_since_progress > b->uploaded_since_progress;
    });
    for (Peer* peer : uploading) {
        std::snprintf(line, sizeof(line), "  uploading to %-21s %8.2f KB/s | %s total\n", peerName(*peer).c_str(),
                      peer->uploaded_since_progress / seconds / 1024, formatBytes(uploadedByPeer[peerName(*peer)]).c_str());
        std::cout << line;
        peer->uploaded_since_progress = 0;
    }
}

//final tally of everything we uploaded this session, including peers that already left
static void printUploadSummary(){
    if (uploadedByPeer.empty()) {
        std::cout << "Uploaded nothing this session.\n";
        return;
    }
    std::vector<std::pair<std::string, uint64_t>> totals(uploadedByPeer.begin(), uploadedByPeer.end());
    std::sort(totals.begin(), totals.end(), [](const auto& a, const auto& b){ return a.second > b.second; });
    std::cout << "Uploaded " << formatBytes(static_cast<uint64_t>(totalUploaded)) << " to "
              << totals.size() << " peer" << (totals.size() == 1 ? "" : "s") << ":\n";
    for (const auto& [name, bytes] : totals)
        std::cout << "  " << name << ": " << formatBytes(bytes) << '\n';
}

//Called periodically
void intervalCall(){

    VLOG << "Interval call triggered\n";
    printProgress();

    clearPeersPastDealine();

    //pick the 4 cooperative interested peers who sent us the most data this interval
    std::vector<size_t> candidates;
    for(size_t i = 0; i < activePeers.size(); ++i){
        if(activePeers[i].handshake_complete && activePeers[i].peer_interested){
            candidates.push_back(i);
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](size_t a, size_t b) {
        if((activePeers[a].goodBoy > 0) != (activePeers[b].goodBoy > 0))
            return activePeers[a].goodBoy > 0;
        return activePeers[a].downloaded_interval > activePeers[b].downloaded_interval;
    });
    size_t preferred = 0;
    while(preferred < 4 && preferred < candidates.size() && activePeers[candidates[preferred]].goodBoy > 0){
        preferred++;
    }

    //fill the last 2 unchoke slots randomly from whoever is left
    static std::mt19937 random(std::random_device{}());
    std::shuffle(candidates.begin() + preferred, candidates.end(), random);
    std::vector<bool> unchoke(activePeers.size(), false);
    for(size_t i = 0; i < std::min<size_t>(6, candidates.size()); ++i){
        unchoke[candidates[i]] = true;
        if(i >= preferred){
            //give randomly selected peers another chance, even if they're already unchoked
            if(activePeers[candidates[i]].goodBoy < 10){
                VLOG << "Giving peer another chance: " << activePeers[candidates[i]].ip << ':' << activePeers[candidates[i]].port << '\n';
            }
            activePeers[candidates[i]].goodBoy = std::max(activePeers[candidates[i]].goodBoy, 10);
        }
    }

    //only send choke/unchoke when the peer's state changes
    //shutdown failed sockets here, then let poll remove them without messing up the indeces
    std::vector<bool> failed(activePeers.size(), false);
    for(size_t i = 0; i < activePeers.size(); ++i){
        Peer& peer = activePeers[i];
        if(!peer.handshake_complete){
            continue;
        }
        if(unchoke[i] && peer.am_choking){
            if(sendUnchoke(&peer) < 0){
                shutdown(peer.socket_fd, SHUT_RDWR);
                failed[i] = true;
                continue;
            }
            std::cout << "Unchoked peer: " << peer.ip << ':' << peer.port << '\n';
        }
        else if(!unchoke[i] && !peer.am_choking){
            if(sendChoke(&peer) < 0){
                shutdown(peer.socket_fd, SHUT_RDWR);
                failed[i] = true;
                continue;
            }
            std::cout << "Choked peer: " << peer.ip << ':' << peer.port << '\n';
        }
    }

    for(size_t i = 0; i < activePeers.size(); ++i){
        Peer& peer = activePeers[i];
        peer.downloaded_interval = 0;
        if(failed[i] || !peer.handshake_complete){
            continue;
        }
        auto now = Clock::now();

        //disconnect stalled peers so their piece can be picked by someone else
        if(std::any_of(peer.block_requests.begin(), peer.block_requests.end(),
                       [now](const BlockRequest& request){ return now >= request.deadline; })){
            std::cerr << "peer request timed out: " << peer.ip << ':' << peer.port << '\n';
            shutdown(peer.socket_fd, SHUT_RDWR);
            continue;
        }

        if(updateDownload(peer) < 0){
            shutdown(peer.socket_fd, SHUT_RDWR);
            continue;
        }

        //send a keepalive when we haven't sent anything else for a while
        if(now - peer.last_sent >= std::chrono::seconds(90) && sendKeepAlive(&peer) < 0){
            shutdown(peer.socket_fd, SHUT_RDWR);
        }
    }
}

//accept peers on a tcp listener after processing the existing poll results, so adding them can't move those peers
int acceptPeers(int listener){
    //limit how many we accept at once
    for(size_t accepted = 0; accepted < MAX_PEERS; ++accepted){
        sockaddr_in address{};
        socklen_t addressLength = sizeof(address);
        int fd = accept(listener, reinterpret_cast<sockaddr*>(&address), &addressLength);

        //a whole shitload of error checking
        if(fd < 0){
            if(errno == EINTR){
                continue;
            }
            if(errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            std::cerr << "accept failed: " << std::strerror(errno) << '\n';
            return -1;
        }

        if(activePeers.size() >= MAX_PEERS){
            std::cerr << "Too many peers, rejecting incoming connection\n";
            close(fd);
            continue;
        }

        char ip[INET_ADDRSTRLEN];
        if(!inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip))){
            std::cerr << "Could not read incoming peer address: " << std::strerror(errno) << '\n';
            close(fd);
            continue;
        }

        //valid peer, add them
        Peer peer;
        peer.ip = ip;
        peer.port = ntohs(address.sin_port);
        peer.socket_fd = fd;
        peer.incoming = true;
        initPeer(peer);
        //add them before the handshake so handleMessage can buffer fragments
        activePeers.push_back(peer);
        std::cout << "Incoming peer connected: " << peer.ip << ':' << peer.port << '\n';
    }
    return 0;
}

// Wait at least this long before next regular announce
static std::chrono::seconds announceGap(int64_t interval){
    return std::chrono::seconds(std::max<int64_t>(interval, REANNOUNCE_RETRY_SECONDS));
}

// Announce to the tracker again and connect to any new peers
void reannounce(const std::string& event){
    announceRequest.event = event;
    announceRequest.downloaded = totalDownloaded;
    announceRequest.uploaded = totalUploaded;
    announceRequest.left = torrent.total_length - totalDownloaded;
    lastAnnounce = Clock::now();

    std::cout << "Reannouncing to tracker" << (event.empty() ? "" : " (" + event + ")") << ": downloaded " << totalDownloaded << ", uploaded " << totalUploaded << ", left " << announceRequest.left << '\n';
    try {
        AnnounceResponse r = announce(torrent.announce, announceRequest);
        announceResponse.interval = r.interval;
        announceResponse.min_interval = r.min_interval;
        announceResponse.peers = r.peers;
        me.timeout_deadline = Clock::now() + announceGap(r.interval);
        std::cout << "Tracker returned " << r.peers.size() << " peers, next announce in " << announceGap(r.interval).count() << "s\n";

        // Don't connect to anyone when we're leaving
        if(event != "stopped"){
            allPeersIndex = 0;
            int started = sendHandshakes(announceResponse.peers);  // Skip peers we're already connected to
            std::cout << "Connecting to " << started << " new peers after reannounce.\n";
        }
    } catch (const std::exception& e) {
        // Keep going and try again later
        std::cerr << "Reannounce failed: " << e.what() << '\n';
        me.timeout_deadline = Clock::now() + std::chrono::seconds(REANNOUNCE_RETRY_SECONDS);
    }
}

int messageMain(const Torrent &t, const AnnounceResponse& ar, const AnnounceRequest& arr) {
    //set global vars
    announceResponse = ar;
    announceRequest = arr;
    me.peer_id = announceRequest.peer_id;
    torrent = t;
    me.bitfield = initBitfield();
    initStrategy();

    installStopHandler();
    downloadStart = Clock::now();
    Listener listener(announceRequest.port);
    std::cout << "Listening for peers on port " << announceRequest.port << '\n';

    // Set next announce gap
    lastAnnounce = Clock::now();
    me.timeout_deadline = lastAnnounce + announceGap(announceResponse.interval);

    //start connecting to some peers, the loop below finishes the connects
    int started = sendHandshakes(announceResponse.peers);
    std::cout << "Connecting to " << started << " peers...\n";

    //poll wakes up at the next interval even if no peers send us anything
    const auto interval = std::chrono::milliseconds(INTERVAL_MS);
    auto next_interval = Clock::now() + interval;
    //when to next try filling free peer slots, so we don't rescan the tracker list on every message
    const auto topUpGap = std::chrono::seconds(1);
    auto next_top_up = Clock::now() + topUpGap;
    std::optional<Clock::time_point> seed_deadline;
    int result = 0;
    while (true) {
        if (stopRequested) {
            std::cout << "Stop requested, shutting down.\n";
            break;
        }

        auto now = Clock::now();
        //check actual piece bits only, not the padding at the end of the bitfield
        if(!seed_deadline){
            bool complete = true;
            for(size_t i = 0; i < torrent.num_pieces(); ++i){
                if(!iHave(i)){
                    complete = false;
                    break;
                }
            }
            if(complete){
                //start seeding people (ayo pause?)
                seed_deadline = now + std::chrono::seconds(SEED_SECONDS);
                double seconds = std::chrono::duration<double>(now - downloadStart).count();
                char summary[128];
                std::snprintf(summary, sizeof(summary), "Download complete: %.1f MB in %.1fs (%.2f MB/s average)\n", totalDownloaded / (1024.0 * 1024), seconds, seconds > 0 ? totalDownloaded / (1024.0 * 1024) / seconds : 0.0);
                std::cout << summary;
                std::cout << "Seeding for " << SEED_SECONDS << " seconds.\n";
                reannounce("completed");
                now = Clock::now();
            }
        }
        if(seed_deadline && now >= *seed_deadline){
            std::cout << "Finished seeding.\n";
            break;
        }

        if (now >= next_interval) {
            intervalCall();
            now = Clock::now();
            //skip missed intervals instead of running a bunch of calls at once
            next_interval += ((now - next_interval) / interval + 1) * interval;
        }

        // Regular reannounce or early reannounce if every peer is gone
        if (now >= me.timeout_deadline || (activePeers.empty() && now - lastAnnounce >= announceGap(announceResponse.min_interval))) {
            reannounce("");
            now = Clock::now();
        }

        //replace peers we lost, the connects finish in later loops
        bool slotsFree = activePeers.size() + connecting.size() < MAX_ACTIVE_PEERS;
        if (slotsFree && now >= next_top_up) {
            sendHandshakes(announceResponse.peers);
            next_top_up = now + topUpGap;
            slotsFree = activePeers.size() + connecting.size() < MAX_ACTIVE_PEERS;
        }

        std::vector<pollfd> poll_fds;
        //listener is index 0, then activePeers, then pending connects
        poll_fds.push_back({listener.fd, POLLIN, 0});
        //poll each connected peer for incoming data
        for (const auto& peer : activePeers)
            poll_fds.push_back({peer.socket_fd, POLLIN, 0});
        //a pending connect is done (or failed) when its socket becomes writable
        const size_t activeCount = activePeers.size();
        const size_t connectingCount = connecting.size();
        for (const auto& pending : connecting)
            poll_fds.push_back({pending.peer.socket_fd, POLLOUT, 0});

        //wake up for whichever comes first, even if no socket has anything
        auto wakeup = seed_deadline ? std::min(next_interval, *seed_deadline) : next_interval;
        for (const auto& pending : connecting)
            wakeup = std::min(wakeup, pending.deadline);//so connects time out on time
        if (slotsFree)
            wakeup = std::min(wakeup, next_top_up);
        auto timeout = std::chrono::ceil<std::chrono::milliseconds>(wakeup - Clock::now());
        int ready = poll(poll_fds.data(), poll_fds.size(),
                         timeout.count() > 0 ? static_cast<int>(timeout.count()) : 0);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            std::cerr << "poll failed: " << std::strerror(errno) << '\n';
            result = -1;
            break;
        }
        if(poll_fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)){
            std::cerr << "peer listener failed\n";
            result = -1;
            break;
        }

        //go backwards so removing a peer doesn't change the indexes we still need to process
        for (size_t i = activeCount; i > 0; --i) {
            short events = poll_fds[i].revents;
            if (events == 0)
                continue;

            Peer& peer = activePeers[i - 1];
            bool disconnected = (events & (POLLERR | POLLNVAL)) != 0;
            bool skipReconnect = false;
            if (events & (POLLIN | POLLHUP)) {
                char buffer[4096];
                ssize_t received;
                do {
                    received = recv(peer.socket_fd, buffer, sizeof(buffer), 0);
                } while (received < 0 && errno == EINTR);

                if (received > 0) {
                    VLOG << "Received " << received << " bytes from " << peer.ip << ':' << peer.port << '\n';

                    int messageResult = handleMessage(buffer, received, &peer);
                    if(messageResult == STORAGE_ERROR){
                        //smth broke and it doesnt have to do with the peer
                        std::cerr << "Stopping client after storage or verification failure.\n";
                        result = -1;
                        break;
                    }
                    if (messageResult < 0) {
                        //if handlers return errors, remove the peer here so the list stays valid
                        std::cerr << "Unable to handle message from " << peer.ip << ':' << peer.port << '\n';
                        disconnected = true;
                        skipReconnect = true;
                    }
                } else if (received == 0 ||
                           (errno != EAGAIN && errno != EWOULDBLOCK)) {
                    disconnected = true;
                }
            }

            if (disconnected) {
                std::cout << "Peer disconnected: " << peer.ip << ':' << peer.port << '\n';
                close(peer.socket_fd);
                removePeer(peer.socket_fd, skipReconnect);
            }
        }

        if(result < 0)
            break;
        //after the peer loop, so new peers don't shift the indexes it used
        finishConnections(poll_fds, 1 + activeCount, connectingCount);
        if((poll_fds[0].revents & POLLIN) && acceptPeers(listener.fd) < 0){
            result = -1;
            break;
        }
    }

    printUploadSummary();

    // Tell the tracker we're leaving
    reannounce("stopped");

    for(const auto& peer : activePeers)
        close(peer.socket_fd);
    activePeers.clear();
    for(const auto& pending : connecting)
        close(pending.peer.socket_fd);
    connecting.clear();
    return result;
}