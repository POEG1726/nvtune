#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "real_backend.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../core/app.h"
#include "../core/errors.h"
#include "../core/fabric.h"
#include "nvapi_private.h"
#include "nvml_min.h"

namespace nvtune {

namespace {

std::string winErrorText(DWORD err) {
    return "Win32 error " + std::to_string(err);
}

// Loads a DLL from the system directory only, so a planted nvml.dll /
// nvapi64.dll in the working directory or on PATH is never picked up.
HMODULE loadSystemDll(const wchar_t* name, std::string& why) {
    HMODULE h = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) why = winErrorText(GetLastError());
    return h;
}

class RealBackend : public IGpuBackend {
public:
    RealBackend() {
        loadNvml();
        loadNvapi();  // failure is tolerated; curve/voltage/lock-state calls then report it
    }

    ~RealBackend() override {
        if (nvapiInitialized_) {
            auto unload = reinterpret_cast<nvapi::NvStatus (*)()>(query(nvapi::ID_Unload));
            if (unload) unload();
        }
        if (nvmlInitialized_ && nvmlShutdown_) nvmlShutdown_();
        if (nvapiDll_) FreeLibrary(nvapiDll_);
        if (nvmlDll_) FreeLibrary(nvmlDll_);
    }

    std::string name() const override { return "nvml+nvapi"; }

    // ---- devices -------------------------------------------------------
    std::vector<DeviceInfo> listDevices() override {
        std::vector<DeviceInfo> out;
        unsigned int count = 0;
        nvmlCheck(fn<nvml::PFN_DeviceGetCount_v2>("nvmlDeviceGetCount_v2")(&count), "nvmlDeviceGetCount_v2");
        char drv[nvml::SYSTEM_DRIVER_VERSION_BUFFER_SIZE] = {};
        std::string driver;
        if (fn<nvml::PFN_SystemGetDriverVersion>("nvmlSystemGetDriverVersion")(drv, sizeof drv) == nvml::kSuccess)
            driver = drv;
        for (unsigned int i = 0; i < count; ++i) {
            nvml::Device d = nullptr;
            nvmlCheck(fn<nvml::PFN_DeviceGetHandleByIndex_v2>("nvmlDeviceGetHandleByIndex_v2")(i, &d),
                      "nvmlDeviceGetHandleByIndex_v2");
            DeviceInfo info;
            info.index = static_cast<int>(i);
            info.driverVersion = driver;
            char name[nvml::DEVICE_NAME_V2_BUFFER_SIZE] = {};
            if (fn<nvml::PFN_DeviceGetName>("nvmlDeviceGetName")(d, name, sizeof name) == nvml::kSuccess) info.name = name;
            nvml::PciInfo pci{};
            nvmlCheck(fn<nvml::PFN_DeviceGetPciInfo_v3>("nvmlDeviceGetPciInfo_v3")(d, &pci), "nvmlDeviceGetPciInfo_v3");
            info.pciDeviceId = pci.pciDeviceId;
            info.pciSubsystemId = pci.pciSubSystemId;
            info.busId = pci.busId;
            info.busNumber = pci.bus;
            char vbios[nvml::DEVICE_VBIOS_VERSION_BUFFER_SIZE] = {};
            if (fn<nvml::PFN_DeviceGetVbiosVersion>("nvmlDeviceGetVbiosVersion")(d, vbios, sizeof vbios) == nvml::kSuccess)
                info.vbios = vbios;
            out.push_back(info);
        }
        return out;
    }

    void selectDevice(int index) override {
        nvmlCheck(fn<nvml::PFN_DeviceGetHandleByIndex_v2>("nvmlDeviceGetHandleByIndex_v2")(
                      static_cast<unsigned int>(index), &dev_),
                  "nvmlDeviceGetHandleByIndex_v2");
        nvml::PciInfo pci{};
        nvmlCheck(fn<nvml::PFN_DeviceGetPciInfo_v3>("nvmlDeviceGetPciInfo_v3")(dev_, &pci), "nvmlDeviceGetPciInfo_v3");
        matchNvapiGpu(pci);
    }

