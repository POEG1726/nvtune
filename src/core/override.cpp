#include "override.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "app.h"
#include "errors.h"
#include "hash.h"
#include "vbios.h"

namespace nvtune {

namespace {

constexpr size_t kMaxRomFile = 32u * 1024 * 1024;
const char* kClassPrefix = "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Class\\";

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string shaHex(const Bytes& b) { return sha256Hex(b.data(), b.size()); }

uint16_t deviceId16(const DeviceInfo* dev) { return dev ? static_cast<uint16_t>(dev->pciDeviceId >> 16) : 0x2B85; }

std::string hardwarePattern(const DeviceInfo& d) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "VEN_%04X&DEV_%04X&SUBSYS_%08X", d.pciDeviceId & 0xFFFF, d.pciDeviceId >> 16,
                  d.pciSubsystemId);
    return buf;
}

std::string fileStamp(int64_t t) {
    std::string iso = isoTimeUtc(t);  // 2026-12-04T12:10:00Z
    std::string s;
    for (char c : iso)
        if (std::isdigit(static_cast<unsigned char>(c))) s.push_back(c);
    return s.substr(0, 8) + "-" + s.substr(8, 6);
}

Json adapterJson(const DisplayAdapter& a) {
    Json j = Json::object();
    j.set("instance_id", a.instanceId);
    Json ids = Json::array();
    for (const auto& h : a.hardwareIds) ids.push(h);
    j.set("hardware_ids", ids);
    j.set("driver_key", a.driverKey.empty() ? Json() : Json(kClassPrefix + a.driverKey));
    j.set("bus_number", a.busNumber ? Json(*a.busNumber) : Json());
    j.set("present", a.present);
    return j;
}

DisplayAdapter selectAdapter(IOverrideHost& host, const DeviceInfo* dev, const OverrideRequest& req) {
    const auto all = host.findAdapters(dev == nullptr);
    const std::string pattern = dev ? hardwarePattern(*dev) : std::string(kTargetHardwareId);
    std::vector<DisplayAdapter> hits;
    Json seen = Json::array();
    for (const auto& a : all) {
        seen.push(adapterJson(a));
        bool hw = false;
        for (const auto& id : a.hardwareIds)
            if (upper(id).find(pattern) != std::string::npos) hw = true;
        if (!hw) continue;
        if (dev && a.busNumber && *a.busNumber != dev->busNumber) continue;
        if (req.instanceId && upper(a.instanceId) != upper(*req.instanceId)) continue;
        hits.push_back(a);
    }
    Json detail = Json::object();
    detail.set("hardware_id", pattern);
    detail.set("display_adapters", seen);
    if (hits.empty()) throw deviceError("no display adapter with hardware ID " + pattern + " was found", detail);
    if (hits.size() > 1)
        throw deviceError("more than one display adapter matches " + pattern + "; select one with --instance ID",
                          detail);
    const std::string& k = hits[0].driverKey;
    if (lower(k).rfind("{4d36e968-e325-11ce-bfc1-08002be10318}\\", 0) != 0)
        throw deviceError("the adapter has no display-class driver key (is the driver installed?)", detail);
    return hits[0];
}

// ---- registry state ----------------------------------------------------------

struct Marker {
    std::string sha256;
    size_t size = 0;
    int gpcMin = 0, gpcMax = 0, baseMin = 0, baseMax = 0;
    std::string baseSha256;
    std::optional<uint32_t> bootId;
    int64_t bootTime = 0, writtenAt = 0;
    std::string backupDir, version;
};

struct RegState {
    std::optional<RegValue> vbios, marker, firmware;
    std::string vbiosName = kVbiosValueName, markerName = kMarkerValueName;
    std::vector<std::string> romOverrides;
    std::optional<Marker> parsedMarker;
    std::string markerError;
};

RegState readState(IOverrideHost& host, const DisplayAdapter& a) {
    RegState s;
    for (const auto& n : host.listValueNames(a)) {
        const std::string l = lower(n);
        if (l == lower(kVbiosValueName)) {
            s.vbiosName = n;
            s.vbios = host.readValue(a, n);
        } else if (l == lower(kMarkerValueName)) {
            s.markerName = n;
            s.marker = host.readValue(a, n);
        } else if (l == lower(kFirmwareValueName)) {
            s.firmware = host.readValue(a, n);
        } else if (l.rfind("romoverride", 0) == 0) {
            s.romOverrides.push_back(n);
        }
    }
    if (s.marker) {
        try {
            if (s.marker->type != kRegSz) throw std::runtime_error("marker is not REG_SZ");
            Json j = Json::parse(std::string(s.marker->data.begin(), s.marker->data.end()));
            Marker m;
            m.sha256 = j.get("vbios_sha256").asString();
            m.size = static_cast<size_t>(j.get("vbios_size").asInt());
            m.gpcMin = static_cast<int>(j.get("gpc_min_mhz").asInt());
            m.gpcMax = static_cast<int>(j.get("gpc_max_mhz").asInt());
            m.baseMin = static_cast<int>(j.get("base_gpc_min_mhz").asInt());
            m.baseMax = static_cast<int>(j.get("base_gpc_max_mhz").asInt());
            m.baseSha256 = j.get("base_sha256").asString();
            if (j.has("boot_id") && !j.get("boot_id").isNull())
                m.bootId = static_cast<uint32_t>(j.get("boot_id").asInt());
            m.bootTime = j.get("boot_time_unix").asInt();
            m.writtenAt = j.get("written_at_unix").asInt();
            m.backupDir = j.get("backup_dir").asString();
            m.version = j.get("version").asString();
            s.parsedMarker = m;
        } catch (const std::exception& e) {
            s.markerError = e.what();
        }
    }
    return s;
}

