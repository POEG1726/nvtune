#include "vbios.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

#include "hash.h"

namespace nvtune {

namespace {

[[noreturn]] void fail(const std::string& msg) { throw VbiosFormatError(msg); }

std::string hexOff(size_t v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%zx", v);
    return buf;
}

uint8_t rd8(const Bytes& b, size_t at) {
    if (at >= b.size()) fail("read outside the image at " + hexOff(at));
    return b[at];
}
uint16_t rd16(const Bytes& b, size_t at) {
    if (at + 2 > b.size() || at + 2 < at) fail("read outside the image at " + hexOff(at));
    return static_cast<uint16_t>(b[at] | (b[at + 1] << 8));
}
uint32_t rd32(const Bytes& b, size_t at) {
    if (at + 4 > b.size() || at + 4 < at) fail("read outside the image at " + hexOff(at));
    return static_cast<uint32_t>(b[at]) | (static_cast<uint32_t>(b[at + 1]) << 8) |
           (static_cast<uint32_t>(b[at + 2]) << 16) | (static_cast<uint32_t>(b[at + 3]) << 24);
}
int16_t rds16(const Bytes& b, size_t at) { return static_cast<int16_t>(rd16(b, at)); }

uint8_t sum8(const Bytes& b, size_t start, size_t end) {
    unsigned s = 0;
    for (size_t i = start; i < end; ++i) s += b[i];
    return static_cast<uint8_t>(s & 255);
}

bool matchAt(const Bytes& b, size_t at, const char* s, size_t n) {
    return at + n <= b.size() && std::memcmp(b.data() + at, s, n) == 0;
}

// One PCIR ("55 AA") or NPDS ("VN") image at a 512-byte boundary; size from
// the data structure (+0x10, 512-byte blocks), as the editor reads it.
bool readImage(const Bytes& b, size_t start, RomImage& img, bool allowTruncated) {
    if (start + 0x1A > b.size()) return false;
    const bool pcir = b[start] == 0x55 && b[start + 1] == 0xAA;
    const bool npds = b[start] == 'V' && b[start + 1] == 'N';
    if (!pcir && !npds) return false;
    const size_t header = start + rd16(b, start + 0x18);
    if (!matchAt(b, header, pcir ? "PCIR" : "NPDS", 4)) return false;
    if (header < start + 0x1A || header + 0x18 > b.size()) return false;
    img.start = start;
    img.header = header;
    img.vendor = rd16(b, header + 4);
    img.device = rd16(b, header + 6);
    const uint16_t hsize = rd16(b, header + 0x0A);
    const size_t size = static_cast<size_t>(rd16(b, header + 0x10)) * 512;
    img.end = start + size;
    if (hsize < 0x18 || !size || header + hsize > img.end || header + hsize > b.size()) return false;
    if (img.end > b.size() && !allowTruncated) return false;
    img.type = b[header + 0x14];
    img.last = (b[header + 0x15] & 0x80) != 0;
    img.npds = npds;
    return true;
}

std::vector<RomImage> scanImages(const Bytes& b, bool allowTruncated) {
    std::vector<RomImage> out;
    for (size_t at = 0; at + 0x1A <= b.size(); at += 512) {
        RomImage img;
        if (readImage(b, at, img, allowTruncated)) out.push_back(img);
    }
    for (size_t i = 1; i < out.size(); ++i)
        if (out[i - 1].end > out[i].start) fail("overlapping ROM images at " + hexOff(out[i].start));
    return out;
}

// End of the chain starting at `start`: NPDE (when present) overrides the
// block count and the last-image flag. allowShort: the last image may extend
// past the buffer (its declared end is returned).
size_t chainEnd(const Bytes& b, size_t start, bool allowShort = false) {
    size_t at = start;
    for (;;) {
        if (at + 0x1A > b.size()) fail("image chain truncated at " + hexOff(at) + " (no image marked last)");
        const uint16_t sig = rd16(b, at);
        if (sig != 0xAA55 && sig != 0x4E56) fail("unexpected ROM signature at " + hexOff(at));
        const size_t header = at + rd16(b, at + 0x18);
        if (!matchAt(b, header, sig == 0xAA55 ? "PCIR" : "NPDS", 4) || header + 0x18 > b.size())
            fail("missing PCI data structure for the image at " + hexOff(at));
        size_t blocks = rd16(b, header + 0x10);
        bool last = (b[header + 0x15] & 0x80) != 0;
        const size_t npde = (header + rd16(b, header + 0x0A) + 0xF) & ~static_cast<size_t>(0xF);
        if (matchAt(b, npde, "NPDE", 4) && npde + 0x0B <= b.size()) {
            const uint16_t ver = rd16(b, npde + 4);
            if (ver == 0x100 || ver == 0x101) {
                blocks = rd16(b, npde + 8);
                if (rd16(b, npde + 6) >= 0x0B) last = (b[npde + 0x0A] & 0x80) != 0;
            }
        }
        if (!blocks) fail("the image at " + hexOff(at) + " has an invalid length");
        if (at + blocks * 512 > b.size() && !(allowShort && last))
            fail("the image at " + hexOff(at) + " has an invalid length (it ends at " + hexOff(at + blocks * 512) +
                 ", past the end of the data at " + hexOff(b.size()) + ")");
        at += blocks * 512;
        if (last) return at;
    }
}

const DirObject& objectFor(const VbiosLayout& l, size_t at, size_t size) {
    const DirObject* owner = nullptr;
    int n = 0;
    for (const auto& o : l.objects)
        if (o.data <= at && at + size <= o.data + o.size) {
            owner = &o;
            ++n;
        }
    if (n != 1) fail("expected exactly one directory object holding " + hexOff(at) + "+" + std::to_string(size));
    return *owner;
}

// BIT tokens of the legacy image: id -> (version, size, data offset).
struct BitToken {
    uint8_t version = 0;
    uint16_t size = 0;
    size_t data = 0;
};

std::vector<std::pair<char, BitToken>> parseBit(const Bytes& b, const RomImage& legacy) {
    static const char kSig[] = {'\xff', '\xb8', 'B', 'I', 'T', '\0'};
    std::vector<std::vector<std::pair<char, BitToken>>> found;
    for (size_t at = legacy.start; at + 6 <= legacy.end; ++at) {
        if (std::memcmp(b.data() + at, kSig, 6) != 0) continue;
        if (at + 12 > legacy.end) fail("truncated BIT header");
        const size_t hs = b[at + 8], ts = b[at + 9], count = b[at + 10];
        if (hs < 12 || ts < 6 || !count || at + hs + ts * count > legacy.end) fail("invalid BIT dimensions");
        if (sum8(b, at, at + hs)) fail("BIT header checksum failed");
        std::vector<std::pair<char, BitToken>> tokens;
        std::set<char> seen;
        for (size_t i = 0; i < count; ++i) {
            const size_t e = at + hs + ts * i;
            const char id = static_cast<char>(b[e]);
            BitToken t;
            t.version = b[e + 1];
            t.size = rd16(b, e + 2);
            const uint16_t ptr = rd16(b, e + 4);
            if (!seen.insert(id).second) fail("duplicate BIT token ID");
            if (static_cast<size_t>(ptr) + t.size > legacy.end - legacy.start) fail("BIT token points outside legacy image");
            t.data = legacy.start + ptr;
            tokens.push_back({id, t});
        }
        found.push_back(tokens);
    }
    if (found.size() != 1) fail("expected one BIT, found " + std::to_string(found.size()));
    return found[0];
}

// Table pointer from a BIT token: an address in the "virtual BIOS" that
// excludes the EFI image.
size_t bitPointer(const Bytes& b, const VbiosLayout& l, const std::vector<std::pair<char, BitToken>>& tokens,
                  char token, size_t byteOffset) {
    const BitToken* t = nullptr;
    for (const auto& kv : tokens)
        if (kv.first == token) t = &kv.second;
    if (!t) fail(std::string("BIT token '") + token + "' is absent");
    if (t->version != 2) fail(std::string("unsupported BIT token '") + token + "' version");
    if (byteOffset + 4 > t->size) fail("BIT pointer is outside its token");
    const uint32_t ptr = rd32(b, t->data + byteOffset);
    if (!ptr) fail("requested table is absent");
    size_t at = l.legacy.start + ptr;
    if (ptr >= l.legacy.end - l.legacy.start) at += l.efi.end - l.efi.start;
    if (at + 16 > l.ext.end) fail("table pointer is outside the BIOS data");
    return at;
}

void parseDirectory(const Bytes& b, VbiosLayout& l) {
    struct Candidate {
        size_t header, base;
        std::vector<DirObject> objs;
    };
    std::vector<Candidate> cands;
    for (size_t at = l.meta.start; at + 16 <= l.meta.header; ++at) {
        if (rd32(b, at) != 3 || rd32(b, at + 4) != 16) continue;
        const size_t hs = rd32(b, at + 4), count = rd32(b, at + 8);
        const uint32_t device = rd32(b, at + 12);
        if (count < 2 || count > 1024 || device != l.legacy.device) continue;
        const size_t base = at + hs + count * 60;
        if (!(at < base && base <= l.meta.header)) continue;
        std::vector<DirObject> objs;
        for (size_t i = 0; i < count; ++i) {
            DirObject o;
            o.header = at + hs + i * 60;
            o.id = rd32(b, o.header);
            const size_t offset = rd32(b, o.header + 4);
            o.size = rd32(b, o.header + 8);
            o.data = base + offset;
            o.hashOffset = o.header + 12;
            if (!o.size || o.data < base || o.data + o.size > l.ext.end) break;
            objs.push_back(o);
        }
        if (objs.size() != count || objs[0].id != 0xFB || objs[1].id != 0xBE) continue;
        if (objs[1].data != l.meta.header) continue;
        cands.push_back({at, base, objs});
    }
    if (cands.size() != 1) fail("expected one object directory, found " + std::to_string(cands.size()));
    l.directoryHeader = cands[0].header;
    l.directoryDataBase = cands[0].base;
    l.objects = cands[0].objs;
    l.digestOffset = l.meta.start + 0x209;
    if (l.digestOffset + 48 > l.directoryHeader) fail("object directory digest overlaps the directory");
    std::set<uint32_t> ids;
    for (const auto& o : l.objects)
        if (!ids.insert(o.id).second) fail("duplicate object IDs in the directory");
}

void parseClockRanges(const Bytes& b, VbiosLayout& l, size_t at) {
    if (objectFor(l, at, 1).id != 3 || rd8(b, at) != 0x50) fail("unsupported clock offset table");
    const size_t hs = rd8(b, at + 1), entry = rd8(b, at + 2), count = rd8(b, at + 3), sub = rd8(b, at + 4),
                 subsize = rd8(b, at + 5);
    if (hs != 13 || entry != 15 || count != 9 || sub != 3 || (subsize != 1 && subsize != 2))
        fail("unsupported clock offset rows");
    const size_t stride = entry + sub * subsize;
    objectFor(l, at, hs + stride * count);
    // Domain index pairs (bytes +1, +2 of each row) of the two reviewed layouts,
    // and the identity descriptor (u16 at +9) of each row.
    static const uint8_t kLayouts[2][9][2] = {
        {{13, 13}, {17, 17}, {8, 12}, {15, 15}, {14, 14}, {16, 16}, {22, 26}, {0, 7}, {18, 21}},
        {{12, 12}, {16, 16}, {8, 11}, {14, 14}, {13, 13}, {15, 15}, {21, 25}, {0, 7}, {17, 20}},
    };
    static const uint16_t kDescriptors[9] = {0x43, 0x84, 0x182, 0xC5, 0x106, 0x147, 0x8, 0x200, 0x1C1};
    static const char* kNames[5] = {"GPC", "XBAR", "DRAM", "SYS", "VID"};
    bool layoutOk = false;
    for (const auto& layout : kLayouts) {
        bool same = true;
        for (size_t i = 0; i < count; ++i) {
            const size_t row = at + hs + stride * i;
            if (rd8(b, row + 1) != layout[i][0] || rd8(b, row + 2) != layout[i][1]) same = false;
        }
        layoutOk = layoutOk || same;
    }
    if (!layoutOk) fail("unsupported clock domain index layout");
    l.clockTable = at;
    l.clockRanges.clear();
    for (size_t i = 0; i < count; ++i) {
        const size_t row = at + hs + stride * i;
        const uint16_t desc = rd16(b, row + 9);
        // The notebook image sets bit 12 on the DRAM row descriptor.
        if (rd8(b, row) != 2 || (desc != kDescriptors[i] && !(i == 2 && desc == 0x1182)))
            fail("unsupported clock domain identity descriptor");
        ClockRangeRow r;
        r.row = static_cast<int>(i);
        r.domain = i < 5 ? kNames[i]
                         : std::to_string(rd8(b, row + 1)) + ".." + std::to_string(rd8(b, row + 2));
        r.minOffset = row + 3;
        r.maxOffset = row + 5;
        r.minMhz = rds16(b, r.minOffset);
        r.maxMhz = rds16(b, r.maxOffset);
        l.clockRanges.push_back(r);
    }
}

Json imageJson(const RomImage& i) {
    Json j = Json::object();
    j.set("start", static_cast<unsigned long long>(i.start));
    j.set("end", static_cast<unsigned long long>(i.end));
    j.set("type", static_cast<int>(i.type));
    char id[16];
    std::snprintf(id, sizeof id, "%04X:%04X", i.vendor, i.device);
    j.set("pci_id", id);
    j.set("last", i.last);
    return j;
}

}  // namespace

const ClockRangeRow& VbiosLayout::gpc() const {
    for (const auto& r : clockRanges)
        if (r.domain == "GPC") return r;
    fail("no GPC row in the clock offset table");
}

Json IntegrityReport::toJson() const {
    Json j = Json::object();
    j.set("valid", valid());
    Json bad = Json::array();
    for (uint32_t id : badObjectIds) bad.push(static_cast<unsigned>(id));
    j.set("bad_object_ids", bad);
    j.set("directory_sha384_ok", directoryDigestOk);
    j.set("image_checksums_ok", imageChecksumsOk);
    j.set("partial", partial);
    if (partial) {
        Json un = Json::array();
        for (uint32_t id : unavailableObjectIds) un.push(static_cast<unsigned>(id));
        j.set("objects_not_in_readout", un);
        j.set("consistent_so_far", consistent());
        j.set("note", "partial read-out: the objects listed and the last image's checksum could not be checked");
    }
    j.set("cryptographic_signature", "not verified");
    return j;
}

size_t findLegacyImage(const Bytes& blob, uint16_t device) {
    std::vector<size_t> legacy;
    for (size_t at = 0; at + 0x200 <= blob.size(); at += 0x200) {
        if (blob[at] != 0x55 || blob[at + 1] != 0xAA) continue;
        const size_t rel = rd16(blob, at + 0x18);
        if (rel > blob.size() - at - 0x18) continue;
        const size_t pcir = at + rel;
        if (!matchAt(blob, pcir, "PCIR", 4) || pcir + 0x18 > blob.size() || blob[pcir + 0x14] != 0) continue;
        if (rd16(blob, pcir + 4) != 0x10DE) continue;
        if (device && rd16(blob, pcir + 6) != device)
            fail("legacy image at " + hexOff(at) + " is for device " + hexOff(rd16(blob, pcir + 6)) + ", not " +
                 hexOff(device));
        legacy.push_back(at);
    }
    if (legacy.size() != 1)
        fail("expected exactly one NVIDIA legacy image, found " + std::to_string(legacy.size()) +
             (legacy.size() > 1 ? " (a full dump with two banks?)" : ""));
    return legacy[0];
}

std::pair<size_t, size_t> findImageChain(const Bytes& blob, uint16_t device) {
    const size_t start = findLegacyImage(blob, device);
    return {start, chainEnd(blob, start)};
}

ChainRange locateChain(const Bytes& blob, uint16_t device) {
    ChainRange r;
    r.start = findLegacyImage(blob, device);
    Bytes tail(blob.begin() + static_cast<std::ptrdiff_t>(r.start), blob.end());
    r.declaredEnd = r.start + chainEnd(tail, 0, true);
    r.complete = r.declaredEnd <= blob.size();
    r.end = r.complete ? r.declaredEnd : blob.size();
    return r;
}

VbiosLayout parseGb20x(const Bytes& b, bool partial) {
    VbiosLayout l;
    std::vector<RomImage> imgs = scanImages(b, partial);
    std::vector<RomImage> legacy;
    for (const auto& i : imgs)
        if (!i.npds && i.type == 0 && i.vendor == 0x10DE) legacy.push_back(i);
    if (legacy.size() != 1 || legacy[0].start != 0) fail("expected one NVIDIA legacy image at the start of the chain");
    l.legacy = legacy[0];
    if (sum8(b, l.legacy.start, l.legacy.end)) fail("legacy image checksum is not zero");
    auto next = [&](size_t start, bool npds, uint8_t type, const char* what) {
        for (const auto& i : imgs)
            if (i.start == start && i.npds == npds && i.type == type) return i;
        fail(std::string("expected the ") + what + " image at " + hexOff(start));
    };
    l.efi = next(l.legacy.end, false, 3, "EFI");
    const bool efiIdOk = (l.efi.vendor == 0 && l.efi.device == 0) || (l.efi.vendor == 0x10DE && l.efi.device == 0) ||
                         (l.efi.vendor == 0x10DE && l.efi.device == l.legacy.device);
    if (!efiIdOk) fail("EFI PCI identity disagrees with the legacy image");
    l.meta = next(l.efi.end, false, 0xE0, "signed data");
    if (l.meta.vendor != 0x10DE || (l.meta.device & 0xFF80) != (l.legacy.device & 0xFF80))
        fail("signed data image identity disagrees with the legacy image");
    l.ext = next(l.meta.end, true, 0xE0, "extended data (NPDS)");
    if (l.ext.vendor != 0x10DE || !l.ext.last || l.ext.device != l.meta.device)
        fail("extended data image identity or last-image flag is inconsistent");
    for (const RomImage* i : {&l.legacy, &l.efi, &l.meta})
        if (i->end > b.size()) fail("the image at " + hexOff(i->start) + " is not complete");
    if (chainEnd(b, 0, partial) != l.ext.end) fail("the image chain does not end at the extended data image");
    if (partial) {
        if (b.size() >= l.ext.end) fail("the chain is complete; parse it as a complete chain");
    } else if (b.size() != l.ext.end) {
        fail("bytes follow the image chain");
    }
    l.partial = partial;
    l.available = b.size();
    parseDirectory(b, l);
    auto tokens = parseBit(b, l.legacy);
    parseClockRanges(b, l, bitPointer(b, l, tokens, 'C', 8));
    return l;
}

size_t VbiosLayout::identifyingPrefix() const {
    const DirObject* clock = nullptr;
    for (const auto& o : objects)
        if (o.data <= clockTable && clockTable < o.data + o.size) clock = &o;
    return std::max(meta.end, clock ? clock->data + clock->size : meta.end);
}

IntegrityReport checkIntegrity(const Bytes& b, const VbiosLayout& l) {
    IntegrityReport r;
    r.partial = l.partial;
    for (const auto& o : l.objects) {
        if (o.data + o.size > b.size()) {
            r.unavailableObjectIds.push_back(o.id);
            continue;
        }
        auto h = sha384(b.data() + o.data, o.size);
        if (std::memcmp(h.data(), b.data() + o.hashOffset, 48) != 0) r.badObjectIds.push_back(o.id);
    }
    auto d = sha384(b.data() + l.directoryHeader, l.directoryDataBase - l.directoryHeader);
    r.directoryDigestOk = std::memcmp(d.data(), b.data() + l.digestOffset, 48) == 0;
    r.imageChecksumsOk = sum8(b, l.legacy.start, l.legacy.end) == 0 && sum8(b, l.efi.start, l.efi.end) == 0 &&
                         sum8(b, l.meta.start, l.meta.end) == 0 &&
                         (l.partial || sum8(b, l.ext.start, l.ext.end) == 0);
    return r;
}

GpcPatchResult patchGpcRange(const Bytes& chain, int newMin, int newMax) {
    if (newMin > 0 || newMax < 0 || newMin < -32768 || newMax > 32767)
        fail("the GPC offset range must keep 0 inside it and fit in 16 bits");
    const VbiosLayout l = parseGb20x(chain);
    const IntegrityReport before = checkIntegrity(chain, l);
    if (!before.valid()) fail("the source image fails integrity checks; refusing to edit it");
    const ClockRangeRow gpc = l.gpc();

    GpcPatchResult res;
    res.oldMinMhz = gpc.minMhz;
    res.oldMaxMhz = gpc.maxMhz;
    res.newMinMhz = newMin;
    res.newMaxMhz = newMax;
    res.repairs = Json::array();
    Bytes t = chain;
    std::set<size_t> allowed;
    std::vector<std::pair<size_t, size_t>> writes;
    auto put16 = [&](size_t at, int v) {
        const uint16_t u = static_cast<uint16_t>(static_cast<int16_t>(v));
        t[at] = static_cast<uint8_t>(u & 0xFF);
        t[at + 1] = static_cast<uint8_t>(u >> 8);
        allowed.insert(at);
        allowed.insert(at + 1);
        writes.push_back({at, at + 2});
    };
    put16(gpc.minOffset, newMin);
    put16(gpc.maxOffset, newMax);

    auto intersects = [&](size_t s, size_t e) {
        for (const auto& w : writes)
            if (w.first < e && s < w.second) return true;
        return false;
    };
    for (const auto& o : l.objects) {
        if (!intersects(o.data, o.data + o.size)) continue;
        auto h = sha384(t.data() + o.data, o.size);
        std::memcpy(t.data() + o.hashOffset, h.data(), 48);
        for (size_t i = 0; i < 48; ++i) allowed.insert(o.hashOffset + i);
        Json rj = Json::object();
        rj.set("kind", "object_sha384");
        rj.set("object_id", static_cast<unsigned>(o.id));
        rj.set("offset", static_cast<unsigned long long>(o.hashOffset));
        res.repairs.push(rj);
    }
    {
        auto d = sha384(t.data() + l.directoryHeader, l.directoryDataBase - l.directoryHeader);
        std::memcpy(t.data() + l.digestOffset, d.data(), 48);
        for (size_t i = 0; i < 48; ++i) allowed.insert(l.digestOffset + i);
        Json rj = Json::object();
        rj.set("kind", "directory_sha384");
        rj.set("offset", static_cast<unsigned long long>(l.digestOffset));
        res.repairs.push(rj);
    }
    for (const RomImage* img : {&l.meta, &l.ext}) {
        bool touched = false;
        for (size_t at : allowed)
            if (at >= img->start && at < img->end) touched = true;
        if (!touched) continue;
        const size_t ck = img->end - 1;
        for (const auto& o : l.objects)
            if (o.data <= ck && ck < o.data + o.size) fail("the checksum byte overlaps a hashed object");
        if (allowed.count(ck)) fail("an edited byte overlaps the checksum byte");
        t[ck] = static_cast<uint8_t>((t[ck] - sum8(t, img->start, img->end)) & 255);
        allowed.insert(ck);
        Json rj = Json::object();
        rj.set("kind", "additive_checksum");
        rj.set("offset", static_cast<unsigned long long>(ck));
        res.repairs.push(rj);
    }

    // Verify the result independently of how it was built.
    const VbiosLayout after = parseGb20x(t);
    if (!checkIntegrity(t, after).valid()) fail("the edited image fails integrity checks");
    if (after.objects.size() != l.objects.size() || after.clockTable != l.clockTable ||
        after.directoryHeader != l.directoryHeader || after.legacy.end != l.legacy.end || after.ext.end != l.ext.end)
        fail("the edit changed the image structure");
    for (size_t i = 0; i < l.objects.size(); ++i)
        if (after.objects[i].id != l.objects[i].id || after.objects[i].data != l.objects[i].data ||
            after.objects[i].size != l.objects[i].size)
            fail("the edit changed the object directory");
    for (size_t i = 0; i < l.clockRanges.size(); ++i) {
        const auto& a = after.clockRanges[i];
        const auto& o = l.clockRanges[i];
        const bool isGpc = o.domain == "GPC";
        if (isGpc ? (a.minMhz != newMin || a.maxMhz != newMax) : (a.minMhz != o.minMhz || a.maxMhz != o.maxMhz))
            fail("the clock offset table does not read back as intended");
    }
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i] != chain[i]) {
            if (!allowed.count(i)) fail("the edit changed an undeclared byte at " + hexOff(i));
            res.changedOffsets.push_back(i);
        }
    res.image = std::move(t);
    return res;
}

