#include "core.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>

#include "steps.h"

namespace nvtune {

// ---- small helpers -------------------------------------------------------

const char* domainName(ClockDomain d) { return d == ClockDomain::Core ? "core" : "mem"; }

static Json optJson(const std::optional<uint32_t>& v) { return v ? Json(*v) : Json(); }
static Json optJson(const std::optional<int>& v) { return v ? Json(*v) : Json(); }

// Formats a number for human-readable messages: at most 2 decimals, no trailing zeros.
static std::string num(double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.2f", v);
    std::string s = buf;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

static double round2(double v) { return std::round(v * 100.0) / 100.0; }

static double percentOf(uint32_t mw, uint32_t defaultMw) {
    return defaultMw ? round2(mw * 100.0 / defaultMw) : 0.0;
}

Json deviceJson(const DeviceInfo& d) {
    Json j = Json::object();
    j.set("index", d.index);
    j.set("name", d.name);
    j.set("pci_device_id", hex32(d.pciDeviceId));
    j.set("pci_subsystem_id", hex32(d.pciSubsystemId));
    j.set("bus_id", d.busId);
    j.set("vbios", d.vbios);
    j.set("driver_version", d.driverVersion);
    j.set("is_target_device", d.pciDeviceId == kTargetPciDeviceId);
    return j;
}

Json lockStateJson(const LockState& s) {
    Json j = Json::object();
    j.set("known", s.known);
    j.set("max_mhz", optJson(s.maxMhz));
    j.set("min_mhz", optJson(s.minMhz));
    j.set("voltage_lock_uv", optJson(s.voltageUv));
    if (!s.detail.empty()) j.set("detail", s.detail);
    return j;
}

std::vector<std::string> decodeClocksEventReasons(uint64_t mask) {
    // Bit values from nvml.h (nvmlClocksEventReason* / nvmlClocksThrottleReason*).
    static const std::pair<uint64_t, const char*> kBits[] = {
        {0x1, "gpu_idle"},
        {0x2, "applications_clocks_setting"},
        {0x4, "sw_power_cap"},
        {0x8, "hw_slowdown"},
        {0x10, "sync_boost"},
        {0x20, "sw_thermal_slowdown"},
        {0x40, "hw_thermal_slowdown"},
        {0x80, "hw_power_brake_slowdown"},
        {0x100, "display_clock_setting"},
        {0x200, "board_limit"},
        {0x400, "reliability"},
    };
    std::vector<std::string> out;
    uint64_t known = 0;
    for (const auto& b : kBits) {
        known |= b.first;
        if (mask & b.first) out.emplace_back(b.second);
    }
    for (int bit = 0; bit < 64; ++bit) {
        uint64_t m = 1ull << bit;
        if ((mask & m) && !(known & m)) out.push_back("unknown_bit_" + std::to_string(bit));
    }
    return out;
}

static std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static bool allDigits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// ---- device selection -----------------------------------------------------

DeviceInfo selectGpu(IGpuBackend& backend, const Options& opt) {
    std::vector<DeviceInfo> devs = backend.listDevices();
    Json list = Json::array();
    for (const auto& d : devs) list.push(deviceJson(d));
    Json detail = Json::object();
    detail.set("devices", list);

    if (devs.empty()) throw deviceError("no NVIDIA GPU found", detail);

    const DeviceInfo* chosen = nullptr;
    if (opt.gpuSelector) {
        const std::string sel = lower(*opt.gpuSelector);
        for (const auto& d : devs) {
            if (allDigits(sel)) {
                if (std::to_string(d.index) == sel) chosen = &d;
            } else {
                std::string bus = lower(d.busId);
                if (bus == sel || (bus.size() >= sel.size() && bus.compare(bus.size() - sel.size(), sel.size(), sel) == 0))
                    chosen = &d;
            }
            if (chosen) break;
        }
        if (!chosen) throw deviceError("no GPU matches --gpu " + *opt.gpuSelector, detail);
    } else {
        if (devs.size() > 1)
            throw deviceError("more than one NVIDIA GPU present; select one with --gpu INDEX|BUS_ID", detail);
        chosen = &devs[0];
    }

    if (chosen->pciDeviceId != kTargetPciDeviceId && !opt.allowUnsupportedDevice) {
        throw deviceError("selected GPU " + hex32(chosen->pciDeviceId) +
                              " is not 10DE:2B85 (RTX 5090); refusing to operate on it "
                              "(override with --allow-unsupported-device)",
                          detail);
    }
    backend.selectDevice(chosen->index);
    return *chosen;
}

// ---- curve helpers -------------------------------------------------------

PointRange pointOffsetRange(IGpuBackend& backend, const Options& opt) {
    if (opt.pointRangeKhz) return {opt.pointRangeKhz->first, opt.pointRangeKhz->second, "cli_override"};
    OffsetInfo o = backend.getClockOffset(ClockDomain::Core, 0);
    // No driver interface reports a per-point range. Default to the NVML P0
    // graphics offset range (same choice as LACT); the target-machine
    // validation is expected to measure the real per-point limits.
    return {o.minMhz * 1000, o.maxMhz * 1000, "assumed_equal_to_nvml_core_offset_range_p0"};
}

// Blackwell effective frequencies sit on a 15 MHz grid (617.42: floored,
// residual -3..-10 MHz on the target), so effective offsets are compared with
// a tolerance of strictly less than one bin.
constexpr int64_t kGridTolKhz = 15000;

static bool withinGridBin(int64_t a, int64_t b) { return (a > b ? a - b : b - a) < kGridTolKhz; }

int64_t pointBaseKhz(const VfPoint& p) {
    if (p.baseFreqKhz) return static_cast<int64_t>(*p.baseFreqKhz);
    return static_cast<int64_t>(p.freqKhz) - p.offsetKhz;
}

std::vector<MonotonicViolation> checkMonotonic(const VfCurve& curve, const std::map<int, int32_t>& predicted) {
    std::vector<const VfPoint*> pts;
    for (const auto& p : curve.points)
        if (p.editable) pts.push_back(&p);
    std::stable_sort(pts.begin(), pts.end(), [](const VfPoint* a, const VfPoint* b) {
        if (a->voltageUv != b->voltageUv) return a->voltageUv < b->voltageUv;
        return a->index < b->index;
    });
    auto offsetOf = [&](const VfPoint* p) {
        auto it = predicted.find(p->index);
        return it != predicted.end() ? it->second : p->offsetKhz;
    };
    std::vector<MonotonicViolation> out;
    for (size_t k = 1; k < pts.size(); ++k) {
        const VfPoint* lo = pts[k - 1];
        const VfPoint* hi = pts[k];
        int64_t fLo = pointBaseKhz(*lo) + offsetOf(lo);
        int64_t fHi = pointBaseKhz(*hi) + offsetOf(hi);
        if (fHi < fLo) {
            bool changed = offsetOf(lo) != lo->offsetKhz || offsetOf(hi) != hi->offsetKhz;
            out.push_back({lo->index, hi->index, lo->voltageUv, hi->voltageUv, fLo, fHi, changed});
        }
    }
    return out;
}

static Json violationJson(const MonotonicViolation& v) {
    Json j = Json::object();
    j.set("lower_index", v.lowerIndex);
    j.set("lower_voltage_uv", v.lowerVoltageUv);
    j.set("lower_freq_khz", v.lowerFreqKhz);
    j.set("upper_index", v.upperIndex);
    j.set("upper_voltage_uv", v.upperVoltageUv);
    j.set("upper_freq_khz", v.upperFreqKhz);
    return j;
}

// ---- read-only reports -----------------------------------------------------

static Json errorJson(const std::exception& e) {
    Json j = Json::object();
    j.set("error", e.what());
    return j;
}

Json buildCurveReport(IGpuBackend& backend, const Options& opt) {
    VfCurve c = backend.getCurve();
    Json out = Json::object();
    out.set("status_layout", c.statusLayout);
    out.set("base_tuple_supported", c.baseSupported);
    if (!c.statusNote.empty()) out.set("status_note", c.statusNote);

    std::optional<int> globalMhz;
    try {
        OffsetInfo g = backend.getClockOffset(ClockDomain::Core, 0);
        globalMhz = g.currentMhz;
        Json gj = Json::object();
        gj.set("pstate", 0);
        gj.set("mhz", g.currentMhz);
        gj.set("min_mhz", g.minMhz);
        gj.set("max_mhz", g.maxMhz);
        out.set("global_core_offset", gj);
    } catch (const std::exception& e) {
        out.set("global_core_offset", errorJson(e));
    }
    try {
        PointRange r = pointOffsetRange(backend, opt);
        Json rj = Json::object();
        rj.set("min_khz", r.minKhz);
        rj.set("max_khz", r.maxKhz);
        rj.set("source", r.source);
        out.set("point_offset_range", rj);
    } catch (const std::exception& e) {
        out.set("point_offset_range", errorJson(e));
    }

    const int64_t globalKhz = globalMhz ? static_cast<int64_t>(*globalMhz) * 1000 : 0;
    const int64_t kTolKhz = kGridTolKhz;
    auto near = withinGridBin;
    int editable = 0, editableOffsetIsGlobal = 0;
    int compared = 0, equalGlobal = 0, equalZero = 0, offsetIsGlobal = 0;
    // Points whose effective frequency is not base + point offset (and, on a
    // stacking driver, not base + point + global either): clamped by the driver.
    Json clampedPoints = Json::array();
    int unclampedOffsetIsGlobal = 0;
    int64_t residMin = std::numeric_limits<int64_t>::max(), residMax = std::numeric_limits<int64_t>::min();
    int64_t maxTotal = std::numeric_limits<int64_t>::min();
    Json points = Json::array();
    for (const auto& p : c.points) {
        Json pj = Json::object();
        pj.set("index", p.index);
        pj.set("voltage_uv", p.voltageUv);
        pj.set("base_freq_khz", optJson(p.baseFreqKhz));
        pj.set("offset_khz", p.offsetKhz);
        pj.set("freq_khz", p.freqKhz);
        pj.set("editable", p.editable);
        pj.set("type", p.type);
        pj.set("voltage_based", p.voltageBased);
        pj.set("base_voltage_uv", optJson(p.baseVoltageUv));
        pj.set("tuple_offset_freq_khz", optJson(p.tupleOffsetFreqKhz));
        pj.set("tuple_offset_voltage_uv", optJson(p.tupleOffsetVoltageUv));
        if (p.editable) {
            ++editable;
            if (globalMhz && p.offsetKhz == globalKhz) ++editableOffsetIsGlobal;
        }
        if (p.baseFreqKhz) {
            // residual = what remains of the effective frequency after base and
            // the point's own offset are removed. If offsets stack, it equals
            // the global offset on every unclamped point.
            int64_t total = static_cast<int64_t>(p.freqKhz) - *p.baseFreqKhz;
            int64_t resid = total - p.offsetKhz;
            pj.set("total_offset_khz", total);
            pj.set("residual_khz", resid);
            if (p.editable) {
                ++compared;
                residMin = std::min(residMin, resid);
                residMax = std::max(residMax, resid);
                maxTotal = std::max(maxTotal, total);
                const bool residGlobal = globalMhz && near(resid, globalKhz);
                const bool residZero = near(resid, 0);
                if (residGlobal) ++equalGlobal;
                if (residZero) ++equalZero;
                if (globalMhz && p.offsetKhz == globalKhz) {
                    ++offsetIsGlobal;
                    if (residZero) ++unclampedOffsetIsGlobal;
                }
                if (!residZero && !(residGlobal && globalKhz != 0)) {
                    pj.set("clamped", true);
                    Json cj = Json::object();
                    cj.set("index", p.index);
                    cj.set("voltage_uv", p.voltageUv);
                    cj.set("offset_khz", p.offsetKhz);
                    cj.set("effective_offset_khz", total);
                    cj.set("residual_khz", resid);
                    clampedPoints.push(cj);
                }
            }
        }
        points.push(pj);
    }
    out.set("point_count", static_cast<int>(c.points.size()));
    out.set("editable_count", editable);
    out.set("points", points);

    Json analysis = Json::object();
    std::map<int, int32_t> current;
    for (const auto& p : c.points) current[p.index] = p.offsetKhz;
    auto viol = checkMonotonic(c, current);
    analysis.set("monotonic", viol.empty());
    Json vj = Json::array();
    for (const auto& v : viol) vj.push(violationJson(v));
    analysis.set("monotonic_violations", vj);

    Json st = Json::object();
    if (compared == 0) {
        st.set("available", false);
        st.set("reason", "driver did not return the V3 base tuple; stock frequency per point is unknown");
    } else {
        st.set("available", true);
        st.set("points_compared", compared);
        st.set("global_core_offset_khz", globalMhz ? Json(globalKhz) : Json());
        st.set("residual_khz_min", residMin);
        st.set("residual_khz_max", residMax);
        st.set("residual_tolerance_khz", kTolKhz);
        st.set("points_residual_equals_global", equalGlobal);
        st.set("points_residual_zero", equalZero);
        st.set("points_offset_equals_global", offsetIsGlobal);
        st.set("max_total_offset_khz", maxTotal);
        const int clamped = static_cast<int>(clampedPoints.size());
        const int unclamped = compared - clamped;
        st.set("points_clamped", clamped);
        st.set("clamped_points", clampedPoints);
        // NVML returns the last value written through the global interface;
        // on 617.42 curve writes do not update it (feedback_02).
        const bool readingMatches = globalMhz && editableOffsetIsGlobal == editable;
        st.set("global_reading_matches_points", globalMhz ? Json(readingMatches) : Json());
        // verdict: stable machine-readable code; interpretation: prose.
        std::string verdict, interp;
        if (!globalMhz) {
            verdict = "global_unknown";
            interp = "NVML global core offset could not be read; stacking cannot be judged";
        } else if (globalKhz == 0) {
            verdict = "global_zero";
            interp = "global offset is 0; set a non-zero global offset to test stacking";
        } else if (equalGlobal == compared) {
            verdict = "additive";
            interp = "additive: freq = base + point_offset + global_offset on every compared point "
                     "(within one 15 MHz bin)";
        } else if (unclamped == 0 || clamped > unclamped) {
            verdict = "mixed";
            interp = "mixed: most points run neither at base + point_offset nor at base + point_offset + "
                     "global_offset; inspect per-point residual_khz (clamping or base drift)";
        } else if (offsetIsGlobal == compared && unclampedOffsetIsGlobal == unclamped) {
            verdict = "global_is_per_point";
            interp = "every point offset equals the NVML global reading and freq = base + point_offset "
                     "(within one 15 MHz bin): the global offset and the per-point offsets are the same data, "
                     "not two stacked layers";
        } else {
            verdict = "point_only";
            interp = "freq = base + point_offset (within one 15 MHz bin); the global offset adds nothing on top";
            if (!readingMatches)
                interp += ". The NVML global reading (" + std::to_string(*globalMhz) +
                          " MHz) is not what the points hold: on 617.42 it is the last value written through "
                          "the global interface, and curve writes do not update it - the point offsets are "
                          "authoritative";
        }
        if (clamped)
            interp += "; " + std::to_string(clamped) +
                      " point(s) store an offset they do not run at (clamped by the driver, see clamped_points)";
        st.set("verdict", verdict);
        st.set("interpretation", interp);
    }
    analysis.set("stacking", st);
    out.set("analysis", analysis);
    return out;
}

Json buildStatus(IGpuBackend& backend, const DeviceInfo& dev, const Options& opt) {
    Json out = Json::object();
    out.set("device", deviceJson(dev));

    Json priv = Json::object();
    priv.set("elevated", backend.isElevated());
    out.set("privileges", priv);

    try {
        PowerInfo p = backend.getPower();
        Json pj = Json::object();
        pj.set("current_mw", p.currentMw);
        pj.set("default_mw", p.defaultMw);
        pj.set("min_mw", p.minMw);
        pj.set("max_mw", p.maxMw);
        pj.set("enforced_mw", optJson(p.enforcedMw));
        pj.set("current_percent", percentOf(p.currentMw, p.defaultMw));
        pj.set("min_percent", percentOf(p.minMw, p.defaultMw));
        pj.set("max_percent", percentOf(p.maxMw, p.defaultMw));
        out.set("power", pj);
    } catch (const std::exception& e) {
        out.set("power", errorJson(e));
    }

    try {
        Json offs = Json::array();
        for (int ps : backend.supportedPstates()) {
            Json pj = Json::object();
            pj.set("pstate", ps);
            try {
                OffsetInfo o = backend.getClockOffset(ClockDomain::Core, ps);
                Json cj = Json::object();
                cj.set("mhz", o.currentMhz);
                cj.set("min_mhz", o.minMhz);
                cj.set("max_mhz", o.maxMhz);
                pj.set("core", cj);
            } catch (const std::exception& e) {
                pj.set("core", errorJson(e));
            }
            try {
                OffsetInfo o = backend.getClockOffset(ClockDomain::Mem, ps);
                Json mj = Json::object();
                mj.set("nvml_mhz", o.currentMhz);
                mj.set("nvml_min_mhz", o.minMhz);
                mj.set("nvml_max_mhz", o.maxMhz);
                mj.set("mhz", memDisplayFromNvml(o.currentMhz));
                mj.set("min_mhz", memDisplayFromNvml(o.minMhz));
                mj.set("max_mhz", memDisplayFromNvml(o.maxMhz));
                pj.set("mem", mj);
            } catch (const std::exception& e) {
                pj.set("mem", errorJson(e));
            }
            offs.push(pj);
        }
        Json oj = Json::object();
        oj.set("mem_unit_note", "mem.mhz = nvml_mhz / 2 (mVolt+/Afterburner scale)");
        oj.set("core_note",
               "core.mhz is the last value written through the NVML global offset interface. On 5090 / 617.42 "
               "that write sets every curve point, but later curve writes do not update this reading; the "
               "curve point offsets (curve.offset_khz_min/max, 'nvtune curve get') are what the GPU runs");
        oj.set("pstates", offs);
        out.set("offsets", oj);
    } catch (const std::exception& e) {
        out.set("offsets", errorJson(e));
    }

    Json lock = Json::object();
    try {
        LockRange r = backend.getLockRange();
        Json rj = Json::object();
        rj.set("min_mhz", r.minMhz);
        rj.set("max_mhz", r.maxMhz);
        lock.set("range", rj);
    } catch (const std::exception& e) {
        lock.set("range", errorJson(e));
    }
    try {
        lock.set("state", lockStateJson(backend.getLockState()));
    } catch (const std::exception& e) {
        lock.set("state", errorJson(e));
    }
    out.set("lock", lock);

    try {
        VfCurve c = backend.getCurve();
        Json cj = Json::object();
        int editable = 0, nonzero = 0, clamped = 0;
        uint32_t vmin = 0, vmax = 0;
        int32_t omin = 0, omax = 0;
        for (const auto& p : c.points) {
            if (!p.editable) continue;
            if (editable == 0 || p.voltageUv < vmin) vmin = p.voltageUv;
            if (editable == 0 || p.voltageUv > vmax) vmax = p.voltageUv;
            if (editable == 0 || p.offsetKhz < omin) omin = p.offsetKhz;
            if (editable == 0 || p.offsetKhz > omax) omax = p.offsetKhz;
            ++editable;
            if (p.offsetKhz != 0) ++nonzero;
            if (p.baseFreqKhz &&
                !withinGridBin(static_cast<int64_t>(p.freqKhz) - *p.baseFreqKhz - p.offsetKhz, 0))
                ++clamped;
        }
        cj.set("status_layout", c.statusLayout);
        cj.set("point_count", static_cast<int>(c.points.size()));
        cj.set("editable_count", editable);
        cj.set("editable_voltage_min_uv", vmin);
        cj.set("editable_voltage_max_uv", vmax);
        cj.set("nonzero_offset_points", nonzero);
        cj.set("offset_khz_min", omin);
        cj.set("offset_khz_max", omax);
        // Points whose freq is not base + offset (driver clamp, or a stacking
        // global layer); details in 'nvtune curve get' -> analysis.stacking.
        cj.set("points_not_at_base_plus_offset", c.baseSupported ? Json(clamped) : Json());
        try {
            PointRange r = pointOffsetRange(backend, opt);
            Json rj = Json::object();
            rj.set("min_khz", r.minKhz);
            rj.set("max_khz", r.maxKhz);
            rj.set("source", r.source);
            cj.set("point_offset_range", rj);
        } catch (const std::exception& e) {
            cj.set("point_offset_range", errorJson(e));
        }
        out.set("curve", cj);
    } catch (const std::exception& e) {
        out.set("curve", errorJson(e));
    }

    Telemetry t = backend.getTelemetry();
    Json tj = Json::object();
    tj.set("pstate", optJson(t.pstate));
    tj.set("core_mhz", optJson(t.coreMhz));
    tj.set("mem_mhz", optJson(t.memMhz));
    tj.set("core_voltage_uv", optJson(t.coreVoltageUv));
    tj.set("power_mw", optJson(t.powerMw));
    tj.set("temperature_c", optJson(t.temperatureC));
    if (t.clocksEventReasons) {
        Json r = Json::object();
        char buf[32];
        std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(*t.clocksEventReasons));
        r.set("raw", buf);
        Json a = Json::array();
        for (auto& s : decodeClocksEventReasons(*t.clocksEventReasons)) a.push(s);
        r.set("active", a);
        tj.set("clocks_event_reasons", r);
    } else {
        tj.set("clocks_event_reasons", Json());
    }
    if (!t.errors.empty()) {
        Json ej = Json::object();
        for (const auto& kv : t.errors) ej.set(kv.first, kv.second);
        tj.set("errors", ej);
    }
    out.set("telemetry", tj);

    try {
        out.set("fabric", buildFabricStatus(backend, false));
    } catch (const std::exception& e) {
        out.set("fabric", errorJson(e));
    }
    return out;
}

// ---- transactional executor ----------------------------------------------

namespace {

Json powerJson(uint32_t mw, uint32_t defaultMw) {
    Json j = Json::object();
    j.set("mw", mw);
    j.set("percent", percentOf(mw, defaultMw));
    return j;
}

Json offsetJson(ClockDomain d, int nvmlMhz) {
    Json j = Json::object();
    if (d == ClockDomain::Mem) {
        j.set("nvml_mhz", nvmlMhz);
        j.set("mhz", memDisplayFromNvml(nvmlMhz));
    } else {
        j.set("mhz", nvmlMhz);
    }
    return j;
}

Json lockTargetJson(LockAction a, uint32_t mn, uint32_t mx) {
    Json j = Json::object();
    if (a == LockAction::Release) {
        j.set("released", true);
    } else {
        j.set("min_mhz", mn);
        j.set("max_mhz", mx);
    }
    return j;
}

bool lockMatches(const LockState& s, std::optional<uint32_t> mn, std::optional<uint32_t> mx) {
    auto norm = [](std::optional<uint32_t> v) { return (v && *v != 0) ? v : std::optional<uint32_t>(); };
    return norm(s.minMhz) == norm(mn) && norm(s.maxMhz) == norm(mx);
}

Json curveOffsetsJson(const VfCurve& c, const std::map<int, int32_t>& offs) {
    Json a = Json::array();
    for (const auto& kv : offs) {
        Json j = Json::object();
        j.set("index", kv.first);
        for (const auto& p : c.points)
            if (p.index == kv.first) j.set("voltage_uv", p.voltageUv);
        j.set("offset_khz", kv.second);
        a.push(j);
    }
    return a;
}

// Reads back the per-point control block (offsets must equal `expected`) and,
// for the points in `checkEffective`, the effective frequency: the driver can
// store an offset it does not apply (617.42 stores +1500 MHz but runs the
// point at +1000 MHz, feedback_02), so a matching control block alone is not
// proof that the curve is what was asked for.
Verification verifyCurve(IGpuBackend& b, const std::map<int, int32_t>& expected,
                         const std::set<int>& checkEffective = {}) {
    Verification v;
    VfCurve now = b.getCurve();
    Json mism = Json::array();
    for (const auto& kv : expected) {
        const VfPoint* p = nullptr;
        for (const auto& q : now.points)
            if (q.index == kv.first) p = &q;
        if (!p || p->offsetKhz != kv.second) {
            Json m = Json::object();
            m.set("index", kv.first);
            m.set("expected_offset_khz", kv.second);
            m.set("readback_offset_khz", p ? Json(p->offsetKhz) : Json());
            mism.push(m);
        }
    }
    if (mism.size()) {
        v.ok = false;
        v.message = std::to_string(mism.size()) + " curve point(s) read back different from the requested offset";
        v.readback = mism;
        return v;
    }
    std::string text = "all " + std::to_string(expected.size()) + " editable points match";
    if (checkEffective.empty()) {
        v.readback = Json(text);
        return v;
    }

    // Effective check. Accepted: freq = base + offset (within one 15 MHz bin),
    // or base + offset + NVML global offset (a driver where the two stack).
    std::optional<int64_t> globalKhz;
    try {
        globalKhz = static_cast<int64_t>(b.getClockOffset(ClockDomain::Core, 0).currentMhz) * 1000;
    } catch (const std::exception&) {
        // Only the per-point model can be checked.
    }
    Json clamped = Json::array();
    int checked = 0;
    for (const auto& p : now.points) {
        if (!checkEffective.count(p.index) || !p.baseFreqKhz) continue;
        ++checked;
        const int64_t effective = static_cast<int64_t>(p.freqKhz) - *p.baseFreqKhz;
        const int64_t resid = effective - p.offsetKhz;
        if (withinGridBin(resid, 0) || (globalKhz && *globalKhz != 0 && withinGridBin(resid, *globalKhz))) continue;
        Json c = Json::object();
        c.set("index", p.index);
        c.set("voltage_uv", p.voltageUv);
        c.set("offset_khz", p.offsetKhz);
        c.set("base_freq_khz", *p.baseFreqKhz);
        c.set("freq_khz", p.freqKhz);
        c.set("effective_offset_khz", effective);
        clamped.push(c);
    }
    if (clamped.size()) {
        v.ok = false;
        v.message = std::to_string(clamped.size()) +
                    " curve point(s) store the requested offset but do not run at base + offset "
                    "(effective offset differs by one 15 MHz bin or more; the driver clamps it, "
                    "e.g. at +1000 MHz on 617.42)";
        Json r = Json::object();
        r.set("control_block", text);
        r.set("clamped_points", clamped);
        v.readback = r;
        return v;
    }
    if (checked == 0)
        text += "; effective frequency not checked (driver returned no V3 base tuple)";
    else
        text += "; " + std::to_string(checked) + " written point(s) run at base + offset";
    v.readback = Json(text);
    return v;
}

std::map<int, int32_t> editablePointOffsets(IGpuBackend& b) {
    std::map<int, int32_t> m;
    for (const auto& p : b.getCurve().points)
        if (p.editable) m[p.index] = p.offsetKhz;
    return m;
}

// On 5090 / 617.42 a P0 memory offset write also rewrites the core per-point
// offsets from the global core offset (0.4.0 target feedback: an apply with a
// curve and offsets.mem_mhz lost all 127 points). A memory offset write
// therefore puts back every editable point that moved, to `keep`.
struct MemCurveGuard {
    std::optional<std::map<int, int32_t>> keep;  // curve offsets right before the memory write
    std::string note;                            // why the curve is not guarded
    int restored = 0;                            // points put back by the last write
};

void setMemOffsetKeepingCurve(IGpuBackend& b, int pstate, int mhz, MemCurveGuard& g, bool takeSnapshot) {
    if (takeSnapshot || !g.keep) {
        g.note.clear();
        try {
            g.keep = editablePointOffsets(b);
        } catch (const std::exception& e) {
            g.keep.reset();
            g.note = std::string("core curve unreadable before the memory offset write (") + e.what() +
                     "); points are not guarded";
        }
    }
    g.restored = 0;
    b.setClockOffset(ClockDomain::Mem, pstate, mhz);
    if (!g.keep) return;
    const auto after = editablePointOffsets(b);
    std::map<int, int32_t> back;
    for (const auto& [i, o] : *g.keep) {
        auto it = after.find(i);
        if (it == after.end() || it->second != o) back[i] = o;
    }
    if (!back.empty()) {
        b.setCurveOffsets(back);
        g.restored = static_cast<int>(back.size());
    }
}

}  // namespace

Json executePlan(IGpuBackend& backend, const Plan& plan, const Options& opt) {
    if (plan.empty()) throw usageError("nothing to do");

    // Refuse early (before any driver write) when not elevated.
    if (!opt.dryRun && !backend.isElevated()) {
        throw NvtuneError(ExitCode::Permission, "permission",
                          "this command writes GPU settings and needs an elevated (administrator) process; "
                          "nvtune never elevates itself. Re-run from an elevated shell, or use --dry-run");
    }

    std::vector<std::string> problems;
    std::vector<std::string> warnings;
    std::vector<Step> powerSteps, lockSetSteps, curveSteps, offsetSteps, fabricSteps, lockReleaseSteps;

    // -- power ------------------------------------------------------------
    int powerSources = (plan.powerPercent ? 1 : 0) + (plan.powerMw ? 1 : 0) + (plan.powerDefault ? 1 : 0);
    if (powerSources > 1) throw usageError("give only one of power percent / mW / default");
    if (powerSources == 1) {
        PowerInfo p = backend.getPower();
        uint32_t target = 0;
        bool ok = true;
        if (plan.powerPercent) {
            double pct = *plan.powerPercent;
            if (!(pct > 0.0) || !std::isfinite(pct)) {
                problems.push_back("power percent must be a positive number");
                ok = false;
            } else {
                target = static_cast<uint32_t>(std::llround(p.defaultMw * pct / 100.0));
            }
        } else if (plan.powerMw) {
            target = *plan.powerMw;
        } else {
            target = p.defaultMw;
        }
        if (ok && (target < p.minMw || target > p.maxMw)) {
            problems.push_back("power limit " + std::to_string(target) + " mW (" +
                               num(percentOf(target, p.defaultMw)) + " %) is outside the allowed range " +
                               std::to_string(p.minMw) + ".." + std::to_string(p.maxMw) + " mW (" +
                               num(percentOf(p.minMw, p.defaultMw)) + ".." +
                               num(percentOf(p.maxMw, p.defaultMw)) + " %)");
            ok = false;
        }
        if (ok) {
            const uint32_t before = p.currentMw, def = p.defaultMw;
            Step s;
            s.name = "power";
            s.before = powerJson(before, def);
            s.target = powerJson(target, def);
            s.write = [&backend, target] { backend.setPowerLimit(target); };
            auto check = [&backend, def](uint32_t want) {
                Verification v;
                uint32_t got = backend.getPower().currentMw;
                v.readback = powerJson(got, def);
                if (got != want) {
                    v.ok = false;
                    v.message = "power limit reads back " + std::to_string(got) + " mW, expected " + std::to_string(want);
                }
                return v;
            };
            s.verify = [check, target] { return check(target); };
            s.undo = [&backend, before] { backend.setPowerLimit(before); };
            s.verifyUndo = [check, before] { return check(before); };
            powerSteps.push_back(std::move(s));
        }
    }

    // -- lock -------------------------------------------------------------
    if (plan.lock != LockAction::None) {
        LockState before = backend.getLockState();
        bool ok = true;
        std::optional<LockRange> range;
        if (plan.lock == LockAction::Set) {
            range = backend.getLockRange();
            if (plan.lockMinMhz > plan.lockMaxMhz) {
                problems.push_back("lock min " + std::to_string(plan.lockMinMhz) + " MHz is above max " +
                                   std::to_string(plan.lockMaxMhz) + " MHz");
                ok = false;
            }
            if (plan.lockMinMhz < range->minMhz || plan.lockMaxMhz > range->maxMhz) {
                problems.push_back("lock " + std::to_string(plan.lockMinMhz) + ".." + std::to_string(plan.lockMaxMhz) +
                                   " MHz is outside the allowed range " + std::to_string(range->minMhz) + ".." +
                                   std::to_string(range->maxMhz) + " MHz");
                ok = false;
            }
        }
        if (!before.known)
            warnings.push_back("current lock state is unreadable (" + before.detail +
                               "); rollback of the lock step would release all locks");
        if (ok) {
            const LockAction action = plan.lock;
            const uint32_t mn = plan.lockMinMhz, mx = plan.lockMaxMhz;
            Step s;
            s.name = action == LockAction::Set ? "lock" : "lock_release";
            s.before = lockStateJson(before);
            s.target = lockTargetJson(action, mn, mx);
            if (action == LockAction::Set)
                s.write = [&backend, mn, mx] { backend.setLockedClocks(mn, mx); };
            else
                s.write = [&backend] { backend.resetLockedClocks(); };
            auto check = [&backend](std::optional<uint32_t> wantMin, std::optional<uint32_t> wantMax) {
                Verification v;
                LockState now = backend.getLockState();
                v.readback = lockStateJson(now);
                if (!now.known) {
                    v.verified = false;
                    v.message = "lock state cannot be read back (" + now.detail + "); result is unverified";
                } else if (!lockMatches(now, wantMin, wantMax)) {
                    v.ok = false;
                    v.message = "locked clocks read back different from the request";
                }
                return v;
            };
            if (action == LockAction::Set)
                s.verify = [check, mn, mx] { return check(mn, mx); };
            else
                s.verify = [check] { return check(std::nullopt, std::nullopt); };
            const uint32_t rangeMax = range ? range->maxMhz : 0;
            s.undo = [&backend, before, rangeMax] {
                if (before.known && before.maxMhz && *before.maxMhz != 0)
                    backend.setLockedClocks(before.minMhz.value_or(0), *before.maxMhz);
                else if (before.known && before.minMhz && *before.minMhz != 0)
                    backend.setLockedClocks(*before.minMhz, rangeMax ? rangeMax : backend.getLockRange().maxMhz);
                else
                    backend.resetLockedClocks();
            };
            s.verifyUndo = [check, before] {
                if (!before.known) {
                    Verification v = check(std::nullopt, std::nullopt);
                    v.verified = false;
                    v.message = "lock state before the write was unknown; locks were released";
                    return v;
                }
                return check(before.minMhz, before.maxMhz);
            };
            (action == LockAction::Set ? lockSetSteps : lockReleaseSteps).push_back(std::move(s));
        }
    }

    // -- curve ------------------------------------------------------------
    Json autoRaised = Json::array();
    if (plan.hasCurve()) {
        VfCurve curve = backend.getCurve();
        std::optional<PointRange> range;
        try {
            range = pointOffsetRange(backend, opt);
        } catch (const std::exception& e) {
            problems.push_back(std::string("cannot determine the point offset range (") + e.what() +
                               "); pass --point-range-khz MIN,MAX explicitly");
        }
        std::map<int, int32_t> before;  // every editable point
        for (const auto& p : curve.points)
            if (p.editable) before[p.index] = p.offsetKhz;
        if (before.empty()) problems.push_back("the driver reports no editable curve points");

        std::map<int, int32_t> target;
        for (const auto& e : plan.curveEdits) {
            const VfPoint* pt = nullptr;
            std::string label;
            if (e.index) {
                label = "index " + std::to_string(*e.index);
                for (const auto& p : curve.points)
                    if (p.index == *e.index) pt = &p;
                if (!pt) {
                    problems.push_back("curve point " + label + " does not exist");
                    continue;
                }
            } else if (e.voltageUv) {
                label = std::to_string(*e.voltageUv) + " uV";
                std::vector<const VfPoint*> hits;
                for (const auto& p : curve.points)
                    if (p.editable && p.voltageUv == *e.voltageUv) hits.push_back(&p);
                if (hits.empty()) {
                    // Help the caller by naming the closest editable voltages.
                    const VfPoint* nearest = nullptr;
                    for (const auto& p : curve.points) {
                        if (!p.editable) continue;
                        auto dist = [&](const VfPoint* q) {
                            return q->voltageUv > *e.voltageUv ? q->voltageUv - *e.voltageUv : *e.voltageUv - q->voltageUv;
                        };
                        if (!nearest || dist(&p) < dist(nearest)) nearest = &p;
                    }
                    problems.push_back("no editable curve point at exactly " + label +
                                       (nearest ? " (nearest: index " + std::to_string(nearest->index) + " at " +
                                                      std::to_string(nearest->voltageUv) + " uV)"
                                                : std::string()));
                    continue;
                }
                if (hits.size() > 1) {
                    problems.push_back("voltage " + label + " matches " + std::to_string(hits.size()) +
                                       " points; select by index instead");
                    continue;
                }
                pt = hits[0];
            } else {
                problems.push_back("curve edit without index or voltage");
                continue;
            }
            if (!pt->editable) {
                problems.push_back("curve point " + label + " is not editable (type " + std::to_string(pt->type) + ")");
                continue;
            }
            if (target.count(pt->index)) {
                problems.push_back("curve point index " + std::to_string(pt->index) + " is given more than once");
                continue;
            }
            if (range && (e.offsetKhz < range->minKhz || e.offsetKhz > range->maxKhz)) {
                problems.push_back("offset " + std::to_string(e.offsetKhz) + " kHz for point index " +
                                   std::to_string(pt->index) + " is outside the allowed range " +
                                   std::to_string(range->minKhz) + ".." + std::to_string(range->maxKhz) + " kHz (" +
                                   range->source + ")");
                continue;
            }
            target[pt->index] = e.offsetKhz;
        }

        // Voltage ranges: every editable point inside gets the same offset.
        for (const auto& r : plan.curveRanges) {
            const std::string label = std::to_string(r.fromUv) + ".." + std::to_string(r.toUv) + " uV";
            if (r.fromUv > r.toUv) {
                problems.push_back("curve range " + label + ": from is above to");
                continue;
            }
            if (range && (r.offsetKhz < range->minKhz || r.offsetKhz > range->maxKhz)) {
                problems.push_back("offset " + std::to_string(r.offsetKhz) + " kHz for curve range " + label +
                                   " is outside the allowed range " + std::to_string(range->minKhz) + ".." +
                                   std::to_string(range->maxKhz) + " kHz (" + range->source + ")");
                continue;
            }
            int hits = 0;
            for (const auto& p : curve.points) {
                if (!p.editable || p.voltageUv < r.fromUv || p.voltageUv > r.toUv) continue;
                ++hits;
                if (target.count(p.index)) {
                    problems.push_back("curve point index " + std::to_string(p.index) + " (" +
                                       std::to_string(p.voltageUv) + " uV) is covered by more than one point/range");
                    continue;
                }
                target[p.index] = r.offsetKhz;
            }
            if (hits == 0) problems.push_back("no editable curve point in range " + label);
        }

        // Blackwell-style monotonic fix-up above the ranges: raise, never lower.
        if (!plan.curveRanges.empty() && plan.raiseAbove) {
            uint32_t lowestUv = std::numeric_limits<uint32_t>::max();
            for (const auto& r : plan.curveRanges) lowestUv = std::min(lowestUv, r.fromUv);
            const std::map<int, int32_t> named = target;
            std::vector<const VfPoint*> pts;
            for (const auto& p : curve.points)
                if (p.editable && p.voltageUv >= lowestUv) pts.push_back(&p);
            std::stable_sort(pts.begin(), pts.end(), [](const VfPoint* a, const VfPoint* b) {
                if (a->voltageUv != b->voltageUv) return a->voltageUv < b->voltageUv;
                return a->index < b->index;
            });
            int64_t envelope = std::numeric_limits<int64_t>::min();
            for (const VfPoint* p : pts) {
                const int64_t base = pointBaseKhz(*p);
                auto t = named.find(p->index);
                int32_t offNow = t != named.end() ? t->second : (plan.curveResetOthers ? 0 : before[p->index]);
                int64_t f = base + offNow;
                if (t == named.end() && f < envelope) {
                    const int64_t need = envelope - base;
                    if (need > std::numeric_limits<int32_t>::max() || (range && need > range->maxKhz)) {
                        problems.push_back("keeping the curve monotonic would raise point index " +
                                           std::to_string(p->index) + " (" + std::to_string(p->voltageUv) +
                                           " uV) to an offset of " + std::to_string(need) +
                                           " kHz, above the allowed maximum" +
                                           (range ? " " + std::to_string(range->maxKhz) + " kHz (" + range->source + ")"
                                                  : std::string()));
                        break;
                    }
                    Json aj = Json::object();
                    aj.set("index", p->index);
                    aj.set("voltage_uv", p->voltageUv);
                    aj.set("before_offset_khz", before[p->index]);
                    aj.set("offset_khz", need);
                    aj.set("predicted_freq_khz", envelope);
                    autoRaised.push(aj);
                    target[p->index] = static_cast<int32_t>(need);
                    f = envelope;
                }
                envelope = std::max(envelope, f);
            }
            if (autoRaised.size())
                warnings.push_back(std::to_string(autoRaised.size()) +
                                   " point(s) above the range were raised to keep the curve monotonic "
                                   "(see curve_auto_raised)");
        }

        if (plan.curveResetOthers)
            for (const auto& kv : before)
                if (!target.count(kv.first)) target[kv.first] = 0;

        std::map<int, int32_t> predicted = before;
        for (const auto& kv : target) predicted[kv.first] = kv.second;
        auto viol = checkMonotonic(curve, predicted);
        Json newViol = Json::array();
        int preexisting = 0;
        for (const auto& v : viol) {
            if (v.involvesChange) newViol.push(violationJson(v));
            else ++preexisting;
        }
        if (preexisting)
            warnings.push_back(std::to_string(preexisting) +
                               " monotonicity violation(s) already exist in the current curve and are not touched by this request");
        if (newViol.size()) {
            if (plan.allowNonMonotonic) {
                warnings.push_back("curve will be non-monotonic at " + std::to_string(newViol.size()) +
                                   " place(s); allowed by --allow-nonmonotonic");
            } else {
                problems.push_back("curve would become non-monotonic (frequency drops as voltage rises) at " +
                                   std::to_string(newViol.size()) + " place(s): " + newViol.dump() +
                                   "; pass --allow-nonmonotonic to override");
            }
        }

        // A widened --point-range-khz lets the driver store offsets it does not
        // apply: on 617.42 the effective offset stops at the NVML core range
        // (+1000 MHz, feedback_02). Say so before the write; the effective
        // check after the write rolls such a request back.
        if (range && range->source == std::string("cli_override")) {
            try {
                OffsetInfo g = backend.getClockOffset(ClockDomain::Core, 0);
                int beyond = 0;
                for (const auto& kv : target)
                    if (kv.second > g.maxMhz * 1000 || kv.second < g.minMhz * 1000) ++beyond;
                if (beyond)
                    warnings.push_back(std::to_string(beyond) + " point offset(s) are outside the NVML core offset range " +
                                       std::to_string(g.minMhz) + ".." + std::to_string(g.maxMhz) +
                                       " MHz: the driver stores such offsets but the effective frequency stays "
                                       "within that range (617.42), so the write is expected to be rolled back "
                                       "(exit 5)");
            } catch (const std::exception&) {
                // No reference range; the effective check still applies.
            }
        }

        if (!target.empty() && problems.empty()) {
            std::map<int, int32_t> changedBefore;
            for (const auto& kv : target) changedBefore[kv.first] = before[kv.first];
            std::map<int, int32_t> expectedAfter = before;
            for (const auto& kv : target) expectedAfter[kv.first] = kv.second;
            std::set<int> written;
            for (const auto& kv : target) written.insert(kv.first);

            Step s;
            s.name = "curve";
            s.before = curveOffsetsJson(curve, changedBefore);
            s.target = curveOffsetsJson(curve, target);
            s.write = [&backend, target] { backend.setCurveOffsets(target); };
            // The undo is checked on the control block only: the original
            // curve may itself hold offsets the driver does not apply.
            s.verify = [&backend, expectedAfter, written] { return verifyCurve(backend, expectedAfter, written); };
            s.undo = [&backend, before] { backend.setCurveOffsets(before); };
            s.verifyUndo = [&backend, before] { return verifyCurve(backend, before); };
            curveSteps.push_back(std::move(s));
        }
    }

    // -- global offsets ---------------------------------------------------------
    std::set<std::pair<int, int>> seen;
    for (const auto& r : plan.offsets) {
        if (!seen.insert({static_cast<int>(r.domain), r.pstate}).second)
            throw usageError(std::string(domainName(r.domain)) + " offset for P" + std::to_string(r.pstate) +
                             " given twice");
        OffsetInfo o = backend.getClockOffset(r.domain, r.pstate);
        if (r.nvmlMhz < o.minMhz || r.nvmlMhz > o.maxMhz) {
            if (r.domain == ClockDomain::Mem)
                problems.push_back("memory offset " + num(memDisplayFromNvml(r.nvmlMhz)) + " MHz (NVML " +
                                   std::to_string(r.nvmlMhz) + ") is outside the allowed range " +
                                   num(memDisplayFromNvml(o.minMhz)) + ".." +
                                   num(memDisplayFromNvml(o.maxMhz)) + " MHz (NVML " +
                                   std::to_string(o.minMhz) + ".." + std::to_string(o.maxMhz) + ")");
            else
                problems.push_back("core offset " + std::to_string(r.nvmlMhz) + " MHz is outside the allowed range " +
                                   std::to_string(o.minMhz) + ".." + std::to_string(o.maxMhz) + " MHz");
            continue;
        }
        const ClockDomain d = r.domain;
        const int ps = r.pstate, value = r.nvmlMhz, before = o.currentMhz;
        Step s;
        s.name = std::string("offset_") + domainName(d) + "_p" + std::to_string(ps);
        s.before = offsetJson(d, before);
        s.target = offsetJson(d, value);
        auto guard = std::make_shared<MemCurveGuard>();
        s.write = [&backend, d, ps, value, guard] {
            if (d == ClockDomain::Mem)
                setMemOffsetKeepingCurve(backend, ps, value, *guard, true);
            else
                backend.setClockOffset(d, ps, value);
        };
        auto check = [&backend, d, ps, guard](int want, bool curve) {
            Verification v;
            int got = backend.getClockOffset(d, ps).currentMhz;
            v.readback = offsetJson(d, got);
            if (got != want) {
                v.ok = false;
                v.message = std::string(domainName(d)) + " offset reads back " + std::to_string(got) +
                            " (NVML MHz), expected " + std::to_string(want);
            }
            if (d == ClockDomain::Mem && curve) {
                v.readback.set("curve_points_restored", guard->restored);
                if (guard->keep) {
                    int moved = 0;
                    for (const auto& [i, o] : editablePointOffsets(backend)) {
                        auto it = guard->keep->find(i);
                        if (it == guard->keep->end() || it->second != o) ++moved;
                    }
                    if (moved && v.ok) {
                        v.ok = false;
                        v.message = std::to_string(moved) +
                                    " core curve point(s) moved with the memory offset write and could not be put back";
                    }
                } else if (!guard->note.empty() && v.ok) {
                    v.verified = false;
                    v.message = guard->note;
                }
            }
            return v;
        };
        s.verify = [check, value] { return check(value, true); };
        // The undo keeps the curve as it was right before this step's write
        // (the same as now unless that write failed half way).
        s.undo = [&backend, d, ps, before, guard] {
            if (d == ClockDomain::Mem)
                setMemOffsetKeepingCurve(backend, ps, before, *guard, false);
            else
                backend.setClockOffset(d, ps, before);
        };
        s.verifyUndo = [check, before] { return check(before, false); };
        offsetSteps.push_back(std::move(s));
    }
    // Core before memory: a memory step keeps the curve as it found it, so a
    // core offset (stored as the per-point offsets) must already be written.
    std::stable_partition(offsetSteps.begin(), offsetSteps.end(),
                          [](const Step& s) { return s.name.rfind("offset_core", 0) == 0; });

    // On 5090 / 617.42 the NVML global core offset is stored as the per-point
    // offsets (feedback_01): writing it after the curve step would overwrite
    // the curve (and its undo would overwrite it again). Only the reset-stock
    // shape, where both end at 0, is consistent either way.
    {
        bool coreOffset = false, coreAllZero = true;
        for (const auto& r : plan.offsets)
            if (r.domain == ClockDomain::Core) {
                coreOffset = true;
                coreAllZero = coreAllZero && r.nvmlMhz == 0;
            }
        bool curveToZero = plan.curveResetOthers && plan.curveRanges.empty();
        for (const auto& e : plan.curveEdits) curveToZero = curveToZero && e.offsetKhz == 0;
        if (coreOffset && plan.hasCurve() && !(coreAllZero && curveToZero))
            problems.push_back("the global core offset and curve point offsets cannot be changed in the same request: "
                               "on this driver the global core offset is stored as the per-point offsets, so the "
                               "later write would overwrite the earlier one; run them as two separate commands");
    }

    // -- fabric clocks (XBAR / SYS) ---------------------------------------------
    planFabric(backend, plan.fabric, fabricSteps, problems, warnings);

    if (!problems.empty()) {
        Json pj = Json::array();
        for (auto& p : problems) pj.push(p);
        Json d = Json::object();
        d.set("problems", pj);
        throw validationError("request rejected before any write: " + problems.front() +
                                  (problems.size() > 1 ? " (+" + std::to_string(problems.size() - 1) + " more)" : ""),
                              d);
    }

    // Order matters for safety: a new lock (ceiling) is armed before the curve
    // and offsets change, and a lock release happens only after them.
    std::vector<Step> steps;
    for (auto* group : {&powerSteps, &lockSetSteps, &curveSteps, &offsetSteps, &fabricSteps, &lockReleaseSteps})
        for (auto& s : *group) steps.push_back(std::move(s));

    Json result = Json::object();
    result.set("dry_run", opt.dryRun);
    if (autoRaised.size()) result.set("curve_auto_raised", autoRaised);
    Json warnJ = Json::array();
    for (auto& w : warnings) warnJ.push(w);

    Json stepsJ = Json::array();
    if (opt.dryRun) {
        for (auto& s : steps) {
            Json sj = Json::object();
            sj.set("name", s.name);
            sj.set("before", s.before);
            sj.set("target", s.target);
            sj.set("status", "planned");
            stepsJ.push(sj);
        }
        result.set("steps", stepsJ);
        result.set("writes_performed", 0);
        result.set("warnings", warnJ);
        return result;
    }

    int writes = 0;

    // Rolls back steps [0, lastApplied], newest first, then throws. When
    // failedStepThrew is set, the step at lastApplied is the one whose write
    // call threw; it is only undone if its setting no longer reads as before.
    auto rollbackAndThrow = [&](size_t lastApplied, const std::string& failedName,
                                const std::optional<NvtuneError>& writeErr, bool failedStepThrew,
                                const std::string& message, const Json& extra) {
        bool rollbackOk = true;
        Json rb = Json::array();
        for (size_t k = lastApplied + 1; k-- > 0;) {
            Json rj = Json::object();
            rj.set("name", steps[k].name);
            rj.set("restore_to", steps[k].before);
            if (k == lastApplied && failedStepThrew) {
                // The write call itself failed. If the setting still reads as
                // before, the driver did not apply anything: no undo needed.
                try {
                    Verification pre = steps[k].verifyUndo();
                    if (pre.ok && pre.verified) {
                        rj.set("readback", pre.readback);
                        rj.set("status", "unchanged");
                        rb.push(rj);
                        continue;
                    }
                } catch (const std::exception&) {
                    // Fall through to an explicit undo.
                }
            }
            try {
                ++writes;
                steps[k].undo();
                Verification uv = steps[k].verifyUndo();
                rj.set("readback", uv.readback);
                rj.set("verified", uv.verified);
                if (!uv.ok) {
                    rollbackOk = false;
                    rj.set("status", "restore_mismatch");
                    rj.set("error", uv.message);
                } else {
                    rj.set("status", "restored");
                }
            } catch (const std::exception& e) {
                rollbackOk = false;
                rj.set("status", "restore_failed");
                rj.set("error", e.what());
            }
            rb.push(rj);
        }

        Json detail = Json::object();
        detail.set("failed_step", failedName);
        detail.set("steps", stepsJ);
        for (const auto& kv : extra.members()) detail.set(kv.first, kv.second);
        Json rbj = Json::object();
        rbj.set("ok", rollbackOk);
        rbj.set("steps", rb);
        detail.set("rollback", rbj);
        detail.set("warnings", warnJ);

        if (!rollbackOk)
            throw NvtuneError(ExitCode::RollbackFailed, "rollback_failed",
                              "step '" + failedName + "' failed and the rollback did not fully succeed; GPU state is "
                              "NOT the original - check detail.rollback and run 'nvtune status'",
                              detail);
        if (writeErr)
            throw NvtuneError(writeErr->code, "write_failed",
                              "step '" + failedName + "' failed (" + writeErr->what() + "); all changes were rolled back",
                              detail);
        throw NvtuneError(ExitCode::ReadbackMismatch, "readback_mismatch",
                          "step '" + failedName + "': " + message + "; all changes were rolled back", detail);
    };

    for (size_t i = 0; i < steps.size(); ++i) {
        Step& s = steps[i];
        Json sj = Json::object();
        sj.set("name", s.name);
        sj.set("before", s.before);
        sj.set("target", s.target);

        std::optional<NvtuneError> writeErr;
        Verification v;
        try {
            ++writes;
            s.write();
            v = s.verify();
        } catch (const NvtuneError& e) {
            writeErr = e;
        } catch (const std::exception& e) {
            writeErr = NvtuneError(ExitCode::Error, "internal", e.what());
        }

        if (!writeErr && v.ok) {
            sj.set("readback", v.readback);
            sj.set("verified", v.verified);
            if (!v.verified) warnJ.push(s.name + ": " + v.message);
            sj.set("status", "applied");
            stepsJ.push(sj);
            continue;
        }

        // ---- failure: roll back this step and every earlier one, newest first.
        sj.set("status", writeErr ? "write_failed" : "readback_mismatch");
        sj.set("error", writeErr ? std::string(writeErr->what()) : v.message);
        if (!writeErr) sj.set("readback", v.readback);
        stepsJ.push(sj);
        rollbackAndThrow(i, s.name, writeErr, writeErr.has_value(), v.message, Json::object());
    }

    // Final cross-check: a later step must not have silently changed what an
    // earlier step verified (e.g. a global offset rewriting curve points).
    if (steps.size() > 1) {
        Json fc = Json::array();
        for (size_t i = 0; i < steps.size(); ++i) {
            Json cj = Json::object();
            cj.set("name", steps[i].name);
            std::string why;
            try {
                Verification v = steps[i].verify();
                cj.set("readback", v.readback);
                if (!v.ok) why = v.message;
            } catch (const std::exception& e) {
                why = std::string("cannot read back: ") + e.what();
            }
            cj.set("status", why.empty() ? "ok" : "changed");
            if (!why.empty()) cj.set("error", why);
            fc.push(cj);
            if (!why.empty()) {
                Json extra = Json::object();
                extra.set("final_check", fc);
                rollbackAndThrow(steps.size() - 1, steps[i].name, std::nullopt, false,
                                 "no longer reads back as applied after the later steps (" + why + ")", extra);
            }
        }
        result.set("final_check", fc);
    }

    result.set("steps", stepsJ);
    result.set("writes_performed", writes);
    result.set("warnings", warnJ);
    return result;
}

// ---- apply file -----------------------------------------------------------

namespace {

void onlyKeys(const Json& obj, const std::string& where, std::initializer_list<const char*> allowed) {
    if (!obj.isObject()) throw usageError(where + " must be a JSON object");
    for (const auto& kv : obj.members()) {
        bool ok = false;
        for (const char* a : allowed) ok = ok || kv.first == a;
        if (!ok) throw usageError("unknown key '" + kv.first + "' in " + where);
    }
}

int64_t intField(const Json& obj, const std::string& key, const std::string& where, int64_t lo, int64_t hi) {
    const Json& v = obj.get(key);
    int64_t x;
    try {
        x = v.asInt();
    } catch (const std::exception&) {
        throw usageError(where + "." + key + " must be an integer");
    }
    if (x < lo || x > hi) throw usageError(where + "." + key + " is out of representable range");
    return x;
}

}  // namespace

Plan parseApplyFile(const Json& doc) {
    onlyKeys(doc, "apply file", {"nvtune_apply", "comment", "power", "offsets", "lock", "curve", "fabric"});
    if (!doc.has("nvtune_apply") || !doc.get("nvtune_apply").isInt() || doc.get("nvtune_apply").asInt() != 1)
        throw usageError("apply file must contain \"nvtune_apply\": 1");

    Plan plan;
    constexpr int64_t i32min = std::numeric_limits<int32_t>::min(), i32max = std::numeric_limits<int32_t>::max();

    if (const Json* p = doc.find("power")) {
        onlyKeys(*p, "power", {"percent", "mw", "default"});
        if (p->size() != 1) throw usageError("power must have exactly one of percent / mw / default");
        if (p->has("percent")) {
            if (!p->get("percent").isNumber()) throw usageError("power.percent must be a number");
            plan.powerPercent = p->get("percent").asDouble();
        } else if (p->has("mw")) {
            plan.powerMw = static_cast<uint32_t>(intField(*p, "mw", "power", 1, 0xFFFFFFFFll));
        } else {
            if (!p->get("default").isBool() || !p->get("default").asBool())
                throw usageError("power.default must be true");
            plan.powerDefault = true;
        }
    }

    if (const Json* o = doc.find("offsets")) {
        onlyKeys(*o, "offsets", {"core_mhz", "mem_mhz", "mem_nvml_mhz", "pstate"});
        int ps = o->has("pstate") ? static_cast<int>(intField(*o, "pstate", "offsets", 0, 15)) : 0;
        if (o->has("mem_mhz") && o->has("mem_nvml_mhz"))
            throw usageError("offsets: give mem_mhz or mem_nvml_mhz, not both");
        if (o->has("core_mhz"))
            plan.offsets.push_back({ClockDomain::Core, ps, static_cast<int>(intField(*o, "core_mhz", "offsets", -100000, 100000))});
        if (o->has("mem_mhz"))
            plan.offsets.push_back(
                {ClockDomain::Mem, ps, memNvmlFromDisplay(static_cast<int>(intField(*o, "mem_mhz", "offsets", -100000, 100000)))});
        if (o->has("mem_nvml_mhz"))
            plan.offsets.push_back({ClockDomain::Mem, ps, static_cast<int>(intField(*o, "mem_nvml_mhz", "offsets", -200000, 200000))});
        if (plan.offsets.empty()) throw usageError("offsets has no core_mhz / mem_mhz / mem_nvml_mhz");
    }

    if (const Json* l = doc.find("lock")) {
        if (l->isString()) {
            if (l->asString() != "release") throw usageError("lock must be \"release\" or {min_mhz, max_mhz}");
            plan.lock = LockAction::Release;
        } else {
            onlyKeys(*l, "lock", {"min_mhz", "max_mhz"});
            plan.lock = LockAction::Set;
            plan.lockMinMhz = static_cast<uint32_t>(intField(*l, "min_mhz", "lock", 0, 100000));
            plan.lockMaxMhz = static_cast<uint32_t>(intField(*l, "max_mhz", "lock", 0, 100000));
        }
    }

    if (const Json* c = doc.find("curve")) {
        onlyKeys(*c, "curve", {"points", "ranges", "raise_above", "reset_others", "allow_nonmonotonic"});
        if (c->has("raise_above")) {
            if (!c->get("raise_above").isBool()) throw usageError("curve.raise_above must be a boolean");
            if (!c->has("ranges")) throw usageError("curve.raise_above only applies together with curve.ranges");
            plan.raiseAbove = c->get("raise_above").asBool();
        }
        if (c->has("ranges")) {
            const Json& rs = c->get("ranges");
            if (!rs.isArray()) throw usageError("curve.ranges must be an array");
            for (size_t i = 0; i < rs.size(); ++i) {
                const Json& r = rs.at(i);
                std::string where = "curve.ranges[" + std::to_string(i) + "]";
                onlyKeys(r, where, {"from_uv", "to_uv", "offset_khz"});
                for (const char* k : {"from_uv", "to_uv", "offset_khz"})
                    if (!r.has(k)) throw usageError(where + " needs " + k);
                CurveRangeEdit e;
                e.fromUv = static_cast<uint32_t>(intField(r, "from_uv", where, 1, 3000000));
                e.toUv = static_cast<uint32_t>(intField(r, "to_uv", where, 1, 3000000));
                if (e.fromUv > e.toUv) throw usageError(where + ": from_uv is above to_uv");
                e.offsetKhz = static_cast<int32_t>(intField(r, "offset_khz", where, i32min, i32max));
                plan.curveRanges.push_back(e);
            }
        }
        if (c->has("reset_others")) {
            if (!c->get("reset_others").isBool()) throw usageError("curve.reset_others must be a boolean");
            plan.curveResetOthers = c->get("reset_others").asBool();
        }
        if (c->has("allow_nonmonotonic")) {
            if (!c->get("allow_nonmonotonic").isBool()) throw usageError("curve.allow_nonmonotonic must be a boolean");
            plan.allowNonMonotonic = c->get("allow_nonmonotonic").asBool();
        }
        if (c->has("points")) {
            const Json& pts = c->get("points");
            if (!pts.isArray()) throw usageError("curve.points must be an array");
            for (size_t i = 0; i < pts.size(); ++i) {
                const Json& p = pts.at(i);
                std::string where = "curve.points[" + std::to_string(i) + "]";
                onlyKeys(p, where, {"voltage_uv", "index", "offset_khz"});
                if (p.has("voltage_uv") == p.has("index")) throw usageError(where + " needs exactly one of voltage_uv / index");
                if (!p.has("offset_khz")) throw usageError(where + " needs offset_khz");
                CurveEdit e;
                if (p.has("index")) e.index = static_cast<int>(intField(p, "index", where, 0, 254));
                else e.voltageUv = static_cast<uint32_t>(intField(p, "voltage_uv", where, 0, 0xFFFFFFFFll));
                e.offsetKhz = static_cast<int32_t>(intField(p, "offset_khz", where, i32min, i32max));
                plan.curveEdits.push_back(e);
            }
        }
        if (plan.curveEdits.empty() && plan.curveRanges.empty() && !plan.curveResetOthers)
            throw usageError("curve has no points / ranges and reset_others is not true");
    }

    if (const Json* f = doc.find("fabric")) {
        onlyKeys(*f, "fabric",
                 {"xbar_mhz", "sys_mhz", "core_vdemand_mv", "xbar_vdemand_mv", "sys_vdemand_mv", "msvdd_clock_ratio"});
        auto opt = [&](const char* key) -> std::optional<int> {
            if (!f->has(key)) return std::nullopt;
            return static_cast<int>(intField(*f, key, "fabric", -100000, 100000));
        };
        plan.fabric.xbarMhz = opt("xbar_mhz");
        plan.fabric.sysMhz = opt("sys_mhz");
        plan.fabric.coreVdemandMv = opt("core_vdemand_mv");
        plan.fabric.xbarVdemandMv = opt("xbar_vdemand_mv");
        plan.fabric.sysVdemandMv = opt("sys_vdemand_mv");
        if (f->has("msvdd_clock_ratio")) {
            if (!f->get("msvdd_clock_ratio").isNumber()) throw usageError("fabric.msvdd_clock_ratio must be a number");
            plan.fabric.ratio = f->get("msvdd_clock_ratio").asDouble();
        }
        if (!plan.fabric.any()) throw usageError("fabric has no setting");
    }

    if (plan.empty()) throw usageError("apply file contains nothing to apply");
    return plan;
}

}  // namespace nvtune