bool vbiosOwnedByNvtune(const RegState& s) {
    return s.vbios && s.parsedMarker && s.vbios->type == kRegBinary && shaHex(s.vbios->data) == s.parsedMarker->sha256;
}

Json gpcJson(int mn, int mx) {
    Json j = Json::object();
    j.set("min_mhz", mn);
    j.set("max_mhz", mx);
    return j;
}

Json storedImageJson(const RegValue& v) {
    Json j = Json::object();
    j.set("type", static_cast<unsigned>(v.type));
    j.set("size", static_cast<unsigned long long>(v.data.size()));
    j.set("sha256", shaHex(v.data));
    if (v.type == kRegBinary) {
        try {
            VbiosLayout l = parseGb20x(v.data);
            j.set("gpc_offset_range", gpcJson(l.gpc().minMhz, l.gpc().maxMhz));
            j.set("integrity", checkIntegrity(v.data, l).toJson());
        } catch (const VbiosFormatError& e) {
            j.set("parse_error", e.what());
        }
    }
    return j;
}

Json markerJson(const Marker& m) {
    Json j = Json::object();
    j.set("tool", "nvtune");
    j.set("version", m.version);
    j.set("vbios_sha256", m.sha256);
    j.set("vbios_size", static_cast<unsigned long long>(m.size));
    j.set("gpc_min_mhz", m.gpcMin);
    j.set("gpc_max_mhz", m.gpcMax);
    j.set("base_gpc_min_mhz", m.baseMin);
    j.set("base_gpc_max_mhz", m.baseMax);
    j.set("base_sha256", m.baseSha256);
    j.set("boot_id", m.bootId ? Json(*m.bootId) : Json());
    j.set("boot_time_unix", static_cast<long long>(m.bootTime));
    j.set("written_at_unix", static_cast<long long>(m.writtenAt));
    j.set("written_at", isoTimeUtc(m.writtenAt));
    j.set("backup_dir", m.backupDir);
    return j;
}

Json registryJson(const RegState& s) {
    Json j = Json::object();
    j.set("vbios", s.vbios ? storedImageJson(*s.vbios) : Json());
    Json ro = Json::array();
    for (const auto& n : s.romOverrides) ro.push(n);
    j.set("rom_override_values", ro);
    if (s.firmware) {
        Json f = Json::object();
        f.set("type", static_cast<unsigned>(s.firmware->type));
        if (s.firmware->type == kRegDword && s.firmware->data.size() == 4) {
            const uint32_t v = s.firmware->data[0] | (s.firmware->data[1] << 8) | (s.firmware->data[2] << 16) |
                               (static_cast<uint32_t>(s.firmware->data[3]) << 24);
            f.set("value", hex32(v));
        }
        j.set(kFirmwareValueName, f);
    } else {
        j.set(kFirmwareValueName, Json());
    }
    if (s.parsedMarker) {
        j.set("nvtune_marker", markerJson(*s.parsedMarker));
    } else if (s.marker) {
        Json m = Json::object();
        m.set("unreadable", s.markerError);
        j.set("nvtune_marker", m);
    } else {
        j.set("nvtune_marker", Json());
    }
    std::string owner = "none";
    if (s.vbios) owner = vbiosOwnedByNvtune(s) ? "nvtune" : "other";
    else if (!s.romOverrides.empty()) owner = "other";
    j.set("override_owner", owner);
    return j;
}

Json bootJson(IOverrideHost& host) {
    Json j = Json::object();
    const auto id = host.bootId();
    j.set("boot_id", id ? Json(*id) : Json());
    j.set("boot_time_unix", static_cast<long long>(host.bootTimeUnix()));
    return j;
}

bool restartedSince(IOverrideHost& host, const Marker& m) {
    const auto id = host.bootId();
    if (id && m.bootId) return *id != *m.bootId;
    return host.bootTimeUnix() > m.writtenAt;
}

// ---- running image -------------------------------------------------------------

struct Running {
    Bytes blob;
    std::optional<Bytes> chain;   // complete chain
    std::optional<Bytes> prefix;  // partial: from the legacy image to the end of the read-out
    size_t declaredSize = 0;      // chain length the image headers declare
    std::string error;
};

