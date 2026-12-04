#include "app.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "core.h"
#include "errors.h"
#include "fabric.h"
#include "json.h"
#include "override.h"

namespace nvtune {

namespace {

const std::set<std::string> kValueOptions = {
    "--gpu", "--point-range-khz", "--point", "--index", "--core", "--mem", "--mem-nvml",
    "--pstate", "--percent", "--mw", "--power-percent", "--power-mw",
    "--from-uv", "--to-uv", "--offset-khz",
    "--core-max-mhz", "--core-min-mhz", "--rom", "--out", "--instance",
    "--xbar-mhz", "--sys-mhz", "--core-vdemand-mv", "--xbar-vdemand-mv", "--sys-vdemand-mv", "--msvdd-clock-ratio",
};
const std::set<std::string> kFlagOptions = {
    "--dry-run", "--mock", "--allow-unsupported-device", "--allow-nonmonotonic",
    "--release", "--default", "--power-default", "--help", "--no-raise-above",
    "--offline",
};
const std::set<std::string> kGlobalOptions = {
    "--dry-run", "--mock", "--gpu", "--allow-unsupported-device", "--point-range-khz",
};

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::vector<std::string>> values;
    std::set<std::string> flags;

    bool flag(const std::string& f) const { return flags.count(f) > 0; }
    bool has(const std::string& o) const { return values.count(o) > 0; }
    const std::string& one(const std::string& o) const {
        const auto& v = values.at(o);
        if (v.size() != 1) throw usageError(o + " given more than once");
        return v.front();
    }
};

Args parseArgs(const std::vector<std::string>& argv) {
    Args a;
    for (size_t i = 0; i < argv.size(); ++i) {
        std::string tok = argv[i];
        if (tok.size() > 2 && tok.compare(0, 2, "--") == 0) {
            std::string val;
            bool inlineVal = false;
            size_t eq = tok.find('=');
            if (eq != std::string::npos) {
                val = tok.substr(eq + 1);
                tok = tok.substr(0, eq);
                inlineVal = true;
            }
            if (kValueOptions.count(tok)) {
                if (!inlineVal) {
                    if (i + 1 >= argv.size()) throw usageError(tok + " needs a value");
                    val = argv[++i];
                }
                a.values[tok].push_back(val);
            } else if (kFlagOptions.count(tok)) {
                if (inlineVal) throw usageError(tok + " does not take a value");
                a.flags.insert(tok);
            } else {
                throw usageError("unknown option " + tok);
            }
        } else {
            a.positional.push_back(tok);
        }
    }
    return a;
}

void allowOnly(const Args& a, const std::string& cmd, std::initializer_list<const char*> allowed) {
    auto ok = [&](const std::string& o) {
        if (kGlobalOptions.count(o)) return true;
        for (const char* x : allowed)
            if (o == x) return true;
        return false;
    };
    for (const auto& kv : a.values)
        if (!ok(kv.first)) throw usageError("option " + kv.first + " is not valid for '" + cmd + "'");
    for (const auto& f : a.flags)
        if (!ok(f)) throw usageError("option " + f + " is not valid for '" + cmd + "'");
}

int64_t parseInt(const std::string& s, const std::string& what) {
    size_t i = 0;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
    if (i == s.size()) throw usageError(what + ": '" + s + "' is not an integer");
    for (size_t k = i; k < s.size(); ++k)
        if (s[k] < '0' || s[k] > '9') throw usageError(what + ": '" + s + "' is not an integer");
    if (s.size() - i > 12) throw usageError(what + ": '" + s + "' is too large");
    return std::stoll(s);
}

double parseNumber(const std::string& s, const std::string& what) {
    char* end = nullptr;
    double d = std::strtod(s.c_str(), &end);
    if (s.empty() || *end != '\0' || !std::isfinite(d)) throw usageError(what + ": '" + s + "' is not a number");
    return d;
}

std::vector<std::string> splitList(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

std::pair<int64_t, int64_t> parsePair(const std::string& s, const std::string& what) {
    auto parts = splitList(s, ',');
    if (parts.size() != 2) throw usageError(what + " expects MIN,MAX");
    return {parseInt(parts[0], what), parseInt(parts[1], what)};
}

int32_t toI32(int64_t v, const std::string& what) {
    if (v < INT32_MIN || v > INT32_MAX) throw usageError(what + " out of range");
    return static_cast<int32_t>(v);
}

// "--point 850000=15000,855000=-30000" (voltage in uV) or "--index 40=15000".
void addCurveEdits(Plan& plan, const Args& a, const std::string& opt, bool byIndex) {
    auto it = a.values.find(opt);
    if (it == a.values.end()) return;
    for (const auto& item : it->second) {
        for (const auto& pair : splitList(item, ',')) {
            size_t eq = pair.find('=');
            if (eq == std::string::npos) throw usageError(opt + " expects KEY=OFFSET_KHZ, got '" + pair + "'");
            CurveEdit e;
            int64_t key = parseInt(pair.substr(0, eq), opt);
            if (byIndex) {
                if (key < 0 || key > 254) throw usageError(opt + ": index must be 0..254");
                e.index = static_cast<int>(key);
            } else {
                if (key <= 0 || key > 3000000) throw usageError(opt + ": voltage must be in uV (e.g. 850000)");
                e.voltageUv = static_cast<uint32_t>(key);
            }
            e.offsetKhz = toI32(parseInt(pair.substr(eq + 1), opt), opt);
            plan.curveEdits.push_back(e);
        }
    }
}

Json usageJson() {
    Json u = Json::array();
    for (const char* line : {
             "nvtune [--gpu INDEX|BUS_ID] [--dry-run] [--mock] <command>",
             "nvtune list                                  # all NVIDIA GPUs (read-only)",
             "nvtune status                                # device, ranges, settings, live readings",
             "nvtune curve get                             # all V/F curve points",
             "nvtune curve set --point V_UV=OFFSET_KHZ[,...] [--index I=OFFSET_KHZ[,...]] [--allow-nonmonotonic]",
             "nvtune curve set --from-uv V1 --to-uv V2 --offset-khz X [--no-raise-above]   # every point V1..V2; points above raised to stay monotonic",
             "nvtune curve reset                           # all point offsets -> 0",
             "nvtune offset [--core MHZ] [--mem MHZ | --mem-nvml MHZ] [--pstate N]   # --mem uses mVolt+ scale (NVML/2)",
             "nvtune lock --core MIN,MAX | --release",
             "nvtune power --percent P | --mw MW | --default",
             "nvtune reset-stock --power-percent P | --power-mw MW | --power-default",
             "nvtune apply FILE.json",
             "nvtune fabric status                         # XBAR/SYS offsets, voltage fields, ratio, measured clocks (read-only)",
             "nvtune fabric dump [--out DIR]               # save the raw ClkDomains/PropRels blocks (read-only)",
             "nvtune fabric set [--xbar-mhz N] [--sys-mhz N] [--core-vdemand-mv MV] [--xbar-vdemand-mv MV] [--sys-vdemand-mv MV] [--msvdd-clock-ratio R] [--dry-run]   # vdemand -300..0 mV, ratio 0.5..1.3 (stock 0.8999)",
             "nvtune override dump [--out FILE]            # save the running VBIOS (NvAPI, read-only; default under %ProgramData%/nvtune/override/dumps) and report its GPC range",
             "nvtune override inspect --rom FILE [--core-max-mhz N [--core-min-mhz M]]   # check a ROM dump (read-only; no driver, no registry)",
             "nvtune override status [--offline]           # registry values, running image, NVML range (read-only)",
             "nvtune override set --core-max-mhz N [--core-min-mhz M] [--rom FILE] [--dry-run]   # N <= 2000; applies after a Windows restart",
             "nvtune override verify                       # after the restart: checks NVML and the running image, removes the override on mismatch",
             "nvtune override remove [--offline] [--instance ID] [--dry-run]   # --offline: registry only, no NVIDIA driver needed",
             "options: --allow-unsupported-device  --point-range-khz MIN,MAX (override assumed per-point range; offsets beyond +-1000 MHz are stored by the driver but not applied)",
         })
        u.push(line);
    return u;
}

std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw usageError("cannot open apply file '" + path + "'");
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string s = ss.str();
    if (s.size() > 1024 * 1024) throw usageError("apply file is larger than 1 MiB");
    return s;
}

Json briefDevice(const DeviceInfo& d) {
    Json j = Json::object();
    j.set("index", d.index);
    j.set("name", d.name);
    j.set("pci_device_id", hex32(d.pciDeviceId));
    j.set("bus_id", d.busId);
    return j;
}

}  // namespace

