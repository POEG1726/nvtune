// Backend-independent logic: GPU selection, request validation, curve
// monotonicity, and the transactional "write -> read back -> roll back" engine.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "backend.h"
#include "errors.h"
#include "fabric.h"
#include "json.h"

namespace nvtune {

// ---- requests -------------------------------------------------------------

struct CurveEdit {
    std::optional<uint32_t> voltageUv;  // select point by exact voltage ...
    std::optional<int> index;           // ... or by index
    int32_t offsetKhz = 0;
};

// Every editable point with fromUv <= voltage <= toUv gets offsetKhz.
struct CurveRangeEdit {
    uint32_t fromUv = 0;
    uint32_t toUv = 0;
    int32_t offsetKhz = 0;
};

struct OffsetRequest {
    ClockDomain domain = ClockDomain::Core;
    int pstate = 0;
    int nvmlMhz = 0;  // value passed to NVML (memory: NVML effective units = 2x mVolt+)
};

enum class LockAction { None, Set, Release };

struct Plan {
    // Power limit: at most one of the two.
    std::optional<double> powerPercent;  // percent of the default limit
    std::optional<uint32_t> powerMw;
    bool powerDefault = false;           // reset-stock: back to default limit

    std::vector<OffsetRequest> offsets;

    LockAction lock = LockAction::None;
    uint32_t lockMinMhz = 0;
    uint32_t lockMaxMhz = 0;

    std::vector<CurveEdit> curveEdits;
    std::vector<CurveRangeEdit> curveRanges;
    // With ranges: walking up from the lowest range, every editable point not
    // named by an edit or range whose predicted frequency would fall below the
    // highest predicted frequency so far is raised to that frequency (only
    // raised, never lowered; points below the lowest range are never touched).
    bool raiseAbove = true;
    bool curveResetOthers = false;  // every editable point not listed goes to 0
    bool allowNonMonotonic = false;

    // XBAR / SYS clock offsets, voltage demand, MSVDD clock ratio.
    FabricRequest fabric;

    bool hasCurve() const { return !curveEdits.empty() || !curveRanges.empty() || curveResetOthers; }
    bool empty() const {
        return !powerPercent && !powerMw && !powerDefault && offsets.empty() && lock == LockAction::None &&
               !hasCurve() && !fabric.any();
    }
};

struct Options {
    bool dryRun = false;
    std::optional<std::string> gpuSelector;
    bool allowUnsupportedDevice = false;
    // Per-point offset range override (kHz). No driver API exposes the
    // per-point range, so by default the NVML P0 graphics offset range is used.
    std::optional<std::pair<int32_t, int32_t>> pointRangeKhz;
};

// ---- helpers ----------------------------------------------------------------

// Memory offsets: NVML reports/accepts "effective" MHz, which is 2x the value
// shown by mVolt+/Afterburner. Odd NVML values have no exact mVolt+ equivalent.
inline int memNvmlFromDisplay(int displayMhz) { return displayMhz * 2; }
inline double memDisplayFromNvml(int nvmlMhz) { return nvmlMhz / 2.0; }

const char* domainName(ClockDomain d);
Json deviceJson(const DeviceInfo& d);
Json lockStateJson(const LockState& s);
std::vector<std::string> decodeClocksEventReasons(uint64_t mask);

// Picks the device the command acts on and calls backend.selectDevice().
// Default policy: only 10DE:2B85; with several GPUs present --gpu is mandatory.
DeviceInfo selectGpu(IGpuBackend& backend, const Options& opt);

struct PointRange {
    int32_t minKhz = 0;
    int32_t maxKhz = 0;
    std::string source;
};
PointRange pointOffsetRange(IGpuBackend& backend, const Options& opt);

// Frequency the point would have without its own offset (stock reference
// used for the monotonicity check).
int64_t pointBaseKhz(const VfPoint& p);

struct MonotonicViolation {
    int lowerIndex, upperIndex;
    uint32_t lowerVoltageUv, upperVoltageUv;
    int64_t lowerFreqKhz, upperFreqKhz;
    bool involvesChange;
};
// predictedOffsetKhz: index -> offset that will be in effect after the write.
std::vector<MonotonicViolation> checkMonotonic(const VfCurve& curve, const std::map<int, int32_t>& predictedOffsetKhz);

// ---- commands -----------------------------------------------------------------

Json buildStatus(IGpuBackend& backend, const DeviceInfo& dev, const Options& opt);
Json buildCurveReport(IGpuBackend& backend, const Options& opt);

// Validates the plan against ranges read from the device, then (unless
// dryRun) executes it step by step with read-back verification. Any failure
// rolls back every step already taken and throws NvtuneError whose detail
// contains the per-step record and rollback outcome.
Json executePlan(IGpuBackend& backend, const Plan& plan, const Options& opt);

// Parses an apply file (see docs/apply_format in README).
Plan parseApplyFile(const Json& doc);

}  // namespace nvtune
