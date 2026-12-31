#pragma once
#include <iostream>

// Set by the -v flag in main, off by default
inline bool verbose = false;

// When verbose is off the line isn't formatted
#define VLOG if (!verbose) {} else std::cout