// NVAPI function IDs and structure layouts used by nvtune.
//
// Public functions: IDs from NVIDIA's own SDK header nvapi_interface.h
//   https://github.com/NVIDIA/nvapi  (MIT), commit 51e5aae4bc40c3ccd3fb7d4dfd94256e7bfc496e
//
// Private (undocumented) functions: NVIDIA does not publish them. Every ID and
// layout below was cross-checked in three independent open-source projects;
// byte sizes agree across all three (see docs/interfaces.md for the full table):
//   [LACT]  ilya-zlobintsev/LACT (MIT) @ 0e88b69dad2557f797052f7268ab04265702607e
//           lact-daemon/src/server/gpu_controller/nvidia/nvapi.rs  (names + field layout)
//           lact-daemon/src/server/gpu_controller/nvidia.rs        (call sequence, editable test)
//   [GC]    aufkrawall/green-curve (MIT) @ 32271cc556f9346493bfcc5ea687eee951767a82
//           source/vf_backends.cpp (Blackwell sizes/offsets), source/nvapi_client_lock_table.h
//   [NAW]   falahati/NvAPIWrapper (LGPL-3.0) @ 2a41eb4d6b1bceff5dbb33a3b5ea70bd582214a7
//           NvAPIWrapper/Native/Helpers/FunctionId.cs, Native/GPU/Structures/Private*.cs
//           (older names: GetClockBoostMask / GetClockBoostTable / SetClockBoostTable / GetVFPCurve)
// Only facts (numbers, sizes, field order) are used; no code was copied.
//
// Everything here is either read-only or the single VF-point offset setter.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nvtune::nvapi {

using NvStatus = int32_t;
using NvPhysicalGpuHandle = void*;

constexpr int kMaxPhysicalGpus = 64;     // NVAPI_MAX_PHYSICAL_GPUS (nvapi_lite_common.h)
constexpr int kShortStringMax = 64;      // NVAPI_SHORT_STRING_MAX
constexpr int kMaxVfPoints = 255;        // array length in [LACT] (mask is 8 x 32 bits)

// NvAPI_Status values (nvapi_lite_common.h)
constexpr NvStatus NVAPI_OK = 0;
constexpr NvStatus NVAPI_INCOMPATIBLE_STRUCT_VERSION = -9;
constexpr NvStatus NVAPI_NOT_SUPPORTED = -104;
constexpr NvStatus NVAPI_INVALID_USER_PRIVILEGE = -137;

// MAKE_NVAPI_VERSION(type, ver) = sizeof(type) | (ver << 16)   (nvapi_lite_common.h)
template <typename T>
constexpr uint32_t makeVersion(uint32_t ver) {
    return static_cast<uint32_t>(sizeof(T)) | (ver << 16);
}

// ---- function IDs --------------------------------------------------------

// Public (nvapi_interface.h)
constexpr uint32_t ID_Initialize = 0x0150E828;
constexpr uint32_t ID_Unload = 0xD22BDD7E;
constexpr uint32_t ID_GetErrorMessage = 0x6C2D048C;
constexpr uint32_t ID_EnumPhysicalGPUs = 0xE5AC921F;
constexpr uint32_t ID_GPU_GetBusId = 0x1BE0B8E5;
constexpr uint32_t ID_GPU_GetPCIIdentifiers = 0x2DDFB66E;

// Private, VF curve. [LACT] names / [NAW] names:
//   ClockClientClkVfPointsGetInfo    / GetClockBoostMask
constexpr uint32_t ID_ClkVfPointsGetInfo = 0x507B4B59;
//   ClockClientClkVfPointsGetStatus  / GetVFPCurve
constexpr uint32_t ID_ClkVfPointsGetStatus = 0x21537AD4;
//   ClockClientClkVfPointsGetControl / GetClockBoostTable
constexpr uint32_t ID_ClkVfPointsGetControl = 0x23F1B133;
//   ClockClientClkVfPointsSetControl / SetClockBoostTable   (the only private WRITE nvtune uses)
constexpr uint32_t ID_ClkVfPointsSetControl = 0x0733E009;

