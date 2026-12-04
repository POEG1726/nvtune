// Error type and process exit codes shared by every command.
#pragma once

#include <stdexcept>
#include <string>

#include "json.h"

namespace nvtune {

// Process exit codes. 0 is success; everything else is a failure that the
// caller (the gpuctl scripts) can branch on without parsing the message.
enum class ExitCode : int {
    Ok = 0,
    Error = 1,               // unexpected/internal error
    Usage = 2,               // bad command line or apply file
    Permission = 3,          // write requested without administrator rights
    Validation = 4,          // value out of range, non-monotonic curve, unknown point ...
    ReadbackMismatch = 5,    // write did not read back as requested; all changes were rolled back
    RollbackFailed = 6,      // a rollback itself failed: GPU state is NOT what it was before
    Driver = 7,              // driver library missing / driver call failed
    Device = 8,              // GPU selection problem (none, ambiguous, unsupported)
};

// Machine-readable error categories used in the "error.kind" JSON field.
struct NvtuneError : std::runtime_error {
    NvtuneError(ExitCode c, std::string k, const std::string& msg, Json d = Json())
        : std::runtime_error(msg), code(c), kind(std::move(k)), detail(std::move(d)) {}
    ExitCode code;
    std::string kind;
    Json detail;
};

inline NvtuneError usageError(const std::string& msg) { return NvtuneError(ExitCode::Usage, "usage", msg); }
inline NvtuneError validationError(const std::string& msg, Json d = Json()) {
    return NvtuneError(ExitCode::Validation, "validation", msg, std::move(d));
}
inline NvtuneError driverError(const std::string& msg, Json d = Json()) {
    return NvtuneError(ExitCode::Driver, "driver", msg, std::move(d));
}
inline NvtuneError deviceError(const std::string& msg, Json d = Json()) {
    return NvtuneError(ExitCode::Device, "device", msg, std::move(d));
}

}  // namespace nvtune
