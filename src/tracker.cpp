#include "tracker.hpp"
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <random>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "bencode.hpp"

namespace {
    constexpr int kTimeoutMs = 10000;         // connect / read timeout
    constexpr size_t kMaxResponse = 4 << 20;  // refuse large replies

    struct Url {
        std::string host;
        std::string port;
        std::string path_and_query;  // starts with '/'
    };

    // Minimal parser for http://host[:port][/path][?query]
    Url parse_http_url(const std::string& url) {
        const std::string scheme = "http://";
        if (url.compare(0, scheme.size(), scheme) != 0)
            throw TrackerError("only http:// trackers are supported: " + url);

        std::string rest = url.substr(scheme.size());
        size_t slash = rest.find_first_of("/?");
        std::string authority = rest.substr(0, slash);
        Url u;
        u.path_and_query = slash == std::string::npos ? "/" : rest.substr(slash);
        if (u.path_and_query[0] == '?')
            u.path_and_query = "/" + u.path_and_query;

        if (!authority.empty() && authority[0] == '[') {  // IPv6
            size_t close = authority.find(']');
            if (close == std::string::npos)
                throw TrackerError("bad IPv6 host in " + url);

            u.host = authority.substr(1, close - 1);
            if (close + 1 < authority.size() && authority[close + 1] == ':')
                u.port = authority.substr(close + 2);
        } else {
            size_t colon = authority.rfind(':');
            u.host = authority.substr(0, colon);
            if (colon != std::string::npos)
                u.port = authority.substr(colon + 1);
        }

        if (u.port.empty())
            u.port = "80";

        if (u.host.empty())
            throw TrackerError("no host in " + url);

        return u;
    }

    // Wrapper so every early return/throw closes the socket
    struct Socket {
        int fd = -1;
        ~Socket() {
            if (fd >= 0)
                close(fd);
        }
    };

    // Connect with a timeout, non-blocking connect, then poll
    void connect_with_timeout(Socket& s, const Url& u) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        int rc = getaddrinfo(u.host.c_str(), u.port.c_str(), &hints, &res);
        if (rc != 0)
            throw TrackerError("cannot resolve " + u.host + ": " + gai_strerror(rc));

        // Try each resolved address (IPv4 and IPv6)
        std::string errors;
        for (addrinfo* ai = res; ai; ai = ai->ai_next) {
            char addr[INET6_ADDRSTRLEN] = "?";
            getnameinfo(ai->ai_addr, ai->ai_addrlen, addr, sizeof(addr), nullptr, 0, NI_NUMERICHOST);
            std::string last_err;

            int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (fd < 0)
                continue;

            int flags = fcntl(fd, F_GETFL, 0);
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);

            int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
            if (r < 0 && errno == EINPROGRESS) {
                pollfd p{fd, POLLOUT, 0};
                r = poll(&p, 1, kTimeoutMs);
                if (r == 1) {
                    int err = 0;
                    socklen_t len = sizeof(err);
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
                    r = err == 0 ? 0 : -1;
                    if (err)
                        last_err = std::strerror(err);
                } else {
                    last_err = "connect timed out";
                    r = -1;
                }
            } else if (r < 0) {
                last_err = std::strerror(errno);
            }

            if (r == 0) {
                fcntl(fd, F_SETFL, flags);  // back to blocking for simple send/recv
                timeval tv{kTimeoutMs / 1000, 0};
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                s.fd = fd;
                freeaddrinfo(res);
                return;
            }

