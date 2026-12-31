#include "pieceManager.hpp"
#include <stdexcept>   


void PieceManager::mark_done(int index) {
    if (index < 0 || static_cast<size_t>(index) >= state.size())
        throw std::out_of_range("bad piece index " + std::to_string(index));
    state[index] = PieceState::Done;
}


void PieceManager::mark_failed(int index) {
    if (index < 0 || static_cast<size_t>(index) >= state.size())
        throw std::out_of_range("bad piece index " + std::to_string(index));
    state[index] = PieceState::Missing;
}


// Pick a piece this peer has that nobody else is working on.
// Marks it InProgress so other peers skip it, and returns its index.
// Returns -1 if this peer has nothing we still need.
int PieceManager::pick_piece(const std::vector<bool>& peer_has) {
    for (size_t i = 0; i < state.size(); i++) {
        // peer_has can be shorter than state (missing bitfield / few "have"s)
        // or longer (bitfields are padded to a multiple of 8 bits)
        bool peer_has_it = i < peer_has.size() && peer_has[i];

        if (peer_has_it && state[i] == PieceState::Missing) {
            state[i] = PieceState::InProgress;
            return static_cast<int>(i);
        }
    }

    return -1;
}