    bool isElevated() override {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        TOKEN_ELEVATION elev{};
        DWORD len = 0;
        BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof elev, &len);
        CloseHandle(token);
        return ok && elev.TokenIsElevated != 0;
    }

    // ---- power -----------------------------------------------------------
    PowerInfo getPower() override {
        requireDevice();
        PowerInfo p;
        nvmlCheck(fn<nvml::PFN_DeviceGetPowerManagementLimit>("nvmlDeviceGetPowerManagementLimit")(dev_, &p.currentMw),
                  "nvmlDeviceGetPowerManagementLimit");
        nvmlCheck(fn<nvml::PFN_DeviceGetPowerManagementDefaultLimit>("nvmlDeviceGetPowerManagementDefaultLimit")(
                      dev_, &p.defaultMw),
                  "nvmlDeviceGetPowerManagementDefaultLimit");
        nvmlCheck(fn<nvml::PFN_DeviceGetPowerManagementLimitConstraints>(
                      "nvmlDeviceGetPowerManagementLimitConstraints")(dev_, &p.minMw, &p.maxMw),
                  "nvmlDeviceGetPowerManagementLimitConstraints");
        unsigned int enforced = 0;
        if (auto f = optFn<nvml::PFN_DeviceGetEnforcedPowerLimit>("nvmlDeviceGetEnforcedPowerLimit"))
            if (f(dev_, &enforced) == nvml::kSuccess) p.enforcedMw = enforced;
        return p;
    }

    void setPowerLimit(uint32_t mw) override {
        requireDevice();
        nvmlCheck(fn<nvml::PFN_DeviceSetPowerManagementLimit>("nvmlDeviceSetPowerManagementLimit")(dev_, mw),
                  "nvmlDeviceSetPowerManagementLimit");
    }

    // ---- global offsets ------------------------------------------------------
    std::vector<int> supportedPstates() override {
        requireDevice();
        int ps[nvml::MAX_GPU_PERF_PSTATES];
        std::fill(std::begin(ps), std::end(ps), nvml::PSTATE_UNKNOWN);
        nvmlCheck(fn<nvml::PFN_DeviceGetSupportedPerformanceStates>("nvmlDeviceGetSupportedPerformanceStates")(
                      dev_, ps, static_cast<unsigned int>(sizeof ps)),
                  "nvmlDeviceGetSupportedPerformanceStates");
        std::vector<int> out;
        for (int p : ps)
            if (p != nvml::PSTATE_UNKNOWN) out.push_back(p);
        std::sort(out.begin(), out.end());
        return out;
    }

    OffsetInfo getClockOffset(ClockDomain d, int pstate) override {
        requireDevice();
        nvml::ClockOffsetV1 o{};
        o.version = nvml::kClockOffsetV1Version;
        o.type = d == ClockDomain::Core ? nvml::CLOCK_GRAPHICS : nvml::CLOCK_MEM;
        o.pstate = pstate;
        nvmlCheck(fn<nvml::PFN_DeviceGetClockOffsets>("nvmlDeviceGetClockOffsets")(dev_, &o), "nvmlDeviceGetClockOffsets");
        return {pstate, o.clockOffsetMHz, o.minClockOffsetMHz, o.maxClockOffsetMHz};
    }

    void setClockOffset(ClockDomain d, int pstate, int mhz) override {
        requireDevice();
        nvml::ClockOffsetV1 o{};
        o.version = nvml::kClockOffsetV1Version;
        o.type = d == ClockDomain::Core ? nvml::CLOCK_GRAPHICS : nvml::CLOCK_MEM;
        o.pstate = pstate;
        o.clockOffsetMHz = mhz;
        nvmlCheck(fn<nvml::PFN_DeviceSetClockOffsets>("nvmlDeviceSetClockOffsets")(dev_, &o), "nvmlDeviceSetClockOffsets");
    }