// Private, read-only.
//   ClientVoltRailsGetStatus [LACT] / GetCurrentVoltage [NAW]
constexpr uint32_t ID_ClientVoltRailsGetStatus = 0x465F9BCF;
//   Client clock/voltage lock table [GC] / GetClockBoostLock [NAW]. Read only;
//   the matching setter (0x39442CFB in [NAW]) is deliberately NOT used.
constexpr uint32_t ID_ClientLockTableGet = 0xE440B867;
// [VIX] Panchovix/nvidia-windows-vbios-vix-loader (GPL-3.0), src/nvapi.rs:
//   NvAPI_GPU_GetVbiosImage, read only; present in 617.42 and 621.01.
constexpr uint32_t ID_GPU_GetVbiosImage = 0xFC13EE11;

// ---- VF points: info (V1, 0x182C bytes) ----------------------------------
// [LACT] ClockClientClkVfPointsInfoV1; [GC] infoBufferSize 0x182C, version 1,
// mask at 0x04; [NAW] PrivateClockBoostMasksV1 is the same 6188 bytes.
struct VfPointInfoV1 {
    uint32_t type;          // 0 == PROG (programmable)
    uint8_t voltageBased;   // bVoltageBased
    uint8_t rsvd[16];
};
struct VfPointsInfoV1 {
    uint32_t version;
    uint32_t mask[8];       // which of the 255 entries exist
    uint8_t rsvd[32];
    VfPointInfoV1 points[kMaxVfPoints];
};
static_assert(sizeof(VfPointInfoV1) == 24, "VfPointInfoV1 layout");
static_assert(sizeof(VfPointsInfoV1) == 0x182C, "VfPointsInfoV1 layout");

// ---- VF points: status V1 (0x1C28 bytes) ---------------------------------
// [GC] statusBufferSize 0x1C28, version 1, mask at 0x04, frequency of entry i
// at 0x48 + i*0x1C (so the entry starts at 0x44 with one leading u32);
// [NAW] PrivateVFPCurveV1 (7208 bytes, entry = {u32, freq kHz, voltage uV, 4 x u32}).
struct VfPointStatusV1 {
    uint32_t unknown0;
    uint32_t freqKhz;
    uint32_t voltageUv;
    uint8_t rsvd[16];
};
struct VfPointsStatusV1 {
    uint32_t version;
    uint32_t mask[8];
    uint8_t rsvd[32];
    VfPointStatusV1 points[kMaxVfPoints];
};
static_assert(sizeof(VfPointStatusV1) == 0x1C, "VfPointStatusV1 layout");
static_assert(offsetof(VfPointsStatusV1, points) == 0x44, "VfPointsStatusV1 entries offset");
static_assert(sizeof(VfPointsStatusV1) == 0x1C28, "VfPointsStatusV1 layout");

// ---- VF points: status V3 ---------------------------------------------------
// [LACT] ClockClientClkVfPointsStatusV3: adds the base (stock) and offset tuples.
// Used by LACT on Linux including Blackwell; acceptance by the Windows 617.42
// driver is UNCONFIRMED - nvtune falls back to V1 on INCOMPATIBLE_STRUCT_VERSION.
struct VfTupleV1 {
    uint32_t freqKhz;
    uint32_t voltageUv;
    uint8_t rsvd[32];
};
struct VfPointStatusV3 {
    uint32_t type;
    uint32_t freqKhz;
    uint32_t voltageUv;
    VfTupleV1 base;
    VfTupleV1 offset;
    uint8_t rsvd[256];
};
struct VfPointsStatusV3 {
    uint32_t version;
    uint32_t mask[8];
    uint8_t baseSupported;  // bVfTupleBaseSupported
    uint8_t rsvd[64];
    VfPointStatusV3 points[kMaxVfPoints];
};
static_assert(sizeof(VfTupleV1) == 40, "VfTupleV1 layout");
static_assert(sizeof(VfPointStatusV3) == 348, "VfPointStatusV3 layout");
static_assert(offsetof(VfPointsStatusV3, points) == 104, "VfPointsStatusV3 entries offset");
static_assert(sizeof(VfPointsStatusV3) == 88844, "VfPointsStatusV3 layout (Rust repr(C) equivalent)");

