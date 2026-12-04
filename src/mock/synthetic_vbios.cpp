#include "synthetic_vbios.h"

#include <cstring>

#include "../core/hash.h"

namespace nvtune {

namespace {

void w8(Bytes& b, size_t at, unsigned v) { b[at] = static_cast<uint8_t>(v & 0xFF); }
void w16(Bytes& b, size_t at, unsigned v) {
    w8(b, at, v);
    w8(b, at + 1, v >> 8);
}
void w32(Bytes& b, size_t at, uint32_t v) {
    w16(b, at, v & 0xFFFF);
    w16(b, at + 2, v >> 16);
}

// ROM header + PCIR/NPDS data structure for one image.
void image(Bytes& b, size_t start, size_t end, bool npds, uint16_t vendor, uint16_t device, uint8_t type, bool last,
           size_t headerRel) {
    if (npds) {
        b[start] = 'V';
        b[start + 1] = 'N';
    } else {
        b[start] = 0x55;
        b[start + 1] = 0xAA;
    }
    w16(b, start + 0x18, static_cast<unsigned>(headerRel));
    const size_t h = start + headerRel;
    std::memcpy(b.data() + h, npds ? "NPDS" : "PCIR", 4);
    w16(b, h + 4, vendor);
    w16(b, h + 6, device);
    w16(b, h + 0x0A, 0x18);
    w16(b, h + 0x10, static_cast<unsigned>((end - start) / 512));
    w8(b, h + 0x14, type);
    w8(b, h + 0x15, last ? 0x80 : 0);
}

void fixChecksum(Bytes& b, size_t start, size_t end) {
    unsigned s = 0;
    for (size_t i = start; i < end - 1; ++i) s += b[i];
    b[end - 1] = static_cast<uint8_t>((256 - (s & 255)) & 255);
}

}  // namespace

Bytes buildSyntheticVbios(const SyntheticVbiosOptions& opt) {
    using O = SyntheticVbiosOffsets;
    Bytes b(O::kExtEnd, 0);

    image(b, 0, O::kLegacyEnd, false, 0x10DE, opt.device, 0, false, 0x40);
    image(b, O::kLegacyEnd, O::kEfiEnd, false, 0x10DE, opt.device, 3, false, 0x40);
    image(b, O::kEfiEnd, O::kMetaEnd, false, 0x10DE, opt.device, 0xE0, false, O::kMetaPcir - O::kEfiEnd);
    image(b, O::kMetaEnd, O::kExtEnd, true, 0x10DE, opt.device, 0xE0, true, 0x40);

    // BIT in the legacy image: two tokens, 'B' (empty) and 'C' v2.
    const size_t bit = 0x200;
    const uint8_t sig[] = {0xFF, 0xB8, 'B', 'I', 'T', 0};
    std::memcpy(b.data() + bit, sig, sizeof sig);
    w16(b, bit + 6, 0x0100);
    w8(b, bit + 8, 12);
    w8(b, bit + 9, 6);
    w8(b, bit + 10, 2);
    {
        unsigned s = 0;
        for (size_t i = bit; i < bit + 11; ++i) s += b[i];
        w8(b, bit + 11, (256 - (s & 255)) & 255);
    }
    const size_t tokens = bit + 12;
    w8(b, tokens, 'B');
    w8(b, tokens + 1, 1);
    w8(b, tokens + 6, 'C');
    w8(b, tokens + 7, 2);
    w16(b, tokens + 8, 12);
    w16(b, tokens + 10, 0x300);
    // Pointer into the "virtual BIOS" that omits the EFI image.
    w32(b, 0x300 + 8, static_cast<uint32_t>(O::kClockTable - (O::kEfiEnd - O::kLegacyEnd)));

    // Clock offset table (object 3, in the extended-data image).
    static const uint8_t kLayouts[2][9][2] = {
        {{13, 13}, {17, 17}, {8, 12}, {15, 15}, {14, 14}, {16, 16}, {22, 26}, {0, 7}, {18, 21}},
        {{12, 12}, {16, 16}, {8, 11}, {14, 14}, {13, 13}, {15, 15}, {21, 25}, {0, 7}, {17, 20}},
    };
    static const uint16_t kDescriptors[9] = {0x43, 0x84, 0x182, 0xC5, 0x106, 0x147, 0x8, 0x200, 0x1C1};
    const size_t ct = O::kClockTable;
    w8(b, ct, 0x50);
    w8(b, ct + 1, 13);
    w8(b, ct + 2, 15);
    w8(b, ct + 3, 9);
    w8(b, ct + 4, 3);
    w8(b, ct + 5, 1);
    for (size_t i = 0; i < 9; ++i) {
        const size_t row = ct + 13 + 18 * i;
        w8(b, row, 2);
        w8(b, row + 1, kLayouts[opt.layout & 1][i][0]);
        w8(b, row + 2, kLayouts[opt.layout & 1][i][1]);
        int mn = -500, mx = 500;
        if (i == 0) mn = opt.gpcMinMhz, mx = opt.gpcMaxMhz;
        if (i == 2) mn = opt.dramMinMhz, mx = opt.dramMaxMhz;
        w16(b, row + 3, static_cast<uint16_t>(static_cast<int16_t>(mn)));
        w16(b, row + 5, static_cast<uint16_t>(static_cast<int16_t>(mx)));
        w16(b, row + 9, i == 2 && opt.dramDescriptorNotebook ? 0x1182 : kDescriptors[i]);
    }

    // Object directory in the signed-data image.
    const size_t dir = O::kDirectory;
    const uint32_t count = 3;
    w32(b, dir, 3);
    w32(b, dir + 4, 16);
    w32(b, dir + 8, count);
    w32(b, dir + 12, opt.device);
    const size_t base = dir + 16 + count * 60;
    struct Obj {
        uint32_t id;
        size_t data, size;
    } objs[3] = {{0xFB, base, 0x100}, {0xBE, O::kMetaPcir, 0x100}, {0x03, O::kObject3Data, O::kObject3Size}};
    // Some content in each object so the hashes are not all equal.
    b[base + 0x10] = 0xFB;
    for (size_t i = 0; i < 3; ++i) {
        const size_t e = dir + 16 + i * 60;
        w32(b, e, objs[i].id);
        w32(b, e + 4, static_cast<uint32_t>(objs[i].data - base));
        w32(b, e + 8, static_cast<uint32_t>(objs[i].size));
        auto h = sha384(b.data() + objs[i].data, objs[i].size);
        std::memcpy(b.data() + e + 12, h.data(), 48);
    }
    auto digest = sha384(b.data() + dir, base - dir);
    std::memcpy(b.data() + O::kEfiEnd + 0x209, digest.data(), 48);

    fixChecksum(b, 0, O::kLegacyEnd);
    fixChecksum(b, O::kLegacyEnd, O::kEfiEnd);
    fixChecksum(b, O::kEfiEnd, O::kMetaEnd);
    fixChecksum(b, O::kMetaEnd, O::kExtEnd);
    return b;
}

}  // namespace nvtune
