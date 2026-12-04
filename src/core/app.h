// Command-line front end. Platform independent: the backend comes from a
// factory, so the unit tests can run whole commands against the mock.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "backend.h"

namespace nvtune {

constexpr const char* kToolVersion = "0.2.1";

// mock == true when the user passed --mock.
using BackendFactory = std::function<std::shared_ptr<IGpuBackend>(bool mock)>;

struct AppResult {
    int exitCode = 0;
    std::string output;  // exactly one line of JSON, no trailing newline
};

AppResult runApp(const std::vector<std::string>& args, const BackendFactory& factory);

}  // namespace nvtune