Running readRunning(IGpuBackend& b, uint16_t device) {
    Running r;
    r.blob = b.readVbiosImage();
    try {
        const ChainRange range = locateChain(r.blob, device);
        Bytes part(r.blob.begin() + static_cast<std::ptrdiff_t>(range.start),
                   r.blob.begin() + static_cast<std::ptrdiff_t>(range.end));
        r.declaredSize = range.declaredEnd - range.start;
        if (range.complete) r.chain = std::move(part);
        else r.prefix = std::move(part);
    } catch (const VbiosFormatError& e) {
        r.error = e.what();
    }
    return r;
}

// The running image is `image`: the whole chain when NvAPI returned it whole;
// otherwise the read-out must be a prefix of `image` that covers at least the
// signed-data image and the clock table's object. That prefix holds the
// object directory, whose digest and per-object SHA-384 hashes bind every
// other object of `image`, so a complete `image` that passes its integrity
// checks and starts with this prefix is the running image.
bool runningMatches(const Running& r, const Bytes& image) {
    if (r.chain) return *r.chain == image;
    if (!r.prefix) return false;
    size_t need = 0;
    try {
        need = parseGb20x(image).identifyingPrefix();
    } catch (const VbiosFormatError&) {
        return false;
    }
    const Bytes& p = *r.prefix;
    return p.size() >= need && p.size() < image.size() && std::equal(p.begin(), p.end(), image.begin());
}

Json runningJson(const Running& r) {
    Json j = Json::object();
    j.set("size", static_cast<unsigned long long>(r.blob.size()));
    j.set("sha256", shaHex(r.blob));
    j.set("possibly_cut_short", r.blob.size() == kVbiosReadBufferSize);
    const Bytes* data = r.chain ? &*r.chain : (r.prefix ? &*r.prefix : nullptr);
    if (!data) {
        j.set("chain_error", r.error);
        return j;
    }
    j.set("chain_complete", r.chain.has_value());
    j.set("chain_size", static_cast<unsigned long long>(data->size()));
    j.set("chain_declared_size", static_cast<unsigned long long>(r.declaredSize));
    j.set("chain_sha256", shaHex(*data));
    try {
        VbiosLayout l = parseGb20x(*data, !r.chain);
        j.set("gpc_offset_range", gpcJson(l.gpc().minMhz, l.gpc().maxMhz));
        j.set("integrity", checkIntegrity(*data, l).toJson());
    } catch (const VbiosFormatError& e) {
        j.set("parse_error", e.what());
    }
    return j;
}

Json nvmlRangeJson(const OffsetInfo& o) {
    Json j = gpcJson(o.minMhz, o.maxMhz);
    j.set("pstate", o.pstate);
    j.set("current_mhz", o.currentMhz);
    return j;
}

// ---- writes -------------------------------------------------------------------

// Deletes nvtune's values (vbios only when asked) and reads back that they
// are gone. Returns the names deleted; anything that went wrong is appended
// to `problems`.
std::vector<std::string> deleteOwnValues(IOverrideHost& host, const DisplayAdapter& a, const RegState& s,
                                         bool deleteVbios, Json& problems) {
    std::vector<std::string> removed;
    auto del = [&](const std::string& name) {
        try {
            if (host.deleteValue(a, name)) removed.push_back(name);
        } catch (const std::exception& e) {
            problems.push(name + ": " + e.what());
        }
    };
    if (deleteVbios) del(s.vbiosName);
    del(s.markerName);
    // Read back.
    try {
        if (deleteVbios && host.readValue(a, s.vbiosName)) problems.push(s.vbiosName + " is still present");
        if (host.readValue(a, s.markerName)) problems.push(s.markerName + " is still present");
    } catch (const std::exception& e) {
        problems.push(std::string("read back failed: ") + e.what());
    }
    return removed;
}

std::vector<uint8_t> utf16leWithBom(const std::string& ascii) {
    std::vector<uint8_t> out = {0xFF, 0xFE};
    for (char c : ascii) {
        out.push_back(static_cast<uint8_t>(c));
        out.push_back(0);
    }
    return out;
}

std::vector<uint8_t> textBytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

std::string restoreReg(const DisplayAdapter& a) {
    return "Windows Registry Editor Version 5.00\r\n\r\n"
           "; nvtune VBIOS override - removes the values nvtune wrote. Restart Windows afterwards.\r\n"
           "[" + std::string("HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Class\\") + a.driverKey +
           "]\r\n\"" + kVbiosValueName + "\"=-\r\n\"" + kMarkerValueName + "\"=-\r\n";
}

Json restoreInstructions(const DisplayAdapter& a) {
    Json j = Json::array();
    j.push("nvtune override remove --offline   (no NVIDIA driver needed; works in Safe Mode)");
    const std::string key = std::string(kClassPrefix) + a.driverKey;
    j.push("reg delete \"" + key + "\" /v " + kVbiosValueName + " /f");
    j.push("reg delete \"" + key + "\" /v " + kMarkerValueName + " /f");
    j.push("then restart Windows (Restart, not Shut down, when Fast Startup is on)");
    return j;
}