    // ---- locked clocks ---------------------------------------------------------
    LockRange getLockRange() override {
        requireDevice();
        LockRange r;
        nvmlCheck(fn<nvml::PFN_DeviceGetMaxClockInfo>("nvmlDeviceGetMaxClockInfo")(dev_, nvml::CLOCK_GRAPHICS, &r.maxMhz),
                  "nvmlDeviceGetMaxClockInfo");
        bool any = false;
        for (int ps : supportedPstates()) {
            unsigned int mn = 0, mx = 0;
            if (fn<nvml::PFN_DeviceGetMinMaxClockOfPState>("nvmlDeviceGetMinMaxClockOfPState")(
                    dev_, nvml::CLOCK_GRAPHICS, ps, &mn, &mx) == nvml::kSuccess) {
                if (!any || mn < r.minMhz) r.minMhz = mn;
                any = true;
            }
        }
        if (!any) throw driverError("nvmlDeviceGetMinMaxClockOfPState failed for every P-state");
        return r;
    }

    std::vector<uint8_t> readVbiosImage() override {
        requireNvapiGpu();
        auto f = reinterpret_cast<nvapi::NvStatus (*)(nvapi::NvPhysicalGpuHandle, nvapi::VbiosImageV2*)>(
            query(nvapi::ID_GPU_GetVbiosImage));
        if (!f) throw driverError("this driver has no NvAPI_GPU_GetVbiosImage (0xFC13EE11)");
        std::vector<uint8_t> buf(kVbiosReadBufferSize, 0);
        nvapi::VbiosImageV2 req{};
        req.version = nvapi::makeVersion<nvapi::VbiosImageV2>(2);
        req.size = static_cast<uint32_t>(buf.size());
        req.buffer = buf.data();
        nvapiCheck(f(gpu_, &req), "NvAPI_GPU_GetVbiosImage");
        if (req.size == 0 || req.size > buf.size())
            throw driverError("NvAPI_GPU_GetVbiosImage returned an invalid size (" + std::to_string(req.size) + ")");
        buf.resize(req.size);
        return buf;
    }

    // NVML has no getter for locked clocks; decode the NVAPI client lock
    // table instead (read-only). Anything unexpected -> known = false.
    LockState getLockState() override {
        LockState s;
        if (!gpu_) {
            s.detail = nvapiUnavailableReason();
            return s;
        }
        auto f = reinterpret_cast<nvapi::NvStatus (*)(nvapi::NvPhysicalGpuHandle, nvapi::ClientLockTableV1*)>(
            query(nvapi::ID_ClientLockTableGet));
        if (!f) {
            s.detail = "lock table function 0xE440B867 not present in this driver";
            return s;
        }
        auto t = std::make_unique<nvapi::ClientLockTableV1>();
        std::memset(t.get(), 0, sizeof *t);
        t->version = nvapi::makeVersion<nvapi::ClientLockTableV1>(1);
        nvapi::NvStatus st = f(gpu_, t.get());
        if (st != nvapi::NVAPI_OK) {
            s.detail = "lock table read failed: " + nvapiErrorText(st);
            return s;
        }
        if (t->version != nvapi::makeVersion<nvapi::ClientLockTableV1>(1) || t->count > 32) {
            s.detail = "lock table header not recognised";
            return s;
        }
        for (uint32_t i = 0; i < t->count; ++i) {
            const auto& e = t->entries[i];
            if (e.index != i) {
                s.detail = "lock table entry " + std::to_string(i) + " has unexpected index";
                return s;
            }
            if (e.mode == nvapi::kLockModeNone) continue;
            if (e.mode == nvapi::kLockModeFrequency && (i == 0 || i == 1)) {
                if (e.value == 0) continue;  // frequency entry without a bound
                if (e.value < 1000 || e.value > 10000000) {
                    s.detail = "lock table clock value implausible";
                    return s;
                }
                uint32_t mhz = e.value / 1000;
                if (e.value % 1000 != 0) {
                    s.detail = "lock table clock value is not a whole MHz";
                    return s;
                }
                (i == 0 ? s.maxMhz : s.minMhz) = mhz;
            } else if (e.mode == nvapi::kLockModeVoltage && i == 6) {
                if (e.value < 200000 || e.value > 2000000) {
                    s.detail = "lock table voltage value implausible";
                    return s;
                }
                s.voltageUv = e.value;
            } else {
                s.detail = "lock table entry " + std::to_string(i) + " has unknown mode " + std::to_string(e.mode);
                return s;
            }
        }
        s.known = true;
        return s;
    }