// ---- VF points: control V1 (0x2420 bytes) - read AND write ---------------
// [LACT] ClockClientClkVfPointsControlV1; [GC] controlBufferSize 0x2420,
// version 1, mask at 0x04, entries at 0x44, stride 0x24, delta at +0x14,
// graphicsFrequencyScale 1 for Blackwell (2 only for Pascal);
// [NAW] PrivateClockBoostTableV1 (9248 bytes, delta kHz after 5 x u32).
struct VfPointControlV1 {
    uint32_t type;
    uint8_t rsvd[16];
    int32_t freqOffsetKhz;  // data.prog.freqOffsetKhz (union member for PROG points)
    uint8_t rsvd2[12];      // remainder of the 16-byte data union
};
struct VfPointsControlV1 {
    uint32_t version;
    uint32_t mask[8];
    uint8_t rsvd[32];
    VfPointControlV1 points[kMaxVfPoints];
};
static_assert(sizeof(VfPointControlV1) == 0x24, "VfPointControlV1 layout");
static_assert(offsetof(VfPointControlV1, freqOffsetKhz) == 0x14, "VfPointControlV1 delta offset");
static_assert(offsetof(VfPointsControlV1, points) == 0x44, "VfPointsControlV1 entries offset");
static_assert(sizeof(VfPointsControlV1) == 0x2420, "VfPointsControlV1 layout");

// ---- voltage rails status (V1, 76 bytes) - read only ---------------------
// [LACT] ClientVoltRailsStatusV1; [GC] version word 0x0001004C.
struct VoltRailStatusV1 {
    uint32_t railId;
    uint32_t currentVoltageUv;
    uint8_t rsvd[32];
};
struct VoltRailsStatusV1 {
    uint32_t version;
    uint8_t rsvd[32];
    VoltRailStatusV1 rails[1];
};
static_assert(sizeof(VoltRailsStatusV1) == 76, "VoltRailsStatusV1 layout");

// ---- VBIOS image (read only) ----------------------------------------------
// [VIX] NV_GPU_VBIOS_IMAGE version 2 = 0x00020010 (16 bytes on x64). size is
// in: the buffer size (the driver accepts only 0xFA000), out: bytes written.
struct VbiosImageV2 {
    uint32_t version;
    uint32_t size;
    void* buffer;
};
static_assert(sizeof(VbiosImageV2) == 0x10, "VbiosImageV2 layout");

// ---- client lock table (V1, 0x30C bytes) - read only ----------------------
// [GC] source/nvapi_client_lock_table.h, validated on RTX 5070 / driver 621.24:
// entry 0 = graphics clock ceiling (kHz, mode 2), entry 1 = floor (kHz, mode 2),
// entry 6 = VF voltage lock (uV, mode 3). Unconfirmed on driver 617.42.
struct ClientLockEntry {
    uint32_t index;
    uint32_t unknown1;
    uint32_t mode;   // 0 none, 2 frequency, 3 voltage
    uint32_t unknown3;
    uint32_t value;
    uint32_t unknown5;
};
struct ClientLockTableV1 {
    uint32_t version;
    uint32_t flags;
    uint32_t count;  // <= 32
    ClientLockEntry entries[32];
};
static_assert(sizeof(ClientLockEntry) == 24, "ClientLockEntry layout");
static_assert(sizeof(ClientLockTableV1) == 0x30C, "ClientLockTableV1 layout");
constexpr uint32_t kLockModeNone = 0, kLockModeFrequency = 2, kLockModeVoltage = 3;

}  // namespace nvtune::nvapi
