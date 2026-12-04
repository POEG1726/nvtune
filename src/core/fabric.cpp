#include "fabric.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <tuple>

#include "errors.h"
#include "hash.h"
#include "override.h"
#include "override_host.h"
#include "vbios.h"

namespace nvtune {

using Bytes = std::vector<uint8_t>;

int32_t readS32(const Bytes& b, size_t off) {
    if (off + 4 > b.size())
        throw driverError("fabric block too short: field at " + hex32(static_cast<uint32_t>(off)) + " is beyond " +
                          std::to_string(b.size()) + " bytes");
    uint32_t v = static_cast<uint32_t>(b[off]) | static_cast<uint32_t>(b[off + 1]) << 8 |
                 static_cast<uint32_t>(b[off + 2]) << 16 | static_cast<uint32_t>(b[off + 3]) << 24;
    return static_cast<int32_t>(v);
}

void writeS32(Bytes& b, size_t off, int32_t v) {
    if (off + 4 > b.size()) throw driverError("fabric block too short for a write at " + hex32(static_cast<uint32_t>(off)));
    const uint32_t u = static_cast<uint32_t>(v);
    for (int i = 0; i < 4; ++i) b[off + i] = static_cast<uint8_t>(u >> (8 * i));
}

namespace {

uint32_t readU32(const Bytes& b, size_t off) { return static_cast<uint32_t>(readS32(b, off)); }

const char* entryDomain(int i) {
    switch (i) {
        case 0: return "GPC";
        case 1: return "XBAR";
        case 2: return "DRAM";
        case 3: return "SYS";
        case 4: return "VID";
        default: return nullptr;
    }
}

Json errorJson(const std::exception& e) {
    Json j = Json::object();
    j.set("error", e.what());
    return j;
}

// ---- ranges from the running VBIOS clock table ------------------------------

struct Rows {
    std::vector<ClockRangeRow> rows;
    std::string error;  // non-empty: rows unavailable
};

Rows vbiosRows(IGpuBackend& b) {
    Rows r;
    try {
        Bytes blob = b.readVbiosImage();
        const ChainRange range = locateChain(blob, 0);
        Bytes part(blob.begin() + static_cast<std::ptrdiff_t>(range.start),
                   blob.begin() + static_cast<std::ptrdiff_t>(range.end));
        r.rows = parseGb20x(part, !range.complete).clockRanges;
    } catch (const std::exception& e) {
        r.error = e.what();
    }
    return r;
}

struct OffsetRange {
    int minMhz = fabric::kFallbackOffsetMinMhz;
    int maxMhz = fabric::kFallbackOffsetMaxMhz;
    std::string source;
};

// The clock table row of `domain` must sit at the same index as nvtune's
// pinned ClkDomains entry; anything else means a different layout.
OffsetRange domainRange(const Rows& rows, const std::string& domain, int entry, std::vector<std::string>* problems,
                        std::vector<std::string>* warnings) {
    OffsetRange r;
    if (!rows.error.empty()) {
        r.source = "fallback: stock VBIOS table range (running VBIOS unreadable: " + rows.error + ")";
        if (warnings)
            warnings->push_back(domain + " offset range taken from the stock table (" +
                                std::to_string(r.minMhz) + ".." + std::to_string(r.maxMhz) +
                                " MHz) because the running VBIOS could not be read: " + rows.error);
        return r;
    }
    for (size_t i = 0; i < rows.rows.size(); ++i) {
        if (rows.rows[i].domain != domain) continue;
        if (static_cast<int>(i) != entry && problems)
            problems->push_back("the running VBIOS clock table has " + domain + " at row " + std::to_string(i) +
                                ", but nvtune's pinned ClkDomains entry is " + std::to_string(entry) +
                                "; refusing to write a different layout");
        r.minMhz = rows.rows[i].minMhz;
        r.maxMhz = rows.rows[i].maxMhz;
        r.source = "running VBIOS clock table, row " + std::to_string(i);
        return r;
    }
    if (problems) problems->push_back("the running VBIOS clock table has no " + domain + " row");
    r.source = "none";
    return r;
}

Json rangeJson(const OffsetRange& r) {
    Json j = Json::object();
    j.set("min_mhz", r.minMhz);
    j.set("max_mhz", r.maxMhz);
    j.set("source", r.source);
    return j;
}

Json measured(IGpuBackend& b) {
    Json m = Json::object();
    for (auto [name, bit] : {std::pair<const char*, uint32_t>{"gpc", fabric::kMeasureGpc},
                             {"xbar", fabric::kMeasureXbar},
                             {"sys", fabric::kMeasureSys}}) {
        try {
            m.set(std::string(name) + "_khz", b.measureClockKhz(bit));
        } catch (const std::exception& e) {
            m.set(std::string(name) + "_khz", errorJson(e));
        }
    }
    return m;
}

std::vector<std::pair<size_t, uint32_t>> nonzeroDwords(const Bytes& b) {
    std::vector<std::pair<size_t, uint32_t>> out;
    for (size_t off = 0; off + 4 <= b.size(); off += 4) {
        uint32_t v = readU32(b, off);
        if (v) out.push_back({off, v});
    }
    return out;
}

Json dwordListJson(const std::vector<std::pair<size_t, uint32_t>>& list, size_t maxItems) {
    Json a = Json::array();
    for (size_t i = 0; i < list.size() && i < maxItems; ++i) {
        Json j = Json::object();
        j.set("offset", hex32(static_cast<uint32_t>(list[i].first)));
        j.set("value", hex32(list[i].second));
        j.set("s32", static_cast<int32_t>(list[i].second));
        a.push(j);
    }
    return a;
}

std::vector<size_t> offsetsOf(const Bytes& b, uint32_t value) {
    std::vector<size_t> out;
    for (size_t off = 0; off + 4 <= b.size(); off += 4)
        if (readU32(b, off) == value) out.push_back(off);
    return out;
}

Json offsetsJson(const std::vector<size_t>& offs) {
    Json a = Json::array();
    for (size_t o : offs) a.push(hex32(static_cast<uint32_t>(o)));
    return a;
}

Json entryJson(const Bytes& blk, int i) {
    Json e = Json::object();
    e.set("entry", i);
    const char* d = entryDomain(i);
    e.set("domain", d ? Json(d) : Json());
    e.set("marker", hex32(readU32(blk, fabric::entryOffset(i, 0))));
    e.set("freq_offset_khz", readS32(blk, fabric::entryOffset(i, fabric::kFreqField)));
    e.set("field_0x118", readS32(blk, fabric::entryOffset(i, fabric::kVoltField0)));
    e.set("field_0x11c", readS32(blk, fabric::entryOffset(i, fabric::kVoltField1)));
    return e;
}

std::map<int, int32_t> curveOffsets(IGpuBackend& b) {
    std::map<int, int32_t> m;
    for (const auto& p : b.getCurve().points)
        if (p.editable) m[p.index] = p.offsetKhz;
    return m;
}

std::string fileStamp(int64_t t) {
    std::string s;
    for (char c : isoTimeUtc(t))
        if (std::isdigit(static_cast<unsigned char>(c))) s.push_back(c);
    return s.substr(0, 8) + "-" + s.substr(8, 6);
}

double ratioValue(uint32_t raw) { return std::round(raw / 65536.0 * 100000.0) / 100000.0; }

// One ClkDomains field nvtune writes.
struct ClkField {
    const char* key;    // readback key: xbar_khz, core_vdemand_uv, ...
    const char* label;  // for messages
    const char* unit;   // kHz / uV
    int entry;
    size_t field;
};

constexpr ClkField kXbarFreq{"xbar_khz", "XBAR offset", "kHz", fabric::kEntryXbar, fabric::kFreqField};
constexpr ClkField kSysFreq{"sys_khz", "SYS offset", "kHz", fabric::kEntrySys, fabric::kFreqField};
constexpr ClkField kCoreVd{"core_vdemand_uv", "core voltage demand", "uV", fabric::kEntryGpc,
                           fabric::kCoreVdemandField};
constexpr ClkField kXbarVd{"xbar_vdemand_uv", "xbar voltage demand", "uV", fabric::kEntryXbar,
                           fabric::kXbarVdemandField};
constexpr ClkField kSysVd{"sys_vdemand_uv", "sys voltage demand", "uV", fabric::kEntrySys, fabric::kSysVdemandField};

size_t clkOffset(const ClkField& f) { return fabric::entryOffset(f.entry, f.field); }

// The voltage fields of entries 0/1/3 nvtune does not own (never seen non-zero).
std::vector<size_t> unknownVoltFields() {
    using namespace fabric;
    return {entryOffset(kEntryGpc, kVoltField1), entryOffset(kEntryXbar, kVoltField0),
            entryOffset(kEntrySys, kVoltField0)};
}

std::vector<std::pair<size_t, uint32_t>> changedDwords(const Bytes& now, const Bytes& pre,
                                                       const std::vector<size_t>& owned) {
    std::vector<std::pair<size_t, uint32_t>> out;
    for (size_t off = 0; off + 4 <= now.size() && off + 4 <= pre.size(); off += 4) {
        bool own = false;
        for (size_t o : owned) own = own || o == off;
        if (!own && readU32(now, off) != readU32(pre, off)) out.push_back({off, readU32(now, off)});
    }
    if (now.size() != pre.size()) out.push_back({now.size(), 0});
    return out;
}

Json vdemandJson(const Bytes& blk, const ClkField& f, bool full) {
    Json j = Json::object();
    const int32_t uv = readS32(blk, clkOffset(f));
    j.set("mv", uv / 1000.0);
    j.set("uv", uv);
    if (full) j.set("field", hex32(static_cast<uint32_t>(clkOffset(f))));
    return j;
}

// Reads both PropRels blocks and checks their layout.
struct PropRels {
    Bytes info, control;
    uint32_t defaultRaw = 0;
};

PropRels readPropRels(IGpuBackend& b) {
    PropRels p;
    p.info = b.readFabricBlock(FabricBlock::PropRelsInfo);
    p.defaultRaw = checkPropRelsInfoLayout(p.info);
    p.control = b.readFabricBlock(FabricBlock::PropRelsControl);
    checkPropRelsControlLayout(p.control);
    return p;
}

Json ratioJson(const PropRels& p, bool full) {
    using namespace fabric;
    Json j = Json::object();
    const uint32_t raw = readU32(p.control, kPropRelsControlRatio);
    j.set("value", ratioValue(raw));
    j.set("raw", hex32(raw));
    j.set("default", ratioValue(p.defaultRaw));
    j.set("default_raw", hex32(p.defaultRaw));
    j.set("is_default", raw == p.defaultRaw);
    if (full) {
        Json r = Json::object();
        r.set("min", kRatioMin);
        r.set("max", kRatioMax);
        j.set("range", r);
        j.set("field", "prop_rels control " + hex32(static_cast<uint32_t>(kPropRelsControlRatio)) + " (U16.16)");
    }
    return j;
}

}  // namespace

void checkClkDomainsLayout(const Bytes& blk) {
    using namespace fabric;
    if (blk.size() < blockSize(kClkDomainsVersionWord))
        throw driverError("ClkDomains control block is " + std::to_string(blk.size()) + " bytes, expected " +
                          std::to_string(blockSize(kClkDomainsVersionWord)));
    const uint32_t word = readU32(blk, 0);
    if (word != kClkDomainsVersionWord)
        throw driverError("ClkDomains control block has version word " + hex32(word) + ", nvtune only knows " +
                          hex32(kClkDomainsVersionWord));
    for (int i : {kEntryGpc, kEntryXbar, kEntrySys}) {
        const uint32_t m = readU32(blk, entryOffset(i, 0));
        if (m != kEntryMarker)
            throw driverError("ClkDomains entry " + std::to_string(i) + " has marker " + hex32(m) + ", expected " +
                              hex32(kEntryMarker) + " (unknown layout)");
    }
}

uint32_t checkPropRelsInfoLayout(const Bytes& info) {
    using namespace fabric;
    if (info.size() < blockSize(kPropRelsInfoVersionWord))
        throw driverError("PropRels info block is " + std::to_string(info.size()) + " bytes, expected " +
                          std::to_string(blockSize(kPropRelsInfoVersionWord)));
    const uint32_t word = readU32(info, 0);
    if (word != kPropRelsInfoVersionWord)
        throw driverError("PropRels info block has version word " + hex32(word) + ", nvtune only knows " +
                          hex32(kPropRelsInfoVersionWord));
    const size_t r = kPropRelsInfoRecord0;
    const uint32_t type = readU32(info, r);
    const uint8_t src = info[r + 4], dst = info[r + 5], bidir = info[r + 6];
    if (type != kPropRelsInfoRecord0Type || src != kPropRelsInfoSrcGpc || dst != kPropRelsInfoDstXbar ||
        bidir != kPropRelsInfoBidir)
        throw driverError("PropRels info record 0 is type " + std::to_string(type) + ", " + std::to_string(src) +
                          "->" + std::to_string(dst) + ", bidir " + std::to_string(bidir) +
                          "; nvtune only knows type 0, GPC(0)->XBAR(1), bidir 1 (unknown layout)");
    const uint32_t def = readU32(info, kPropRelsInfoRatioDefault);
    const double d = def / 65536.0;
    if (d < kRatioMin || d > kRatioMax)
        throw driverError("PropRels info record 0 has default ratio " + hex32(def) +
                          ", outside 0.5..1.3 (unknown layout)");
    return def;
}

void checkPropRelsControlLayout(const Bytes& c) {
    using namespace fabric;
    if (c.size() < blockSize(kPropRelsControlVersionWord))
        throw driverError("PropRels control block is " + std::to_string(c.size()) + " bytes, expected " +
                          std::to_string(blockSize(kPropRelsControlVersionWord)));
    const uint32_t word = readU32(c, 0);
    if (word != kPropRelsControlVersionWord)
        throw driverError("PropRels control block has version word " + hex32(word) + ", nvtune only knows " +
                          hex32(kPropRelsControlVersionWord));
    const uint32_t e0 = readU32(c, kPropRelsControlEntry0);
    if (e0 != 0)
        throw driverError("PropRels control relation 0 starts with " + hex32(e0) + ", expected 0 (unknown layout)");
    if (readU32(c, kPropRelsControlRatio) == 0)
        throw driverError("PropRels control relation 0 has ratio 0 (unknown layout)");
}

uint32_t ratioRaw(double ratio, uint32_t defaultRaw) {
    if (std::fabs(ratio - defaultRaw / 65536.0) < fabric::kRatioDefaultSnap) return defaultRaw;
    return static_cast<uint32_t>(std::llround(ratio * 65536.0));
}

Json buildFabricStatus(IGpuBackend& b, bool full) {
    using namespace fabric;
    Json out = Json::object();
    Rows rows;
    if (full) rows = vbiosRows(b);

    Json clk = Json::object();
    Json vd = Json::object();
    try {
        Bytes blk = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        clk.set("version_word", hex32(blk.size() >= 4 ? readU32(blk, 0) : 0));
        try {
            checkClkDomainsLayout(blk);
            clk.set("layout", "v2 (pinned)");
            for (auto [name, entry] : {std::pair<const char*, int>{"xbar", kEntryXbar}, {"sys", kEntrySys}}) {
                Json d = Json::object();
                const int32_t khz = readS32(blk, entryOffset(entry, kFreqField));
                d.set("offset_khz", khz);
                d.set("offset_mhz", khz / 1000.0);
                if (full)
                    d.set("range", rangeJson(domainRange(rows, name == std::string("xbar") ? "XBAR" : "SYS", entry,
                                                         nullptr, nullptr)));
                clk.set(name, d);
            }
            vd.set("core", vdemandJson(blk, kCoreVd, full));
            vd.set("xbar", vdemandJson(blk, kXbarVd, full));
            vd.set("sys", vdemandJson(blk, kSysVd, full));
            if (full) {
                Json r = Json::object();
                r.set("min_mv", kVdemandMinMv);
                r.set("max_mv", kVdemandMaxMv);
                vd.set("range", r);
                Json entries = Json::array();
                for (int i = 0; i < kEntryCount; ++i) entries.push(entryJson(blk, i));
                clk.set("entries", entries);
            }
        } catch (const NvtuneError& e) {
            clk.set("layout_error", e.what());
            vd.set("error", std::string("ClkDomains layout: ") + e.what());
        }
    } catch (const std::exception& e) {
        clk.set("error", e.what());
        vd.set("error", std::string("ClkDomains: ") + e.what());
    }
    out.set("clk_domains", clk);
    out.set("voltage_demand", vd);

    Json ratio = Json::object();
    try {
        const PropRels p = readPropRels(b);
        ratio = ratioJson(p, full);
        if (full) {
            Json pr = Json::object();
            Json ij = Json::object();
            ij.set("version_word", hex32(readU32(p.info, 0)));
            Json rec = Json::object();
            rec.set("offset", hex32(static_cast<uint32_t>(kPropRelsInfoRecord0)));
            rec.set("type", readU32(p.info, kPropRelsInfoRecord0));
            rec.set("src", static_cast<int>(p.info[kPropRelsInfoRecord0 + 4]));
            rec.set("dst", static_cast<int>(p.info[kPropRelsInfoRecord0 + 5]));
            rec.set("bidir", static_cast<int>(p.info[kPropRelsInfoRecord0 + 6]));
            rec.set("default_raw", hex32(p.defaultRaw));
            rec.set("inverse_raw", hex32(readU32(p.info, kPropRelsInfoRatioInverse)));
            ij.set("record0", rec);
            pr.set("info", ij);
            Json cj = Json::object();
            cj.set("version_word", hex32(readU32(p.control, 0)));
            cj.set("ratio_raw", hex32(readU32(p.control, kPropRelsControlRatio)));
            pr.set("control", cj);
            out.set("prop_rels", pr);
        }
    } catch (const std::exception& e) {
        ratio.set("error", e.what());
    }
    out.set("msvdd_clock_ratio", ratio);

    out.set("measured", measured(b));
    if (!full) {
        out.set("note", "'nvtune fabric status' has ranges, raw layout and all entries");
        return out;
    }
    if (!rows.error.empty()) out.set("vbios_rows_error", rows.error);
    return out;
}

FabricRequest fabricStockRequest(IGpuBackend& b, std::vector<std::string>& warnings) {
    using namespace fabric;
    FabricRequest r;
    try {
        Bytes blk = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(blk);
        if (readS32(blk, clkOffset(kXbarFreq)) != 0) r.xbarMhz = 0;
        if (readS32(blk, clkOffset(kSysFreq)) != 0) r.sysMhz = 0;
        if (readS32(blk, clkOffset(kCoreVd)) != 0) r.coreVdemandMv = 0;
        if (readS32(blk, clkOffset(kXbarVd)) != 0) r.xbarVdemandMv = 0;
        if (readS32(blk, clkOffset(kSysVd)) != 0) r.sysVdemandMv = 0;
        Json nz = Json::array();
        for (size_t off : unknownVoltFields())
            if (readS32(blk, off) != 0) nz.push(hex32(static_cast<uint32_t>(off)));
        if (nz.size())
            warnings.push_back("ClkDomains field(s) " + nz.dump() +
                               " are not 0; nvtune does not own them and does not reset them (another tool set them)");
    } catch (const std::exception& e) {
        warnings.push_back(std::string("fabric clocks and voltage demand not reset (ClkDomains unreadable or "
                                       "unknown layout: ") +
                           e.what() + ")");
    }
    try {
        const PropRels p = readPropRels(b);
        if (readU32(p.control, kPropRelsControlRatio) != p.defaultRaw) r.ratio = p.defaultRaw / 65536.0;
    } catch (const std::exception& e) {
        warnings.push_back(std::string("MSVDD clock ratio not reset (PropRels unreadable or unknown layout: ") +
                           e.what() + ")");
    }
    return r;
}

namespace {

// Both fabric steps: read the whole block, change only the owned fields,
// write it back, and read back. Nothing else in the block, and nothing in
// the other fabric blocks or the core curve, may change.
struct Snapshot {
    Bytes pre;  // the written block right before the write
    std::map<FabricBlock, Bytes> others;
    std::optional<std::map<int, int32_t>> curve;
    std::string curveError;
    bool crossChecked = false;  // the other blocks are compared on the first verify only (a later step may own them)
};

void takeOthers(IGpuBackend& b, FabricBlock written, Snapshot& s) {
    for (FabricBlock fb : {FabricBlock::ClkDomainsControl, FabricBlock::PropRelsInfo, FabricBlock::PropRelsControl}) {
        if (fb == written) continue;
        try {
            s.others[fb] = b.readFabricBlock(fb);
        } catch (const std::exception&) {
            // Not checkable; the written block and the curve still are.
        }
    }
    try {
        s.curve = curveOffsets(b);
    } catch (const std::exception& e) {
        s.curveError = e.what();
    }
}

const char* blockName(FabricBlock fb) {
    switch (fb) {
        case FabricBlock::ClkDomainsControl: return "ClkDomains";
        case FabricBlock::PropRelsInfo: return "PropRels info";
        case FabricBlock::PropRelsControl: return "PropRels control";
    }
    return "?";
}

// Appends the side-effect checks to a verification of the written block.
void checkSideEffects(IGpuBackend& b, FabricBlock written, const Bytes& now, const std::vector<size_t>& owned,
                      const Snapshot& s, Json& rb, std::string& why, Verification& v) {
    if (!s.pre.empty()) {
        const auto other = changedDwords(now, s.pre, owned);
        if (!other.empty()) {
            rb.set("other_changed_dwords", dwordListJson(other, 16));
            if (why.empty())
                why = std::to_string(other.size()) + " other dword(s) of the " + blockName(written) + " block changed";
        }
    }
    for (const auto& [fb, before] : s.others) {
        if (s.crossChecked) break;
        Bytes after;
        try {
            after = b.readFabricBlock(fb);
        } catch (const std::exception& e) {
            if (why.empty()) why = std::string(blockName(fb)) + " block cannot be re-read: " + e.what();
            continue;
        }
        const auto ch = changedDwords(after, before, {});
        if (!ch.empty()) {
            rb.set(std::string("changed_in_") + (fb == FabricBlock::ClkDomainsControl ? "clk_domains"
                                                  : fb == FabricBlock::PropRelsInfo   ? "prop_rels_info"
                                                                                      : "prop_rels_control"),
                   dwordListJson(ch, 16));
            if (why.empty())
                why = std::string("the ") + blockName(written) + " write also changed " +
                      std::to_string(ch.size()) + " dword(s) of the " + blockName(fb) + " block";
        }
    }
    if (s.curve) {
        try {
            if (curveOffsets(b) != *s.curve && why.empty())
                why = std::string("the core V/F curve point offsets changed with the ") + blockName(written) +
                      " write";
        } catch (const std::exception& e) {
            v.verified = false;
            v.message = std::string("core curve cannot be re-read: ") + e.what();
        }
    } else if (!s.curveError.empty()) {
        v.verified = false;
        v.message = "core curve could not be read before the write (" + s.curveError +
                    "); its stability is unverified";
    }
}

// Undo of a side effect on the other control block: put it back as it was
// right before this step's write. In a rollback the later steps are undone
// first, so a block that still differs was changed by this step's write.
void restoreOthers(IGpuBackend& b, const Snapshot& s) {
    for (const auto& [fb, before] : s.others) {
        if (fb == FabricBlock::PropRelsInfo) continue;
        const Bytes now = b.readFabricBlock(fb);
        if (now != before && now.size() == before.size()) b.writeFabricBlock(fb, before);
    }
}

void planClkDomains(IGpuBackend& b, const FabricRequest& req, std::vector<Step>& steps,
                    std::vector<std::string>& problems, std::vector<std::string>& warnings) {
    using namespace fabric;
    const bool vdemand = req.coreVdemandMv || req.xbarVdemandMv || req.sysVdemandMv;
    if (!req.xbarMhz && !req.sysMhz && !vdemand) return;

    Bytes blk;
    try {
        blk = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(blk);
    } catch (const std::exception& e) {
        problems.push_back(std::string("cannot use the ClkDomains block (XBAR/SYS offsets, voltage demand): ") +
                           e.what());
        return;
    }

    struct Field {
        ClkField f;
        int32_t before;
        int32_t target;
    };
    std::vector<Field> fields;
    const size_t problemsBefore = problems.size();

    if (req.xbarMhz || req.sysMhz) {
        const Rows rows = vbiosRows(b);
        for (auto [f, domain, v] : {std::tuple<ClkField, const char*, std::optional<int>>{kXbarFreq, "XBAR", req.xbarMhz},
                                    {kSysFreq, "SYS", req.sysMhz}}) {
            if (!v) continue;
            const OffsetRange range = domainRange(rows, domain, f.entry, &problems, &warnings);
            if (*v < range.minMhz || *v > range.maxMhz) {
                problems.push_back(std::string(domain) + " offset " + std::to_string(*v) +
                                   " MHz is outside the allowed range " + std::to_string(range.minMhz) + ".." +
                                   std::to_string(range.maxMhz) + " MHz (" + range.source + ")");
                continue;
            }
            fields.push_back({f, readS32(blk, clkOffset(f)), *v * 1000});
        }
    }
    for (auto [f, v] : {std::pair<ClkField, std::optional<int>>{kCoreVd, req.coreVdemandMv},
                        {kXbarVd, req.xbarVdemandMv},
                        {kSysVd, req.sysVdemandMv}}) {
        if (!v) continue;
        if (*v < kVdemandMinMv || *v > kVdemandMaxMv) {
            problems.push_back(std::string(f.label) + " " + std::to_string(*v) + " mV is outside " +
                               std::to_string(kVdemandMinMv) + ".." + std::to_string(kVdemandMaxMv) +
                               " mV (only lowering is allowed)");
            continue;
        }
        fields.push_back({f, readS32(blk, clkOffset(f)), *v * 1000});
    }
    if (problems.size() != problemsBefore || fields.empty()) return;

    auto valuesJson = [](const std::vector<Field>& fs, bool target) {
        Json j = Json::object();
        for (const auto& x : fs) j.set(x.f.key, target ? x.target : x.before);
        return j;
    };
    std::vector<size_t> owned;
    for (const auto& x : fields) owned.push_back(clkOffset(x.f));

    auto ctx = std::make_shared<Snapshot>();
    Step s;
    s.name = "fabric_clocks";
    s.before = valuesJson(fields, false);
    s.target = valuesJson(fields, true);
    s.write = [&b, fields, ctx] {
        Bytes cur = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(cur);
        *ctx = Snapshot{};
        ctx->pre = cur;
        takeOthers(b, FabricBlock::ClkDomainsControl, *ctx);
        for (const auto& x : fields) writeS32(cur, clkOffset(x.f), x.target);
        b.writeFabricBlock(FabricBlock::ClkDomainsControl, cur);
    };
    s.verify = [&b, fields, owned, ctx] {
        Verification v;
        Bytes now = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(now);
        Json rb = Json::object();
        std::string why;
        for (const auto& x : fields) {
            const int32_t got = readS32(now, clkOffset(x.f));
            rb.set(x.f.key, got);
            if (got != x.target && why.empty())
                why = std::string(x.f.label) + " reads back " + std::to_string(got) + " " + x.f.unit +
                      ", expected " + std::to_string(x.target);
        }
        checkSideEffects(b, FabricBlock::ClkDomainsControl, now, owned, *ctx, rb, why, v);
        ctx->crossChecked = true;
        rb.set("measured", measured(b));
        v.readback = rb;
        if (!why.empty()) {
            v.ok = false;
            v.message = why;
        }
        return v;
    };
    // Back to the block as it was right before the write (this also undoes a
    // side effect on another field); without that copy, the owned fields are
    // set back on a fresh block.
    s.undo = [&b, fields, ctx] {
        Bytes cur = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(cur);
        if (ctx->pre.size() == cur.size()) {
            cur = ctx->pre;
        } else {
            for (const auto& x : fields) writeS32(cur, clkOffset(x.f), x.before);
        }
        b.writeFabricBlock(FabricBlock::ClkDomainsControl, cur);
        restoreOthers(b, *ctx);
    };
    s.verifyUndo = [&b, fields] {
        Verification v;
        Bytes now = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(now);
        Json rb = Json::object();
        for (const auto& x : fields) {
            const int32_t got = readS32(now, clkOffset(x.f));
            rb.set(x.f.key, got);
            if (got != x.before && v.ok) {
                v.ok = false;
                v.message = std::string(x.f.label) + " reads back " + std::to_string(got) + " " + x.f.unit +
                            ", expected " + std::to_string(x.before);
            }
        }
        v.readback = rb;
        return v;
    };
    steps.push_back(std::move(s));
}

void planRatio(IGpuBackend& b, const FabricRequest& req, std::vector<Step>& steps,
               std::vector<std::string>& problems) {
    using namespace fabric;
    if (!req.ratio) return;
    const double r = *req.ratio;
    if (!std::isfinite(r) || r < kRatioMin || r > kRatioMax) {
        problems.push_back("MSVDD clock ratio " + std::to_string(r) + " is outside 0.5..1.3");
        return;
    }
    PropRels p;
    try {
        p = readPropRels(b);
    } catch (const std::exception& e) {
        problems.push_back(std::string("cannot use the MSVDD clock ratio (PropRels): ") + e.what());
        return;
    }
    const uint32_t before = readU32(p.control, kPropRelsControlRatio);
    const uint32_t target = ratioRaw(r, p.defaultRaw);

    auto ratioJ = [](uint32_t raw) {
        Json j = Json::object();
        j.set("ratio", ratioValue(raw));
        j.set("ratio_raw", hex32(raw));
        return j;
    };
    const std::vector<size_t> owned{kPropRelsControlRatio};
    auto ctx = std::make_shared<Snapshot>();

    Step s;
    s.name = "fabric_ratio";
    s.before = ratioJ(before);
    s.target = ratioJ(target);
    s.write = [&b, target, ctx] {
        Bytes cur = b.readFabricBlock(FabricBlock::PropRelsControl);
        checkPropRelsControlLayout(cur);
        *ctx = Snapshot{};
        ctx->pre = cur;
        takeOthers(b, FabricBlock::PropRelsControl, *ctx);
        writeS32(cur, kPropRelsControlRatio, static_cast<int32_t>(target));
        b.writeFabricBlock(FabricBlock::PropRelsControl, cur);
    };
    s.verify = [&b, target, owned, ctx, ratioJ] {
        Verification v;
        Bytes now = b.readFabricBlock(FabricBlock::PropRelsControl);
        checkPropRelsControlLayout(now);
        const uint32_t got = readU32(now, kPropRelsControlRatio);
        Json rb = ratioJ(got);
        std::string why;
        if (got != target)
            why = "MSVDD clock ratio reads back " + hex32(got) + ", expected " + hex32(target);
        checkSideEffects(b, FabricBlock::PropRelsControl, now, owned, *ctx, rb, why, v);
        ctx->crossChecked = true;
        rb.set("measured", measured(b));
        v.readback = rb;
        if (!why.empty()) {
            v.ok = false;
            v.message = why;
        }
        return v;
    };
    s.undo = [&b, before, ctx] {
        Bytes cur = b.readFabricBlock(FabricBlock::PropRelsControl);
        checkPropRelsControlLayout(cur);
        if (ctx->pre.size() == cur.size())
            cur = ctx->pre;
        else
            writeS32(cur, kPropRelsControlRatio, static_cast<int32_t>(before));
        b.writeFabricBlock(FabricBlock::PropRelsControl, cur);
        restoreOthers(b, *ctx);
    };
    s.verifyUndo = [&b, before, ratioJ] {
        Verification v;
        Bytes now = b.readFabricBlock(FabricBlock::PropRelsControl);
        checkPropRelsControlLayout(now);
        const uint32_t got = readU32(now, kPropRelsControlRatio);
        v.readback = ratioJ(got);
        if (got != before) {
            v.ok = false;
            v.message = "MSVDD clock ratio reads back " + hex32(got) + ", expected " + hex32(before);
        }
        return v;
    };
    steps.push_back(std::move(s));
}

}  // namespace

void planFabric(IGpuBackend& b, const FabricRequest& req, std::vector<Step>& steps,
                std::vector<std::string>& problems, std::vector<std::string>& warnings) {
    if (!req.any()) return;
    planClkDomains(b, req, steps, problems, warnings);
    planRatio(b, req, steps, problems);
}

Json fabricDump(IGpuBackend& b, IOverrideHost& host, const std::optional<std::string>& outDir) {
    const std::string dir =
        outDir ? *outDir : host.joinPath(host.joinPath(host.backupRoot(), "fabric-dumps"), fileStamp(host.nowUnix()));
    Json out = Json::object();
    out.set("saved_to", dir);
    Json blocks = Json::object();
    for (auto [key, block, file] : {std::tuple<const char*, FabricBlock, const char*>{
                                        "clk_domains_control", FabricBlock::ClkDomainsControl, "clk_domains_control.bin"},
                                    {"prop_rels_info", FabricBlock::PropRelsInfo, "prop_rels_info.bin"},
                                    {"prop_rels_control", FabricBlock::PropRelsControl, "prop_rels_control.bin"}}) {
        Json j = Json::object();
        try {
            Bytes data = b.readFabricBlock(block);
            const std::string path = host.joinPath(dir, file);
            try {
                host.writeFile(path, data);
            } catch (const std::exception& e) {
                throw NvtuneError(ExitCode::Error, "file", "could not save '" + path + "': " + e.what());
            }
            j.set("file", path);
            j.set("size", static_cast<unsigned long long>(data.size()));
            j.set("sha256", sha256Hex(data.data(), data.size()));
            j.set("version_word", hex32(data.size() >= 4 ? readU32(data, 0) : 0));
            const auto nz = nonzeroDwords(data);
            j.set("nonzero_dword_count", static_cast<unsigned long long>(nz.size()));
            // Control blocks are small enough to list; the info block is in the file.
            if (block != FabricBlock::PropRelsInfo) j.set("nonzero_dwords", dwordListJson(nz, 4096));
            j.set("stock_ratio_offsets", offsetsJson(offsetsOf(data, fabric::kRatioStockRaw)));
        } catch (const NvtuneError& e) {
            if (e.kind == "file") throw;
            j.set("error", e.what());
        } catch (const std::exception& e) {
            j.set("error", e.what());
        }
        blocks.set(key, j);
    }
    out.set("blocks", blocks);
    out.set("measured", measured(b));
    out.set("note", "read only: GET calls only; compare two dumps to see which dwords a setting changes");
    return out;
}

}  // namespace nvtune