    void setLockedClocks(uint32_t minMhz, uint32_t maxMhz) override {
        requireDevice();
        nvmlCheck(fn<nvml::PFN_DeviceSetGpuLockedClocks>("nvmlDeviceSetGpuLockedClocks")(dev_, minMhz, maxMhz),
                  "nvmlDeviceSetGpuLockedClocks");
    }

    void resetLockedClocks() override {
        requireDevice();
        nvmlCheck(fn<nvml::PFN_DeviceResetGpuLockedClocks>("nvmlDeviceResetGpuLockedClocks")(dev_),
                  "nvmlDeviceResetGpuLockedClocks");
    }

    // ---- V/F curve -----------------------------------------------------------
    VfCurve getCurve() override {
        requireNvapiGpu();
        auto info = readInfo();
        VfCurve c;

        auto control = readControl(info->mask);

        // Prefer status V3 (has the stock/base tuple); fall back to V1 when the
        // driver rejects the version.
        auto v3 = std::make_unique<nvapi::VfPointsStatusV3>();
        std::memset(v3.get(), 0, sizeof *v3);
        v3->version = nvapi::makeVersion<nvapi::VfPointsStatusV3>(3);
        std::memcpy(v3->mask, info->mask, sizeof v3->mask);
        nvapi::NvStatus st = callGpu(nvapi::ID_ClkVfPointsGetStatus, v3.get());
        std::unique_ptr<nvapi::VfPointsStatusV1> v1;
        if (st == nvapi::NVAPI_OK) {
            c.statusLayout = "status_v3";
            c.baseSupported = v3->baseSupported != 0;
        } else if (st == nvapi::NVAPI_INVALID_USER_PRIVILEGE) {
            nvapiCheck(st, "ClkVfPointsGetStatus(V3)");
        } else {
            // Any other refusal (normally INCOMPATIBLE_STRUCT_VERSION): try the
            // V1 layout that Green Curve uses on Windows Blackwell.
            c.statusNote = "status V3 rejected (" + nvapiErrorText(st) + "), used V1";
            v1 = std::make_unique<nvapi::VfPointsStatusV1>();
            std::memset(v1.get(), 0, sizeof *v1);
            v1->version = nvapi::makeVersion<nvapi::VfPointsStatusV1>(1);
            std::memcpy(v1->mask, info->mask, sizeof v1->mask);
            nvapi::NvStatus st1 = callGpu(nvapi::ID_ClkVfPointsGetStatus, v1.get());
            if (st1 != nvapi::NVAPI_OK)
                nvapiCheck(st1, ("ClkVfPointsGetStatus: V3 -> " + nvapiErrorText(st) + ", V1").c_str());
            c.statusLayout = "status_v1";
        }

        for (int i = 0; i < nvapi::kMaxVfPoints; ++i) {
            if (!maskBit(info->mask, i)) continue;
            VfPoint p;
            p.index = i;
            p.type = info->points[i].type;
            p.voltageBased = info->points[i].voltageBased == 1;
            p.editable = p.type == 0 && p.voltageBased;  // PROG + voltage based, as in LACT
            p.offsetKhz = control->points[i].freqOffsetKhz;
            if (v1) {
                p.freqKhz = v1->points[i].freqKhz;
                p.voltageUv = v1->points[i].voltageUv;
            } else {
                const auto& s = v3->points[i];
                p.freqKhz = s.freqKhz;
                p.voltageUv = s.voltageUv;
                if (c.baseSupported) {
                    p.baseFreqKhz = s.base.freqKhz;
                    p.baseVoltageUv = s.base.voltageUv;
                    p.tupleOffsetFreqKhz = static_cast<int32_t>(s.offset.freqKhz);
                    p.tupleOffsetVoltageUv = static_cast<int32_t>(s.offset.voltageUv);
                }
            }
            c.points.push_back(p);
        }
        return c;
    }

