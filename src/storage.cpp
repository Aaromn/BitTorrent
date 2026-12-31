#include "storage.hpp"
#include "log.hpp"

#include "sha1.hpp"
#include "torrent.hpp"

#include <arpa/inet.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>

extern Torrent torrent;

namespace {

//the piece currently being assembled from its blocks
struct PieceBuffer {
    int64_t index = -1;//-1 when nothing is buffered
    std::string data;//sized to the piece once the first block arrives
    uint64_t received = 0;//bytes filled so far, blocks must arrive in order
};

PieceBuffer buffer;

void resetBuffer(){
    buffer.index = -1;
    buffer.data.clear();
    buffer.received = 0;
}

//reject path parts that could escape the download directory
bool safePathPart(const std::string& part){
    return !part.empty() && part != "." && part != ".." && part.find('/') == std::string::npos &&
           part.find('\0') == std::string::npos;
}

//where a file from the torrent lives on disk
//single-file torrents are saved as <name>, multi-file torrents as <name>/<path...>
bool filePath(const FileEntry& file, std::filesystem::path& out){
    if(!safePathPart(torrent.name))
        return false;
    out = torrent.multi_file ? std::filesystem::path(torrent.name) : std::filesystem::path();
    for(const auto& part : file.path){
        if(!safePathPart(part))
            return false;
        out /= part;
    }
    return true;
}

//write all of data at offset, retrying short writes
bool writeAll(int fd, const char* data, size_t length, off_t offset){
    while(length > 0){
        ssize_t written = pwrite(fd, data, length, offset);
        if(written < 0){
            if(errno == EINTR)
                continue;
            return false;
        }
        data += written;
        length -= static_cast<size_t>(written);
        offset += written;
    }
    return true;
}

//write a verified piece at its place in the torrent's byte stream
//a piece can start in one file and end in later ones, so split it at file boundaries
bool savePiece(int64_t index, const std::string& data){
    int64_t pieceStart = index * torrent.piece_length;
    int64_t pieceEnd = pieceStart + static_cast<int64_t>(data.size());
    int64_t fileStart = 0;

    for(const auto& file : torrent.files){
        int64_t fileEnd = fileStart + file.length;
        int64_t start = std::max(pieceStart, fileStart);
        int64_t end = std::min(pieceEnd, fileEnd);

        if(start < end){
            std::filesystem::path path;
            if(!filePath(file, path)){
                std::cerr << "Refusing to write file with unsafe path in torrent\n";
                return false;
            }

            std::error_code ec;
            if(path.has_parent_path())
                std::filesystem::create_directories(path.parent_path(), ec);
            if(ec){
                std::cerr << "Could not create directory " << path.parent_path() << ": " << ec.message() << '\n';
                return false;
            }

            int fd = open(path.c_str(), O_WRONLY | O_CREAT, 0644);
            if(fd < 0){
                std::cerr << "Could not open " << path << ": " << std::strerror(errno) << '\n';
                return false;
            }
            bool ok = writeAll(fd, data.data() + (start - pieceStart),
                               static_cast<size_t>(end - start), static_cast<off_t>(start - fileStart));
            int error = errno;
            close(fd);
            if(!ok){
                std::cerr << "Could not write " << path << ": " << std::strerror(error) << '\n';
                return false;
            }
        }

        if(fileEnd >= pieceEnd)
            break;
        fileStart = fileEnd;
    }
    return true;
}

}

//message layout: <length:4><id=7:1><index:4><begin:4><block data>
int writeBlockToFile(char* message){
    uint32_t length_n, index_n, begin_n;
    std::memcpy(&length_n, message, sizeof(length_n));
    std::memcpy(&index_n, message + 5, sizeof(index_n));
    std::memcpy(&begin_n, message + 9, sizeof(begin_n));
    uint32_t length = ntohl(length_n);
    uint32_t index = ntohl(index_n);
    uint32_t begin = ntohl(begin_n);

    if(length < 9 || index >= torrent.num_pieces()){
        std::cerr << "Malformed block for storage\n";
        resetBuffer();
        return -1;
    }
    uint64_t blockLength = length - 9;
    uint64_t pieceSize = static_cast<uint64_t>(torrent.piece_size(index));

    //start a new piece, dropping any leftover partial piece
    if(buffer.index != static_cast<int64_t>(index)){
        resetBuffer();
        buffer.index = index;
        buffer.data.assign(pieceSize, '\0');
    }

    if(begin != buffer.received || buffer.received + blockLength > pieceSize){
        std::cerr << "Block for piece " << index << " at offset " << begin << " is out of order or too long\n";
        resetBuffer();
        return -1;
    }

    std::memcpy(&buffer.data[begin], message + 13, blockLength);
    buffer.received += blockLength;
    if(buffer.received < pieceSize)
        return 0;

    //the whole piece is here, check it before anything touches the disk
    if(Sha1::hash(buffer.data) != torrent.pieces[index]){
        std::cerr << "Piece " << index << " failed its hash check\n";
        resetBuffer();
        return HASH_MISMATCH;
    }

    bool saved = savePiece(index, buffer.data);
    resetBuffer();
    if(!saved)
        return -1;

    VLOG << "Verified and saved piece " << index << '\n';
    return 0;
}

//read a block of a piece we already have, for sending to a peer
//the block can span files, so read each part from the file that holds it
//returns an empty vector if the request is out of range or the data can't be read
std::vector<uint8_t> readBlockFromFile(int pieceIndex, int blockOffset, int blockLength){
    if(pieceIndex < 0 || static_cast<size_t>(pieceIndex) >= torrent.num_pieces() ||
       blockOffset < 0 || blockLength <= 0 ||
       static_cast<int64_t>(blockOffset) + blockLength > torrent.piece_size(pieceIndex)){
        std::cerr << "Block read out of range: piece " << pieceIndex << ", offset " << blockOffset
                  << ", length " << blockLength << '\n';
        return {};
    }

    std::vector<uint8_t> block(static_cast<size_t>(blockLength));
    int64_t blockStart = static_cast<int64_t>(pieceIndex) * torrent.piece_length + blockOffset;
    int64_t blockEnd = blockStart + blockLength;
    int64_t fileStart = 0;

    for(const auto& file : torrent.files){
        int64_t fileEnd = fileStart + file.length;
        int64_t start = std::max(blockStart, fileStart);
        int64_t end = std::min(blockEnd, fileEnd);

        if(start < end){
            std::filesystem::path path;
            if(!filePath(file, path)){
                std::cerr << "Refusing to read file with unsafe path in torrent\n";
                return {};
            }

            int fd = open(path.c_str(), O_RDONLY);
            if(fd < 0){
                std::cerr << "Could not open " << path << ": " << std::strerror(errno) << '\n';
                return {};
            }

            //pread can return less than asked for, so keep reading until this part is filled
            uint8_t* out = block.data() + (start - blockStart);
            size_t remaining = static_cast<size_t>(end - start);
            off_t offset = static_cast<off_t>(start - fileStart);
            while(remaining > 0){
                ssize_t got = pread(fd, out, remaining, offset);
                if(got < 0 && errno == EINTR)
                    continue;
                if(got <= 0){
                    std::cerr << "Could not read " << path << ": "
                              << (got < 0 ? std::strerror(errno) : "file is shorter than expected") << '\n';
                    close(fd);
                    return {};
                }
                out += got;
                remaining -= static_cast<size_t>(got);
                offset += got;
            }
            close(fd);
        }

        if(fileEnd >= blockEnd)
            break;
        fileStart = fileEnd;
    }
    return block;
}
