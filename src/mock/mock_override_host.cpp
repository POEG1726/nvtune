#include "mock_override_host.h"

#include <cctype>
#include <stdexcept>

namespace nvtune {

namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Registry value names are case-insensitive.
std::map<std::string, RegValue>::iterator findName(std::map<std::string, RegValue>& m, const std::string& name) {
    for (auto it = m.begin(); it != m.end(); ++it)
        if (lower(it->first) == lower(name)) return it;
    return m.end();
}

}  // namespace

MockOverrideHost::MockOverrideHost() {
    DisplayAdapter nv;
    nv.instanceId = "PCI\\VEN_10DE&DEV_2B85&SUBSYS_176119DA&REV_A1\\4&MOCK&0&0008";
    nv.hardwareIds = {"PCI\\VEN_10DE&DEV_2B85&SUBSYS_176119DA&REV_A1", "PCI\\VEN_10DE&DEV_2B85&SUBSYS_176119DA"};
    nv.driverKey = "{4d36e968-e325-11ce-bfc1-08002be10318}\\0000";
    nv.busNumber = 1;
    adapters.push_back(nv);
    DisplayAdapter amd;
    amd.instanceId = "PCI\\VEN_1002&DEV_13C0&SUBSYS_88771043&REV_C9\\4&MOCK&0&0041";
    amd.hardwareIds = {"PCI\\VEN_1002&DEV_13C0&SUBSYS_88771043&REV_C9"};
    amd.driverKey = "{4d36e968-e325-11ce-bfc1-08002be10318}\\0001";
    amd.busNumber = 0x0C;
    adapters.push_back(amd);
    // A few ordinary values like the ones on the target's driver key.
    key(0)["DriverVersion"] = {kRegSz, {'3', '2', '.', '0', '.', '1', '6', '.', '1', '7', '4', '2'}};
    key(0)["RMGpuId"] = {kRegDword, {0x00, 0x01, 0x00, 0x00}};
    key(1)["DriverVersion"] = {kRegSz, {'3', '1'}};
}

void MockOverrideHost::restart() {
    if (bootIdValue) ++*bootIdValue;
    bootTime = now + 30;
    now += 120;
}

std::vector<DisplayAdapter> MockOverrideHost::findAdapters(bool includeAbsent) {
    std::vector<DisplayAdapter> out;
    for (const auto& a : adapters)
        if (a.present || includeAbsent) out.push_back(a);
    return out;
}

std::vector<std::string> MockOverrideHost::listValueNames(const DisplayAdapter& a) {
    std::vector<std::string> out;
    for (const auto& kv : registry[a.driverKey]) out.push_back(kv.first);
    return out;
}

std::optional<RegValue> MockOverrideHost::readValue(const DisplayAdapter& a, const std::string& name) {
    auto& m = registry[a.driverKey];
    auto it = findName(m, name);
    if (it == m.end()) return std::nullopt;
    return it->second;
}

void MockOverrideHost::setValue(const DisplayAdapter& a, const std::string& name, const RegValue& v) {
    log.push_back("set " + name);
    if (failSetValue && (!failSetValueName || *failSetValueName == name))
        throw std::runtime_error("mock: injected RegSetValueEx failure");
    auto& m = registry[a.driverKey];
    auto it = findName(m, name);
    RegValue stored = v;
    if (corruptBinaryOnWrite && stored.type == kRegBinary && !stored.data.empty()) stored.data[stored.data.size() / 2] ^= 1;
    if (it != m.end()) it->second = stored;
    else m[name] = stored;
}

bool MockOverrideHost::deleteValue(const DisplayAdapter& a, const std::string& name) {
    log.push_back("delete " + name);
    if (failDeleteValue) throw std::runtime_error("mock: injected RegDeleteValue failure");
    auto& m = registry[a.driverKey];
    auto it = findName(m, name);
    if (it == m.end()) return false;
    m.erase(it);
    return true;
}

void MockOverrideHost::writeFile(const std::string& path, const std::vector<uint8_t>& data) {
    log.push_back("file " + path);
    if (failWriteFile) throw std::runtime_error("mock: injected file write failure");
    if (files.count(path)) throw std::runtime_error("file exists");
    files[path] = data;
}

std::vector<uint8_t> MockOverrideHost::readFile(const std::string& path, size_t maxBytes) {
    auto it = files.find(path);
    if (it == files.end()) throw std::runtime_error("file not found");
    if (it->second.size() > maxBytes) throw std::runtime_error("file too large");
    return it->second;
}

}  // namespace nvtune
