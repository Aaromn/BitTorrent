#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <netinet/in.h>
#include <string>
#include <vector>

#include "sha1.hpp"
#include "tracker.hpp"
#include "torrent.hpp"

using Clock = std::chrono::steady_clock;

struct BlockRequest {
    uint32_t piece_index;
    uint32_t offset;
    uint32_t length;
    Clock::time_point deadline;
};

struct Peer {
    std::string ip;
    uint16_t port = 0;
    std::string peer_id;
    int socket_fd = -1;
    std::chrono::steady_clock::time_point timeout_deadline{};
    std::vector<uint8_t> bitfield;
    std::vector<char> messageBuffer;//tcp can be fragmented

    bool am_choking = true;
    bool am_interested = false;
    bool peer_choking = true;
    bool peer_interested = false;

    bool bitfieldSent = false;//have u sent them ur bitfield yet
    bool handshake_complete = false;//don't process messages until the handshake is checked
    bool incoming = false;//peer connected to our listener
    bool sentKeepAlive = false;//so u don't clog the network with repeated keepalives
    int goodBoy = 10;//how well peer is behaving, higher is better
    uint64_t downloaded_interval = 0;//bytes this peer sent us during the current interval
    uint64_t uploaded_since_progress = 0;//bytes we sent this peer since the last progress line
    int64_t downloading_piece = -1;//piece reserved for this peer, -1 if none
    std::map<uint32_t, std::vector<char>> piece_blocks;//received blocks indexed by offset
    uint64_t received_bytes = 0;
    uint64_t next_request_offset = 0;
    std::vector<BlockRequest> block_requests;//requests waiting for a response
    std::vector<BlockRequest> canceled_requests;//late blocks from requests canceled by a choke
    Clock::time_point last_sent{};//last outgoing message, for keepalives
};

extern Peer me;//yourself, sent in handshakes and stuff
extern std::vector<Peer> activePeers;//peers you're currently talking to, with state info

//initial message sent to the peer to initiate the connection
struct HandshakeMessage {
    uint32_t length = 68;
    char msg[68]{};

    HandshakeMessage();
};

Peer initPeer(PeerAddr pros_peer);
void initPeer(Peer& peer);
int findPeer(const std::string& peer_id);
int findPeer(int sockfd);
std::vector<uint8_t> initBitfield();
bool iHave(size_t piece_index);
int addToBitfield(Peer *peer, size_t piece_index);
//starts non-blocking connects; the main poll loop finishes them and sends the handshake
int sendHandshakes(const std::vector<PeerAddr>& peersh, const PeerAddr* skip = nullptr);
int recieveHandshake(char* message, Peer* peer);

int sendKeepAlive(Peer* peer);
int recieveKeepAlive(char* message, Peer* peer);
int sendChoke(Peer* peer);
int recieveChoke(char* message, Peer* peer);
int sendUnchoke(Peer* peer);
int recieveUnchoke(char* message, Peer* peer);
int sendInterested(Peer* peer);
int recieveInterested(char* message, Peer* peer);
int sendNotInterested(Peer* peer);
int recieveNotInterested(char* message, Peer* peer);
int sendHave(Peer* peer, uint32_t piece_index);
int recieveHave(char* message, Peer* peer);
int sendBitfield(Peer* peer);
int recieveBitfield(char* message, Peer* peer);
int sendRequest(Peer* peer, uint32_t piece_index, uint32_t begin, uint32_t length_field);
int recieveRequest(char* message, Peer* peer);
int sendPiece(Peer* peer, uint32_t piece_index, uint32_t begin, const std::vector<uint8_t>& block);
int recieveBlock(char* message, Peer* peer);
int sendCancel(Peer* peer, uint32_t piece_index, uint32_t begin, uint32_t length_field);
int recieveCancel(char* message, Peer* peer);

int handleFullMessage(char* message, Peer* peer);
int handleMessage(char* message, size_t length, Peer* peer);
int messageMain(const Torrent &t, const AnnounceResponse& ar, const AnnounceRequest& arr);

