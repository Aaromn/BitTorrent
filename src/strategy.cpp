#include "strategy.hpp"

#include "messages.hpp"
#include "log.hpp"
#include "pieceManager.hpp"

#include <algorithm>
#include <climits>
#include <iostream>
#include <memory>
#include <stdexcept>

extern Torrent torrent;

static std::unique_ptr<PieceManager> pieceManager;//tracks which pieces are being downloaded

//set up piece tracking for the torrent
void initStrategy(){
    if(torrent.num_pieces() > INT_MAX){
        throw std::runtime_error("too many pieces for the piece manager");
    }

    pieceManager = std::make_unique<PieceManager>(
        PieceManager{torrent, std::vector<PieceState>(torrent.num_pieces(), PieceState::Missing)});

    std::cout << "Initialized strategy for " << torrent.num_pieces() << " pieces.\n";
}

//let another peer try to send us this piece if this peer chokes us or disconnects
void releasePiece(Peer& peer){
    if(peer.downloading_piece >= 0){
        pieceManager->mark_failed(static_cast<int>(peer.downloading_piece));
        VLOG << "Released piece " << peer.downloading_piece << " from peer: " << peer.ip << ':' << peer.port << '\n';
    }

    auto now = Clock::now();
    peer.canceled_requests.erase(
        std::remove_if(peer.canceled_requests.begin(), peer.canceled_requests.end(),
                       [now](const BlockRequest& request){ return request.deadline <= now; }),
        peer.canceled_requests.end());
    peer.canceled_requests.insert(peer.canceled_requests.end(), peer.block_requests.begin(), peer.block_requests.end());
    if(peer.canceled_requests.size() > MAX_BLOCK_REQUESTS * 16){
        peer.canceled_requests.erase(peer.canceled_requests.begin(),
                                    peer.canceled_requests.end() - MAX_BLOCK_REQUESTS * 16);
    }
    peer.downloading_piece = -1;
    peer.piece_blocks.clear();
    peer.received_bytes = 0;
    peer.next_request_offset = 0;
    peer.block_requests.clear();
}

void completePiece(Peer& peer){
    pieceManager->mark_done(static_cast<int>(peer.downloading_piece));
    peer.downloading_piece = -1;
    peer.piece_blocks.clear();
    peer.received_bytes = 0;
    peer.next_request_offset = 0;
    peer.block_requests.clear();
}

//update our interest in this peer and request the next block if we can
int updateDownload(Peer& peer){

    //find pieces this peer has that we still need
    std::vector<bool> available(torrent.num_pieces(), false);
    bool interested = false;
    for(size_t i = 0; i < torrent.num_pieces(); ++i){
        available[i] = i / 8 < peer.bitfield.size() &&
                       (peer.bitfield[i / 8] & (1u << (7 - i % 8))) != 0 &&
                       !iHave(i);
        interested = interested || available[i];
    }

    //change our interest in this peer based on the pieces they have and our current interest
    if(interested != peer.am_interested){
        if((interested ? sendInterested(&peer) : sendNotInterested(&peer)) < 0){
            return -1;
        }
        std::cout << (interested ? "Interested in peer: " : "No longer interested in peer: ")
                  << peer.ip << ':' << peer.port << '\n';
    }

    //if u cant get data then leave
    if(!interested || peer.peer_choking){
        return 0;
    }

    //pick_piece reserves the piece so other peers don't request it too
    if(peer.downloading_piece < 0){
        peer.downloading_piece = pieceManager->pick_piece(available);
        if(peer.downloading_piece >= 0){
            VLOG << "Picked piece " << peer.downloading_piece << " from peer: " << peer.ip << ':' << peer.port << '\n';
        }
    }
    if(peer.downloading_piece < 0){
        return 0;
    }

    const auto piece = static_cast<size_t>(peer.downloading_piece);
    const auto size = static_cast<uint64_t>(torrent.piece_size(piece));
    if(size > UINT32_MAX){
        throw std::runtime_error("piece too large for peer protocol offsets");
    }

    //keep several requests in flight to avoid waiting for RTTs
    while(peer.block_requests.size() < MAX_BLOCK_REQUESTS && peer.next_request_offset < size){
        uint32_t offset = static_cast<uint32_t>(peer.next_request_offset);
        uint32_t length = static_cast<uint32_t>(std::min<uint64_t>(BLOCK_SIZE, size - offset));
        if(sendRequest(&peer, static_cast<uint32_t>(piece), offset, length) < 0){
            return -1;
        }

        peer.block_requests.push_back({static_cast<uint32_t>(piece), offset, length,
                                       Clock::now() + std::chrono::seconds(30)});
        peer.next_request_offset += length;
        VLOG << "Requested piece " << piece << ", offset " << offset << ", length " << length << " from peer: " << peer.ip << ':' << peer.port << '\n';
    }
    return 0;
}
