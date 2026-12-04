// Fabric clocks: XBAR / SYS clock offsets and the per-domain voltage demand
// (NVAPI private ClkDomains*), and the GPC->XBAR clock propagation ratio that
// mVolt+ calls the MSVDD clock ratio (NVAPI private PropRels*).
//
// Sources (facts only, no code copied; see docs/interfaces.md section 7):
//   [GC]   aufkrawall/green-curve (MIT), docs/gpu_backend.md "XBAR/SYS ClkDomains"
//          and source/gpu_backend_xbar.h: IDs, V2 version word, entry geometry,
//          entry marker 0x0F, frequency field +0x114, entry 1 = XBAR and
//          entry 3 = SYS (established by differential writes + CLK_MEASURE).
//   [XBC]  SHANAjam/rtx5090-xbar-control (MIT) @ 3db3a51b: same IDs and
//          geometry on an RTX 5090; PropRels IDs and version words;
//          CLK_MEASURE request layout; stock ratio raw 0xE660.
//   [LACT] ilya-zlobintsev/LACT (MIT) issue #1147 / PR #1158: the same
//          surfaces on Linux RM; stock ratio 0xE660 = 0.8999.
//   VBIOS clock table (nvtune's own parser): rows GPC 0, XBAR 1, DRAM 2,
//          SYS 3, VID 4 on the target ROM - the same indices as the entries.
//   Target calibration 2026-12-04 (docs/target_validation.md 10.2): mVolt+
//          set one value at a time, nvtune dumped the raw blocks; every
//          setting changed exactly one dword:
//            XBAR offset -15 MHz      -> ClkDomains 0x53C (entry 1 +0x114) = -15000
//            SYS offset -30 MHz       -> ClkDomains 0xB44 (entry 3 +0x114) = -30000
//            core vdemand -10 mV      -> ClkDomains 0x23C (entry 0 +0x118) = -10000
//            xbar vdemand -20 mV      -> ClkDomains 0x544 (entry 1 +0x11C) = -20000
//            sys vdemand -30 mV       -> ClkDomains 0xB4C (entry 3 +0x11C) = -30000
//            MSVDD clock ratio 0.85   -> PropRels control 0x68 = 55706 (U16.16)
//          and returning to stock gave byte-identical blocks. The info block
//          never changed; its record 0 (0x8E8) is GPC(0)->XBAR(1), bidir, with
//          the default ratio 0xE660 at 0x8F0.
//
// The voltage fields are per rail: +0x118 is rail 0 (NVVDD, the core rail),
// +0x11C is rail 1 (MSVDD, which carries XBAR and SYS).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "backend.h"
#include "json.h"
#include "steps.h"