    void setCurveOffsets(const std::map<int, int32_t>& offsetsKhz) override {
        requireNvapiGpu();
        auto info = readInfo();
        auto control = readControl(info->mask);  // read-modify-write keeps every other point as is
        for (const auto& kv : offsetsKhz) {
            int i = kv.first;
            if (i < 0 || i >= nvapi::kMaxVfPoints || !maskBit(info->mask, i))
                throw driverError("curve point index " + std::to_string(i) + " does not exist");
            if (!(info->points[i].type == 0 && info->points[i].voltageBased == 1))
                throw driverError("curve point index " + std::to_string(i) + " is not editable");
            control->points[i].freqOffsetKhz = kv.second;
        }
        control->version = nvapi::makeVersion<nvapi::VfPointsControlV1>(1);
        nvapiCheck(callGpu(nvapi::ID_ClkVfPointsSetControl, control.get()), "ClkVfPointsSetControl");
    }

    // ---- fabric clocks (ClkDomains / PropRels, see core/fabric.h) -----------------
    // Request words only; core/fabric.cpp checks the returned layout. The
    // buffers are zeroed and much larger than the declared size, as in [GC]
    // (0x13000) and [XBC] (0x20000).
    static constexpr size_t kFabricCapacity = 0x20000;

    std::vector<uint8_t> readFabricBlock(FabricBlock b) override {
        requireNvapiGpu();
        uint32_t id = 0, word = 0, mask = 0;
        size_t maskOffset = 0;
        const char* what = "";
        switch (b) {
            case FabricBlock::ClkDomainsControl:
                id = fabric::ID_ClkDomainsGetControl;
                word = fabric::kClkDomainsVersionWord;
                maskOffset = fabric::kClkDomainsMaskOffset;
                mask = fabric::kClkDomainsMask;
                what = "ClkDomainsGetControl";
                break;
            case FabricBlock::PropRelsInfo:
                id = fabric::ID_PropRelsGetInfo;
                word = fabric::kPropRelsInfoVersionWord;
                what = "PropRelsGetInfo";
                break;
            case FabricBlock::PropRelsControl:
                id = fabric::ID_PropRelsGetControl;
                word = fabric::kPropRelsControlVersionWord;
                maskOffset = fabric::kPropRelsControlMaskOffset;
                mask = fabric::kPropRelsMask;
                what = "PropRelsGetControl";
                break;
        }
        std::vector<uint8_t> buf(kFabricCapacity, 0);
        std::memcpy(buf.data(), &word, 4);
        if (maskOffset) std::memcpy(buf.data() + maskOffset, &mask, 4);
        nvapiCheck(callGpu(id, buf.data()), what);
        buf.resize(fabric::blockSize(word));
        return buf;
    }

    void writeFabricBlock(FabricBlock b, const std::vector<uint8_t>& block) override {
        requireNvapiGpu();
        // Control blocks only, written back whole as read (core/fabric.cpp
        // changes only the calibrated fields). The info block is read-only.
        uint32_t id = 0, word = 0;
        const char* what = "";
        switch (b) {
            case FabricBlock::ClkDomainsControl:
                id = fabric::ID_ClkDomainsSetControl;
                word = fabric::kClkDomainsVersionWord;
                what = "ClkDomainsSetControl";
                break;
            case FabricBlock::PropRelsControl:
                id = fabric::ID_PropRelsSetControl;
                word = fabric::kPropRelsControlVersionWord;
                what = "PropRelsSetControl";
                break;
            case FabricBlock::PropRelsInfo:
                throw driverError("the PropRels info block is read-only");
        }
        if (block.size() != fabric::blockSize(word)) throw driverError(std::string(what) + ": block has the wrong size");
        uint32_t got = 0;
        std::memcpy(&got, block.data(), 4);
        if (got != word) throw driverError(std::string(what) + ": block has the wrong version word");
        std::vector<uint8_t> buf(kFabricCapacity, 0);
        std::memcpy(buf.data(), block.data(), block.size());
        nvapiCheck(callGpu(id, buf.data()), what);
    }

