#include "mock_backend.h"

#include <algorithm>

#include "../core/errors.h"
#include "../core/fabric.h"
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

    using namespace fabric;
    clkDomains.assign(blockSize(kClkDomainsVersionWord), 0);
    writeS32(clkDomains, 0, static_cast<int32_t>(kClkDomainsVersionWord));
    writeS32(clkDomains, kClkDomainsMaskOffset, static_cast<int32_t>(kClkDomainsMask));
    for (int i = 0; i < kEntryCount; ++i) writeS32(clkDomains, entryOffset(i, 0), static_cast<int32_t>(kEntryMarker));
    // PropRels as dumped on the target (docs/target_validation.md 10.2):
    // info record 0 = type 0, GPC(0)->XBAR(1), bidir, default 0xE660 and its
    // inverse; control relation 0 with the ratio at 0x68.
    propRelsInfo.assign(blockSize(kPropRelsInfoVersionWord), 0);
    writeS32(propRelsInfo, 0, static_cast<int32_t>(kPropRelsInfoVersionWord));
    writeS32(propRelsInfo, 4, 0xF);
    writeS32(propRelsInfo, 8, 0x3FFF);
    writeS32(propRelsInfo, kPropRelsInfoRecord0, static_cast<int32_t>(kPropRelsInfoRecord0Type));
    propRelsInfo[kPropRelsInfoRecord0 + 4] = kPropRelsInfoSrcGpc;
    propRelsInfo[kPropRelsInfoRecord0 + 5] = kPropRelsInfoDstXbar;
    propRelsInfo[kPropRelsInfoRecord0 + 6] = kPropRelsInfoBidir;
    writeS32(propRelsInfo, kPropRelsInfoRatioDefault, static_cast<int32_t>(kRatioStockRaw));
    writeS32(propRelsInfo, kPropRelsInfoRatioInverse, 0x11C79);
    propRelsControl.assign(blockSize(kPropRelsControlVersionWord), 0);
    writeS32(propRelsControl, 0, static_cast<int32_t>(kPropRelsControlVersionWord));
    writeS32(propRelsControl, kPropRelsControlMaskOffset, static_cast<int32_t>(kPropRelsMask));
    writeS32(propRelsControl, kPropRelsControlRatio, static_cast<int32_t>(kRatioStockRaw));
}

std::vector<uint8_t> MockBackend::readFabricBlock(FabricBlock b) {
    if (failReadFabric) throw driverError("mock: injected fabric read failure");
    switch (b) {
        case FabricBlock::ClkDomainsControl: return clkDomains;
        case FabricBlock::PropRelsInfo: return propRelsInfo;
        case FabricBlock::PropRelsControl: return propRelsControl;
    }
    throw driverError("mock: unknown fabric block");
}

void MockBackend::writeFabricBlock(FabricBlock b, const std::vector<uint8_t>& block) {
    using namespace fabric;
    countWrite(b == FabricBlock::ClkDomainsControl ? "fabric clk_domains" : "fabric prop_rels");
    if (failSetFabric) throw driverError("mock: injected fabric write failure");
    if (b == FabricBlock::PropRelsInfo) throw driverError("mock: NVAPI_NOT_SUPPORTED (info is read-only)");
    if (b == FabricBlock::PropRelsControl) {
        if (failSetPropRels) throw driverError("mock: injected PropRels write failure");
        if (block.size() != propRelsControl.size() ||
            readS32(block, 0) != static_cast<int32_t>(kPropRelsControlVersionWord))
            throw driverError("mock: NVAPI_INCOMPATIBLE_STRUCT_VERSION");
        std::vector<uint8_t> next = block;
        const uint32_t raw = static_cast<uint32_t>(readS32(next, kPropRelsControlRatio));
        if (ratioClampMaxRaw && raw > *ratioClampMaxRaw)
            writeS32(next, kPropRelsControlRatio, static_cast<int32_t>(*ratioClampMaxRaw));
        if (fabricWriteTouchesOtherDword) writeS32(next, 0x40, readS32(next, 0x40) + 1);
        if (ratioWriteTouchesClkDomains)
            writeS32(clkDomains, entryOffset(kEntryXbar, kFreqField),
                     readS32(clkDomains, entryOffset(kEntryXbar, kFreqField)) + 1000);
        propRelsControl = next;
        return;
    }
    if (block.size() != clkDomains.size() || readS32(block, 0) != static_cast<int32_t>(kClkDomainsVersionWord))
        throw driverError("mock: NVAPI_INCOMPATIBLE_STRUCT_VERSION");
    std::vector<uint8_t> next = block;
    const size_t xo = entryOffset(kEntryXbar, kFreqField);
    if (xbarClampMaxKhz && readS32(next, xo) > *xbarClampMaxKhz) writeS32(next, xo, *xbarClampMaxKhz);
    const size_t co = entryOffset(kEntryGpc, kCoreVdemandField);
    if (coreVdemandClampMinUv && readS32(next, co) < *coreVdemandClampMinUv) writeS32(next, co, *coreVdemandClampMinUv);
    if (fabricWriteTouchesOtherDword) writeS32(next, 0x40, readS32(next, 0x40) + 1);
    if (fabricWriteMovesCurve)
        for (auto& p : points)
            if (p.editable) p.offsetKhz += 1000;
    clkDomains = next;
}

uint32_t MockBackend::measureClockKhz(uint32_t bit) {
    using namespace fabric;
    if (failReadFabric) throw driverError("mock: injected measure failure");
    if (bit == kMeasureGpc) return 210000;
    if (bit == kMeasureXbar)
        return static_cast<uint32_t>(measureXbarBaseKhz + readS32(clkDomains, entryOffset(kEntryXbar, kFreqField)));
    if (bit == kMeasureSys)
        return static_cast<uint32_t>(measureSysBaseKhz + readS32(clkDomains, entryOffset(kEntrySys, kFreqField)));
    throw driverError("mock: NVAPI_INVALID_ARGUMENT (measure domain)");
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
    // Target, 0.4.0 feedback: a P0 memory offset write also rewrites the core
    // per-point offsets from the global core offset.
    if (d == ClockDomain::Mem && memOffsetRewritesCurve) {
        auto core = offsets.find({static_cast<int>(ClockDomain::Core), 0});
        const int coreMhz = core == offsets.end() ? 0 : core->second.currentMhz;
        for (auto& p : points)
            if (p.editable) p.offsetKhz = coreMhz * 1000;
    }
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