NvtuneError formatError(const VbiosFormatError& e, const std::string& what) {
    return NvtuneError(ExitCode::Validation, "vbios_format", what + ": " + e.what());
}

// ---- actions -----------------------------------------------------------------

Json doDump(const OverrideRequest& req, IGpuBackend& b, const DeviceInfo* dev, IOverrideHost& host) {
    Bytes blob = b.readVbiosImage();
    Json j = Json::object();
    Json img = analyzeVbios(blob, deviceId16(dev));
    img.set("possibly_cut_short", blob.size() == kVbiosReadBufferSize);
    j.set("image", img);
    // Default: next to the backups (an elevated shell often starts in System32).
    const std::string path =
        req.outPath ? *req.outPath
                    : host.joinPath(host.joinPath(host.backupRoot(), "dumps"),
                                    "nvtune-vbios-" + fileStamp(host.nowUnix()) + ".rom");
    try {
        host.writeFile(path, blob);
    } catch (const std::exception& e) {
        throw NvtuneError(ExitCode::Error, "file", "could not save the image to '" + path + "': " + e.what());
    }
    j.set("saved_to", path);
    j.set("note", "read only: NvAPI_GPU_GetVbiosImage returns the image the driver is running");
    return j;
}

// Read-only: a ROM file, no driver and no registry. With --core-max-mhz it
// also builds the override image in memory and reports it.
Json doInspect(const OverrideRequest& req, IOverrideHost& host) {
    Bytes file;
    try {
        file = host.readFile(*req.romPath, kMaxRomFile);
    } catch (const std::exception& e) {
        throw usageError("cannot read --rom '" + *req.romPath + "': " + e.what());
    }
    Json j = Json::object();
    j.set("rom", *req.romPath);
    j.set("image", analyzeVbios(file, deviceId16(nullptr)));
    if (req.coreMaxMhz) {
        Bytes chain;
        try {
            auto range = findImageChain(file, deviceId16(nullptr));
            chain.assign(file.begin() + static_cast<std::ptrdiff_t>(range.first),
                         file.begin() + static_cast<std::ptrdiff_t>(range.second));
            const VbiosLayout l = parseGb20x(chain);
            GpcPatchResult p = patchGpcRange(chain, req.coreMinMhz ? *req.coreMinMhz : l.gpc().minMhz, *req.coreMaxMhz);
            Json pj = Json::object();
            pj.set("size", static_cast<unsigned long long>(p.image.size()));
            pj.set("sha256", shaHex(p.image));
            pj.set("gpc_offset_range", gpcJson(p.newMinMhz, p.newMaxMhz));
            pj.set("changed_bytes", static_cast<unsigned long long>(p.changedOffsets.size()));
            pj.set("repairs", p.repairs);
            pj.set("integrity", checkIntegrity(p.image, parseGb20x(p.image)).toJson());
            j.set("override_preview", pj);
        } catch (const VbiosFormatError& e) {
            throw formatError(e, "override preview");
        }
    }
    j.set("note", "read only: nothing was written");
    return j;
}

Json doStatus(const OverrideRequest& req, IGpuBackend* b, const DeviceInfo* dev, IOverrideHost& host) {
    const DisplayAdapter a = selectAdapter(host, dev, req);
    const RegState s = readState(host, a);
    Json j = Json::object();
    j.set("offline", dev == nullptr);
    j.set("adapter", adapterJson(a));
    j.set("registry", registryJson(s));
    j.set("current_boot", bootJson(host));
    std::optional<bool> restarted;
    if (s.parsedMarker) {
        restarted = restartedSince(host, *s.parsedMarker);
        j.set("restarted_since_write", *restarted);
    }
    std::optional<bool> matches;
    std::optional<OffsetInfo> nvml;
    if (b) {
        try {
            Running r = readRunning(*b, deviceId16(dev));
            j.set("running_image", runningJson(r));
            if (s.vbios) {
                matches = runningMatches(r, s.vbios->data);
                j.set("running_matches_stored", *matches);
            }
        } catch (const NvtuneError& e) {
            j.set("running_image", Json(std::string("unavailable: ") + e.what()));
        }
        nvml = b->getClockOffset(ClockDomain::Core, 0);
        j.set("nvml_core_offset_range_p0", nvmlRangeJson(*nvml));
    }
    std::string state;
    if (!s.vbios && !s.marker && s.romOverrides.empty()) state = "none";
    else if (s.vbios && !vbiosOwnedByNvtune(s)) state = "foreign_override";
    else if (!s.vbios && !s.romOverrides.empty()) state = "foreign_override";
    else if (!s.vbios) state = "incomplete";  // marker only
    else if (restarted && !*restarted) state = "pending_restart";
    else if (!b) state = "stored";  // offline: cannot see what runs
    else if (matches && *matches && nvml && nvml->minMhz == s.parsedMarker->gpcMin &&
             nvml->maxMhz == s.parsedMarker->gpcMax)
        state = "active";
    else state = "not_applied";
    j.set("state", state);
    return j;
}

