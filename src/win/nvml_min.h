// The subset of nvml.h that nvtune uses, re-declared so the build does not
// need the CUDA toolkit. Source: nvml.h as mirrored in NVIDIA/go-nvml
// (Apache-2.0) gen/nvml/nvml.h @ bf0799ebabf332cb33757486c3cbffeeeb26ac47.
// Functions are resolved at runtime with GetProcAddress from nvml.dll.
#pragma once

#include <cstdint>

namespace nvtune::nvml {

using Return = int;  // nvmlReturn_t
struct DeviceSt;
using Device = DeviceSt*;  // nvmlDevice_t

constexpr Return kSuccess = 0;
constexpr Return kErrorNotSupported = 3;
constexpr Return kErrorNoPermission = 4;

// nvmlClockType_t
constexpr int CLOCK_GRAPHICS = 0;
constexpr int CLOCK_MEM = 2;
// nvmlTemperatureSensors_t
constexpr int TEMPERATURE_GPU = 0;
// nvmlPstates_t
constexpr int PSTATE_UNKNOWN = 32;
constexpr int MAX_GPU_PERF_PSTATES = 16;

constexpr unsigned DEVICE_NAME_V2_BUFFER_SIZE = 96;
constexpr unsigned DEVICE_VBIOS_VERSION_BUFFER_SIZE = 32;
constexpr unsigned SYSTEM_DRIVER_VERSION_BUFFER_SIZE = 80;

struct PciInfo {                 // nvmlPciInfo_t
    char busIdLegacy[16];        // NVML_DEVICE_PCI_BUS_ID_BUFFER_V2_SIZE
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;    // device << 16 | vendor
    unsigned int pciSubSystemId;
    char busId[32];              // NVML_DEVICE_PCI_BUS_ID_BUFFER_SIZE
};
static_assert(sizeof(PciInfo) == 68, "nvmlPciInfo_t layout");

struct ClockOffsetV1 {           // nvmlClockOffset_v1_t
    unsigned int version;
    int type;                    // nvmlClockType_t
    int pstate;                  // nvmlPstates_t
    int clockOffsetMHz;
    int minClockOffsetMHz;
    int maxClockOffsetMHz;
};
static_assert(sizeof(ClockOffsetV1) == 24, "nvmlClockOffset_v1_t layout");
// NVML_STRUCT_VERSION(ClockOffset, 1) = sizeof | (1 << 24)
constexpr unsigned int kClockOffsetV1Version = static_cast<unsigned int>(sizeof(ClockOffsetV1)) | (1u << 24);

// Function pointer types (all DECLDIR == __cdecl on x64).
using PFN_Init_v2 = Return (*)();
using PFN_Shutdown = Return (*)();
using PFN_ErrorString = const char* (*)(Return);
using PFN_SystemGetDriverVersion = Return (*)(char*, unsigned int);
using PFN_DeviceGetCount_v2 = Return (*)(unsigned int*);
using PFN_DeviceGetHandleByIndex_v2 = Return (*)(unsigned int, Device*);
using PFN_DeviceGetName = Return (*)(Device, char*, unsigned int);
using PFN_DeviceGetPciInfo_v3 = Return (*)(Device, PciInfo*);
using PFN_DeviceGetVbiosVersion = Return (*)(Device, char*, unsigned int);
using PFN_DeviceGetPowerManagementLimit = Return (*)(Device, unsigned int*);
using PFN_DeviceGetPowerManagementLimitConstraints = Return (*)(Device, unsigned int*, unsigned int*);
using PFN_DeviceGetPowerManagementDefaultLimit = Return (*)(Device, unsigned int*);
using PFN_DeviceGetEnforcedPowerLimit = Return (*)(Device, unsigned int*);
using PFN_DeviceSetPowerManagementLimit = Return (*)(Device, unsigned int);
using PFN_DeviceGetClockOffsets = Return (*)(Device, ClockOffsetV1*);
using PFN_DeviceSetClockOffsets = Return (*)(Device, ClockOffsetV1*);
using PFN_DeviceGetSupportedPerformanceStates = Return (*)(Device, int*, unsigned int);
using PFN_DeviceGetMinMaxClockOfPState = Return (*)(Device, int, int, unsigned int*, unsigned int*);
using PFN_DeviceGetMaxClockInfo = Return (*)(Device, int, unsigned int*);
using PFN_DeviceSetGpuLockedClocks = Return (*)(Device, unsigned int, unsigned int);
using PFN_DeviceResetGpuLockedClocks = Return (*)(Device);
using PFN_DeviceGetPerformanceState = Return (*)(Device, int*);
using PFN_DeviceGetClockInfo = Return (*)(Device, int, unsigned int*);
using PFN_DeviceGetPowerUsage = Return (*)(Device, unsigned int*);
using PFN_DeviceGetTemperature = Return (*)(Device, int, unsigned int*);
using PFN_DeviceGetCurrentClocksEventReasons = Return (*)(Device, unsigned long long*);

}  // namespace nvtune::nvml
