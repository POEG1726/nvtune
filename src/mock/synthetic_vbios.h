// A small, fully synthetic GB20x-layout VBIOS chain for the mock backend and
// the unit tests. It has the structure nvtune parses (legacy image with BIT
// and token 'C', EFI image, signed-data image with the object directory,
// NPDS extended-data image with the clock offset table) and valid hashes and
// checksums. It contains no real firmware: every other byte is zero.
#pragma once

#include "../core/vbios.h"

namespace nvtune {

struct SyntheticVbiosOptions {
    uint16_t device = 0x2B85;
    int gpcMinMhz = -1000, gpcMaxMhz = 1000;
    int dramMinMhz = -1000, dramMaxMhz = 3000;
    bool dramDescriptorNotebook = false;  // DRAM row descriptor 0x1182
    int layout = 0;                       // domain index layout 0 or 1
};

Bytes buildSyntheticVbios(const SyntheticVbiosOptions& opt = {});

// Fixed offsets of the synthetic chain, for tests that corrupt bytes.
struct SyntheticVbiosOffsets {
    static constexpr size_t kLegacyEnd = 0x1000, kEfiEnd = 0x2000, kMetaEnd = 0x4000, kExtEnd = 0x6000;
    static constexpr size_t kMetaPcir = 0x3000;
    static constexpr size_t kDirectory = 0x2240;
    static constexpr size_t kClockTable = 0x4900;
    static constexpr size_t kObject3Data = 0x4800, kObject3Size = 0x400;
};

}  // namespace nvtune
