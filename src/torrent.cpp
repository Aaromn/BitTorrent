#include "torrent.hpp"
#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include "bencode.hpp"

int64_t Torrent::piece_size(size_t index) const {
    if (index + 1 < pieces.size()) 
        return piece_length;

    int64_t rem = total_length - piece_length * static_cast<int64_t>(pieces.size() - 1);
    return rem;
}

static std::vector<std::string> parse_path(const bencode::Value& v) {
    std::vector<std::string> out;
    for (const auto& part : v.as_list()) {
        out.push_back(part.as_string());
    }

    if (out.empty()) 
        throw std::runtime_error("torrent: empty file path");

    return out;
}

Torrent parse_torrent(const std::string& data) {
    bencode::Value root = bencode::decode(data);
    if (!root.is_dict()) 
        throw std::runtime_error("torrent: top level is not a dictionary");

    Torrent t;

    if (const auto* a = root.find("announce")) 
        t.announce = a->as_string();

    if (const auto* al = root.find("announce-list")) {
        for (const auto& tier : al->as_list()) {
            std::vector<std::string> urls;
            for (const auto& u : tier.as_list()) {
                urls.push_back(u.as_string());
            }

            if (!urls.empty()) 
                t.announce_list.push_back(std::move(urls));
        }
    }

    if (t.announce.empty() && !t.announce_list.empty()) 
        t.announce = t.announce_list[0][0];

    const bencode::Value& info = root.at("info");
    if (!info.is_dict()) 
        throw std::runtime_error("torrent: 'info' is not a dictionary");

    t.name = info.at("name").as_string();
    t.piece_length = info.at("piece length").as_int();
    if (t.piece_length <= 0) 
        throw std::runtime_error("torrent: invalid piece length");

    const std::string& pieces = info.at("pieces").as_string();
    if (pieces.size() % 20 != 0) {
        throw std::runtime_error("torrent: 'pieces' length is not a multiple of 20");
    }

    t.pieces.resize(pieces.size() / 20);
    for (size_t i = 0; i < t.pieces.size(); ++i) {
        std::copy_n(reinterpret_cast<const uint8_t*>(pieces.data()) + 20 * i, 20, t.pieces[i].begin());
    }

    if (const auto* len = info.find("length")) {
        // Single-file mode
        t.multi_file = false;
        t.total_length = len->as_int();
        t.files.push_back({{t.name}, t.total_length});
    } else if (const auto* files = info.find("files")) {
        // Multi-file mode
        t.multi_file = true;
        for (const auto& f : files->as_list()) {
            FileEntry fe;
            fe.length = f.at("length").as_int();
            fe.path = parse_path(f.at("path"));
            t.total_length += fe.length;
            t.files.push_back(std::move(fe));
        }
    } else {
        throw std::runtime_error("torrent: info has neither 'length' nor 'files'");
    }

    // Piece count must match total length
    int64_t expected = (t.total_length + t.piece_length - 1) / t.piece_length;
    if (expected != static_cast<int64_t>(t.pieces.size())) {
        throw std::runtime_error("torrent: piece count does not match total length");
    }

    // info_hash: SHA-1 over the info dictionary's bencoded bytes
    std::string_view raw_info = bencode::raw_dict_value(data, "info");
    t.info_hash = Sha1::hash(raw_info);
    return t;
}

Torrent load_torrent(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) 
        throw std::runtime_error("cannot open " + path);

    std::ostringstream ss;
    ss << in.rdbuf();
    return parse_torrent(ss.str());
}