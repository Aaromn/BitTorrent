CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pedantic
BUILD    := build

SRCS     := src/bencode.cpp src/sha1.cpp src/torrent.cpp src/tracker.cpp src/messages.cpp src/pieceManager.cpp src/strategy.cpp src/storage.cpp src/main.cpp
OBJS     := $(SRCS:src/%.cpp=$(BUILD)/%.o)

.PHONY: all clean

all: $(BUILD)/bittorrent

$(BUILD)/%.o: src/%.cpp src/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/bittorrent: $(OBJS) $(BUILD)/main.o
	$(CXX) $(CXXFLAGS) $(OBJS) -o $@

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)