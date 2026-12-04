// Hardware backend interface. The real implementation talks to nvml.dll and
// nvapi64.dll; the mock implementation is an in-memory simulation used by the
// unit tests. All core logic (validation, read-back, rollback) only sees this
// interface, so it is tested without touching a GPU.
//
// Every write method here is a single, narrow, runtime-only driver call. There
// is intentionally no method for voltage limits, OCP, fans or anything
// persisted to firmware. XBAR/SYS clocks go through the raw fabric block
// methods below; core/fabric.cpp decides which fields of a block may change. The VBIOS is only read here; the registry
// override lives in override_host.h, not in this interface.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace nvtune {

// The only device the tool operates on by default: RTX 5090 (GB202).
constexpr uint32_t kTargetPciDeviceId = 0x2B8510DE;  // NVML packing: device << 16 | vendor

struct DeviceInfo {
    int index = -1;              // NVML device index
    std::string name;
    uint32_t pciDeviceId = 0;    // e.g. 0x2B8510DE
    uint32_t pciSubsystemId = 0; // e.g. 0x176119DA
    std::string busId;           // NVML bus id string, e.g. "00000000:01:00.0"
    uint32_t busNumber = 0;
    std::string vbios;
    std::string driverVersion;
};

struct PowerInfo {
    uint32_t currentMw = 0;   // nvmlDeviceGetPowerManagementLimit
    uint32_t defaultMw = 0;   // nvmlDeviceGetPowerManagementDefaultLimit
    uint32_t minMw = 0;       // nvmlDeviceGetPowerManagementLimitConstraints
    uint32_t maxMw = 0;
    std::optional<uint32_t> enforcedMw;  // nvmlDeviceGetEnforcedPowerLimit (read-only)
};

enum class ClockDomain { Core, Mem };

// Values exactly as NVML reports them (MHz). For memory, NVML uses "effective"
// units that are 2x what mVolt+/Afterburner display; conversion happens in core.
struct OffsetInfo {
    int pstate = 0;
    int currentMhz = 0;
    int minMhz = 0;
    int maxMhz = 0;
};

struct LockRange {
    uint32_t minMhz = 0;  // lowest graphics clock of any supported P-state
    uint32_t maxMhz = 0;  // nvmlDeviceGetMaxClockInfo(GRAPHICS)
};

// Decoded from the NVAPI client lock table (read-only). NVML has no getter
// for locked clocks, so "known == false" means we cannot verify a lock.
struct LockState {
    bool known = false;
    std::optional<uint32_t> maxMhz;  // graphics clock ceiling held by any client
    std::optional<uint32_t> minMhz;  // graphics clock floor held by any client
    std::optional<uint32_t> voltageUv;  // VF voltage lock held by another tool (read-only info)
    std::string detail;  // why unknown, or decoder notes
};

struct VfPoint {
    int index = 0;
    uint32_t type = 0;            // info.type (0 == PROG, the only editable type)
    bool voltageBased = false;    // info.bVoltageBased
    bool editable = false;        // type == PROG && voltageBased
    uint32_t freqKhz = 0;         // status: effective frequency of this point
    uint32_t voltageUv = 0;       // status: voltage of this point
    std::optional<uint32_t> baseFreqKhz;      // status V3 vfTupleBase.freq (stock), if supported
    std::optional<uint32_t> baseVoltageUv;    // status V3 vfTupleBase.voltage
    // status V3 vfTupleOffset (raw). Despite the name, on 5090 / 617.42 it reads
    // equal to the effective (freq, voltage) of the point, not a delta
    // (feedback_01). Reported as-is; no logic depends on it.
    std::optional<int32_t> tupleOffsetFreqKhz;
    std::optional<int32_t> tupleOffsetVoltageUv;
    int32_t offsetKhz = 0;        // control: per-point frequency offset
};

struct VfCurve {
    std::vector<VfPoint> points;   // only points whose bit is set in the info mask
    std::string statusLayout;      // "status_v3" or "status_v1"
    bool baseSupported = false;    // status V3 bVfTupleBaseSupported
    std::string statusNote;        // e.g. why V3 was not used
};

struct Telemetry {
    std::optional<int> pstate;
    std::optional<uint32_t> coreMhz;
    std::optional<uint32_t> memMhz;
    std::optional<uint32_t> coreVoltageUv;
    std::optional<uint32_t> powerMw;
    std::optional<uint32_t> temperatureC;
    std::optional<uint64_t> clocksEventReasons;
    std::map<std::string, std::string> errors;  // field -> why it could not be read
};

enum class FabricBlock {
    ClkDomainsControl,  // XBAR / SYS clock offsets and per-domain voltage fields
    PropRelsInfo,       // clock propagation relationships (read only)
    PropRelsControl,    // propagation ratios
};

class IGpuBackend {
public:
    virtual ~IGpuBackend() = default;

    virtual std::string name() const = 0;  // "nvml+nvapi" or "mock"

    // Device enumeration / selection.
    virtual std::vector<DeviceInfo> listDevices() = 0;
    virtual void selectDevice(int index) = 0;  // all calls below act on this device

    // Process privileges (write commands need an elevated token).
    virtual bool isElevated() = 0;

    // Power limit.
    virtual PowerInfo getPower() = 0;
    virtual void setPowerLimit(uint32_t mw) = 0;

    // Global clock offsets (NVML, per P-state).
    virtual std::vector<int> supportedPstates() = 0;
    virtual OffsetInfo getClockOffset(ClockDomain d, int pstate) = 0;
    virtual void setClockOffset(ClockDomain d, int pstate, int mhz) = 0;

    // Locked graphics clocks.
    virtual LockRange getLockRange() = 0;
    virtual LockState getLockState() = 0;
    virtual void setLockedClocks(uint32_t minMhz, uint32_t maxMhz) = 0;
    virtual void resetLockedClocks() = 0;

    // Core V/F curve (NVAPI private ClockClientClkVfPoints*).
    virtual VfCurve getCurve() = 0;
    // Writes per-point offsets (index -> kHz). Points not in the map keep the
    // value the driver currently holds (read-modify-write of the control block).
    virtual void setCurveOffsets(const std::map<int, int32_t>& offsetsKhz) = 0;

    // Live readings.
    virtual Telemetry getTelemetry() = 0;

    // The VBIOS image the driver is running (NvAPI_GPU_GetVbiosImage, read
    // only): the registry override once the driver accepted it, otherwise the
    // card's own image. At most kVbiosReadBufferSize bytes; an image of exactly
    // that size may have been cut short.
    virtual std::vector<uint8_t> readVbiosImage() = 0;

    // Fabric clock domains (NVAPI private ClkDomains* / PropRels*), raw
    // blocks. The backend only fills the request words (version word, mask)
    // and makes the call; core/fabric.cpp checks the returned layout and
    // decodes it. Writes take a block previously returned by the matching
    // read with only the owned fields changed.
    virtual std::vector<uint8_t> readFabricBlock(FabricBlock b) = 0;
    virtual void writeFabricBlock(FabricBlock b, const std::vector<uint8_t>& block) = 0;  // control blocks only
    // Physical clock of one domain (CLK_MEASURE, read-only): domainBit is the
    // one-hot mask, GPC 0x1, XBAR 0x2, SYS 0x4.
    virtual uint32_t measureClockKhz(uint32_t domainBit) = 0;
};

constexpr size_t kVbiosReadBufferSize = 0xFA000;  // the only size the driver accepts

}  // namespace nvtune