    uint32_t measureClockKhz(uint32_t domainBit) override {
        requireNvapiGpu();
        struct Measure {
            uint32_t version;  // 0x0001000C: version 1, 12 bytes
            uint32_t domain;   // one-hot domain bit
            uint32_t khz;      // out
            uint32_t spare[13];
        } m{};
        m.version = fabric::kClkMeasureVersionWord;
        m.domain = domainBit;
        nvapiCheck(callGpu(fabric::ID_ClkMeasureFreq, &m), "ClkDomainsMeasureFreq");
        return m.khz;
    }

    // ---- telemetry -------------------------------------------------------------
    Telemetry getTelemetry() override {
        Telemetry t;
        if (!dev_) {
            t.errors["all"] = "no device selected";
            return t;
        }
        int ps = 0;
        nvml::Return r = fn<nvml::PFN_DeviceGetPerformanceState>("nvmlDeviceGetPerformanceState")(dev_, &ps);
        if (r == nvml::kSuccess) t.pstate = ps; else t.errors["pstate"] = nvmlText(r);
        unsigned int v = 0;
        r = fn<nvml::PFN_DeviceGetClockInfo>("nvmlDeviceGetClockInfo")(dev_, nvml::CLOCK_GRAPHICS, &v);
        if (r == nvml::kSuccess) t.coreMhz = v; else t.errors["core_mhz"] = nvmlText(r);
        r = fn<nvml::PFN_DeviceGetClockInfo>("nvmlDeviceGetClockInfo")(dev_, nvml::CLOCK_MEM, &v);
        if (r == nvml::kSuccess) t.memMhz = v; else t.errors["mem_mhz"] = nvmlText(r);
        r = fn<nvml::PFN_DeviceGetPowerUsage>("nvmlDeviceGetPowerUsage")(dev_, &v);
        if (r == nvml::kSuccess) t.powerMw = v; else t.errors["power_mw"] = nvmlText(r);
        r = fn<nvml::PFN_DeviceGetTemperature>("nvmlDeviceGetTemperature")(dev_, nvml::TEMPERATURE_GPU, &v);
        if (r == nvml::kSuccess) t.temperatureC = v; else t.errors["temperature_c"] = nvmlText(r);

        unsigned long long reasons = 0;
        auto ev = optFn<nvml::PFN_DeviceGetCurrentClocksEventReasons>("nvmlDeviceGetCurrentClocksEventReasons");
        if (!ev) ev = optFn<nvml::PFN_DeviceGetCurrentClocksEventReasons>("nvmlDeviceGetCurrentClocksThrottleReasons");
        if (ev) {
            r = ev(dev_, &reasons);
            if (r == nvml::kSuccess) t.clocksEventReasons = reasons; else t.errors["clocks_event_reasons"] = nvmlText(r);
        } else {
            t.errors["clocks_event_reasons"] = "function not exported by nvml.dll";
        }

        if (!gpu_) {
            t.errors["core_voltage_uv"] = nvapiUnavailableReason();
        } else {
            nvapi::VoltRailsStatusV1 vr{};
            vr.version = nvapi::makeVersion<nvapi::VoltRailsStatusV1>(1);
            nvapi::NvStatus st = callGpu(nvapi::ID_ClientVoltRailsGetStatus, &vr);
            if (st == nvapi::NVAPI_OK) t.coreVoltageUv = vr.rails[0].currentVoltageUv;
            else t.errors["core_voltage_uv"] = nvapiErrorText(st);
        }
        return t;
    }

private:
    // ---- NVML plumbing -----------------------------------------------------------
    void loadNvml() {
        std::string why;
        nvmlDll_ = loadSystemDll(L"nvml.dll", why);
        if (!nvmlDll_) {
            // Older driver packages put nvml.dll only under NVSMI.
            wchar_t pf[MAX_PATH] = {};
            DWORD n = GetEnvironmentVariableW(L"ProgramW6432", pf, MAX_PATH);
            if (n > 0 && n < MAX_PATH) {
                std::wstring path = std::wstring(pf) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
                nvmlDll_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            }
        }
        if (!nvmlDll_) throw driverError("cannot load nvml.dll from the system directory (" + why + ")");
        errorString_ = optFn<nvml::PFN_ErrorString>("nvmlErrorString");
        nvmlShutdown_ = optFn<nvml::PFN_Shutdown>("nvmlShutdown");
        nvmlCheck(fn<nvml::PFN_Init_v2>("nvmlInit_v2")(), "nvmlInit_v2");
        nvmlInitialized_ = true;
    }

