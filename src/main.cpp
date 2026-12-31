#include <iostream>
#include <string>
#include <vector>
#include "log.hpp"
#include "messages.hpp"
#include "torrent.hpp"
#include "tracker.hpp"

static void usage(const char* prog) {
    std::cerr << "usage: " << prog << " info <file.torrent>\n       " << prog << " [-v] peers <file.torrent>\n"
              << "  -v, --verbose   log every message and block\n";
}

static int cmd_info(const std::string& path) {
    Torrent t = load_torrent(path);
    std::cout << "announce:     " << t.announce << "\n";
    if (!t.announce_list.empty()) {
        std::cout << "announce-list:\n";
        for (size_t i = 0; i < t.announce_list.size(); ++i) {
            for (const auto& url : t.announce_list[i]) {
                std::cout << "  tier " << i << ": " << url << "\n";
            }
        }
    }

    std::cout << "name:         " << t.name << "\n"
              << "mode:         " << (t.multi_file ? "multi-file" : "single-file") << "\n"
              << "total length: " << t.total_length << " bytes\n"
              << "piece length: " << t.piece_length << " bytes\n"
              << "pieces:       " << t.num_pieces() << " (last piece "
              << (t.num_pieces() ? t.piece_size(t.num_pieces() - 1) : 0) << " bytes)\n"
              << "info_hash:    " << to_hex(t.info_hash) << "\n";
    if (t.multi_file) {
        std::cout << "files:\n";
        for (const auto& f : t.files) {
            std::string p;
            for (const auto& part : f.path) {
                p += (p.empty() ? "" : "/") + part;
            }

            std::cout << "  " << p << " (" << f.length << " bytes)\n";
        }
    }

    return 0;
}

// Announce to the tracker once, print the peers it returns, and start the message protocol
static int cmd_peers(const std::string& path) {
    Torrent t = load_torrent(path);
    if (t.announce.empty())
        throw std::runtime_error("torrent has no announce URL");

    AnnounceRequest req;
    req.info_hash = t.info_hash;
    req.peer_id = generate_peer_id();
    req.port = 6881;
    req.left = t.total_length;
    req.event = "started";

    std::cout << "announcing to " << t.announce << "\n";
    AnnounceResponse r = announce(t.announce, req);
    std::cout << "interval: " << r.interval << "s";
    if (r.complete >= 0)
        std::cout << ", seeders: " << r.complete << ", leechers: " << r.incomplete;

    std::cout << ", " << r.peers.size() << " peers\n";
    for (const auto& p : r.peers){
        VLOG << "  " << p.ip << ":" << p.port << "\n";
    }

    //start the message protocol with the peers returned by tracker
    return messageMain(t, r, req);
}

int main(int argc, char** argv) {
    // check for -v flag
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-v" || arg == "--verbose")
            verbose = true;
        else
            args.push_back(arg);
    }

    if (args.empty()) {
        usage(argv[0]);
        return 1;
    }

    const std::string& cmd = args[0];
    try {
        if (cmd == "info" && args.size() == 2)
            return cmd_info(args[1]);
        if (cmd == "peers" && args.size() == 2)
            return cmd_peers(args[1]);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    usage(argv[0]);
    return 1;
}