Json doSet(const OverrideRequest& req, IGpuBackend& b, const DeviceInfo& dev, IOverrideHost& host) {
    // Device: exactly the configuration the override was prepared for.
    Json devDetail = Json::object();
    devDetail.set("pci_device_id", hex32(dev.pciDeviceId));
    devDetail.set("pci_subsystem_id", hex32(dev.pciSubsystemId));
    devDetail.set("vbios", dev.vbios);
    devDetail.set("driver_version", dev.driverVersion);
    if (dev.pciDeviceId != kTargetPciDeviceId || dev.pciSubsystemId != kRequiredSubsystemId ||
        upper(dev.vbios) != kRequiredVbios || dev.driverVersion != kRequiredDriver)
        throw deviceError(std::string("override set needs exactly 10DE:2B85 subsystem 176119DA, VBIOS ") +
                              kRequiredVbios + ", driver " + kRequiredDriver,
                          devDetail);

    const DisplayAdapter a = selectAdapter(host, &dev, req);
    const RegState s = readState(host, a);
    if (s.vbios || s.marker || !s.romOverrides.empty()) {
        Json d = Json::object();
        d.set("registry", registryJson(s));
        throw validationError("the driver key already holds an override or an nvtune marker; remove it (the tool that "
                              "wrote it, or 'nvtune override remove') and restart Windows first",
                              d);
    }
    if (s.firmware) {
        Json d = Json::object();
        d.set("registry", registryJson(s));
        throw validationError(std::string(kFirmwareValueName) +
                                  " is set: this is not the driver's default mode, which is the only mode nvtune "
                                  "prepares for; nvtune does not change that value",
                              d);
    }
    if (!req.dryRun && !host.isElevated())
        throw NvtuneError(ExitCode::Permission, "permission",
                          "override set writes HKLM: run from an elevated (administrator) shell");

    const uint16_t dev16 = deviceId16(&dev);
    Running r = readRunning(b, dev16);
    Bytes base;
    std::string baseSource;
    if (req.romPath) {
        Bytes file;
        try {
            file = host.readFile(*req.romPath, kMaxRomFile);
        } catch (const std::exception& e) {
            throw usageError("cannot read --rom '" + *req.romPath + "': " + e.what());
        }
        try {
            auto range = findImageChain(file, dev16);
            base.assign(file.begin() + static_cast<std::ptrdiff_t>(range.first),
                        file.begin() + static_cast<std::ptrdiff_t>(range.second));
        } catch (const VbiosFormatError& e) {
            throw formatError(e, "--rom file");
        }
        if (!runningMatches(r, base)) {
            Json d = Json::object();
            d.set("running_image", runningJson(r));
            d.set("rom_chain_size", static_cast<unsigned long long>(base.size()));
            d.set("rom_chain_sha256", shaHex(base));
            throw validationError(
                "the --rom image is not the image the driver is running (compared " +
                    std::string(r.chain ? "the whole chain"
                                        : "the bytes NvAPI returned, which must cover the signed data and the clock "
                                          "table") +
                    ")",
                d);
        }
        baseSource = r.chain ? "rom_file (equal to the running image)"
                             : "rom_file (running read-out is a prefix of it)";
    } else {
        if (!r.chain) {
            Json d = Json::object();
            d.set("running_image", runningJson(r));
            if (r.prefix)
                throw NvtuneError(
                    ExitCode::Validation, "rom_required",
                    "NvAPI returns the driver's copy of the VBIOS, which holds only " +
                        std::to_string(r.prefix->size()) + " of the " + std::to_string(r.declaredSize) +
                        " bytes of the image chain; the override must be the whole chain: pass --rom FILE with a "
                        "full dump of this card's ROM (for example GPU-Z 'Save BIOS' or nvflash --save); nvtune "
                        "checks it against the running read-out and its own hashes",
                    d);
            throw NvtuneError(ExitCode::Validation, "vbios_format", "running image: " + r.error, d);
        }
        base = *r.chain;
        baseSource = "nvapi";
    }

    VbiosLayout layout;
    try {
        layout = parseGb20x(base);
    } catch (const VbiosFormatError& e) {
        throw formatError(e, "base image");
    }
    const IntegrityReport integrity = checkIntegrity(base, layout);
    if (!integrity.valid()) {
        Json d = Json::object();
        d.set("integrity", integrity.toJson());
        throw NvtuneError(ExitCode::Validation, "vbios_format", "the base image fails its own integrity checks", d);
    }
    const int baseMin = layout.gpc().minMhz, baseMax = layout.gpc().maxMhz;
    // How a --rom file was tied to the running image.
    Json romCheck;
    if (req.romPath) {
        romCheck = Json::object();
        const size_t prefix = r.chain ? base.size() : r.prefix->size();
        romCheck.set("compared_with_running_bytes", static_cast<unsigned long long>(prefix));
        size_t objectsBeyond = 0;
        std::vector<bool> covered(base.size(), false);
        for (const auto& o : layout.objects) {
            if (o.data + o.size > prefix) ++objectsBeyond;
            for (size_t i = o.data; i < o.data + o.size; ++i) covered[i] = true;
        }
        size_t loose = 0;
        for (size_t i = prefix; i < base.size(); ++i)
            if (!covered[i]) ++loose;
        romCheck.set("objects_beyond_that_checked_by_sha384", static_cast<unsigned long long>(objectsBeyond));
        romCheck.set("bytes_beyond_that_outside_objects", static_cast<unsigned long long>(loose));
        romCheck.set("note", "the compared bytes hold the object directory whose SHA-384 hashes every object of the "
                             "file must match; only bytes outside objects (padding, checksum) are not tied to it");
    }
    const OffsetInfo nvml = b.getClockOffset(ClockDomain::Core, 0);
    if (nvml.minMhz != baseMin || nvml.maxMhz != baseMax) {
        Json d = Json::object();
        d.set("image_gpc_offset_range", gpcJson(baseMin, baseMax));
        d.set("nvml_core_offset_range_p0", nvmlRangeJson(nvml));
        throw validationError("the image's GPC range differs from the NVML P0 core offset range; a change may be "
                              "pending a restart, or this table is not what NVML reports",
                              d);
    }
    const int newMax = *req.coreMaxMhz;
    const int newMin = req.coreMinMhz ? *req.coreMinMhz : baseMin;
    if (newMin == baseMin && newMax == baseMax)
        throw validationError("the requested range is already the image's range; nothing to do");

    GpcPatchResult patch;
    try {
        patch = patchGpcRange(base, newMin, newMax);
    } catch (const VbiosFormatError& e) {
        throw formatError(e, "patch");
    }

    const int64_t now = host.nowUnix();
    const std::string backupDir = host.joinPath(host.backupRoot(), fileStamp(now));
    Marker m;
    m.version = kToolVersion;
    m.sha256 = shaHex(patch.image);
    m.size = patch.image.size();
    m.gpcMin = newMin;
    m.gpcMax = newMax;
    m.baseMin = baseMin;
    m.baseMax = baseMax;
    m.baseSha256 = shaHex(base);
    m.bootId = host.bootId();
    m.bootTime = host.bootTimeUnix();
    m.writtenAt = now;
    m.backupDir = backupDir;

    Json j = Json::object();
    j.set("adapter", adapterJson(a));
    Json bj = Json::object();
    bj.set("source", baseSource);
    bj.set("size", static_cast<unsigned long long>(base.size()));
    bj.set("sha256", m.baseSha256);
    bj.set("gpc_offset_range", gpcJson(baseMin, baseMax));
    if (!romCheck.isNull()) bj.set("rom_check", romCheck);
    j.set("base_image", bj);
    Json nj = Json::object();
    nj.set("size", static_cast<unsigned long long>(patch.image.size()));
    nj.set("sha256", m.sha256);
    nj.set("gpc_offset_range", gpcJson(newMin, newMax));
    nj.set("changed_bytes", static_cast<unsigned long long>(patch.changedOffsets.size()));
    nj.set("repairs", patch.repairs);
    nj.set("integrity", checkIntegrity(patch.image, parseGb20x(patch.image)).toJson());
    j.set("override_image", nj);
    j.set("nvml_core_offset_range_p0", nvmlRangeJson(nvml));
    Json writes = Json::array();
    for (const char* n : {kMarkerValueName, kVbiosValueName}) {
        Json w = Json::object();
        w.set("value", n);
        w.set("type", std::string(n) == kVbiosValueName ? "REG_BINARY" : "REG_SZ");
        writes.push(w);
    }
    j.set("registry_writes", writes);
    j.set("backup_dir", backupDir);
    j.set("restore", restoreInstructions(a));

    if (req.dryRun) {
        j.set("dry_run", true);
        j.set("restart_required", false);
        return j;
    }

    // Backup first; nothing reaches the registry if it fails.
    Json markerDoc = markerJson(m);
    try {
        host.writeFile(host.joinPath(backupDir, "original.rom"), base);
        host.writeFile(host.joinPath(backupDir, "override.rom"), patch.image);
        host.writeFile(host.joinPath(backupDir, "nvapi-image.bin"), r.blob);
        host.writeFile(host.joinPath(backupDir, "restore.reg"), utf16leWithBom(restoreReg(a)));
        Json manifest = Json::object();
        manifest.set("marker", markerDoc);
        manifest.set("adapter", adapterJson(a));
        manifest.set("previous_values", "none: vbios, NvtuneVbiosOverride, romOverride* and EnableGpuFirmware were absent");
        manifest.set("restore", restoreInstructions(a));
        manifest.set("override_image", nj);
        host.writeFile(host.joinPath(backupDir, "manifest.json"), textBytes(manifest.dump()));
    } catch (const std::exception& e) {
        throw NvtuneError(ExitCode::Error, "backup",
                          std::string("backup failed, nothing was written to the registry: ") + e.what());
    }

    RegValue markerValue{kRegSz, textBytes(markerDoc.dump())};
    RegValue vbiosValue{kRegBinary, patch.image};
    RegState own;  // the names nvtune uses
    auto rollback = [&](const std::string& why, const std::string& kind, Json detail) -> NvtuneError {
        Json problems = Json::array();
        std::vector<std::string> removed = deleteOwnValues(host, a, own, true, problems);
        Json rm = Json::array();
        for (const auto& n : removed) rm.push(n);
        detail.set("rolled_back", rm);
        if (!problems.items().empty()) {
            detail.set("rollback_problems", problems);
            detail.set("restore", restoreInstructions(a));
            return NvtuneError(ExitCode::RollbackFailed, "rollback_failed",
                               why + "; removing the values again FAILED - do not restart before they are gone", detail);
        }
        return NvtuneError(ExitCode::ReadbackMismatch, kind, why + "; the registry values were removed again", detail);
    };
    try {
        host.setValue(a, kMarkerValueName, markerValue);
        host.setValue(a, kVbiosValueName, vbiosValue);
    } catch (const std::exception& e) {
        throw rollback(std::string("registry write failed: ") + e.what(), "registry_write_failed", Json::object());
    }
    std::optional<RegValue> rbMarker, rbVbios;
    try {
        rbMarker = host.readValue(a, kMarkerValueName);
        rbVbios = host.readValue(a, kVbiosValueName);
    } catch (const std::exception& e) {
        throw rollback(std::string("registry read back failed: ") + e.what(), "readback_mismatch", Json::object());
    }
    if (!rbMarker || *rbMarker != markerValue || !rbVbios || *rbVbios != vbiosValue) {
        Json d = Json::object();
        d.set("marker_matches", rbMarker && *rbMarker == markerValue);
        d.set("vbios_matches", rbVbios && *rbVbios == vbiosValue);
        if (rbVbios) d.set("vbios_read_back", storedImageJson(*rbVbios));
        throw rollback("registry values did not read back as written", "readback_mismatch", d);
    }
    j.set("written", true);
    j.set("restart_required", true);
    j.set("next_step",
          "restart Windows (Restart, not Shut down, when Fast Startup is on), then run 'nvtune override verify' "
          "from an elevated shell; it removes the override again if the driver does not run it");
    return j;
}

