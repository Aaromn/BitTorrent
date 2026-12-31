#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>
#include "sha1.hpp"

// A peer address as returned by the tracker
// peer_id only filled for non-compact responses
struct PeerAddr {
    std::string ip;  // dotted IPv4
    uint16_t port = 0;
    std::string peer_id;
};

struct AnnounceRequest {
    Sha1Digest info_hash{};
    std::string peer_id;  // exactly 20 bytes
    uint16_t port = 6881;
    int64_t uploaded = 0;
    int64_t downloaded = 0;
    int64_t left = 0;
    std::string event;  // "started", "completed", "stopped", or ""
    int numwant = 50;
};

struct AnnounceResponse {
    int64_t interval = 0;      // seconds to wait before re-announcing
    int64_t min_interval = 0;  // 0 if the tracker didn't send one
    int64_t complete = -1;     // seeders
    int64_t incomplete = -1;   // leechers
    std::string tracker_id;    // echo back in later announces
    std::vector<PeerAddr> peers;
};

class TrackerError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Random peer id followed by 12 random digits
std::string generate_peer_id();

// Percent-encode arbitrary bytes for a URL query
std::string url_encode(const std::string& bytes);

// Build the full announce URL (announce + query string)
std::string build_announce_url(const std::string& announce, const AnnounceRequest& req);

// Send the announce over HTTP and parse the reply
AnnounceResponse announce(const std::string& announce_url, const AnnounceRequest& req);

// Parse a bencoded tracker response body
AnnounceResponse parse_announce_response(const std::string& body);