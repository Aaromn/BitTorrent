#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

using Sha1Digest = std::array<uint8_t, 20>;

class Sha1 {
public:
    Sha1();
    void update(const void* data, size_t len);
    void update(std::string_view s) { update(s.data(), s.size()); }
    Sha1Digest finish();

    static Sha1Digest hash(std::string_view s) {
        Sha1 h;
        h.update(s);
        return h.finish();
    }

private:
    void process_block(const uint8_t* block);

    uint32_t h_[5];
    uint8_t buf_[64];
    size_t buf_len_ = 0;
    uint64_t total_len_ = 0;  // bytes
};

// Lowercase hex string of a digest
std::string to_hex(const uint8_t* data, size_t len);
inline std::string to_hex(const Sha1Digest& d) { return to_hex(d.data(), d.size()); }