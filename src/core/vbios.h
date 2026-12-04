// GB20x (Blackwell) VBIOS image: parse, integrity check, and the one edit
// nvtune makes - the GPC (core) clock offset range in the clock table.
//
// Format facts come from the public documentation and source of
// Panchovix/nvidia-vbios-vix-editor and nvidia-windows-vbios-vix-loader
// (GPL-3.0); this is an independent implementation of those facts, see
// docs/override_mechanism.md. Everything here works on bytes only: no driver,
// no registry, no file system.
#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "json.h"

namespace nvtune {

using Bytes = std::vector<uint8_t>;

struct VbiosFormatError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct RomImage {
    size_t start = 0, end = 0;  // [start, end)
    size_t header = 0;          // PCIR / NPDS offset
    uint16_t vendor = 0, device = 0;
    uint8_t type = 0;
    bool last = false;
    bool npds = false;
};

struct DirObject {
    uint32_t id = 0;
    size_t header = 0;      // directory entry
    size_t data = 0, size = 0;
    size_t hashOffset = 0;  // 48-byte SHA-384 of the data, inside the entry
};

struct ClockRangeRow {
    int row = 0;
    std::string domain;  // GPC, XBAR, DRAM, SYS, VID, or the raw index pair
    int minMhz = 0, maxMhz = 0;
    size_t minOffset = 0, maxOffset = 0;  // s16 little endian
};

// Offsets are relative to the chain buffer (legacy image at 0).
struct VbiosLayout {
    RomImage legacy, efi, meta, ext;
    size_t directoryHeader = 0, directoryDataBase = 0, digestOffset = 0;
    std::vector<DirObject> objects;
    size_t clockTable = 0;
    std::vector<ClockRangeRow> clockRanges;
    // Partial read-out: the buffer ends inside the last (NPDS) image. The
    // driver's copy returned by NvAPI can be like this (5090 / 617.42: the
    // last ~400 KB of firmware objects are not in it).
    bool partial = false;
    size_t available = 0;  // bytes present (== ext.end when complete)
    const ClockRangeRow& gpc() const;
    // Bytes a partial read-out must hold to identify an image: everything up
    // to the end of the signed-data image and of the clock table's object.
    size_t identifyingPrefix() const;
};

struct IntegrityReport {
    std::vector<uint32_t> badObjectIds;
    std::vector<uint32_t> unavailableObjectIds;  // partial read-out: not (fully) present
    bool directoryDigestOk = false;
    bool imageChecksumsOk = false;  // every PCI image and both data regions sum to 0
    bool partial = false;           // ext checksum and unavailable objects not checked
    // What is present is consistent.
    bool consistent() const { return badObjectIds.empty() && directoryDigestOk && imageChecksumsOk; }
    // Complete and consistent: the only state nvtune edits or stores.
    bool valid() const { return consistent() && !partial; }
    Json toJson() const;
};

// Locates the single NVIDIA legacy image in `blob` (a ROM dump or the NvAPI
// read-out, which may carry a prefix) and returns [start, end) of its image
// chain: PCIR/NPDS images followed through NPDE lengths up to the image
// marked last. device == 0 accepts any NVIDIA device ID.
std::pair<size_t, size_t> findImageChain(const Bytes& blob, uint16_t device = 0);

// Start of the single NVIDIA legacy image (same rules as findImageChain), for
// a read-out that may be cut short before the end of the chain.
size_t findLegacyImage(const Bytes& blob, uint16_t device = 0);

// Like findImageChain, but also accepts a read-out that ends inside the last
// image of the chain: end is then blob.size() and complete is false.
struct ChainRange {
    size_t start = 0, end = 0, declaredEnd = 0;
    bool complete = false;
};
ChainRange locateChain(const Bytes& blob, uint16_t device = 0);

// Parses a GB20x chain (legacy image at offset 0). Throws VbiosFormatError
// for anything that is not exactly the reviewed layout.
// partial: accept a chain that ends inside its last (NPDS) image; the
// result has partial = true and is for reporting and comparison only.
VbiosLayout parseGb20x(const Bytes& chain, bool partial = false);

IntegrityReport checkIntegrity(const Bytes& chain, const VbiosLayout& layout);

struct GpcPatchResult {
    Bytes image;
    int oldMinMhz = 0, oldMaxMhz = 0;
    int newMinMhz = 0, newMaxMhz = 0;
    std::vector<size_t> changedOffsets;  // every byte that differs from the input
    Json repairs;                        // object hashes, directory digest, checksums
};

// Writes the GPC offset range (s16 MHz, NVML scale) and repairs every object
// hash, the directory digest and the image checksums it affects. Refuses
// (VbiosFormatError) an input that fails integrity, and verifies afterwards
// that the result passes integrity, keeps the same structure, holds the new
// range, leaves every other clock row as it was, and differs from the input
// only in the declared bytes.
GpcPatchResult patchGpcRange(const Bytes& chain, int newMinMhz, int newMaxMhz);

// Read-only report for 'override dump' / 'override status'.
Json analyzeVbios(const Bytes& blob, uint16_t device);

}  // namespace nvtune