Json doVerify(const OverrideRequest& req, IGpuBackend& b, const DeviceInfo& dev, IOverrideHost& host) {
    const DisplayAdapter a = selectAdapter(host, &dev, req);
    const RegState s = readState(host, a);
    if (!s.parsedMarker) {
        Json d = Json::object();
        d.set("registry", registryJson(s));
        throw validationError(s.marker ? "the nvtune marker is unreadable: " + s.markerError
                                       : "no nvtune override is recorded in this driver key",
                              d);
    }
    if (!vbiosOwnedByNvtune(s)) {
        Json d = Json::object();
        d.set("registry", registryJson(s));
        throw validationError("the vbios value is missing or is not the one nvtune wrote; run 'nvtune override "
                              "status' and 'nvtune override remove'",
                              d);
    }
    if (!host.isElevated())
        throw NvtuneError(ExitCode::Permission, "permission",
                          "override verify may need to remove the override: run from an elevated shell");
    const Marker& m = *s.parsedMarker;
    Json j = Json::object();
    j.set("adapter", adapterJson(a));
    j.set("marker", markerJson(m));
    j.set("current_boot", bootJson(host));
    if (!restartedSince(host, m)) {
        j.set("state", "pending_restart");
        j.set("restart_required", true);
        j.set("next_step", "restart Windows, then run 'nvtune override verify' again");
        return j;
    }

    const OffsetInfo nvml = b.getClockOffset(ClockDomain::Core, 0);
    Running r = readRunning(b, deviceId16(&dev));
    const bool nvmlOk = nvml.minMhz == m.gpcMin && nvml.maxMhz == m.gpcMax;
    const bool imageOk = runningMatches(r, s.vbios->data);
    Json checks = Json::object();
    checks.set("expected_gpc_offset_range", gpcJson(m.gpcMin, m.gpcMax));
    checks.set("nvml_core_offset_range_p0", nvmlRangeJson(nvml));
    checks.set("nvml_range_matches", nvmlOk);
    checks.set("running_image", runningJson(r));
    checks.set("running_image_matches_stored", imageOk);
    j.set("checks", checks);
    if (nvmlOk && imageOk) {
        j.set("state", "active");
        j.set("restart_required", false);
        return j;
    }

    // The driver does not run the override as intended: remove it.
    Json problems = Json::array();
    std::vector<std::string> removed = deleteOwnValues(host, a, s, true, problems);
    Json d = Json::object();
    d.set("checks", checks);
    Json rm = Json::array();
    for (const auto& n : removed) rm.push(n);
    d.set("rolled_back", rm);
    d.set("restart_required", true);
    if (!problems.items().empty()) {
        d.set("rollback_problems", problems);
        d.set("restore", restoreInstructions(a));
        throw NvtuneError(ExitCode::RollbackFailed, "rollback_failed",
                          "the override is not running as written and removing it FAILED", d);
    }
    throw NvtuneError(ExitCode::ReadbackMismatch, "override_not_applied",
                      std::string("the override is not running as written (") +
                          (nvmlOk ? "" : "NVML range differs") + (!nvmlOk && !imageOk ? ", " : "") +
                          (imageOk ? "" : "running image differs") +
                          "); it was removed from the registry - restart Windows to return to the card's own image",
                      d);
}