    template <typename F>
    F optFn(const char* name) {
        return reinterpret_cast<F>(GetProcAddress(nvmlDll_, name));
    }

    template <typename F>
    F fn(const char* name) {
        F f = optFn<F>(name);
        if (!f) throw driverError(std::string(name) + " is not exported by this nvml.dll (driver too old?)");
        return f;
    }

    std::string nvmlText(nvml::Return r) const {
        std::string s = "NVML error " + std::to_string(r);
        if (errorString_) s += std::string(" (") + errorString_(r) + ")";
        return s;
    }

    void nvmlCheck(nvml::Return r, const char* what) const {
        if (r == nvml::kSuccess) return;
        if (r == nvml::kErrorNoPermission)
            throw NvtuneError(ExitCode::Permission, "permission",
                              std::string(what) + ": " + nvmlText(r) + " - run from an elevated (administrator) shell");
        throw driverError(std::string(what) + ": " + nvmlText(r));
    }

    void requireDevice() const {
        if (!dev_) throw deviceError("no device selected");
    }

    // ---- NVAPI plumbing ------------------------------------------------------------
    void loadNvapi() {
        std::string why;
        nvapiDll_ = loadSystemDll(L"nvapi64.dll", why);
        if (!nvapiDll_) {
            nvapiError_ = "cannot load nvapi64.dll from the system directory (" + why + ")";
            return;
        }
        queryInterface_ = reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapiDll_, "nvapi_QueryInterface"));
        if (!queryInterface_) {
            nvapiError_ = "nvapi64.dll does not export nvapi_QueryInterface";
            return;
        }
        auto init = reinterpret_cast<nvapi::NvStatus (*)()>(query(nvapi::ID_Initialize));
        if (!init) {
            nvapiError_ = "NvAPI_Initialize not available";
            return;
        }
        nvapi::NvStatus st = init();
        if (st != nvapi::NVAPI_OK) {
            nvapiError_ = "NvAPI_Initialize failed: " + nvapiErrorText(st);
            return;
        }
        nvapiInitialized_ = true;
    }

    void* query(uint32_t id) const { return queryInterface_ ? queryInterface_(id) : nullptr; }

    std::string nvapiErrorText(nvapi::NvStatus st) const {
        std::string s = "NVAPI status " + std::to_string(st);
        auto f = reinterpret_cast<nvapi::NvStatus (*)(nvapi::NvStatus, char*)>(query(nvapi::ID_GetErrorMessage));
        char buf[nvapi::kShortStringMax] = {};
        if (f && f(st, buf) == nvapi::NVAPI_OK) s += std::string(" (") + buf + ")";
        return s;
    }

    void nvapiCheck(nvapi::NvStatus st, const char* what) const {
        if (st == nvapi::NVAPI_OK) return;
        if (st == nvapi::NVAPI_INVALID_USER_PRIVILEGE)
            throw NvtuneError(ExitCode::Permission, "permission",
                              std::string(what) + ": " + nvapiErrorText(st) + " - run from an elevated (administrator) shell");
        throw driverError(std::string(what) + ": " + nvapiErrorText(st));
    }

    template <typename T>
    nvapi::NvStatus callGpu(uint32_t id, T* data) const {
        auto f = reinterpret_cast<nvapi::NvStatus (*)(nvapi::NvPhysicalGpuHandle, T*)>(query(id));
        if (!f) throw driverError("NVAPI function " + hex32(id) + " is not available in this driver");
        return f(gpu_, data);
    }

    std::string nvapiUnavailableReason() const {
        if (!nvapiError_.empty()) return nvapiError_;
        if (!gpuMatchError_.empty()) return gpuMatchError_;
        return "NVAPI GPU handle not available";
    }

    void requireNvapiGpu() const {
        if (!gpu_) throw driverError(nvapiUnavailableReason());
    }

    // Find the NVAPI physical GPU that is the same board as the NVML device:
    // same PCI bus number and same PCI device id.
    void matchNvapiGpu(const nvml::PciInfo& pci) {
        gpu_ = nullptr;
        gpuMatchError_.clear();
        if (!nvapiInitialized_) return;
        auto enumGpus = reinterpret_cast<nvapi::NvStatus (*)(nvapi::NvPhysicalGpuHandle*, uint32_t*)>(
            query(nvapi::ID_EnumPhysicalGPUs));
        auto busId = reinterpret_cast<nvapi::NvStatus (*)(nvapi::NvPhysicalGpuHandle, uint32_t*)>(
            query(nvapi::ID_GPU_GetBusId));
        auto pciIds = reinterpret_cast<nvapi::NvStatus (*)(nvapi::NvPhysicalGpuHandle, uint32_t*, uint32_t*, uint32_t*,
                                                           uint32_t*)>(query(nvapi::ID_GPU_GetPCIIdentifiers));
        if (!enumGpus || !busId || !pciIds) {
            gpuMatchError_ = "NVAPI enumeration functions not available";
            return;
        }
        nvapi::NvPhysicalGpuHandle handles[nvapi::kMaxPhysicalGpus] = {};
        uint32_t count = 0;
        nvapi::NvStatus st = enumGpus(handles, &count);
        if (st != nvapi::NVAPI_OK) {
            gpuMatchError_ = "NvAPI_EnumPhysicalGPUs failed: " + nvapiErrorText(st);
            return;
        }
        for (uint32_t i = 0; i < count && i < static_cast<uint32_t>(nvapi::kMaxPhysicalGpus); ++i) {
            uint32_t bus = 0, dev = 0, sub = 0, rev = 0, ext = 0;
            if (busId(handles[i], &bus) != nvapi::NVAPI_OK) continue;
            if (pciIds(handles[i], &dev, &sub, &rev, &ext) != nvapi::NVAPI_OK) continue;
            if (bus == pci.bus && dev == pci.pciDeviceId) {
                gpu_ = handles[i];
                return;
            }
        }
        gpuMatchError_ = "no NVAPI GPU matches the NVML device (bus " + std::to_string(pci.bus) + ")";
    }

    static bool maskBit(const uint32_t mask[8], int i) { return (mask[i / 32] >> (i % 32)) & 1u; }

    std::unique_ptr<nvapi::VfPointsInfoV1> readInfo() const {
        auto info = std::make_unique<nvapi::VfPointsInfoV1>();
        std::memset(info.get(), 0, sizeof *info);
        info->version = nvapi::makeVersion<nvapi::VfPointsInfoV1>(1);
        nvapiCheck(callGpu(nvapi::ID_ClkVfPointsGetInfo, info.get()), "ClkVfPointsGetInfo");
        return info;
    }

    std::unique_ptr<nvapi::VfPointsControlV1> readControl(const uint32_t mask[8]) const {
        auto control = std::make_unique<nvapi::VfPointsControlV1>();
        std::memset(control.get(), 0, sizeof *control);
        control->version = nvapi::makeVersion<nvapi::VfPointsControlV1>(1);
        std::memcpy(control->mask, mask, sizeof control->mask);
        nvapiCheck(callGpu(nvapi::ID_ClkVfPointsGetControl, control.get()), "ClkVfPointsGetControl");
        return control;
    }

    HMODULE nvmlDll_ = nullptr;
    HMODULE nvapiDll_ = nullptr;
    bool nvmlInitialized_ = false;
    bool nvapiInitialized_ = false;
    nvml::PFN_ErrorString errorString_ = nullptr;
    nvml::PFN_Shutdown nvmlShutdown_ = nullptr;
    void* (*queryInterface_)(uint32_t) = nullptr;
    std::string nvapiError_;
    std::string gpuMatchError_;
    nvml::Device dev_ = nullptr;
    nvapi::NvPhysicalGpuHandle gpu_ = nullptr;
};

}  // namespace

std::shared_ptr<IGpuBackend> makeRealBackend() { return std::make_shared<RealBackend>(); }

}  // namespace nvtune