Json analyzeVbios(const Bytes& blob, uint16_t device) {
    Json j = Json::object();
    j.set("size", static_cast<unsigned long long>(blob.size()));
    j.set("sha256", sha256Hex(blob.data(), blob.size()));
    try {
        const ChainRange range = locateChain(blob, device);
        Bytes chain(blob.begin() + static_cast<std::ptrdiff_t>(range.start),
                    blob.begin() + static_cast<std::ptrdiff_t>(range.end));
        Json cj = Json::object();
        cj.set("start", static_cast<unsigned long long>(range.start));
        cj.set("end", static_cast<unsigned long long>(range.end));
        cj.set("size", static_cast<unsigned long long>(chain.size()));
        cj.set("sha256", sha256Hex(chain.data(), chain.size()));
        cj.set("complete", range.complete);
        cj.set("declared_size", static_cast<unsigned long long>(range.declaredEnd - range.start));
        cj.set("trailing_bytes", static_cast<unsigned long long>(blob.size() - range.end));
        if (!range.complete)
            cj.set("note", "the data ends inside the last image of the chain (the driver's copy can be partial); "
                           "it identifies the image but cannot be stored as an override");
        j.set("chain", cj);
        VbiosLayout l = parseGb20x(chain, !range.complete);
        Json ij = Json::object();
        ij.set("legacy", imageJson(l.legacy));
        ij.set("efi", imageJson(l.efi));
        ij.set("signed_data", imageJson(l.meta));
        ij.set("extended_data", imageJson(l.ext));
        j.set("images", ij);
        j.set("object_count", static_cast<int>(l.objects.size()));
        j.set("identifying_prefix", static_cast<unsigned long long>(l.identifyingPrefix()));
        j.set("clock_table_offset", static_cast<unsigned long long>(l.clockTable));
        Json rows = Json::array();
        for (const auto& r : l.clockRanges) {
            Json rj = Json::object();
            rj.set("row", r.row);
            rj.set("domain", r.domain);
            rj.set("min_mhz", r.minMhz);
            rj.set("max_mhz", r.maxMhz);
            rows.push(rj);
        }
        j.set("clock_offset_ranges", rows);
        Json g = Json::object();
        g.set("min_mhz", l.gpc().minMhz);
        g.set("max_mhz", l.gpc().maxMhz);
        g.set("note", "table MHz = NVML MHz for GPC");
        j.set("gpc_offset_range", g);
        j.set("integrity", checkIntegrity(chain, l).toJson());
        j.set("parsed", true);
    } catch (const VbiosFormatError& e) {
        j.set("parsed", false);
        j.set("parse_error", e.what());
    }
    return j;
}

}  // namespace nvtune
