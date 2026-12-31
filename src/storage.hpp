#pragma once

#include <cstdint>
#include <vector>

constexpr int HASH_MISMATCH = -3;//piece data didn't match its SHA-1, the peer sent bad data

//accept one piece message; blocks arrive in order after the whole piece is received
//returns 0 when the block is buffered, or when the last block completes a verified, saved piece
//returns HASH_MISMATCH if the finished piece fails its SHA-1 check (nothing is written)
//returns -1 on a malformed block or a disk error
//any nonzero return discards the incomplete piece
int writeBlockToFile(char* message);
std::vector<uint8_t> readBlockFromFile(int pieceIndex, int blockOffset, int blockLength);