            close(fd);
            errors += std::string(errors.empty() ? "" : "; ") + addr + ": " + last_err;
        }

        freeaddrinfo(res);
        throw TrackerError("cannot connect to " + u.host + ":" + u.port + " (" + errors + ")");
    }

    void send_all(int fd, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = send(fd, data.data() + sent, data.size() - sent, 0);
            if (n < 0 && errno == EINTR)
                continue;

            if (n <= 0)
                throw TrackerError(std::string("send failed: ") + std::strerror(errno));

            sent += static_cast<size_t>(n);
        }
    }

    // Read until the server closes the connection
    std::string recv_all(int fd) {
        std::string out;
        char buf[8192];
        while (true) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n < 0 && errno == EINTR)
                continue;
            
            if (n < 0)
                throw TrackerError(std::string("recv failed: ") + std::strerror(errno));
            
            if (n == 0)
                break;

            out.append(buf, static_cast<size_t>(n));
            if (out.size() > kMaxResponse)
                throw TrackerError("tracker response too large");
        }

        return out;
    }

    std::string to_lower(std::string s) {
        for (auto& c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        
        return s;
    }

    // Undo "Transfer-Encoding: chunked"
    std::string dechunk(const std::string& body) {
        std::string out;
        size_t pos = 0;
        while (true) {
            size_t eol = body.find("\r\n", pos);
            if (eol == std::string::npos)
                throw TrackerError("malformed chunked body");
            
            size_t size = std::stoul(body.substr(pos, eol - pos), nullptr, 16);
            pos = eol + 2;
            if (size == 0)
                break;
            
            if (pos + size > body.size())
                throw TrackerError("truncated chunked body");
        
            out.append(body, pos, size);
            pos += size + 2;  // skip data + trailing CRLF
        }

        return out;
    }

    // Split a raw HTTP response into its body
    std::string extract_http_body(const std::string& resp) {
        size_t header_end = resp.find("\r\n\r\n");
        if (header_end == std::string::npos)
            throw TrackerError("malformed HTTP response (no header terminator)");

        std::string headers = resp.substr(0, header_end);
        std::string body = resp.substr(header_end + 4);

        // Status line: HTTP/1.x <code> <reason>
        size_t sp = headers.find(' ');
        if (headers.compare(0, 5, "HTTP/") != 0 || sp == std::string::npos)
            throw TrackerError("malformed HTTP status line");

        int status = std::atoi(headers.c_str() + sp + 1);
        if (status != 200) {
            std::string line = headers.substr(0, headers.find("\r\n"));
            throw TrackerError("tracker returned " + line);
        }

        if (to_lower(headers).find("transfer-encoding: chunked") != std::string::npos)
            body = dechunk(body);

        return body;
    }

    std::string format_ipv4(const unsigned char* p) {
        return std::to_string(p[0]) + "." + std::to_string(p[1]) + "." + std::to_string(p[2]) + "." + std::to_string(p[3]);
    }

    // Compact peers: 6 bytes each = 4-byte IPv4 + 2-byte big-endian port
    void append_compact_peers(const unsigned char* p, size_t len, std::vector<PeerAddr>& out) {
        if (len % 6 != 0)
            throw TrackerError("compact peers length is not a multiple of 6");

        for (size_t i = 0; i < len; i += 6) {
            PeerAddr pa;
            pa.ip = format_ipv4(p + i);
            pa.port = static_cast<uint16_t>((p[i + 4] << 8) | p[i + 5]);
            if (pa.port != 0)
                out.push_back(pa);
        }
    }

    // UDP tracker protocol
    constexpr uint64_t kUdpProtocolId = 0x41727101980ULL;  // constant for connect
    constexpr uint32_t kActionConnect = 0;
    constexpr uint32_t kActionAnnounce = 1;
    constexpr uint32_t kActionError = 3;
    constexpr int kUdpMaxTries = 4;  // waits of 3, 6, 12, and 24 seconds
    constexpr int kUdpBaseTimeoutMs = 3000;
    constexpr int kConnIdLifetimeSec = 60;  // connection ids expire after one minute

    // Big-endian packing helpers
    void put_u32(std::string& b, uint32_t v) {
        for (int s = 24; s >= 0; s -= 8) {
            b += static_cast<char>((v >> s) & 0xFF);
        }
    }

    void put_u64(std::string& b, uint64_t v) {
        for (int s = 56; s >= 0; s -= 8) {
            b += static_cast<char>((v >> s) & 0xFF);
        }
    }

    uint32_t get_u32(const unsigned char* p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    }

    uint64_t get_u64(const unsigned char* p) {
        return (uint64_t(get_u32(p)) << 32) | get_u32(p + 4);
    }

    uint32_t random_u32() {
        static std::mt19937 gen(std::random_device{}());

        return static_cast<uint32_t>(gen());
    }

    // udp://host:port/something -> host, port
    void parse_udp_url(const std::string& url, std::string& host, std::string& port) {
        std::string rest = url.substr(6);  // after "udp://"
        rest = rest.substr(0, rest.find('/'));
        size_t colon = rest.rfind(':');
        if (colon == std::string::npos || colon + 1 == rest.size())
            throw TrackerError("UDP tracker URL needs a port: " + url);

        host = rest.substr(0, colon);
        port = rest.substr(colon + 1);
        if (host.empty())
            throw TrackerError("no host in " + url);
    }

    // Connect UDP socket to the tracker
    void open_udp_socket(Socket& s, const std::string& host, const std::string& port) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
        if (rc != 0)
            throw TrackerError("cannot resolve " + host + ": " + gai_strerror(rc));

        for (addrinfo* ai = res; ai; ai = ai->ai_next) {
            int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (fd < 0)
                continue;

            if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
                s.fd = fd;
                freeaddrinfo(res);

                return;
            }

            close(fd);
        }

        freeaddrinfo(res);
        throw TrackerError("cannot open UDP socket to " + host + ":" + port);
    }

    // Send packet and wait for a reply
    std::string udp_transact(int fd, const std::string& packet, uint32_t txn, int timeout_ms) {
        if (send(fd, packet.data(), packet.size(), 0) < 0)
            throw TrackerError(std::string("UDP send failed: ") + std::strerror(errno));

        unsigned char buf[2048];  // roughly 300 peers
        while (true) {
            pollfd p{fd, POLLIN, 0};
            int r = poll(&p, 1, timeout_ms);
            if (r < 0 && errno == EINTR)
                continue;

            if (r <= 0)
                return "";  // time out or poll error, caller retries

            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n < 0) {
                if (errno == ECONNREFUSED)  // nothing is listening on that port
                    throw TrackerError("UDP tracker refused connection (nothing listening on that port)");

                if (errno == EINTR)
                    continue;

                throw TrackerError(std::string("UDP recv failed: ") + std::strerror(errno));
            }

            if (n < 8 || get_u32(buf + 4) != txn)
                continue;  // too short or a stale reply

            if (get_u32(buf) == kActionError)
                throw TrackerError("tracker failure: " + std::string(reinterpret_cast<char*>(buf + 8), n - 8));

            return std::string(reinterpret_cast<char*>(buf), n);
        }
    }

    uint32_t udp_event_code(const std::string& event) {
        if (event == "completed")
            return 1;

        if (event == "started")
            return 2;

        if (event == "stopped")
            return 3;

        return 0;
    }

    AnnounceResponse udp_announce(const std::string& url, const AnnounceRequest& req) {
        std::string host, port;
        parse_udp_url(url, host, port);
        Socket s;
        open_udp_socket(s, host, port);

        uint64_t conn_id = 0;
        time_t conn_time = 0;  // 0 = no valid connection id
        const uint32_t key = random_u32();  // lets the tracker recognize us if our IP changes

        for (int attempt = 0; attempt < kUdpMaxTries; ++attempt) {
            int timeout_ms = kUdpBaseTimeoutMs << attempt;

            // Step 1: get connection id
            if (conn_time == 0 || time(nullptr) - conn_time >= kConnIdLifetimeSec) {
                uint32_t txn = random_u32();
                std::string pkt;
                put_u64(pkt, kUdpProtocolId);
                put_u32(pkt, kActionConnect);
                put_u32(pkt, txn);

                std::string resp = udp_transact(s.fd, pkt, txn, timeout_ms);
                if (resp.empty())
                    continue;  // timed out, retry

                const auto* p = reinterpret_cast<const unsigned char*>(resp.data());
                if (resp.size() < 16 || get_u32(p) != kActionConnect)
                    throw TrackerError("bad UDP connect response");

                conn_id = get_u64(p + 8);
                conn_time = time(nullptr);
            }

            // Step 2: announce
            uint32_t txn = random_u32();
            std::string pkt;
            put_u64(pkt, conn_id);
            put_u32(pkt, kActionAnnounce);
            put_u32(pkt, txn);
            pkt.append(reinterpret_cast<const char*>(req.info_hash.data()), 20);
            pkt.append(req.peer_id, 0, 20);
            put_u64(pkt, static_cast<uint64_t>(req.downloaded));
            put_u64(pkt, static_cast<uint64_t>(req.left));
            put_u64(pkt, static_cast<uint64_t>(req.uploaded));
            put_u32(pkt, udp_event_code(req.event));
            put_u32(pkt, 0);  // IP address: 0 = use the packet's source address
            put_u32(pkt, key);
            put_u32(pkt, req.numwant > 0 ? static_cast<uint32_t>(req.numwant) : 0xFFFFFFFF);  // -1 = default
            pkt += static_cast<char>(req.port >> 8);
            pkt += static_cast<char>(req.port & 0xFF);

            std::string resp = udp_transact(s.fd, pkt, txn, timeout_ms);
            if (resp.empty())
                continue;

            // Reply
            const auto* p = reinterpret_cast<const unsigned char*>(resp.data());
            if (resp.size() < 20 || get_u32(p) != kActionAnnounce)
                throw TrackerError("bad UDP announce response");

            AnnounceResponse r;
            r.interval = get_u32(p + 8);
            r.incomplete = get_u32(p + 12);
            r.complete = get_u32(p + 16);

            size_t peer_bytes = (resp.size() - 20) / 6 * 6;
            append_compact_peers(p + 20, peer_bytes, r.peers);

            return r;
        }

        throw TrackerError("UDP tracker " + host + ":" + port + " did not respond after " + std::to_string(kUdpMaxTries) + " tries");
    }

    AnnounceResponse http_announce(const std::string& announce_url, const AnnounceRequest& req) {
        std::string full = build_announce_url(announce_url, req);
        Url u = parse_http_url(full);

        // HTTP/1.0 + Connection
        std::string host_header = u.host;
        if (u.host.find(':') != std::string::npos)
            host_header = "[" + u.host + "]";

        if (u.port != "80")
            host_header += ":" + u.port;

        std::string request = "GET " + u.path_and_query + " HTTP/1.0\r\n"
                              "Host: " + host_header + "\r\n"
                              "User-Agent: cmsc417-bittorrent/0.1\r\n"
                              "Accept-Encoding: identity\r\n"
                              "Connection: close\r\n\r\n";

        Socket s;
        connect_with_timeout(s, u);
        send_all(s.fd, request);
        std::string resp = recv_all(s.fd);

        return parse_announce_response(extract_http_body(resp));
    }
}

