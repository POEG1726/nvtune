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

constexpr const char* kVdemandPending =
    "not written by this version: which ClkDomains field mVolt+'s --core/--xbar/--sys-vdemand change is not yet "
    "confirmed on the target (docs/target_validation.md section 10)";
constexpr const char* kRatioPending =
    "not written by this version: the PropRels control field of the GPC->XBAR ratio is not yet confirmed on the "
    "target (docs/target_validation.md section 10)";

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

Json buildFabricStatus(IGpuBackend& b, bool full) {
    using namespace fabric;
    Json out = Json::object();
    Rows rows;
    if (full) rows = vbiosRows(b);

    Json clk = Json::object();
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
            if (full) {
                Json entries = Json::array();
                for (int i = 0; i < kEntryCount; ++i) entries.push(entryJson(blk, i));
                clk.set("entries", entries);
            }
        } catch (const NvtuneError& e) {
            clk.set("layout_error", e.what());
        }
    } catch (const std::exception& e) {
        clk.set("error", e.what());
    }
    out.set("clk_domains", clk);
    if (!full) {
        out.set("measured", measured(b));
        out.set("note", "XBAR/SYS offsets and measured clocks; 'nvtune fabric status' has the full report");
        return out;
    }

    Json vd = Json::object();
    vd.set("status", "layout_unconfirmed");
    vd.set("note", std::string(kVdemandPending) + "; the candidate fields are clk_domains.entries[].field_0x118 / "
                                                  "field_0x11c (uV)");
    out.set("voltage_demand", vd);

    Json pr = Json::object();
    pr.set("status", "layout_unconfirmed");
    pr.set("note", kRatioPending);
    try {
        Bytes info = b.readFabricBlock(FabricBlock::PropRelsInfo);
        Json ij = Json::object();
        ij.set("version_word", hex32(info.size() >= 4 ? readU32(info, 0) : 0));
        ij.set("stock_ratio_offsets", offsetsJson(offsetsOf(info, kRatioStockRaw)));
        pr.set("info", ij);
    } catch (const std::exception& e) {
        pr.set("info", errorJson(e));
    }
    try {
        Bytes ctl = b.readFabricBlock(FabricBlock::PropRelsControl);
        Json cj = Json::object();
        cj.set("version_word", hex32(ctl.size() >= 4 ? readU32(ctl, 0) : 0));
        cj.set("stock_ratio_offsets", offsetsJson(offsetsOf(ctl, kRatioStockRaw)));
        cj.set("stock_ratio_raw", hex32(kRatioStockRaw));
        pr.set("control", cj);
    } catch (const std::exception& e) {
        pr.set("control", errorJson(e));
    }
    out.set("prop_rels", pr);

    out.set("measured", measured(b));
    if (!rows.error.empty()) out.set("vbios_rows_error", rows.error);
    return out;
}

FabricRequest fabricStockRequest(IGpuBackend& b, std::vector<std::string>& warnings) {
    using namespace fabric;
    FabricRequest r;
    Bytes blk;
    try {
        blk = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(blk);
    } catch (const std::exception& e) {
        warnings.push_back(std::string("fabric clocks not reset (ClkDomains unreadable or unknown layout: ") +
                           e.what() + ")");
        return r;
    }
    if (readS32(blk, entryOffset(kEntryXbar, kFreqField)) != 0) r.xbarMhz = 0;
    if (readS32(blk, entryOffset(kEntrySys, kFreqField)) != 0) r.sysMhz = 0;
    Json nz = Json::array();
    for (int i : {kEntryGpc, kEntryXbar, kEntrySys})
        for (size_t f : {kVoltField0, kVoltField1})
            if (readS32(blk, entryOffset(i, f)) != 0) nz.push(hex32(static_cast<uint32_t>(entryOffset(i, f))));
    if (nz.size())
        warnings.push_back("ClkDomains voltage field(s) " + nz.dump() +
                           " are not 0 and are not reset by this version (layout unconfirmed); another tool set them");
    return r;
}

