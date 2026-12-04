// "nvtune override ...": the core clock offset range VBIOS override.
//
// The driver reads a full VBIOS image chain from the REG_BINARY value "vbios"
// in the adapter's driver key when Windows starts, and runs it instead of the
// card's ROM. nvtune writes a copy of the running image whose GPC (core) row
// in the clock offset table has a wider range, with every hash and checksum
// repaired. Nothing is flashed; deleting the value and restarting Windows
// returns to the card's own image. See docs/override_mechanism.md.
//
// Registry values nvtune writes: "vbios" and its own marker
// "NvtuneVbiosOverride" (REG_SZ, JSON: what was written, when, by which boot).
// It never writes romOverrideNN or EnableGpuFirmware, and it only ever deletes
// a "vbios" value whose SHA-256 matches its own marker.
#pragma once

#include <optional>
#include <string>

#include "backend.h"
#include "json.h"
#include "override_host.h"

namespace nvtune {

constexpr int kOverrideMaxCoreMhz = 2000;
constexpr int kOverrideMinCoreMhz = -2000;
constexpr const char* kVbiosValueName = "vbios";
constexpr const char* kMarkerValueName = "NvtuneVbiosOverride";
constexpr const char* kFirmwareValueName = "EnableGpuFirmware";
// Offline removal finds the adapter by this hardware ID fragment.
constexpr const char* kTargetHardwareId = "VEN_10DE&DEV_2B85&SUBSYS_176119DA";
// "override set" only runs on exactly this configuration (request_03).
constexpr uint32_t kRequiredSubsystemId = 0x176119DA;
constexpr const char* kRequiredVbios = "98.02.2E.00.B1";
constexpr const char* kRequiredDriver = "617.42";

struct OverrideRequest {
    std::string action;  // dump | status | set | verify | remove
    bool dryRun = false;
    bool offline = false;  // status / remove: registry only, no NVML / NvAPI
    std::optional<int> coreMaxMhz, coreMinMhz;
    std::optional<std::string> romPath, outPath, instanceId;
};

// backend and dev are null for the offline actions. Throws NvtuneError.
Json runOverride(const OverrideRequest& req, IGpuBackend* backend, const DeviceInfo* dev, IOverrideHost& host);

std::string isoTimeUtc(int64_t unixSeconds);  // 2026-12-04T12:10:00Z

}  // namespace nvtune