std::string generate_peer_id() {
    std::random_device rd;
    std::uniform_int_distribution<int> digit(0, 9);
    std::string id = "-BT0001-";
    while (id.size() < 20)
        id += static_cast<char>('0' + digit(rd));

    return id;
}

std::string url_encode(const std::string& bytes) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : bytes) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0xF];
        }
    }
    
    return out;
}

std::string build_announce_url(const std::string& announce, const AnnounceRequest& req) {
    if (req.peer_id.size() != 20)
        throw TrackerError("peer_id must be exactly 20 bytes");

    std::string info_hash(reinterpret_cast<const char*>(req.info_hash.data()), req.info_hash.size());
    std::string url = announce;
    url += announce.find('?') == std::string::npos ? '?' : '&';  // check for a passkey
    url += "info_hash=" + url_encode(info_hash);
    url += "&peer_id=" + url_encode(req.peer_id);
    url += "&port=" + std::to_string(req.port);
    url += "&uploaded=" + std::to_string(req.uploaded);
    url += "&downloaded=" + std::to_string(req.downloaded);
    url += "&left=" + std::to_string(req.left);
    url += "&compact=1";
    if (req.numwant > 0)
        url += "&numwant=" + std::to_string(req.numwant);

    if (!req.event.empty())
        url += "&event=" + req.event;

    return url;
}