void planFabric(IGpuBackend& b, const FabricRequest& req, std::vector<Step>& steps,
                std::vector<std::string>& problems, std::vector<std::string>& warnings) {
    using namespace fabric;
    if (!req.any()) return;

    // Voltage demand and ratio: range-checked, then refused (layout pending).
    for (auto [name, v] : {std::pair<const char*, std::optional<int>>{"core", req.coreVdemandMv},
                           {"xbar", req.xbarVdemandMv},
                           {"sys", req.sysVdemandMv}}) {
        if (!v) continue;
        if (*v < kVdemandMinMv || *v > kVdemandMaxMv)
            problems.push_back(std::string(name) + " voltage demand " + std::to_string(*v) + " mV is outside " +
                               std::to_string(kVdemandMinMv) + ".." + std::to_string(kVdemandMaxMv) +
                               " mV (only lowering is allowed)");
        else
            problems.push_back(std::string(name) + " voltage demand: " + kVdemandPending);
    }
    if (req.ratio) {
        const double r = *req.ratio;
        if (!std::isfinite(r) || r < kRatioMin || r > kRatioMax)
            problems.push_back("MSVDD clock ratio " + std::to_string(r) + " is outside 0.5..1.3");
        else
            problems.push_back(std::string("MSVDD clock ratio: ") + kRatioPending);
    }
    if (!req.xbarMhz && !req.sysMhz) return;

    Bytes blk;
    try {
        blk = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(blk);
    } catch (const std::exception& e) {
        problems.push_back(std::string("cannot use the XBAR/SYS clock offsets: ") + e.what());
        return;
    }
    const Rows rows = vbiosRows(b);

    struct Field {
        std::string name;  // xbar / sys
        size_t offset;
        int32_t beforeKhz;
        int32_t targetKhz;
    };
    std::vector<Field> fields;
    for (auto [name, domain, entry, v] :
         {std::tuple<const char*, const char*, int, std::optional<int>>{"xbar", "XBAR", kEntryXbar, req.xbarMhz},
          {"sys", "SYS", kEntrySys, req.sysMhz}}) {
        if (!v) continue;
        const OffsetRange range = domainRange(rows, domain, entry, &problems, &warnings);
        if (*v < range.minMhz || *v > range.maxMhz) {
            problems.push_back(std::string(domain) + " offset " + std::to_string(*v) +
                               " MHz is outside the allowed range " + std::to_string(range.minMhz) + ".." +
                               std::to_string(range.maxMhz) + " MHz (" + range.source + ")");
            continue;
        }
        const size_t off = entryOffset(entry, kFreqField);
        fields.push_back({name, off, readS32(blk, off), *v * 1000});
    }
    if (!problems.empty() || fields.empty()) return;

    auto offsetsJson = [](const std::vector<Field>& fs, bool target) {
        Json j = Json::object();
        for (const auto& f : fs) j.set(f.name + "_khz", target ? f.targetKhz : f.beforeKhz);
        return j;
    };

    // Filled by the write: the block as it was right before it (all other
    // bytes must read back unchanged) and the core curve offsets (a
    // ClkDomains write must not move them).
    struct Ctx {
        Bytes pre;
        std::optional<std::map<int, int32_t>> curve;
        std::string curveError;
    };
    auto ctx = std::make_shared<Ctx>();

    Step s;
    s.name = "fabric_clocks";
    s.before = offsetsJson(fields, false);
    s.target = offsetsJson(fields, true);
    s.write = [&b, fields, ctx] {
        Bytes cur = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(cur);
        ctx->pre = cur;
        try {
            ctx->curve = curveOffsets(b);
        } catch (const std::exception& e) {
            ctx->curveError = e.what();
        }
        for (const auto& f : fields) writeS32(cur, f.offset, f.targetKhz);
        b.writeFabricBlock(FabricBlock::ClkDomainsControl, cur);
    };
    s.verify = [&b, fields, ctx] {
        Verification v;
        Bytes now = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(now);
        Json rb = Json::object();
        std::string why;
        for (const auto& f : fields) {
            const int32_t got = readS32(now, f.offset);
            rb.set(f.name + "_khz", got);
            if (got != f.targetKhz && why.empty())
                why = f.name + " offset reads back " + std::to_string(got) + " kHz, expected " +
                      std::to_string(f.targetKhz);
        }
        // Nothing else in the block may change.
        if (!ctx->pre.empty()) {
            std::vector<std::pair<size_t, uint32_t>> other;
            for (size_t off = 0; off + 4 <= now.size() && off + 4 <= ctx->pre.size(); off += 4) {
                bool owned = false;
                for (const auto& f : fields) owned = owned || f.offset == off;
                if (!owned && readU32(now, off) != readU32(ctx->pre, off)) other.push_back({off, readU32(now, off)});
            }
            if (!other.empty()) {
                rb.set("other_changed_dwords", dwordListJson(other, 16));
                if (why.empty())
                    why = std::to_string(other.size()) + " other dword(s) of the ClkDomains block changed";
            }
        }
        if (ctx->curve) {
            try {
                if (curveOffsets(b) != *ctx->curve && why.empty())
                    why = "the core V/F curve point offsets changed with the ClkDomains write";
            } catch (const std::exception& e) {
                v.verified = false;
                v.message = std::string("core curve cannot be re-read: ") + e.what();
            }
        } else if (!ctx->curveError.empty()) {
            v.verified = false;
            v.message = "core curve could not be read before the write (" + ctx->curveError +
                        "); its stability is unverified";
        }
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
            for (const auto& f : fields) writeS32(cur, f.offset, f.beforeKhz);
        }
        b.writeFabricBlock(FabricBlock::ClkDomainsControl, cur);
    };
    s.verifyUndo = [&b, fields] {
        Verification v;
        Bytes now = b.readFabricBlock(FabricBlock::ClkDomainsControl);
        checkClkDomainsLayout(now);
        Json rb = Json::object();
        for (const auto& f : fields) {
            const int32_t got = readS32(now, f.offset);
            rb.set(f.name + "_khz", got);
            if (got != f.beforeKhz && v.ok) {
                v.ok = false;
                v.message = f.name + " offset reads back " + std::to_string(got) + " kHz, expected " +
                            std::to_string(f.beforeKhz);
            }
        }
        v.readback = rb;
        return v;
    };
    steps.push_back(std::move(s));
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