Json doRemove(const OverrideRequest& req, const DeviceInfo* dev, IOverrideHost& host) {
    const DisplayAdapter a = selectAdapter(host, dev, req);
    const RegState s = readState(host, a);
    Json j = Json::object();
    j.set("offline", dev == nullptr);
    j.set("adapter", adapterJson(a));
    j.set("registry_before", registryJson(s));
    if (!s.marker) {
        if (s.vbios || !s.romOverrides.empty()) {
            Json d = Json::object();
            d.set("registry", registryJson(s));
            throw validationError("the override in this driver key was not written by nvtune (no marker); remove it "
                                  "with the tool that wrote it",
                                  d);
        }
        j.set("removed", Json::array());
        j.set("restart_required", false);
        j.set("note", "nothing to remove");
        return j;
    }
    if (s.vbios && !vbiosOwnedByNvtune(s)) {
        Json d = Json::object();
        d.set("registry", registryJson(s));
        throw validationError(s.parsedMarker ? "the vbios value differs from the one nvtune wrote (another tool "
                                               "changed it); nvtune does not delete it"
                                             : "the nvtune marker is unreadable, so the vbios value cannot be "
                                               "attributed; nvtune does not delete it",
                              d);
    }
    Json planned = Json::array();
    if (s.vbios) planned.push(s.vbiosName);
    planned.push(s.markerName);
    if (req.dryRun) {
        j.set("dry_run", true);
        j.set("would_remove", planned);
        return j;
    }
    if (!host.isElevated())
        throw NvtuneError(ExitCode::Permission, "permission",
                          "override remove writes HKLM: run from an elevated (administrator) shell");
    Json problems = Json::array();
    std::vector<std::string> removed = deleteOwnValues(host, a, s, s.vbios.has_value(), problems);
    Json rm = Json::array();
    for (const auto& n : removed) rm.push(n);
    if (!problems.items().empty()) {
        Json d = Json::object();
        d.set("removed", rm);
        d.set("problems", problems);
        d.set("restore", restoreInstructions(a));
        throw NvtuneError(ExitCode::ReadbackMismatch, "readback_mismatch",
                          "the override values are still present after deleting them", d);
    }
    j.set("removed", rm);
    if (!s.romOverrides.empty())
        j.set("note", "romOverride* values are present; they were not written by nvtune and were left as they are");
    j.set("restart_required", s.vbios.has_value());
    if (s.vbios)
        j.set("next_step", "restart Windows (Restart, not Shut down, when Fast Startup is on); the driver keeps "
                           "running the override until then");
    return j;
}

}  // namespace