AnnounceResponse parse_announce_response(const std::string& body) {
    bencode::Value root;
    try {
        root = bencode::decode(body);
    } catch (const bencode::Error& e) {
        throw TrackerError(std::string("tracker sent invalid bencode: ") + e.what());
    }

    if (!root.is_dict())
        throw TrackerError("tracker response is not a dictionary");

    if (const auto* fail = root.find("failure reason"))
        throw TrackerError("tracker failure: " + fail->as_string());

    AnnounceResponse r;
    r.interval = root.at("interval").as_int();
    if (const auto* v = root.find("min interval"))
        r.min_interval = v->as_int();

    if (const auto* v = root.find("complete"))
        r.complete = v->as_int();

    if (const auto* v = root.find("incomplete"))
        r.incomplete = v->as_int();
    
    if (const auto* v = root.find("tracker id"))
        r.tracker_id = v->as_string();

    const bencode::Value* peers = root.find("peers");
    if (!peers)
        return r;  // no peers key

    if (peers->is_string()) {
        // Compact: 6 bytes per peer
        const std::string& blob = peers->as_string();
        append_compact_peers(reinterpret_cast<const unsigned char*>(blob.data()), blob.size(), r.peers);
    } else if (peers->is_list()) {
        // Non-compact fallback (tracker ignored compact=1): list of {peer id, ip, port}
        for (const auto& p : peers->as_list()) {
            PeerAddr pa;
            pa.ip = p.at("ip").as_string();
            pa.port = static_cast<uint16_t>(p.at("port").as_int());
            if (const auto* id = p.find("peer id"))
                pa.peer_id = id->as_string();

            r.peers.push_back(pa);
        }
    } else {
        throw TrackerError("tracker 'peers' has unexpected type");
    }

    return r;
}

// Pick protocol from URL scheme
AnnounceResponse announce(const std::string& announce_url, const AnnounceRequest& req) {
    if (req.peer_id.size() != 20)
        throw TrackerError("peer_id must be exactly 20 bytes");

    if (announce_url.compare(0, 6, "udp://") == 0)
        return udp_announce(announce_url, req);

    if (announce_url.compare(0, 7, "http://") == 0)
        return http_announce(announce_url, req);

    throw TrackerError("unsupported tracker protocol: " + announce_url);
}