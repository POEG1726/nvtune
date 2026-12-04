#include "mock_backend.h"

#include <algorithm>

#include "../core/errors.h"
#include "synthetic_vbios.h"

namespace nvtune {

MockBackend::MockBackend() {
    DeviceInfo d;
    d.index = 0;
    d.name = "NVIDIA GeForce RTX 5090 (mock)";
    d.pciDeviceId = 0x2B8510DE;
    d.pciSubsystemId = 0x176119DA;
    d.busId = "00000000:01:00.0";
    d.busNumber = 1;
    d.vbios = "98.02.2E.00.B1";
    d.driverVersion = "617.42";
    devices.push_back(d);

    // Ranges as reported by mVolt+ on the target machine (see prompt).
    power.defaultMw = 575000;
    power.currentMw = 575000;
    power.minMw = 396750;  // 69 %
    power.maxMw = 598000;  // 104 %
    power.enforcedMw = 575000;

    for (int ps : pstates) {
        offsets[{static_cast<int>(ClockDomain::Core), ps}] = {ps, 0, -1000, 1000};
        offsets[{static_cast<int>(ClockDomain::Mem), ps}] = {ps, 0, -2000, 6000};
    }

    // 128 points, 5 mV apart, non-decreasing base frequency. The last point
    // is non-editable to exercise that path.
    for (int i = 0; i < 128; ++i) {
        MockPoint p;
        p.voltageUv = 450000 + static_cast<uint32_t>(i) * 5000;
        p.baseKhz = std::min<uint32_t>(510000 + static_cast<uint32_t>(i) * 22500, 3300000);
        p.editable = i != 127;
        points.push_back(p);
    }

    vbiosImage = buildSyntheticVbios();
}

std::vector<uint8_t> MockBackend::readVbiosImage() {
    if (failReadVbios) throw driverError("mock: injected NvAPI_GPU_GetVbiosImage failure");
    std::vector<uint8_t> out = vbiosImage;
    if (out.size() > kVbiosReadBufferSize) out.resize(kVbiosReadBufferSize);
    return out;
}

void MockBackend::countWrite(const std::string& what) {
    ++writeCount;
    writeLog.push_back(what);
    if (onWrite) onWrite(*this, what);
    if (failWritesAfter && writeCount > *failWritesAfter)
        throw driverError("mock: injected write failure (" + what + ")");
}

void MockBackend::setPowerLimit(uint32_t mw) {
    countWrite("power " + std::to_string(mw));
    if (failSetPower) throw driverError("mock: injected setPowerLimit failure");
    if (mw < power.minMw || mw > power.maxMw) throw driverError("mock: NVML_ERROR_INVALID_ARGUMENT");
    power.currentMw = powerClampMaxMw ? std::min(mw, *powerClampMaxMw) : mw;
}

OffsetInfo MockBackend::getClockOffset(ClockDomain d, int pstate) {
    auto it = offsets.find({static_cast<int>(d), pstate});
    if (it == offsets.end()) throw driverError("mock: NVML_ERROR_NOT_SUPPORTED for this P-state");
    return it->second;
}

void MockBackend::setClockOffset(ClockDomain d, int pstate, int mhz) {
    countWrite(std::string("offset ") + (d == ClockDomain::Core ? "core" : "mem") + " p" + std::to_string(pstate) +
               " " + std::to_string(mhz));
    if (failSetOffset) throw driverError("mock: injected setClockOffset failure");
    auto it = offsets.find({static_cast<int>(d), pstate});
    if (it == offsets.end()) throw driverError("mock: NVML_ERROR_NOT_SUPPORTED for this P-state");
    if (mhz < it->second.minMhz || mhz > it->second.maxMhz) throw driverError("mock: NVML_ERROR_INVALID_ARGUMENT");
    if (d == ClockDomain::Core && coreOffsetClampMaxMhz) mhz = std::min(mhz, *coreOffsetClampMaxMhz);
    if (d == ClockDomain::Mem && memOffsetClampMaxMhz) mhz = std::min(mhz, *memOffsetClampMaxMhz);
    it->second.currentMhz = mhz;
    if (d == ClockDomain::Core && pstate == 0 && globalModel == GlobalModel::PerPoint)
        for (auto& p : points)
            if (p.editable) p.offsetKhz = mhz * 1000;
}

LockState MockBackend::getLockState() {
    LockState s;
    if (!lockTableReadable) {
        s.known = false;
        s.detail = "mock: lock table unreadable";
        return s;
    }
    s.known = true;
    s.minMhz = lockMin;
    s.maxMhz = lockMax;
    return s;
}

void MockBackend::setLockedClocks(uint32_t minMhz, uint32_t maxMhz) {
    countWrite("lock " + std::to_string(minMhz) + "," + std::to_string(maxMhz));
    if (failSetLock) throw driverError("mock: injected setLockedClocks failure");
    lockMin = minMhz ? std::optional<uint32_t>(minMhz) : std::nullopt;
    lockMax = maxMhz + (lockStoreSkewMhz ? *lockStoreSkewMhz : 0);
}

void MockBackend::resetLockedClocks() {
    countWrite("lock reset");
    if (failSetLock) throw driverError("mock: injected resetLockedClocks failure");
    lockMin.reset();
    lockMax.reset();
}

VfCurve MockBackend::getCurve() {
    VfCurve c;
    c.statusLayout = v3Layout ? "status_v3" : "status_v1";
    c.baseSupported = v3Layout;
    const int globalKhz = globalModel == GlobalModel::Stacks
                              ? offsets[{static_cast<int>(ClockDomain::Core), 0}].currentMhz * 1000
                              : 0;
    for (size_t i = 0; i < points.size(); ++i) {
        const MockPoint& m = points[i];
        VfPoint p;
        p.index = static_cast<int>(i);
        p.type = m.editable ? 0 : 1;
        p.voltageBased = true;
        p.editable = m.editable;
        p.voltageUv = m.voltageUv;
        p.offsetKhz = m.offsetKhz;
        const int32_t applied = effectiveOffsetCapKhz ? std::min(m.offsetKhz, *effectiveOffsetCapKhz) : m.offsetKhz;
        int64_t eff = static_cast<int64_t>(m.baseKhz) + applied + globalKhz;
        if (quantize15 && eff > 7000) eff = (eff - 7000) / 15000 * 15000 + 7000;
        p.freqKhz = static_cast<uint32_t>(std::max<int64_t>(eff, 0));
        if (v3Layout) {
            p.baseFreqKhz = m.baseKhz;
            p.baseVoltageUv = m.voltageUv;
            // On 617.42 the "offset" tuple holds the effective (freq, voltage),
            // not a delta (feedback_01); the mock mirrors that.
            p.tupleOffsetFreqKhz = static_cast<int32_t>(p.freqKhz);
            p.tupleOffsetVoltageUv = static_cast<int32_t>(m.voltageUv);
        }
        c.points.push_back(p);
    }
    return c;
}

void MockBackend::setCurveOffsets(const std::map<int, int32_t>& offs) {
    countWrite("curve " + std::to_string(offs.size()) + " point(s)");
    if (failSetCurve) throw driverError("mock: injected setCurveOffsets failure");
    for (const auto& kv : offs) {
        if (kv.first < 0 || kv.first >= static_cast<int>(points.size()) || !points[kv.first].editable)
            throw driverError("mock: NVAPI_INVALID_ARGUMENT (point " + std::to_string(kv.first) + ")");
    }
    for (const auto& kv : offs) {
        int32_t v = kv.second;
        if (curveClampMaxKhz) v = std::min(v, *curveClampMaxKhz);
        points[kv.first].offsetKhz = v;
    }
}

Telemetry MockBackend::getTelemetry() {
    Telemetry t;
    t.pstate = 8;
    t.coreMhz = 210;
    t.memMhz = 405;
    t.coreVoltageUv = 810000;
    t.powerMw = 31000;
    t.temperatureC = 34;
    t.clocksEventReasons = 0x1;
    return t;
}

}  // namespace nvtune