std::string isoTimeUtc(int64_t t) {
    // Days to civil date (H. Hinnant's algorithm), UTC.
    int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400;
    int64_t secs = t - days * 86400;
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const int64_t mo = mp < 10 ? mp + 3 : mp - 9;
    if (mo <= 2) ++y;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04lld-%02lld-%02lldT%02lld:%02lld:%02lldZ", static_cast<long long>(y),
                  static_cast<long long>(mo), static_cast<long long>(d), static_cast<long long>(secs / 3600),
                  static_cast<long long>(secs / 60 % 60), static_cast<long long>(secs % 60));
    return buf;
}

Json runOverride(const OverrideRequest& req, IGpuBackend* backend, const DeviceInfo* dev, IOverrideHost& host) {
    Json j = Json::object();
    j.set("host", host.name());
    Json body;
    if (req.action == "inspect") body = doInspect(req, host);
    else if (req.action == "dump") body = doDump(req, *backend, dev, host);
    else if (req.action == "status") body = doStatus(req, backend, dev, host);
    else if (req.action == "set") body = doSet(req, *backend, *dev, host);
    else if (req.action == "verify") body = doVerify(req, *backend, *dev, host);
    else if (req.action == "remove") body = doRemove(req, dev, host);
    else throw usageError("unknown override action '" + req.action + "'");
    for (const auto& kv : body.members()) j.set(kv.first, kv.second);
    return j;
}

}  // namespace nvtune
