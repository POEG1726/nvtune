// Real backend: nvml.dll + nvapi64.dll, both loaded at runtime from the
// Windows system directory only (no PATH / current-directory search).
#pragma once

#include <memory>

#include "../core/backend.h"

namespace nvtune {

std::shared_ptr<IGpuBackend> makeRealBackend();

}  // namespace nvtune
