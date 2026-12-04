// Command-line front end. Platform independent: the backend comes from a
// factory, so the unit tests can run whole commands against the mock.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "backend.h"
#include "override_host.h"

namespace nvtune {

constexpr const char* kToolVersion = "0.4.1";

// mock == true when the user passed --mock.
using BackendFactory = std::function<std::shared_ptr<IGpuBackend>(bool mock)>;

struct AppResult {
    int exitCode = 0;
    std::string output;  // exactly one line of JSON, no trailing newline
};

// The registry/OS side of "override" commands; mock == true for --mock, which
// must return an in-memory host.
using OverrideHostFactory = std::function<std::shared_ptr<IOverrideHost>(bool mock)>;

AppResult runApp(const std::vector<std::string>& args, const BackendFactory& factory);
AppResult runApp(const std::vector<std::string>& args, const BackendFactory& factory,
                 const OverrideHostFactory& hostFactory);

}  // namespace nvtune
