// In-memory simulation of an RTX 5090 used by the unit tests and by
// "nvtune --mock". It never touches a driver. Public fields are knobs for
// tests: device list, ranges, and failure injection (driver clamps a value,
// a write call fails, every write after the N-th fails, ...).
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../core/backend.h"

namespace nvtune {

class MockBackend : public IGpuBackend {
public:
    MockBackend();

    // ---- state -----------------------------------------------------------
    std::vector<DeviceInfo> devices;
    int selected = -1;
    bool elevated = true;

    PowerInfo power;                          // currentMw is the live setting
    std::vector<int> pstates{0, 2, 3, 5, 8};
    std::map<std::pair<int, int>, OffsetInfo> offsets;  // (domain, pstate) -> info

    LockRange lockRange{180, 3090};
    bool lockTableReadable = true;
    std::optional<uint32_t> lockMin, lockMax;

    struct MockPoint {
        uint32_t voltageUv;
        uint32_t baseKhz;
        int32_t offsetKhz = 0;
        bool editable = true;
    };
    std::vector<MockPoint> points;  // index == position
    bool v3Layout = true;           // false: behave like status V1 (no base tuple)
    // How the NVML global core offset (P0) relates to the per-point offsets.
    enum class GlobalModel {
        Stacks,      // effective = base + point + global (two separate layers)
        NotVisible,  // effective = base + point; global has no effect on the curve
        PerPoint,    // the global offset IS the per-point offsets: setting it
                     // writes every editable point (observed on 5090 / 617.42,
                     // feedback_01). Effective = base + point.
    };
    GlobalModel globalModel = GlobalModel::Stacks;
    // Emulates the target's frequency grid: effective frequencies are floored
    // to 15 MHz steps with a 7 MHz phase (1027, 1822, 1897 ... MHz on 617.42).
    bool quantize15 = false;

    // Running VBIOS image as NvAPI returns it (default: the synthetic chain,
    // GPC range -1000..+1000 to match the NVML core range above).
    std::vector<uint8_t> vbiosImage;
    bool failReadVbios = false;

    // Fabric blocks as the driver returns them (default: the pinned V2
    // ClkDomains layout, PropRels with the stock ratio 0xE660).
    std::vector<uint8_t> clkDomains, propRelsInfo, propRelsControl;
    bool failReadFabric = false;
    bool failSetFabric = false;
    std::optional<int32_t> xbarClampMaxKhz;    // driver silently clamps the XBAR offset above this
    bool fabricWriteTouchesOtherDword = false; // driver also changes an unrelated dword
    bool fabricWriteMovesCurve = false;        // driver rewrites the core curve on a ClkDomains write
    uint32_t measureXbarBaseKhz = 1800000, measureSysBaseKhz = 1700000;
    std::optional<int32_t> coreVdemandClampMinUv;  // driver silently clamps the core vdemand below this
    std::optional<uint32_t> ratioClampMaxRaw;      // driver silently clamps the ratio raw above this
    bool failSetPropRels = false;
    bool ratioWriteTouchesClkDomains = false;      // a PropRels write also moves the XBAR offset
    // A memory offset write also rewrites the core per-point offsets from the
    // global core offset (seen on the target with 0.4.0).
    bool memOffsetRewritesCurve = false;

    // ---- failure injection -------------------------------------------------
    std::optional<int32_t> curveClampMaxKhz;   // driver silently clamps point offsets above this
    // Driver stores the point offset as written, but the effective frequency
    // only applies offsets up to this value (observed: +1000 MHz on 617.42,
    // feedback_02).
    std::optional<int32_t> effectiveOffsetCapKhz;
    std::optional<uint32_t> powerClampMaxMw;   // driver silently clamps power limit above this
    std::optional<int> coreOffsetClampMaxMhz;  // driver silently clamps core offset above this
    std::optional<int> memOffsetClampMaxMhz;   // same for the memory offset (NVML units)
    std::optional<int> lockStoreSkewMhz;       // driver stores lock max + skew
    bool failSetPower = false;
    bool failSetCurve = false;
    bool failSetOffset = false;
    bool failSetLock = false;
    std::optional<int> failWritesAfter;        // every write call after the N-th throws
    // Called on every write (after logging, before the write takes effect);
    // lets a test model side effects of one setting on another.
    std::function<void(MockBackend&, const std::string&)> onWrite;

    // ---- observation -------------------------------------------------------
    int writeCount = 0;
    std::vector<std::string> writeLog;

    // ---- IGpuBackend -------------------------------------------------------
    std::string name() const override { return "mock"; }
    std::vector<DeviceInfo> listDevices() override { return devices; }
    void selectDevice(int index) override { selected = index; }
    bool isElevated() override { return elevated; }

    PowerInfo getPower() override { return power; }
    void setPowerLimit(uint32_t mw) override;

    std::vector<int> supportedPstates() override { return pstates; }
    OffsetInfo getClockOffset(ClockDomain d, int pstate) override;
    void setClockOffset(ClockDomain d, int pstate, int mhz) override;

    LockRange getLockRange() override { return lockRange; }
    LockState getLockState() override;
    void setLockedClocks(uint32_t minMhz, uint32_t maxMhz) override;
    void resetLockedClocks() override;

    VfCurve getCurve() override;
    void setCurveOffsets(const std::map<int, int32_t>& offsetsKhz) override;

    Telemetry getTelemetry() override;
    std::vector<uint8_t> readVbiosImage() override;
    std::vector<uint8_t> readFabricBlock(FabricBlock b) override;
    void writeFabricBlock(FabricBlock b, const std::vector<uint8_t>& block) override;
    uint32_t measureClockKhz(uint32_t domainBit) override;

private:
    void countWrite(const std::string& what);
};

}  // namespace nvtune