AppResult runApp(const std::vector<std::string>& argv, const BackendFactory& factory) {
    return runApp(argv, factory, [](bool) -> std::shared_ptr<IOverrideHost> {
        throw driverError("override commands are not available in this build");
    });
}

AppResult runApp(const std::vector<std::string>& argv, const BackendFactory& factory,
                 const OverrideHostFactory& hostFactory) {
    Json out = Json::object();
    out.set("ok", true);
    out.set("tool", "nvtune");
    out.set("version", kToolVersion);
    std::string command;

    try {
        Args a = parseArgs(argv);
        if (a.positional.empty() || a.flag("--help") || a.positional[0] == "help") {
            command = "help";
            allowOnly(a, "help", {"--help"});
            out.set("command", command);
            out.set("usage", usageJson());
            return {0, out.dump()};
        }

        command = a.positional[0];
        if (command == "curve") {
            if (a.positional.size() < 2) throw usageError("curve needs a subcommand: get | set | reset");
            command += " " + a.positional[1];
        } else if (command == "override") {
            if (a.positional.size() < 2)
                throw usageError("override needs a subcommand: dump | inspect | status | set | verify | remove");
            command += " " + a.positional[1];
        } else if (command == "fabric") {
            if (a.positional.size() < 2) throw usageError("fabric needs a subcommand: status | dump | set");
            command += " " + a.positional[1];
        }
        out.set("command", command);

        if (command == "version") {
            allowOnly(a, command, {});
            return {0, out.dump()};
        }

        const bool isOverride = command.rfind("override ", 0) == 0;
        size_t expectedPositional =
            (command.rfind("curve ", 0) == 0 || command.rfind("fabric ", 0) == 0 || isOverride) ? 2
                                                                                               : (command == "apply" ? 2 : 1);
        if (a.positional.size() != expectedPositional)
            throw usageError(command == "apply" ? "apply needs exactly one FILE.json argument"
                                                : "unexpected arguments for '" + command + "'");

        Options opt;
        opt.dryRun = a.flag("--dry-run");
        opt.allowUnsupportedDevice = a.flag("--allow-unsupported-device");
        if (a.has("--gpu")) opt.gpuSelector = a.one("--gpu");
        if (a.has("--point-range-khz")) {
            auto r = parsePair(a.one("--point-range-khz"), "--point-range-khz");
            if (r.first > r.second) throw usageError("--point-range-khz: MIN is above MAX");
            opt.pointRangeKhz = {toI32(r.first, "--point-range-khz"), toI32(r.second, "--point-range-khz")};
        }

        if (isOverride) {
            OverrideRequest req;
            req.action = a.positional[1];
            req.dryRun = opt.dryRun;
            if (a.has("--point-range-khz")) throw usageError("--point-range-khz is not valid for '" + command + "'");
            if (req.action == "dump") {
                allowOnly(a, command, {"--out"});
                if (req.dryRun) throw usageError("override dump is read-only; --dry-run does not apply");
                if (a.has("--out")) req.outPath = a.one("--out");
            } else if (req.action == "status") {
                allowOnly(a, command, {"--offline", "--instance"});
                if (req.dryRun) throw usageError("override status is read-only; --dry-run does not apply");
                req.offline = a.flag("--offline");
            } else if (req.action == "set" || req.action == "inspect") {
                allowOnly(a, command, {"--core-max-mhz", "--core-min-mhz", "--rom"});
                if (req.action == "inspect") {
                    if (!a.has("--rom")) throw usageError("override inspect needs --rom FILE");
                    if (req.dryRun) throw usageError("override inspect is read-only; --dry-run does not apply");
                    req.offline = true;  // no driver, no registry
                } else if (!a.has("--core-max-mhz")) {
                    throw usageError("override set needs --core-max-mhz N");
                }
                if (a.has("--core-max-mhz")) {
                    const int64_t mx = parseInt(a.one("--core-max-mhz"), "--core-max-mhz");
                    if (mx < 0 || mx > kOverrideMaxCoreMhz)
                        throw validationError("--core-max-mhz must be 0.." + std::to_string(kOverrideMaxCoreMhz));
                    req.coreMaxMhz = static_cast<int>(mx);
                }
                if (a.has("--core-min-mhz")) {
                    const int64_t mn = parseInt(a.one("--core-min-mhz"), "--core-min-mhz");
                    if (mn < kOverrideMinCoreMhz || mn > 0)
                        throw validationError("--core-min-mhz must be " + std::to_string(kOverrideMinCoreMhz) + "..0");
                    req.coreMinMhz = static_cast<int>(mn);
                }
                if (a.has("--rom")) req.romPath = a.one("--rom");
            } else if (req.action == "verify") {
                allowOnly(a, command, {});
                if (req.dryRun) throw usageError("override verify has no --dry-run (it only writes to roll back)");
            } else if (req.action == "remove") {
                allowOnly(a, command, {"--offline", "--instance"});
                req.offline = a.flag("--offline");
            } else {
                throw usageError("unknown override subcommand '" + req.action + "'");
            }
            if (a.has("--instance")) req.instanceId = a.one("--instance");
            if (req.offline && (a.has("--gpu") || a.flag("--allow-unsupported-device")))
                throw usageError("--offline does not use the NVIDIA driver; --gpu does not apply (use --instance ID)");

            std::shared_ptr<IOverrideHost> host = hostFactory(a.flag("--mock"));
            if (req.offline) {
                out.set("backend", "none");
                Json body = runOverride(req, nullptr, nullptr, *host);
                for (const auto& kv : body.members()) out.set(kv.first, kv.second);
                return {0, out.dump()};
            }
            std::shared_ptr<IGpuBackend> backend = factory(a.flag("--mock"));
            out.set("backend", backend->name());
            DeviceInfo dev = selectGpu(*backend, opt);
            out.set("device", briefDevice(dev));
            Json body = runOverride(req, backend.get(), &dev, *host);
            for (const auto& kv : body.members()) out.set(kv.first, kv.second);
            return {0, out.dump()};
        }

        // Validate the command line fully before loading any driver library.
        Plan plan;
        bool isWrite = true;
        std::string applyPath;
        if (command == "list" || command == "status" || command == "curve get" || command == "fabric status") {
            allowOnly(a, command, {});
            if (opt.dryRun && command == "fabric status")
                throw usageError("fabric status is read-only; --dry-run does not apply");
            isWrite = false;
        } else if (command == "fabric dump") {
            allowOnly(a, command, {"--out"});
            if (opt.dryRun) throw usageError("fabric dump is read-only; --dry-run does not apply");
            isWrite = false;
        } else if (command == "fabric set") {
            allowOnly(a, command,
                      {"--xbar-mhz", "--sys-mhz", "--core-vdemand-mv", "--xbar-vdemand-mv", "--sys-vdemand-mv",
                       "--msvdd-clock-ratio"});
            auto opt32 = [&](const char* o) -> std::optional<int> {
                if (!a.has(o)) return std::nullopt;
                return toI32(parseInt(a.one(o), o), o);
            };
            plan.fabric.xbarMhz = opt32("--xbar-mhz");
            plan.fabric.sysMhz = opt32("--sys-mhz");
            plan.fabric.coreVdemandMv = opt32("--core-vdemand-mv");
            plan.fabric.xbarVdemandMv = opt32("--xbar-vdemand-mv");
            plan.fabric.sysVdemandMv = opt32("--sys-vdemand-mv");
            if (a.has("--msvdd-clock-ratio"))
                plan.fabric.ratio = parseNumber(a.one("--msvdd-clock-ratio"), "--msvdd-clock-ratio");
            if (!plan.fabric.any()) throw usageError("fabric set needs at least one setting");
        } else if (command == "curve set") {
            allowOnly(a, command,
                      {"--point", "--index", "--allow-nonmonotonic", "--from-uv", "--to-uv", "--offset-khz",
                       "--no-raise-above"});
            addCurveEdits(plan, a, "--point", false);
            addCurveEdits(plan, a, "--index", true);
            int rangeOpts = (a.has("--from-uv") ? 1 : 0) + (a.has("--to-uv") ? 1 : 0) + (a.has("--offset-khz") ? 1 : 0);
            if (rangeOpts != 0 && rangeOpts != 3)
                throw usageError("a range write needs all of --from-uv, --to-uv and --offset-khz");
            if (rangeOpts == 3) {
                CurveRangeEdit r;
                int64_t from = parseInt(a.one("--from-uv"), "--from-uv"), to = parseInt(a.one("--to-uv"), "--to-uv");
                if (from <= 0 || from > 3000000 || to <= 0 || to > 3000000)
                    throw usageError("--from-uv/--to-uv: voltage must be in uV (e.g. 850000)");
                if (from > to) throw usageError("--from-uv is above --to-uv");
                r.fromUv = static_cast<uint32_t>(from);
                r.toUv = static_cast<uint32_t>(to);
                r.offsetKhz = toI32(parseInt(a.one("--offset-khz"), "--offset-khz"), "--offset-khz");
                plan.curveRanges.push_back(r);
            }
            if (a.flag("--no-raise-above")) {
                if (plan.curveRanges.empty()) throw usageError("--no-raise-above only applies to a range write");
                plan.raiseAbove = false;
            }
            if (plan.curveEdits.empty() && plan.curveRanges.empty())
                throw usageError("curve set needs --point, --index and/or --from-uv/--to-uv/--offset-khz");
            plan.allowNonMonotonic = a.flag("--allow-nonmonotonic");
        } else if (command == "curve reset") {
            allowOnly(a, command, {});
            plan.curveResetOthers = true;
        } else if (command == "offset") {
            allowOnly(a, command, {"--core", "--mem", "--mem-nvml", "--pstate"});
            int ps = a.has("--pstate") ? static_cast<int>(parseInt(a.one("--pstate"), "--pstate")) : 0;
            if (ps < 0 || ps > 15) throw usageError("--pstate must be 0..15");
            if (a.has("--mem") && a.has("--mem-nvml")) throw usageError("give --mem or --mem-nvml, not both");
            if (a.has("--core"))
                plan.offsets.push_back({ClockDomain::Core, ps, toI32(parseInt(a.one("--core"), "--core"), "--core")});
            if (a.has("--mem"))
                plan.offsets.push_back(
                    {ClockDomain::Mem, ps, memNvmlFromDisplay(toI32(parseInt(a.one("--mem"), "--mem"), "--mem"))});
            if (a.has("--mem-nvml"))
                plan.offsets.push_back(
                    {ClockDomain::Mem, ps, toI32(parseInt(a.one("--mem-nvml"), "--mem-nvml"), "--mem-nvml")});
            if (plan.offsets.empty()) throw usageError("offset needs --core and/or --mem/--mem-nvml");
        } else if (command == "lock") {
            allowOnly(a, command, {"--core", "--release"});
            if (a.has("--core") == a.flag("--release")) throw usageError("lock needs exactly one of --core MIN,MAX / --release");
            if (a.flag("--release")) {
                plan.lock = LockAction::Release;
            } else {
                auto r = parsePair(a.one("--core"), "--core");
                if (r.first < 0 || r.second < 0 || r.second > 100000) throw usageError("--core: MHz out of range");
                plan.lock = LockAction::Set;
                plan.lockMinMhz = static_cast<uint32_t>(r.first);
                plan.lockMaxMhz = static_cast<uint32_t>(r.second);
            }
        } else if (command == "power") {
            allowOnly(a, command, {"--percent", "--mw", "--default"});
            int n = (a.has("--percent") ? 1 : 0) + (a.has("--mw") ? 1 : 0) + (a.flag("--default") ? 1 : 0);
            if (n != 1) throw usageError("power needs exactly one of --percent P / --mw MW / --default");
            if (a.has("--percent")) plan.powerPercent = parseNumber(a.one("--percent"), "--percent");
            if (a.has("--mw")) {
                int64_t mw = parseInt(a.one("--mw"), "--mw");
                if (mw <= 0 || mw > 0xFFFFFFFFll) throw usageError("--mw out of range");
                plan.powerMw = static_cast<uint32_t>(mw);
            }
            plan.powerDefault = a.flag("--default");
        } else if (command == "reset-stock") {
            allowOnly(a, command, {"--power-percent", "--power-mw", "--power-default"});
            int n = (a.has("--power-percent") ? 1 : 0) + (a.has("--power-mw") ? 1 : 0) + (a.flag("--power-default") ? 1 : 0);
            if (n != 1)
                throw usageError("reset-stock needs exactly one of --power-percent P / --power-mw MW / --power-default");
            if (a.has("--power-percent")) plan.powerPercent = parseNumber(a.one("--power-percent"), "--power-percent");
            if (a.has("--power-mw")) {
                int64_t mw = parseInt(a.one("--power-mw"), "--power-mw");
                if (mw <= 0 || mw > 0xFFFFFFFFll) throw usageError("--power-mw out of range");
                plan.powerMw = static_cast<uint32_t>(mw);
            }
            plan.powerDefault = a.flag("--power-default");
            plan.lock = LockAction::Release;
            plan.curveResetOthers = true;
            // Global offsets are added below once the backend tells us which P-states exist.
        } else if (command == "apply") {
            allowOnly(a, command, {});
            applyPath = a.positional[1];
            Json doc;
            try {
                doc = Json::parse(readFile(applyPath));
            } catch (const NvtuneError&) {
                throw;
            } catch (const std::exception& e) {
                throw usageError(std::string("apply file: ") + e.what());
            }
            plan = parseApplyFile(doc);
            out.set("apply_file", applyPath);
        } else if (command.rfind("fabric ", 0) == 0) {
            throw usageError("unknown fabric subcommand '" + a.positional[1] + "'");
        } else {
            throw usageError("unknown command '" + command + "'");
        }

        std::shared_ptr<IGpuBackend> backend = factory(a.flag("--mock"));
        out.set("backend", backend->name());

        if (command == "list") {
            Json list = Json::array();
            for (const auto& d : backend->listDevices()) list.push(deviceJson(d));
            out.set("devices", list);
            return {0, out.dump()};
        }

        DeviceInfo dev = selectGpu(*backend, opt);
        out.set("device", briefDevice(dev));

        if (command == "fabric dump") {
            std::shared_ptr<IOverrideHost> host = hostFactory(a.flag("--mock"));
            std::optional<std::string> outDir;
            if (a.has("--out")) outDir = a.one("--out");
            Json body = fabricDump(*backend, *host, outDir);
            for (const auto& kv : body.members()) out.set(kv.first, kv.second);
            return {0, out.dump()};
        }

        if (!isWrite) {
            Json body = command == "status"          ? buildStatus(*backend, dev, opt)
                        : command == "fabric status" ? buildFabricStatus(*backend)
                                                     : buildCurveReport(*backend, opt);
            for (const auto& kv : body.members()) out.set(kv.first, kv.second);
            return {0, out.dump()};
        }

        if (command == "reset-stock") {
            plan.offsets.push_back({ClockDomain::Core, 0, 0});
            plan.offsets.push_back({ClockDomain::Mem, 0, 0});
            for (int ps : backend->supportedPstates()) {
                if (ps == 0) continue;
                for (ClockDomain d : {ClockDomain::Core, ClockDomain::Mem}) {
                    try {
                        if (backend->getClockOffset(d, ps).currentMhz != 0) plan.offsets.push_back({d, ps, 0});
                    } catch (const std::exception&) {
                        // P-state without offset support: nothing to reset there.
                    }
                }
            }
            std::vector<std::string> notes;
            plan.fabric = fabricStockRequest(*backend, notes);
            if (!notes.empty()) {
                Json nj = Json::array();
                for (auto& n : notes) nj.push(n);
                out.set("reset_notes", nj);
            }
        }

        Json body = executePlan(*backend, plan, opt);
        for (const auto& kv : body.members()) out.set(kv.first, kv.second);
        return {0, out.dump()};
    } catch (const NvtuneError& e) {
        Json err = Json::object();
        err.set("kind", e.kind);
        err.set("message", e.what());
        err.set("exit_code", static_cast<int>(e.code));
        if (!e.detail.isNull()) err.set("detail", e.detail);
        out.set("ok", false);
        if (!command.empty()) out.set("command", command);
        out.set("error", err);
        if (e.code == ExitCode::Usage) out.set("usage", usageJson());
        return {static_cast<int>(e.code), out.dump()};
    } catch (const std::exception& e) {
        Json err = Json::object();
        err.set("kind", "internal");
        err.set("message", e.what());
        err.set("exit_code", static_cast<int>(ExitCode::Error));
        out.set("ok", false);
        out.set("error", err);
        return {static_cast<int>(ExitCode::Error), out.dump()};
    }
}

}  // namespace nvtune
