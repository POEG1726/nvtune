#pragma once

#include <memory>

#include "../core/override_host.h"

namespace nvtune {

// SetupAPI + registry + file system. Only opens the display-class driver key
// of an adapter; see override_host.h.
std::shared_ptr<IOverrideHost> makeWindowsOverrideHost();

}  // namespace nvtune
