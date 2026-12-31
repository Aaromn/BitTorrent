#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "sha1.hpp"

struct FileEntry {
    std::vector<std::string> path;  // path components, relative to Torrent::name
    int64_t length = 0;
};

struct Torrent {
    std::string announce;                                 // primary tracker URL
    std::vector<std::vector<std::string>> announce_list;  // BEP 12 tiers

    std::string name;  // file name (single-file) or directory name (multi-file)
    int64_t piece_length = 0;
    std::vector<Sha1Digest> pieces;  // one 20-byte SHA-1 per piece
    int64_t total_length = 0;        // sum of all file lengths

    bool multi_file = false;
    std::vector<FileEntry> files;  // single-file torrents get one entry: {{name}, length}

    Sha1Digest info_hash{};  // SHA-1 of the bencoded info dictionary

    size_t num_pieces() const { return pieces.size(); }
    int64_t piece_size(size_t index) const;
};

// Parse a .torrent file's raw bytes
Torrent parse_torrent(const std::string& data);

// Read a file from disk and parse it
Torrent load_torrent(const std::string& path);