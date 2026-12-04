// One transactional write of executePlan(): write, read back, and the way
// back. Shared by core.cpp and fabric.cpp.
#pragma once

#include <functional>
#include <string>

#include "json.h"

namespace nvtune {

struct Verification {
    bool ok = true;         // read-back matches (or could not be checked, see verified)
    bool verified = true;   // false: no read-back path, result is unverified
    std::string message;
    Json readback;
};

struct Step {
    std::string name;
    Json before;
    Json target;
    std::function<void()> write;
    std::function<Verification()> verify;
    std::function<void()> undo;
    std::function<Verification()> verifyUndo;
};

}  // namespace nvtune
