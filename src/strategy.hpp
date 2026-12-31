#pragma once

#include <cstddef>
#include <cstdint>

struct Peer;

constexpr uint32_t BLOCK_SIZE = 16 * 1024;//max block size we request
constexpr size_t MAX_BLOCK_REQUESTS = 20;//max outstanding block requests per peer

void initStrategy();//set up piece tracking
void releasePiece(Peer& peer);//make this peer's piece available again
void completePiece(Peer& peer);//mark a verified piece done
int updateDownload(Peer& peer);//update interest and request the next block
