// In-memory simulation of an RTX 5090 used by the unit tests and by
// "nvtune --mock". It never touches a driver. Public fields are knobs for
// tests: device list, ranges, and failure injection (driver clamps a value,
// a write call fails, every write after the N-th fails, ...).
#pragma once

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
    bool globalOffsetStacks = true; // effective = base + point + global core offset

    // ---- failure injection -------------------------------------------------
    std::optional<int32_t> curveClampMaxKhz;   // driver silently clamps point offsets above this
    std::optional<uint32_t> powerClampMaxMw;   // driver silently clamps power limit above this
    std::optional<int> coreOffsetClampMaxMhz;  // driver silently clamps core offset above this
    std::optional<int> lockStoreSkewMhz;       // driver stores lock max + skew
    bool failSetPower = false;
    bool failSetCurve = false;
    bool failSetOffset = false;
    bool failSetLock = false;
    std::optional<int> failWritesAfter;        // every write call after the N-th throws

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

private:
    void countWrite(const std::string& what);
};

}  // namespace nvtune
