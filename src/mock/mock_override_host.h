// In-memory IOverrideHost for the unit tests and "nvtune --mock override ...".
// Registry values, files and the boot counter live in this object only.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "../core/override_host.h"

namespace nvtune {

class MockOverrideHost : public IOverrideHost {
public:
    MockOverrideHost();

    // ---- state -----------------------------------------------------------
    std::vector<DisplayAdapter> adapters;  // [0] = the RTX 5090, [1] = an AMD iGPU
    std::map<std::string, std::map<std::string, RegValue>> registry;  // driverKey -> values
    std::map<std::string, std::vector<uint8_t>> files;
    bool elevated = true;
    std::optional<uint32_t> bootIdValue = 41;
    int64_t bootTime = 1796380000;  // 2026-12-04
    int64_t now = 1796385000;

    // ---- failure injection -------------------------------------------------
    bool failSetValue = false;            // setValue throws
    std::optional<std::string> failSetValueName;  // only for this value
    bool corruptBinaryOnWrite = false;    // REG_BINARY stored with one byte flipped
    bool failDeleteValue = false;
    bool failWriteFile = false;

    // ---- observation -------------------------------------------------------
    std::vector<std::string> log;  // "set NAME", "delete NAME", "file PATH"

    // Simulates a Windows restart: new boot id and boot time.
    void restart();
    std::map<std::string, RegValue>& key(size_t adapter = 0) { return registry[adapters.at(adapter).driverKey]; }

    // ---- IOverrideHost -----------------------------------------------------
    std::string name() const override { return "mock"; }
    std::vector<DisplayAdapter> findAdapters(bool includeAbsent) override;
    std::vector<std::string> listValueNames(const DisplayAdapter& a) override;
    std::optional<RegValue> readValue(const DisplayAdapter& a, const std::string& name) override;
    void setValue(const DisplayAdapter& a, const std::string& name, const RegValue& v) override;
    bool deleteValue(const DisplayAdapter& a, const std::string& name) override;
    bool isElevated() override { return elevated; }
    std::optional<uint32_t> bootId() override { return bootIdValue; }
    int64_t bootTimeUnix() override { return bootTime; }
    int64_t nowUnix() override { return now++; }
    std::string backupRoot() override { return "C:\\ProgramData\\nvtune\\override"; }
    void writeFile(const std::string& path, const std::vector<uint8_t>& data) override;
    std::vector<uint8_t> readFile(const std::string& path, size_t maxBytes) override;
    std::string joinPath(const std::string& dir, const std::string& name) const override { return dir + "\\" + name; }
};

}  // namespace nvtune
