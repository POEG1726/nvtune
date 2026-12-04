// Everything the VBIOS override needs from the operating system, behind one
// interface so the override logic is platform independent and testable:
// display adapters and their driver registry key, the few registry values
// nvtune reads/writes there, privileges, boot identity, time and files.
//
// The Windows implementation (src/win/override_host_win.cpp) only ever opens
// HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-...}\NNNN of the
// selected adapter. The mock implementation is in memory and is what
// "nvtune --mock" uses, so a mock run never touches the real registry.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace nvtune {

constexpr uint32_t kRegSz = 1;      // REG_SZ: data is UTF-8 text, no terminator
constexpr uint32_t kRegBinary = 3;  // REG_BINARY
constexpr uint32_t kRegDword = 4;   // REG_DWORD (4 bytes, little endian)

struct RegValue {
    uint32_t type = 0;
    std::vector<uint8_t> data;
    bool operator==(const RegValue& o) const { return type == o.type && data == o.data; }
    bool operator!=(const RegValue& o) const { return !(*this == o); }
};

struct DisplayAdapter {
    std::string instanceId;               // PCI\VEN_10DE&DEV_2B85&SUBSYS_...\...
    std::vector<std::string> hardwareIds; // SPDRP_HARDWAREID
    std::string driverKey;                // SPDRP_DRIVER: {4d36e968-e325-11ce-bfc1-08002be10318}\NNNN
    std::optional<uint32_t> busNumber;    // SPDRP_BUSNUMBER
    bool present = true;
};

class IOverrideHost {
public:
    virtual ~IOverrideHost() = default;
    virtual std::string name() const = 0;  // "windows" or "mock"

    // Display-class devices. includeAbsent: also devices that are installed
    // but not currently present (offline removal).
    virtual std::vector<DisplayAdapter> findAdapters(bool includeAbsent) = 0;

    // The adapter's driver key: HKLM\SYSTEM\CurrentControlSet\Control\Class\<driverKey>.
    virtual std::vector<std::string> listValueNames(const DisplayAdapter& a) = 0;
    virtual std::optional<RegValue> readValue(const DisplayAdapter& a, const std::string& name) = 0;
    virtual void setValue(const DisplayAdapter& a, const std::string& name, const RegValue& v) = 0;  // + flush
    virtual bool deleteValue(const DisplayAdapter& a, const std::string& name) = 0;  // false: was absent; + flush

    virtual bool isElevated() = 0;
    virtual std::optional<uint32_t> bootId() = 0;  // increments every boot, when available
    virtual int64_t bootTimeUnix() = 0;            // approximate (seconds)
    virtual int64_t nowUnix() = 0;

    virtual std::string backupRoot() = 0;  // %ProgramData%\nvtune\override
    // Creates parent directories; never overwrites an existing file.
    virtual void writeFile(const std::string& path, const std::vector<uint8_t>& data) = 0;
    virtual std::vector<uint8_t> readFile(const std::string& path, size_t maxBytes) = 0;
    virtual std::string joinPath(const std::string& dir, const std::string& name) const = 0;
};

}  // namespace nvtune
