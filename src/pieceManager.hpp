#include <string>
#include <vector>
#include "torrent.hpp"

enum class PieceState { Missing, InProgress, Done };

struct PieceManager {
    const Torrent& t;
    std::vector<PieceState> state;          // one per piece
    // Pick a piece this peer has that nobody else is working on
    int pick_piece(const std::vector<bool>& peer_has);
    void mark_done(int index);
    void mark_failed(int index);            // hash mismatch or peer dropped → back to Missing
    bool all_done() const;
};

struct PieceBuffer {
    int index;
    std::string data;        // resized to t.piece_size(index)
    int64_t received = 0;    // bytes filled so far
};