namespace nvtune {

class IOverrideHost;

namespace fabric {

// ---- wire constants (request words; the response must echo them) ----------
constexpr uint32_t ID_ClkDomainsGetControl = 0xF58938F5;
constexpr uint32_t ID_ClkDomainsSetControl = 0xD14B69CF;
constexpr uint32_t ID_PropRelsGetInfo = 0xE826E4F0;
constexpr uint32_t ID_PropRelsGetControl = 0xCBFF71D0;
constexpr uint32_t ID_PropRelsSetControl = 0xEF3D20EA;
constexpr uint32_t ID_ClkMeasureFreq = 0x527FC458;

constexpr uint32_t kClkDomainsVersionWord = 0x000261A4;  // version 2, 0x61A4 bytes
constexpr size_t kClkDomainsMaskOffset = 0x08;
constexpr uint32_t kClkDomainsMask = 0xFF;
constexpr uint32_t kPropRelsInfoVersionWord = 0x00015798;     // version 1, 0x5798 bytes
constexpr uint32_t kPropRelsControlVersionWord = 0x0001075C;  // version 1, 0x75C bytes
constexpr size_t kPropRelsControlMaskOffset = 0x04;
constexpr uint32_t kPropRelsMask = 0xFF;
constexpr uint32_t kClkMeasureVersionWord = 0x0001000C;  // {version, domain bit, kHz}

constexpr size_t blockSize(uint32_t versionWord) { return versionWord & 0xFFFF; }

// ---- ClkDomains V2 layout --------------------------------------------------
constexpr size_t kEntryBase = 0x124;
constexpr size_t kEntryStride = 0x304;
constexpr int kEntryCount = 8;           // entries the 0xFF mask selects
constexpr uint32_t kEntryMarker = 0x0F;  // u32 at the start of every Blackwell entry
constexpr size_t kFreqField = 0x114;     // s32 kHz, clock offset of the domain
constexpr size_t kVoltField0 = 0x118;    // s32 uV, voltage demand on rail 0 (NVVDD)
constexpr size_t kVoltField1 = 0x11C;    // s32 uV, voltage demand on rail 1 (MSVDD)

constexpr int kEntryGpc = 0;
constexpr int kEntryXbar = 1;
constexpr int kEntrySys = 3;

constexpr uint32_t kMeasureGpc = 0x1, kMeasureXbar = 0x2, kMeasureSys = 0x4;

// Voltage demand fields written by nvtune (calibrated, see above).
constexpr size_t kCoreVdemandField = kVoltField0;  // on entry kEntryGpc
constexpr size_t kXbarVdemandField = kVoltField1;  // on entry kEntryXbar
constexpr size_t kSysVdemandField = kVoltField1;   // on entry kEntrySys

constexpr uint32_t kRatioStockRaw = 0xE660;  // 0.89990234375, U16.16

// ---- PropRels layout (calibrated) -------------------------------------------
constexpr size_t kPropRelsInfoRecord0 = 0x8E8;  // u32 type, then u8 src, u8 dst, u8 bidir, u8 pad
constexpr uint32_t kPropRelsInfoRecord0Type = 0;
constexpr uint8_t kPropRelsInfoSrcGpc = 0, kPropRelsInfoDstXbar = 1, kPropRelsInfoBidir = 1;
constexpr size_t kPropRelsInfoRatioDefault = 0x8F0;  // U16.16, the driver default of relation 0
constexpr size_t kPropRelsInfoRatioInverse = 0x8F4;  // U16.16, 1 / default (reported only)
constexpr size_t kPropRelsControlEntry0 = 0x64;      // u32 0 on the target
constexpr size_t kPropRelsControlRatio = 0x68;       // U16.16, GPC->XBAR ratio of relation 0
// A requested ratio this close to the info default is written as the default
// raw value (mVolt+ shows 0xE660 as 0.8999, which is not llround(0.8999*65536)).
constexpr double kRatioDefaultSnap = 0.00005;

// The hard limits of the request (request_04): voltage demand may only be
// lowered; the ratio stays in 0.5..1.3.
constexpr int kVdemandMinMv = -300, kVdemandMaxMv = 0;
constexpr double kRatioMin = 0.5, kRatioMax = 1.3;
// Used when the running VBIOS cannot be read: the stock table range.
constexpr int kFallbackOffsetMinMhz = -1000, kFallbackOffsetMaxMhz = 1000;

constexpr size_t entryOffset(int entry, size_t field) { return kEntryBase + entry * kEntryStride + field; }

}  // namespace fabric

struct FabricRequest {
    std::optional<int> xbarMhz;
    std::optional<int> sysMhz;
    std::optional<int> coreVdemandMv;
    std::optional<int> xbarVdemandMv;
    std::optional<int> sysVdemandMv;
    std::optional<double> ratio;

    bool any() const {
        return xbarMhz || sysMhz || coreVdemandMv || xbarVdemandMv || sysVdemandMv || ratio;
    }
};

// Throws a driver error unless the block has the pinned V2 layout.
void checkClkDomainsLayout(const std::vector<uint8_t>& block);
// Throw a driver error unless the PropRels blocks have the calibrated layout.
// The info check returns the default ratio raw of relation 0.
uint32_t checkPropRelsInfoLayout(const std::vector<uint8_t>& info);
void checkPropRelsControlLayout(const std::vector<uint8_t>& control);
// Raw U16.16 value nvtune writes for a requested ratio.
uint32_t ratioRaw(double ratio, uint32_t defaultRaw);

int32_t readS32(const std::vector<uint8_t>& b, size_t off);
void writeS32(std::vector<uint8_t>& b, size_t off, int32_t v);

// Read-only report. full = false ('status', which scripts call often): the
// written values and measured clocks only, without the VBIOS read, the
// entries list and the layout details.
Json buildFabricStatus(IGpuBackend& backend, bool full = true);

// Validates the request against the ranges read from the device (running
// VBIOS clock table) and the request limits, and appends the write steps.
// Problems make executePlan reject the whole plan before any write.
void planFabric(IGpuBackend& backend, const FabricRequest& req, std::vector<Step>& steps,
                std::vector<std::string>& problems, std::vector<std::string>& warnings);

// reset-stock: the fabric part of the request (offsets and voltage demands
// that are not 0, the ratio if it is not the driver default). Never throws:
// an unreadable block adds a warning and nothing for that block.
FabricRequest fabricStockRequest(IGpuBackend& backend, std::vector<std::string>& warnings);

// Saves the raw blocks (read-only) under outDir (default: a time-stamped
// folder next to the override backups) and lists their non-zero dwords.
Json fabricDump(IGpuBackend& backend, IOverrideHost& host, const std::optional<std::string>& outDir);

}  // namespace nvtune
