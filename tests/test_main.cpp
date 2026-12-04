// Unit tests: whole commands run against the mock backend. No GPU is touched.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../src/core/app.h"
#include "../src/core/core.h"
#include "../src/core/fabric.h"
#include "../src/core/json.h"
#include "../src/core/hash.h"
#include "../src/core/vbios.h"
#include "../src/core/override.h"
#include "../src/mock/mock_backend.h"
#include "../src/mock/mock_override_host.h"
#include "../src/mock/synthetic_vbios.h"

using namespace nvtune;

// ---- tiny test framework ---------------------------------------------------

struct TestFailure {
    std::string where;
    std::string what;
};

static std::vector<std::pair<const char*, void (*)()>>& registry() {
    static std::vector<std::pair<const char*, void (*)()>> r;
    return r;
}
struct Registrar {
    Registrar(const char* n, void (*f)()) { registry().emplace_back(n, f); }
};
#define TEST(name)                                     \
    static void name();                                \
    static Registrar registrar_##name(#name, &name);   \
    static void name()

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (!(cond)) throw TestFailure{std::string(__FILE__) + ":" + std::to_string(__LINE__), #cond}; \
    } while (0)

#define CHECK_EQ(a, b)                                                                                     \
    do {                                                                                                   \
        auto va_ = (a);                                                                                    \
        auto vb_ = (b);                                                                                    \
        if (!(va_ == vb_)) {                                                                               \
            std::ostringstream os_;                                                                        \
            os_ << #a << " == " << #b << "  (got " << va_ << " vs " << vb_ << ")";                         \
            throw TestFailure{std::string(__FILE__) + ":" + std::to_string(__LINE__), os_.str()};          \
        }                                                                                                  \
    } while (0)

// ---- helpers -------------------------------------------------------------------

struct Run {
    int code;
    Json out;
    std::string raw;
};

static Run run(const std::shared_ptr<MockBackend>& m, std::vector<std::string> args) {
    AppResult r = runApp(args, [m](bool) -> std::shared_ptr<IGpuBackend> { return m; });
    CHECK(r.output.find('\n') == std::string::npos);  // exactly one line
    Run x{r.exitCode, Json::parse(r.output), r.output};
    CHECK_EQ(x.out.get("ok").asBool(), r.exitCode == 0);
    return x;
}

static std::shared_ptr<MockBackend> mock() { return std::make_shared<MockBackend>(); }

static std::string errorKind(const Run& r) { return r.out.get("error").get("kind").asString(); }

static int32_t pointOffset(MockBackend& m, int idx) { return m.points[static_cast<size_t>(idx)].offsetKhz; }

static int& off(MockBackend& m, int domain, int pstate) { return m.offsets[{domain, pstate}].currentMhz; }

static bool allCurveZero(MockBackend& m) {
    for (const auto& p : m.points)
        if (p.offsetKhz != 0) return false;
    return true;
}

static std::string writeTemp(const std::string& name, const std::string& content) {
    auto p = std::filesystem::temp_directory_path() / ("nvtune_test_" + name + ".json");
    std::ofstream f(p, std::ios::binary);
    f << content;
    return p.string();
}

static bool hasWarningContaining(const Run& r, const std::string& needle) {
    const Json* w = r.out.find("warnings");
    if (!w) return false;
    for (const auto& x : w->items())
        if (x.asString().find(needle) != std::string::npos) return true;
    return false;
}

// ---- JSON -----------------------------------------------------------------------

TEST(json_roundtrip_and_strictness) {
    Json j = Json::parse(R"({"a":1,"b":[true,null,"x\"y\u00e9"],"c":{"d":-2.5}})");
    CHECK_EQ(j.get("a").asInt(), 1);
    CHECK_EQ(j.get("b").at(2).asString(), std::string("x\"y\xC3\xA9"));
    CHECK_EQ(j.get("c").get("d").asDouble(), -2.5);
    CHECK_EQ(Json::parse(j.dump()).dump(), j.dump());
    bool threw = false;
    try { Json::parse(R"({"a":1,"a":2})"); } catch (const std::exception&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { Json::parse("{} x"); } catch (const std::exception&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { Json::parse("1.5").asInt(); } catch (const std::exception&) { threw = true; }
    CHECK(threw);
}

// ---- read-only commands ------------------------------------------------------------

TEST(status_reports_ranges_and_settings) {
    auto m = mock();
    Run r = run(m, {"status"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out.get("device").get("pci_device_id").asString(), std::string("0x2B8510DE"));
    const Json& p = r.out.get("power");
    CHECK_EQ(p.get("default_mw").asInt(), 575000);
    CHECK_EQ(p.get("min_percent").asDouble(), 69.0);
    CHECK_EQ(p.get("max_percent").asDouble(), 104.0);
    const Json& p0 = r.out.get("offsets").get("pstates").at(0);
    CHECK_EQ(p0.get("core").get("min_mhz").asInt(), -1000);
    CHECK_EQ(p0.get("mem").get("nvml_max_mhz").asInt(), 6000);
    CHECK_EQ(p0.get("mem").get("max_mhz").asDouble(), 3000.0);
    CHECK_EQ(r.out.get("lock").get("range").get("max_mhz").asInt(), 3090);
    CHECK_EQ(r.out.get("curve").get("editable_count").asInt(), 127);
    CHECK_EQ(r.out.get("curve").get("point_offset_range").get("max_khz").asInt(), 1000000);
    CHECK_EQ(m->writeCount, 0);
}

TEST(curve_get_lists_points_and_stacking_analysis) {
    auto m = mock();
    off(*m, 0, 0) = 100;  // global core offset +100 MHz
    m->points[40].offsetKhz = 15000;
    Run r = run(m, {"curve", "get"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out.get("point_count").asInt(), 128);
    const Json& p40 = r.out.get("points").at(40);
    CHECK_EQ(p40.get("offset_khz").asInt(), 15000);
    CHECK_EQ(p40.get("freq_khz").asInt(), p40.get("base_freq_khz").asInt() + 15000 + 100000);
    CHECK_EQ(p40.get("residual_khz").asInt(), 100000);
    const Json& st = r.out.get("analysis").get("stacking");
    CHECK(st.get("interpretation").asString().rfind("additive", 0) == 0);
    CHECK_EQ(st.get("verdict").asString(), std::string("additive"));
    CHECK(r.out.get("analysis").get("monotonic").asBool());

    m->globalModel = MockBackend::GlobalModel::NotVisible;
    r = run(m, {"curve", "get"});
    CHECK(r.out.get("analysis").get("stacking").get("interpretation").asString().find("adds nothing") != std::string::npos);
    CHECK_EQ(r.out.get("analysis").get("stacking").get("verdict").asString(), std::string("point_only"));
}

TEST(curve_get_with_status_v1_layout) {
    auto m = mock();
    m->v3Layout = false;
    Run r = run(m, {"curve", "get"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out.get("status_layout").asString(), std::string("status_v1"));
    CHECK(r.out.get("points").at(0).get("base_freq_khz").isNull());
    CHECK(!r.out.get("analysis").get("stacking").get("available").asBool());
}

// ---- range validation ------------------------------------------------------------------

TEST(power_percent_out_of_range_rejected) {
    auto m = mock();
    Run r = run(m, {"power", "--percent", "105"});
    CHECK_EQ(r.code, 4);
    CHECK_EQ(errorKind(r), std::string("validation"));
    CHECK_EQ(m->writeCount, 0);
    r = run(m, {"power", "--percent", "68.9"});
    CHECK_EQ(r.code, 4);
    r = run(m, {"power", "--mw", "396749"});
    CHECK_EQ(r.code, 4);
    CHECK_EQ(m->writeCount, 0);
    CHECK_EQ(m->power.currentMw, 575000u);
}

TEST(power_percent_applied_and_verified) {
    auto m = mock();
    Run r = run(m, {"power", "--percent", "90"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(m->power.currentMw, 517500u);
    const Json& s = r.out.get("steps").at(0);
    CHECK_EQ(s.get("status").asString(), std::string("applied"));
    CHECK_EQ(s.get("readback").get("mw").asInt(), 517500);
    CHECK(s.get("verified").asBool());
}

TEST(offset_out_of_range_rejected_no_truncation) {
    auto m = mock();
    Run r = run(m, {"offset", "--core", "1001"});
    CHECK_EQ(r.code, 4);
    r = run(m, {"offset", "--mem", "3001"});  // mVolt+ scale -> NVML 6002 > 6000
    CHECK_EQ(r.code, 4);
    r = run(m, {"offset", "--mem-nvml", "-2002"});
    CHECK_EQ(r.code, 4);
    CHECK_EQ(m->writeCount, 0);
    // One bad value rejects the whole request, the good one is not written either.
    r = run(m, {"offset", "--core", "50", "--mem", "5000"});
    CHECK_EQ(r.code, 4);
    CHECK_EQ(m->writeCount, 0);
    CHECK_EQ(off(*m, 0, 0), 0);
}

TEST(offset_mem_uses_mvolt_scale) {
    auto m = mock();
    Run r = run(m, {"offset", "--core", "150", "--mem", "3000"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(off(*m, 0, 0), 150);
    CHECK_EQ(off(*m, 1, 0), 6000);
}

TEST(lock_range_checks) {
    auto m = mock();
    CHECK_EQ(run(m, {"lock", "--core", "1000,3100"}).code, 4);  // above 3090
    CHECK_EQ(run(m, {"lock", "--core", "2000,1500"}).code, 4);  // min > max
    CHECK_EQ(run(m, {"lock", "--core", "100,2000"}).code, 4);   // below range min
    CHECK_EQ(m->writeCount, 0);
    Run r = run(m, {"lock", "--core", "1500,2800"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(*m->lockMax, 2800u);
    CHECK_EQ(*m->lockMin, 1500u);
    r = run(m, {"lock", "--release"});
    CHECK_EQ(r.code, 0);
    CHECK(!m->lockMax.has_value());
}

TEST(curve_point_range_and_selection_checks) {
    auto m = mock();
    CHECK_EQ(run(m, {"curve", "set", "--index", "60=1000001"}).code, 4);   // above +1000 MHz
    CHECK_EQ(run(m, {"curve", "set", "--index", "0=-1000001"}).code, 4);   // below -1000 MHz
    CHECK_EQ(run(m, {"curve", "set", "--point", "851000=1000"}).code, 4);  // no point at that voltage
    CHECK_EQ(run(m, {"curve", "set", "--index", "127=0"}).code, 4);        // not editable
    CHECK_EQ(run(m, {"curve", "set", "--index", "200=0"}).code, 4);        // does not exist
    CHECK_EQ(run(m, {"curve", "set", "--index", "60=0", "--point", "750000=0"}).code, 4);  // same point twice
    CHECK_EQ(m->writeCount, 0);
    // Explicit override widens the range (used for target-machine range probing).
    Run r = run(m, {"curve", "set", "--index", "126=1050000", "--point-range-khz", "-1000000,1100000"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(pointOffset(*m, 126), 1050000);
    // Point 0 (base 510 MHz) cannot run at -1500 MHz: the stored offset is not
    // what the point runs at, so the write is rolled back.
    r = run(m, {"curve", "set", "--index", "0=-1500000", "--point-range-khz", "-2500000,1100000"});
    CHECK_EQ(r.code, 5);
    CHECK_EQ(pointOffset(*m, 0), 0);
}

TEST(curve_set_by_voltage_and_index) {
    auto m = mock();
    // index 80 is at 450000 + 80*5000 = 850000 uV
    Run r = run(m, {"curve", "set", "--point", "850000=15000,855000=15000", "--index", "82=15000"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(pointOffset(*m, 80), 15000);
    CHECK_EQ(pointOffset(*m, 81), 15000);
    CHECK_EQ(pointOffset(*m, 82), 15000);
    CHECK_EQ(pointOffset(*m, 83), 0);
    CHECK_EQ(m->writeCount, 1);
    CHECK_EQ(r.out.get("steps").at(0).get("target").size(), 3u);
}

// ---- monotonicity ---------------------------------------------------------------------------

TEST(curve_nonmonotonic_rejected) {
    auto m = mock();
    // Base step between neighbours is 22.5 MHz; -100 MHz at point 60 drops below point 59.
    Run r = run(m, {"curve", "set", "--index", "60=-100000"});
    CHECK_EQ(r.code, 4);
    CHECK(r.out.get("error").get("message").asString().find("non-monotonic") != std::string::npos);
    CHECK_EQ(m->writeCount, 0);
    // Raising one point above its upper neighbour is also non-monotonic.
    CHECK_EQ(run(m, {"curve", "set", "--index", "60=30000"}).code, 4);
    // Raising within the gap is fine.
    CHECK_EQ(run(m, {"curve", "set", "--index", "60=15000"}).code, 0);
}

TEST(curve_nonmonotonic_allowed_with_flag) {
    auto m = mock();
    Run r = run(m, {"curve", "set", "--index", "60=-100000", "--allow-nonmonotonic"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(pointOffset(*m, 60), -100000);
    CHECK(hasWarningContaining(r, "non-monotonic"));
}

TEST(curve_uniform_shift_is_monotonic) {
    auto m = mock();
    std::string pts;
    for (int i = 0; i < 127; ++i) pts += (i ? "," : "") + std::to_string(i) + "=-50000";
    Run r = run(m, {"curve", "set", "--index", pts});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(pointOffset(*m, 0), -50000);
    CHECK_EQ(pointOffset(*m, 126), -50000);
}

// ---- read-back mismatch -> rollback -------------------------------------------------------

TEST(curve_readback_mismatch_rolls_back) {
    auto m = mock();
    m->points[10].offsetKhz = 5000;  // pre-existing state that must survive
    m->curveClampMaxKhz = 10000;     // "driver" silently clamps to +10 MHz
    Run r = run(m, {"curve", "set", "--index", "60=15000,61=15000"});
    CHECK_EQ(r.code, 5);
    CHECK_EQ(errorKind(r), std::string("readback_mismatch"));
    const Json& d = r.out.get("error").get("detail");
    CHECK_EQ(d.get("failed_step").asString(), std::string("curve"));
    CHECK(d.get("rollback").get("ok").asBool());
    CHECK_EQ(pointOffset(*m, 60), 0);
    CHECK_EQ(pointOffset(*m, 61), 0);
    CHECK_EQ(pointOffset(*m, 10), 5000);
    CHECK_EQ(m->writeCount, 2);  // the write and its undo
}

TEST(power_readback_mismatch_rolls_back) {
    auto m = mock();
    m->power.currentMw = 550000;
    m->powerClampMaxMw = 580000;
    Run r = run(m, {"power", "--percent", "104"});
    CHECK_EQ(r.code, 5);
    CHECK_EQ(m->power.currentMw, 550000u);
}

TEST(multi_step_apply_rolls_back_all_on_mismatch) {
    auto m = mock();
    m->memOffsetClampMaxMhz = 1000;  // memory offset is the last step and will mismatch
    std::string f = writeTemp("multi", R"({
        "nvtune_apply": 1,
        "power": {"percent": 90},
        "lock": {"min_mhz": 1000, "max_mhz": 2800},
        "offsets": {"mem_mhz": 1000},
        "curve": {"points": [{"index": 60, "offset_khz": 15000}]}
    })");
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 5);
    const Json& d = r.out.get("error").get("detail");
    CHECK_EQ(d.get("failed_step").asString(), std::string("offset_mem_p0"));
    CHECK(d.get("rollback").get("ok").asBool());
    // Everything is back to stock.
    CHECK_EQ(m->power.currentMw, 575000u);
    CHECK(!m->lockMax.has_value());
    CHECK(allCurveZero(*m));
    CHECK_EQ(off(*m, 0, 0), 0);
    CHECK_EQ(off(*m, 1, 0), 0);
    // Order of writes: power, lock, curve, memory offset; then undo in reverse.
    CHECK_EQ(m->writeLog.at(0), std::string("power 517500"));
    CHECK_EQ(m->writeLog.at(1), std::string("lock 1000,2800"));
    CHECK_EQ(m->writeLog.at(2), std::string("curve 1 point(s)"));
    CHECK_EQ(m->writeLog.at(3), std::string("offset mem p0 2000"));
    CHECK_EQ(m->writeLog.at(4), std::string("offset mem p0 0"));
    CHECK_EQ(m->writeLog.back(), std::string("power 575000"));
}

TEST(write_failure_rolls_back_earlier_steps) {
    auto m = mock();
    m->failSetOffset = true;
    std::string f = writeTemp("writefail", R"({"nvtune_apply":1,"power":{"percent":80},"offsets":{"core_mhz":100}})");
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 7);
    CHECK_EQ(errorKind(r), std::string("write_failed"));
    CHECK_EQ(m->power.currentMw, 575000u);
}

TEST(rollback_failure_is_reported_distinctly) {
    auto m = mock();
    m->coreOffsetClampMaxMhz = 50;
    m->failWritesAfter = 2;  // power + offset succeed, every undo fails
    std::string f = writeTemp("rbfail", R"({"nvtune_apply":1,"power":{"percent":80},"offsets":{"core_mhz":100}})");
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 6);
    CHECK_EQ(errorKind(r), std::string("rollback_failed"));
    CHECK(!r.out.get("error").get("detail").get("rollback").get("ok").asBool());
}

TEST(rollback_mismatch_is_not_hidden) {
    auto m = mock();
    m->lockMin = 900;
    m->lockMax = 2000;
    m->lockStoreSkewMhz = 15;  // driver stores another bin than requested
    Run r = run(m, {"lock", "--core", "1000,2500"});
    // The write mismatches; restoring the old 900..2000 lock mismatches as well
    // (skew still active), which must surface as a rollback failure.
    CHECK_EQ(r.code, 6);
    CHECK_EQ(errorKind(r), std::string("rollback_failed"));
    const Json& rb = r.out.get("error").get("detail").get("rollback").get("steps").at(0);
    CHECK_EQ(rb.get("status").asString(), std::string("restore_mismatch"));
}

TEST(lock_readback_mismatch_from_unlocked_state) {
    auto m = mock();
    m->lockStoreSkewMhz = 15;
    Run r = run(m, {"lock", "--core", "1000,2500"});
    CHECK_EQ(r.code, 5);
    CHECK(r.out.get("error").get("detail").get("rollback").get("ok").asBool());
    CHECK(!m->lockMax.has_value());
}

TEST(lock_without_readback_is_flagged_unverified) {
    auto m = mock();
    m->lockTableReadable = false;
    Run r = run(m, {"lock", "--core", "1000,2500"});
    CHECK_EQ(r.code, 0);
    CHECK(!r.out.get("steps").at(0).get("verified").asBool());
    CHECK(hasWarningContaining(r, "unverified"));
}

// ---- dry-run -------------------------------------------------------------------------------

TEST(dry_run_never_writes) {
    auto m = mock();
    std::string f = writeTemp("dry", R"({"nvtune_apply":1,"power":{"percent":90},"offsets":{"mem_mhz":500},
        "lock":{"min_mhz":1000,"max_mhz":2800},"curve":{"points":[{"voltage_uv":850000,"offset_khz":15000}]}})");
    std::vector<std::vector<std::string>> cmds = {
        {"--dry-run", "power", "--percent", "90"},
        {"offset", "--core", "100", "--mem", "1000", "--dry-run"},
        {"--dry-run", "lock", "--core", "1000,2800"},
        {"--dry-run", "lock", "--release"},
        {"--dry-run", "curve", "set", "--point", "850000=15000"},
        {"--dry-run", "curve", "reset"},
        {"--dry-run", "reset-stock", "--power-percent", "100"},
        {"--dry-run", "apply", f},
    };
    for (const auto& c : cmds) {
        Run r = run(m, c);
        CHECK_EQ(r.code, 0);
        CHECK(r.out.get("dry_run").asBool());
        CHECK_EQ(r.out.get("writes_performed").asInt(), 0);
        CHECK(r.out.get("steps").size() >= 1);
        CHECK_EQ(r.out.get("steps").at(0).get("status").asString(), std::string("planned"));
    }
    CHECK_EQ(m->writeCount, 0);
}

TEST(dry_run_still_validates) {
    auto m = mock();
    CHECK_EQ(run(m, {"--dry-run", "power", "--percent", "200"}).code, 4);
    CHECK_EQ(m->writeCount, 0);
}

// ---- privileges and device selection -----------------------------------------------------

TEST(writes_refused_without_elevation) {
    auto m = mock();
    m->elevated = false;
    Run r = run(m, {"power", "--percent", "90"});
    CHECK_EQ(r.code, 3);
    CHECK_EQ(errorKind(r), std::string("permission"));
    CHECK_EQ(m->writeCount, 0);
    CHECK_EQ(run(m, {"--dry-run", "power", "--percent", "90"}).code, 0);  // dry-run needs no elevation
    CHECK_EQ(run(m, {"status"}).code, 0);
}

TEST(multi_gpu_requires_explicit_selection) {
    auto m = mock();
    DeviceInfo other = m->devices[0];
    other.index = 1;
    other.name = "Other";
    other.pciDeviceId = 0x24DD10DE;
    other.busId = "00000000:02:00.0";
    m->devices.push_back(other);
    Run r = run(m, {"status"});
    CHECK_EQ(r.code, 8);
    CHECK_EQ(errorKind(r), std::string("device"));
    r = run(m, {"--gpu", "0", "status"});
    CHECK_EQ(r.code, 0);
    r = run(m, {"--gpu", "01:00.0", "power", "--percent", "90"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(m->selected, 0);
    // A non-5090 device is refused unless explicitly allowed.
    CHECK_EQ(run(m, {"--gpu", "1", "status"}).code, 8);
    CHECK_EQ(run(m, {"--gpu", "1", "--allow-unsupported-device", "status"}).code, 0);
    CHECK_EQ(run(m, {"--gpu", "9", "status"}).code, 8);
    CHECK_EQ(run(m, {"list"}).code, 0);
}

TEST(single_non_target_gpu_refused) {
    auto m = mock();
    m->devices[0].pciDeviceId = 0x24DD10DE;
    CHECK_EQ(run(m, {"status"}).code, 8);
    CHECK_EQ(run(m, {"power", "--percent", "90"}).code, 8);
    CHECK_EQ(m->writeCount, 0);
}

// ---- reset-stock ---------------------------------------------------------------------------

TEST(reset_stock_restores_everything) {
    auto m = mock();
    m->power.currentMw = 450000;
    off(*m, 0, 0) = 200;
    off(*m, 1, 0) = 4000;
    off(*m, 0, 2) = 100;  // non-P0 offset must be cleared too
    m->lockMin = 1000;
    m->lockMax = 2500;
    for (int i = 20; i < 40; ++i) m->points[static_cast<size_t>(i)].offsetKhz = 30000;
    Run r = run(m, {"reset-stock", "--power-percent", "100"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(m->power.currentMw, 575000u);
    CHECK_EQ(off(*m, 0, 0), 0);
    CHECK_EQ(off(*m, 1, 0), 0);
    CHECK_EQ(off(*m, 0, 2), 0);
    CHECK(!m->lockMax.has_value());
    CHECK(!m->lockMin.has_value());
    CHECK(allCurveZero(*m));
    // Lock release is the last step.
    const Json& steps = r.out.get("steps");
    CHECK_EQ(steps.at(steps.size() - 1).get("name").asString(), std::string("lock_release"));
}

TEST(curve_reset_zeroes_all_editable_points) {
    auto m = mock();
    for (int i = 0; i < 127; ++i) m->points[static_cast<size_t>(i)].offsetKhz = -20000;
    Run r = run(m, {"curve", "reset"});
    CHECK_EQ(r.code, 0);
    CHECK(allCurveZero(*m));
}

// ---- apply file format ------------------------------------------------------------------------

TEST(apply_file_strict_parsing) {
    auto m = mock();
    CHECK_EQ(run(m, {"apply", writeTemp("nover", R"({"power":{"percent":90}})")}).code, 2);
    CHECK_EQ(run(m, {"apply", writeTemp("typo", R"({"nvtune_apply":1,"powr":{"percent":90}})")}).code, 2);
    CHECK_EQ(run(m, {"apply", writeTemp("both", R"({"nvtune_apply":1,"power":{"percent":90,"mw":500000}})")}).code, 2);
    CHECK_EQ(run(m, {"apply", writeTemp("pt", R"({"nvtune_apply":1,"curve":{"points":[{"index":1,"voltage_uv":500000,"offset_khz":0}]}})")}).code, 2);
    CHECK_EQ(run(m, {"apply", writeTemp("frac", R"({"nvtune_apply":1,"offsets":{"core_mhz":10.5}})")}).code, 2);
    CHECK_EQ(run(m, {"apply", writeTemp("bad", "{not json")}).code, 2);
    CHECK_EQ(run(m, {"apply", "Z:/does/not/exist.json"}).code, 2);
    CHECK_EQ(m->writeCount, 0);
}

TEST(apply_file_full_example) {
    auto m = mock();
    std::string f = writeTemp("full", R"({
        "nvtune_apply": 1,
        "comment": "UV profile",
        "power": {"mw": 500000},
        "offsets": {"mem_nvml_mhz": 2000, "pstate": 0},
        "lock": "release",
        "curve": {"reset_others": true, "points": [
            {"voltage_uv": 850000, "offset_khz": 15000},
            {"index": 81, "offset_khz": 15000}
        ]}
    })");
    m->points[5].offsetKhz = 7000;  // reset_others must clear this
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(m->power.currentMw, 500000u);
    CHECK_EQ(off(*m, 1, 0), 2000);
    CHECK_EQ(pointOffset(*m, 80), 15000);
    CHECK_EQ(pointOffset(*m, 81), 15000);
    CHECK_EQ(pointOffset(*m, 5), 0);
    // Multi-step plans end with a cross-check of every step.
    const Json& fc = r.out.get("final_check");
    CHECK_EQ(fc.size(), r.out.get("steps").size());
    for (size_t i = 0; i < fc.size(); ++i) CHECK_EQ(fc.at(i).get("status").asString(), std::string("ok"));
}

TEST(apply_file_ranges) {
    auto m = mock();
    std::string f = writeTemp("ranges", R"({"nvtune_apply":1,"curve":{"ranges":[
        {"from_uv":800000,"to_uv":850000,"offset_khz":100000}]}})");
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(pointOffset(*m, 70), 100000);
    CHECK_EQ(pointOffset(*m, 80), 100000);
    CHECK_EQ(pointOffset(*m, 81), 77500);
    CHECK_EQ(r.out.get("curve_auto_raised").size(), 4u);

    auto m2 = mock();
    CHECK_EQ(run(m2, {"apply", writeTemp("ranges_noraise", R"({"nvtune_apply":1,"curve":{"raise_above":false,"ranges":[
        {"from_uv":800000,"to_uv":850000,"offset_khz":100000}]}})")}).code, 4);
    CHECK_EQ(run(m2, {"apply", writeTemp("raise_only", R"({"nvtune_apply":1,"curve":{"raise_above":true,"points":[
        {"index":1,"offset_khz":0}]}})")}).code, 2);
    CHECK_EQ(run(m2, {"apply", writeTemp("range_missing", R"({"nvtune_apply":1,"curve":{"ranges":[
        {"from_uv":800000,"offset_khz":100000}]}})")}).code, 2);
    CHECK_EQ(run(m2, {"apply", writeTemp("range_reversed", R"({"nvtune_apply":1,"curve":{"ranges":[
        {"from_uv":850000,"to_uv":800000,"offset_khz":100000}]}})")}).code, 2);
    CHECK_EQ(m2->writeCount, 0);
}

// ---- global offset vs per-point offsets (feedback_01) -------------------------------------

TEST(stacking_verdict_global_is_per_point_with_quantization) {
    auto m = mock();
    m->globalModel = MockBackend::GlobalModel::PerPoint;
    m->quantize15 = true;
    CHECK_EQ(run(m, {"offset", "--core", "850"}).code, 0);
    CHECK_EQ(pointOffset(*m, 0), 850000);
    Run r = run(m, {"curve", "get"});
    CHECK_EQ(r.code, 0);
    const Json& st = r.out.get("analysis").get("stacking");
    CHECK_EQ(st.get("verdict").asString(), std::string("global_is_per_point"));
    CHECK(st.get("residual_khz_min").asInt() < 0);  // quantization is visible ...
    CHECK(st.get("residual_khz_min").asInt() > -15000);  // ... but within one bin
    CHECK_EQ(st.get("points_offset_equals_global").asInt(), 127);

    // Additive model with the same quantization is still recognised.
    auto a = mock();
    a->quantize15 = true;
    off(*a, 0, 0) = 100;
    r = run(a, {"curve", "get"});
    CHECK_EQ(r.out.get("analysis").get("stacking").get("verdict").asString(), std::string("additive"));
}

TEST(core_offset_and_curve_in_one_request_rejected) {
    auto m = mock();
    std::string f = writeTemp("core_and_curve", R"({"nvtune_apply":1,"offsets":{"core_mhz":100},
        "curve":{"points":[{"index":80,"offset_khz":15000}]}})");
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 4);
    CHECK(r.out.get("error").get("message").asString().find("same request") != std::string::npos);
    // Even a 0 core offset is refused next to non-zero curve edits.
    f = writeTemp("core0_and_curve", R"({"nvtune_apply":1,"offsets":{"core_mhz":0},
        "curve":{"points":[{"index":80,"offset_khz":15000}]}})");
    CHECK_EQ(run(m, {"apply", f}).code, 4);
    // Memory offset next to curve edits is fine.
    f = writeTemp("mem_and_curve", R"({"nvtune_apply":1,"offsets":{"mem_mhz":500},
        "curve":{"points":[{"index":80,"offset_khz":15000}]}})");
    CHECK_EQ(run(m, {"apply", f}).code, 0);
}

TEST(mem_offset_keeps_curve_when_driver_rewrites_it) {
    // 0.4.0 on the target: power + lock + 127-point curve + offsets.mem_mhz in
    // one apply ended in exit 5, the memory write had reset every point.
    auto m = mock();
    m->globalModel = MockBackend::GlobalModel::PerPoint;
    m->memOffsetRewritesCurve = true;
    std::string f = writeTemp("mem_curve_rewrite", R"({"nvtune_apply":1,"power":{"percent":90},
        "lock":{"min_mhz":180,"max_mhz":2722},
        "curve":{"reset_others":true,"points":[{"index":40,"offset_khz":15000},{"index":80,"offset_khz":15000}]},
        "offsets":{"mem_mhz":0}})");
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(m->points[40].offsetKhz, 15000);
    CHECK_EQ(m->points[80].offsetKhz, 15000);
    const Json& mem = r.out.get("steps").at(3);
    CHECK_EQ(mem.get("name").asString(), std::string("offset_mem_p0"));
    CHECK_EQ(mem.get("readback").get("curve_points_restored").asInt(), 2);
    // A memory offset on its own keeps a curve set earlier.
    CHECK_EQ(run(m, {"offset", "--mem", "100"}).code, 0);
    CHECK_EQ(m->points[80].offsetKhz, 15000);
    CHECK_EQ(off(*m, 1, 0), 200);
    // A later failure rolls everything back, the curve to its state before the apply.
    m->failSetLock = true;
    std::string f2 = writeTemp("mem_curve_rewrite2", R"({"nvtune_apply":1,
        "curve":{"points":[{"index":60,"offset_khz":15000}]},
        "offsets":{"mem_mhz":500}, "lock":"release"})");
    Run r2 = run(m, {"apply", f2});
    CHECK_EQ(r2.code, 7);
    CHECK(r2.out.get("error").get("detail").get("rollback").get("ok").asBool());
    CHECK_EQ(m->points[60].offsetKhz, 0);
    CHECK_EQ(m->points[80].offsetKhz, 15000);
    CHECK_EQ(off(*m, 1, 0), 200);
}

TEST(reset_stock_with_global_stored_per_point) {
    auto m = mock();
    m->globalModel = MockBackend::GlobalModel::PerPoint;
    CHECK_EQ(run(m, {"offset", "--core", "850"}).code, 0);
    m->lockMax = 2950;
    Run r = run(m, {"reset-stock", "--power-default"});
    CHECK_EQ(r.code, 0);
    CHECK(allCurveZero(*m));
    CHECK_EQ(off(*m, 0, 0), 0);
    CHECK(!m->lockMax.has_value());
}

TEST(final_check_catches_cross_step_interference) {
    auto m = mock();
    // A (hypothetical) driver where releasing the lock also drops the power limit.
    int fired = 0;
    m->onWrite = [&fired](MockBackend& b, const std::string& w) {
        if (w == "lock reset" && fired++ == 0) b.power.currentMw = 450000;
    };
    m->lockMax = 2800;
    std::string f = writeTemp("interfere", R"({"nvtune_apply":1,"power":{"percent":95},"lock":"release"})");
    Run r = run(m, {"apply", f});
    CHECK_EQ(r.code, 5);
    const Json& d = r.out.get("error").get("detail");
    CHECK_EQ(d.get("failed_step").asString(), std::string("power"));
    CHECK(d.has("final_check"));
    CHECK(d.get("rollback").get("ok").asBool());
    CHECK_EQ(m->power.currentMw, 575000u);
    CHECK_EQ(m->lockMax.value_or(0), 2800u);
}

// ---- voltage-range writes ----------------------------------------------------------------

TEST(curve_range_write_raises_points_above) {
    auto m = mock();
    // 800000..850000 uV = indices 70..80; base step 22.5 MHz per point.
    Run r = run(m, {"curve", "set", "--from-uv", "800000", "--to-uv", "850000", "--offset-khz", "100000"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(pointOffset(*m, 69), 0);
    CHECK_EQ(pointOffset(*m, 70), 100000);
    CHECK_EQ(pointOffset(*m, 80), 100000);
    // Raised to the range top (2410 MHz): 81 -> +77.5, 84 -> +10, 85 already above.
    CHECK_EQ(pointOffset(*m, 81), 77500);
    CHECK_EQ(pointOffset(*m, 82), 55000);
    CHECK_EQ(pointOffset(*m, 83), 32500);
    CHECK_EQ(pointOffset(*m, 84), 10000);
    CHECK_EQ(pointOffset(*m, 85), 0);
    CHECK_EQ(r.out.get("curve_auto_raised").size(), 4u);
    CHECK_EQ(m->writeCount, 1);
    CHECK(hasWarningContaining(r, "raised"));
    CHECK(run(m, {"curve", "get"}).out.get("analysis").get("monotonic").asBool());

    // Dry run shows the same plan without writing.
    auto d = mock();
    r = run(d, {"--dry-run", "curve", "set", "--from-uv", "800000", "--to-uv", "850000", "--offset-khz", "100000"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out.get("curve_auto_raised").size(), 4u);
    CHECK_EQ(d->writeCount, 0);
}

TEST(curve_range_write_checks) {
    auto m = mock();
    auto set = [&](std::vector<std::string> extra) {
        std::vector<std::string> a{"curve", "set"};
        a.insert(a.end(), extra.begin(), extra.end());
        return run(m, a).code;
    };
    // Without the fix-up the same request is non-monotonic.
    CHECK_EQ(set({"--from-uv", "800000", "--to-uv", "850000", "--offset-khz", "100000", "--no-raise-above"}), 4);
    CHECK_EQ(set({"--from-uv", "800000", "--to-uv", "850000", "--offset-khz", "1500000"}), 4);  // out of range
    CHECK_EQ(set({"--from-uv", "300000", "--to-uv", "400000", "--offset-khz", "0"}), 4);        // no points
    CHECK_EQ(set({"--from-uv", "800000", "--to-uv", "850000", "--offset-khz", "0", "--index", "75=0"}), 4);  // overlap
    CHECK_EQ(set({"--from-uv", "800000", "--offset-khz", "0"}), 2);                              // incomplete
    CHECK_EQ(set({"--from-uv", "850000", "--to-uv", "800000", "--offset-khz", "0"}), 2);         // reversed
    CHECK_EQ(set({"--point", "850000=0", "--no-raise-above"}), 2);                               // flag needs a range
    // A raise that would exceed the per-point range is refused, not truncated.
    m->points[81].baseKhz = 1000000;  // artificial dip right above the range
    CHECK_EQ(set({"--from-uv", "800000", "--to-uv", "850000", "--offset-khz", "100000"}), 4);
    CHECK_EQ(m->writeCount, 0);
}

// Target-like mock: global stored per point, 15 MHz grid, effective offset
// capped at +1000 MHz while the control block keeps what was written
// (feedback_02).
static std::shared_ptr<MockBackend> mock617() {
    auto m = mock();
    m->globalModel = MockBackend::GlobalModel::PerPoint;
    m->quantize15 = true;
    m->effectiveOffsetCapKhz = 1000000;
    return m;
}

TEST(curve_write_stored_but_not_applied_rolls_back) {
    auto m = mock617();
    m->points[5].offsetKhz = 20000;  // pre-existing state that must survive
    const std::vector<std::string> req{"--point-range-khz", "-1000000,3000000", "curve", "set",
                                       "--index",           "0=1500000",        "--allow-nonmonotonic"};
    std::vector<std::string> dry{"--dry-run"};
    dry.insert(dry.end(), req.begin(), req.end());
    Run d = run(m, dry);
    CHECK_EQ(d.code, 0);
    CHECK(hasWarningContaining(d, "NVML core offset range"));

    Run r = run(m, req);
    CHECK_EQ(r.code, 5);
    CHECK_EQ(errorKind(r), std::string("readback_mismatch"));
    CHECK(r.out.get("error").get("message").asString().find("do not run at base + offset") != std::string::npos);
    const Json& d2 = r.out.get("error").get("detail");
    CHECK(d2.get("rollback").get("ok").asBool());
    const Json& cp = d2.get("steps").at(0).get("readback").get("clamped_points");
    CHECK_EQ(cp.size(), 1u);
    CHECK_EQ(cp.at(0).get("index").asInt(), 0);
    CHECK_EQ(cp.at(0).get("offset_khz").asInt(), 1500000);
    // base 510 MHz + 1000 MHz = 1510 MHz, floored to the grid: 1507 MHz.
    CHECK_EQ(cp.at(0).get("effective_offset_khz").asInt(), 997000);
    CHECK_EQ(pointOffset(*m, 0), 0);
    CHECK_EQ(pointOffset(*m, 5), 20000);
    CHECK_EQ(m->writeCount, 2);  // the write and its undo

    // Exactly at the cap the point runs at base + offset (within one bin).
    r = run(m, {"curve", "set", "--index", "0=1000000", "--allow-nonmonotonic"});
    CHECK_EQ(r.code, 0);
    CHECK(r.out.get("steps").at(0).get("readback").asString().find("run at base + offset") != std::string::npos);
    CHECK_EQ(run(m, {"curve", "reset"}).code, 0);

    // A normal range write on the quantized curve passes the effective check.
    r = run(m, {"curve", "set", "--from-uv", "800000", "--to-uv", "850000", "--offset-khz", "100000"});
    CHECK_EQ(r.code, 0);

    // Stacking driver: freq = base + point + global is accepted too.
    auto s = mock();
    off(*s, 0, 0) = 100;
    CHECK_EQ(run(s, {"curve", "set", "--index", "80=15000"}).code, 0);
}

TEST(stacking_reports_clamped_points_and_stale_global) {
    auto m = mock617();
    CHECK_EQ(run(m, {"offset", "--core", "100"}).code, 0);
    CHECK_EQ(pointOffset(*m, 50), 100000);
    CHECK_EQ(run(m, {"curve", "reset"}).code, 0);
    CHECK_EQ(off(*m, 0, 0), 100);  // NVML still reads the last global write

    Run r = run(m, {"curve", "get"});
    const Json* st = &r.out.get("analysis").get("stacking");
    CHECK_EQ(st->get("verdict").asString(), std::string("point_only"));
    CHECK(!st->get("global_reading_matches_points").asBool());
    CHECK(st->get("interpretation").asString().find("last value written") != std::string::npos);
    CHECK_EQ(st->get("points_clamped").asInt(), 0);

    // Global written while a point holds more than the cap: the verdict is
    // judged on the unclamped points, the clamped one is listed separately.
    CHECK_EQ(run(m, {"offset", "--core", "850"}).code, 0);
    m->points[1].offsetKhz = 1500000;  // one point above the cap
    r = run(m, {"curve", "get"});
    st = &r.out.get("analysis").get("stacking");
    CHECK_EQ(st->get("points_clamped").asInt(), 1);
    CHECK_EQ(st->get("clamped_points").at(0).get("index").asInt(), 1);
    CHECK_EQ(st->get("verdict").asString(), std::string("point_only"));
    CHECK(r.out.get("points").at(1).get("clamped").asBool());

    m->points[1].offsetKhz = 850000;
    r = run(m, {"curve", "get"});
    CHECK_EQ(r.out.get("analysis").get("stacking").get("verdict").asString(), std::string("global_is_per_point"));

    m->points[1].offsetKhz = 1500000;
    Run s = run(m, {"status"});
    CHECK_EQ(s.out.get("curve").get("points_not_at_base_plus_offset").asInt(), 1);
    CHECK_EQ(s.out.get("curve").get("offset_khz_max").asInt(), 1500000);
    CHECK(s.out.get("offsets").has("core_note"));
}

// ---- hashes and VBIOS -------------------------------------------------------------------------

TEST(sha_known_vectors) {
    const uint8_t abc[] = {'a', 'b', 'c'};
    CHECK_EQ(toHex(sha256(abc, 3)), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(toHex(sha384(abc, 3)),
             std::string("cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
                         "8086072ba1e7cc2358baeca134c825a7"));
    CHECK_EQ(toHex(sha256(nullptr, 0)),
             std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    // Two-block padding paths.
    std::string m448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK_EQ(toHex(sha256(reinterpret_cast<const uint8_t*>(m448.data()), m448.size())),
             std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    std::string m896 =
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrst"
        "nopqrstu";
    CHECK_EQ(toHex(sha384(reinterpret_cast<const uint8_t*>(m896.data()), m896.size())),
             std::string("09330c33f71147e83d192fc782cd1b4753111b173b3b05d22fa08086e3b0f712"
                         "fcc7c71a557e2db966c3e9fa91746039"));
}

template <typename F>
static bool throwsFormat(F f) {
    try {
        f();
    } catch (const VbiosFormatError&) {
        return true;
    }
    return false;
}

TEST(vbios_synthetic_parses_and_is_valid) {
    using O = SyntheticVbiosOffsets;
    for (int layout = 0; layout < 2; ++layout) {
        SyntheticVbiosOptions o;
        o.layout = layout;
        o.dramDescriptorNotebook = layout == 1;
        Bytes b = buildSyntheticVbios(o);
        VbiosLayout l = parseGb20x(b);
        CHECK_EQ(l.legacy.end, O::kLegacyEnd);
        CHECK_EQ(l.efi.end, O::kEfiEnd);
        CHECK_EQ(l.meta.header, O::kMetaPcir);
        CHECK_EQ(l.ext.end, O::kExtEnd);
        CHECK_EQ(l.objects.size(), size_t(3));
        CHECK_EQ(l.clockTable, O::kClockTable);
        CHECK_EQ(l.gpc().minMhz, -1000);
        CHECK_EQ(l.gpc().maxMhz, 1000);
        CHECK_EQ(l.clockRanges[2].domain, std::string("DRAM"));
        CHECK_EQ(l.clockRanges[2].maxMhz, 3000);
        CHECK(checkIntegrity(b, l).valid());
    }
}

TEST(vbios_chain_found_inside_larger_blob) {
    Bytes chain = buildSyntheticVbios();
    Bytes blob(0x800, 0xFF);
    blob.insert(blob.end(), chain.begin(), chain.end());
    blob.resize(blob.size() + 0x3000, 0xFF);
    auto r = findImageChain(blob, 0x2B85);
    CHECK_EQ(r.first, size_t(0x800));
    CHECK_EQ(r.second, size_t(0x800) + chain.size());
    CHECK(throwsFormat([&] { findImageChain(blob, 0x2B84); }));
    Json j = analyzeVbios(blob, 0x2B85);
    CHECK(j.get("parsed").asBool());
    CHECK_EQ(j.get("gpc_offset_range").get("max_mhz").asInt(), 1000);
    CHECK(j.get("integrity").get("valid").asBool());
    CHECK_EQ(j.get("chain").get("trailing_bytes").asInt(), 0x3000);
    // Two legacy images (a two-bank dump) are refused.
    Bytes two = chain;
    two.insert(two.end(), chain.begin(), chain.end());
    CHECK(throwsFormat([&] { findImageChain(two, 0); }));
}

TEST(vbios_integrity_detects_corruption) {
    using O = SyntheticVbiosOffsets;
    Bytes b = buildSyntheticVbios();
    VbiosLayout l = parseGb20x(b);
    Bytes c = b;
    c[O::kClockTable + 13 + 5] ^= 1;  // GPC max without rehash
    IntegrityReport r = checkIntegrity(c, l);
    CHECK(!r.valid());
    CHECK_EQ(r.badObjectIds.size(), size_t(1));
    CHECK_EQ(r.badObjectIds[0], 3u);
    CHECK(!r.imageChecksumsOk);
    Bytes d = b;
    d[O::kDirectory + 16 + 12] ^= 1;  // stored hash of object 0xFB
    r = checkIntegrity(d, l);
    CHECK(!r.directoryDigestOk);
    // The patcher refuses a source that fails integrity.
    CHECK(throwsFormat([&] { patchGpcRange(c, -1000, 2000); }));
}

TEST(vbios_patch_gpc_range_repairs_and_verifies) {
    using O = SyntheticVbiosOffsets;
    Bytes b = buildSyntheticVbios();
    GpcPatchResult p = patchGpcRange(b, -1000, 2000);
    CHECK_EQ(p.oldMaxMhz, 1000);
    CHECK_EQ(p.newMaxMhz, 2000);
    VbiosLayout l = parseGb20x(p.image);
    CHECK(checkIntegrity(p.image, l).valid());
    CHECK_EQ(l.gpc().maxMhz, 2000);
    CHECK_EQ(l.gpc().minMhz, -1000);
    CHECK_EQ(l.clockRanges[2].maxMhz, 3000);
    CHECK_EQ(p.image.size(), b.size());
    // Changed bytes: the s16 max (min unchanged), the object 3 hash, the
    // directory digest and the extended-data checksum byte - nothing else.
    for (size_t at : p.changedOffsets) {
        const bool ok = (at >= O::kClockTable + 13 + 3 && at < O::kClockTable + 13 + 7) ||
                        (at >= O::kDirectory + 16 + 2 * 60 + 12 && at < O::kDirectory + 16 + 2 * 60 + 60) ||
                        (at >= O::kEfiEnd + 0x209 && at < O::kEfiEnd + 0x209 + 48) || at == O::kExtEnd - 1 ||
                        at == O::kMetaEnd - 1;
        CHECK(ok);
    }
    CHECK(p.repairs.items().size() >= 3);
    // Range rules.
    CHECK(throwsFormat([&] { patchGpcRange(b, 100, 2000); }));
    CHECK(throwsFormat([&] { patchGpcRange(b, -1000, 40000); }));
    // Re-patching the patched image back gives the original bytes.
    GpcPatchResult back = patchGpcRange(p.image, -1000, 1000);
    CHECK(back.image == b);
}

TEST(vbios_unknown_layouts_refused) {
    using O = SyntheticVbiosOffsets;
    Bytes b = buildSyntheticVbios();
    Bytes c = b;
    c[O::kClockTable] = 0x40;  // table version
    CHECK(throwsFormat([&] { parseGb20x(c); }));
    c = b;
    c[O::kClockTable + 13 + 1] = 9;  // domain index pair
    CHECK(throwsFormat([&] { parseGb20x(c); }));
    c = b;
    c.push_back(0);  // bytes after the chain
    CHECK(throwsFormat([&] { parseGb20x(c); }));
    c = b;
    c[0x200 + 12 + 6 + 1] = 1;  // token 'C' version
    CHECK(throwsFormat([&] { parseGb20x(c); }));
    Json j = analyzeVbios(Bytes(4096, 0), 0x2B85);
    CHECK(!j.get("parsed").asBool());
    CHECK(j.has("parse_error"));
}

// ---- VBIOS override (mock backend + in-memory registry host) ----------------------------------

static Run runO(const std::shared_ptr<MockBackend>& m, const std::shared_ptr<MockOverrideHost>& h,
                std::vector<std::string> args, int* backendCalls = nullptr) {
    AppResult r = runApp(
        args,
        [m, backendCalls](bool) -> std::shared_ptr<IGpuBackend> {
            if (backendCalls) ++*backendCalls;
            return m;
        },
        [h](bool) -> std::shared_ptr<IOverrideHost> { return h; });
    CHECK(r.output.find('\n') == std::string::npos);
    Run x{r.exitCode, Json::parse(r.output), r.output};
    CHECK_EQ(x.out.get("ok").asBool(), r.exitCode == 0);
    return x;
}

static std::shared_ptr<MockOverrideHost> host() { return std::make_shared<MockOverrideHost>(); }

static bool hostWrote(const MockOverrideHost& h) {
    for (const auto& l : h.log)
        if (l.rfind("set ", 0) == 0 || l.rfind("delete ", 0) == 0) return true;
    return false;
}

static bool hasValue(MockOverrideHost& h, const std::string& name) { return h.key(0).count(name) > 0; }

// Windows restarts: the driver runs the stored "vbios" value when it accepts
// it (else the card's own image) and NVML reports that image's GPC range.
static void restartWindows(MockBackend& m, MockOverrideHost& h, bool driverAccepts = true) {
    h.restart();
    Bytes img = buildSyntheticVbios();
    auto it = h.key(0).find("vbios");
    if (it != h.key(0).end() && driverAccepts) img = it->second.data;
    m.vbiosImage = img;
    VbiosLayout l = parseGb20x(img);
    for (auto& kv : m.offsets)
        if (kv.first.first == static_cast<int>(ClockDomain::Core)) {
            kv.second.minMhz = l.gpc().minMhz;
            kv.second.maxMhz = l.gpc().maxMhz;
        }
}

TEST(iso_time_formatting) {
    CHECK_EQ(isoTimeUtc(0), std::string("1970-01-01T00:00:00Z"));
    CHECK_EQ(isoTimeUtc(1700000000), std::string("2023-11-14T22:13:20Z"));
    CHECK_EQ(isoTimeUtc(951782400), std::string("2000-02-29T00:00:00Z"));
}

TEST(override_dump_saves_image_and_reports_range) {
    auto m = mock();
    auto h = host();
    Run r = runO(m, h, {"override", "dump", "--out", "card.rom"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out.get("saved_to").asString(), std::string("card.rom"));
    CHECK(h->files.count("card.rom") == 1);
    CHECK(h->files["card.rom"] == m->vbiosImage);
    const Json& img = r.out.get("image");
    CHECK(img.get("parsed").asBool());
    CHECK_EQ(img.get("gpc_offset_range").get("min_mhz").asInt(), -1000);
    CHECK_EQ(img.get("gpc_offset_range").get("max_mhz").asInt(), 1000);
    CHECK(img.get("integrity").get("valid").asBool());
    CHECK(!img.get("possibly_cut_short").asBool());
    CHECK(!hostWrote(*h));
    CHECK_EQ(m->writeCount, 0);
    // Default file name; never overwrites.
    Run d = runO(m, h, {"override", "dump"});
    CHECK_EQ(d.code, 0);
    CHECK(d.out.get("saved_to").asString().rfind("C:\\ProgramData\\nvtune\\override\\dumps\\nvtune-vbios-", 0) == 0);
    CHECK_EQ(runO(m, h, {"override", "dump", "--out", "card.rom"}).code, 1);
    m->failReadVbios = true;
    CHECK_EQ(runO(m, h, {"override", "dump", "--out", "x.rom"}).code, 7);
}

TEST(override_status_reports_none) {
    auto m = mock();
    auto h = host();
    Run r = runO(m, h, {"override", "status"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out.get("state").asString(), std::string("none"));
    CHECK_EQ(r.out.get("registry").get("override_owner").asString(), std::string("none"));
    CHECK_EQ(r.out.get("nvml_core_offset_range_p0").get("max_mhz").asInt(), 1000);
    CHECK_EQ(r.out.get("running_image").get("gpc_offset_range").get("max_mhz").asInt(), 1000);
    CHECK(r.out.get("adapter").get("driver_key").asString().find("\\0000") != std::string::npos);
    CHECK(!hostWrote(*h));
}

TEST(override_set_dry_run_writes_nothing) {
    auto m = mock();
    auto h = host();
    h->elevated = false;  // a dry run needs no elevation
    Run r = runO(m, h, {"override", "set", "--core-max-mhz", "2000", "--dry-run"});
    CHECK_EQ(r.code, 0);
    CHECK(r.out.get("dry_run").asBool());
    CHECK_EQ(r.out.get("override_image").get("gpc_offset_range").get("max_mhz").asInt(), 2000);
    CHECK_EQ(r.out.get("override_image").get("gpc_offset_range").get("min_mhz").asInt(), -1000);
    CHECK(r.out.get("override_image").get("integrity").get("valid").asBool());
    CHECK_EQ(r.out.get("base_image").get("source").asString(), std::string("nvapi"));
    CHECK(!hostWrote(*h));
    CHECK(h->files.empty());
}

TEST(override_full_cycle_set_restart_verify_remove) {
    auto m = mock();
    auto h = host();
    Run s = runO(m, h, {"override", "set", "--core-max-mhz", "2000"});
    CHECK_EQ(s.code, 0);
    CHECK(s.out.get("restart_required").asBool());
    CHECK(hasValue(*h, "vbios"));
    CHECK(hasValue(*h, kMarkerValueName));
    CHECK_EQ(h->key(0)["vbios"].type, kRegBinary);
    CHECK_EQ(h->key(0)[kMarkerValueName].type, kRegSz);
    // Marker before vbios, nothing else written.
    std::vector<std::string> sets;
    for (const auto& l : h->log)
        if (l.rfind("set ", 0) == 0) sets.push_back(l);
    CHECK_EQ(sets.size(), size_t(2));
    CHECK_EQ(sets[0], std::string("set NvtuneVbiosOverride"));
    CHECK_EQ(sets[1], std::string("set vbios"));
    VbiosLayout l = parseGb20x(h->key(0)["vbios"].data);
    CHECK_EQ(l.gpc().maxMhz, 2000);
    CHECK(checkIntegrity(h->key(0)["vbios"].data, l).valid());
    // Backup files.
    const std::string dir = s.out.get("backup_dir").asString();
    for (const char* f : {"original.rom", "override.rom", "nvapi-image.bin", "restore.reg", "manifest.json"})
        CHECK(h->files.count(dir + "\\" + f) == 1);
    CHECK(h->files[dir + "\\original.rom"] == buildSyntheticVbios());
    CHECK_EQ(m->writeCount, 0);  // no GPU writes at all

    // Before the restart.
    CHECK_EQ(runO(m, h, {"override", "status"}).out.get("state").asString(), std::string("pending_restart"));
    Run v0 = runO(m, h, {"override", "verify"});
    CHECK_EQ(v0.code, 0);
    CHECK_EQ(v0.out.get("state").asString(), std::string("pending_restart"));
    CHECK(hasValue(*h, "vbios"));
    // A second set is refused while one is stored.
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "1500"}).code, 4);

    restartWindows(*m, *h);
    Run st = runO(m, h, {"override", "status"});
    CHECK_EQ(st.out.get("state").asString(), std::string("active"));
    CHECK_EQ(st.out.get("registry").get("override_owner").asString(), std::string("nvtune"));
    Run v = runO(m, h, {"override", "verify"});
    CHECK_EQ(v.code, 0);
    CHECK_EQ(v.out.get("state").asString(), std::string("active"));
    CHECK(v.out.get("checks").get("nvml_range_matches").asBool());
    CHECK(v.out.get("checks").get("running_image_matches_stored").asBool());
    CHECK(hasValue(*h, "vbios"));

    Run rm = runO(m, h, {"override", "remove", "--dry-run"});
    CHECK_EQ(rm.code, 0);
    CHECK(hasValue(*h, "vbios"));
    rm = runO(m, h, {"override", "remove"});
    CHECK_EQ(rm.code, 0);
    CHECK_EQ(rm.out.get("removed").items().size(), size_t(2));
    CHECK(rm.out.get("restart_required").asBool());
    CHECK(!hasValue(*h, "vbios"));
    CHECK(!hasValue(*h, kMarkerValueName));
    CHECK(hasValue(*h, "DriverVersion"));  // untouched
    restartWindows(*m, *h);
    CHECK_EQ(runO(m, h, {"override", "status"}).out.get("state").asString(), std::string("none"));
    CHECK_EQ(m->getClockOffset(ClockDomain::Core, 0).maxMhz, 1000);
}

TEST(override_set_with_min_range) {
    auto m = mock();
    auto h = host();
    Run s = runO(m, h, {"override", "set", "--core-max-mhz", "1500", "--core-min-mhz", "-1200"});
    CHECK_EQ(s.code, 0);
    VbiosLayout l = parseGb20x(h->key(0)["vbios"].data);
    CHECK_EQ(l.gpc().minMhz, -1200);
    CHECK_EQ(l.gpc().maxMhz, 1500);
    restartWindows(*m, *h);
    CHECK_EQ(runO(m, h, {"override", "verify"}).code, 0);
}

TEST(override_verify_rolls_back_when_driver_ignores_it) {
    auto m = mock();
    auto h = host();
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000"}).code, 0);
    restartWindows(*m, *h, false);
    CHECK_EQ(runO(m, h, {"override", "status"}).out.get("state").asString(), std::string("not_applied"));
    h->elevated = false;
    CHECK_EQ(runO(m, h, {"override", "verify"}).code, 3);
    CHECK(hasValue(*h, "vbios"));
    h->elevated = true;
    Run v = runO(m, h, {"override", "verify"});
    CHECK_EQ(v.code, 5);
    CHECK_EQ(errorKind(v), std::string("override_not_applied"));
    CHECK(!v.out.get("error").get("detail").get("checks").get("nvml_range_matches").asBool());
    CHECK(!hasValue(*h, "vbios"));
    CHECK(!hasValue(*h, kMarkerValueName));
}

TEST(override_verify_rolls_back_when_only_image_differs) {
    auto m = mock();
    auto h = host();
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000"}).code, 0);
    restartWindows(*m, *h);
    // Driver runs some other image with the same GPC range.
    SyntheticVbiosOptions o;
    o.gpcMaxMhz = 2000;
    o.dramMaxMhz = 2500;
    m->vbiosImage = buildSyntheticVbios(o);
    Run v = runO(m, h, {"override", "verify"});
    CHECK_EQ(v.code, 5);
    CHECK(v.out.get("error").get("detail").get("checks").get("nvml_range_matches").asBool());
    CHECK(!v.out.get("error").get("detail").get("checks").get("running_image_matches_stored").asBool());
    CHECK(!hasValue(*h, "vbios"));
}

TEST(override_verify_rollback_failure_is_exit_6) {
    auto m = mock();
    auto h = host();
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000"}).code, 0);
    restartWindows(*m, *h, false);
    h->failDeleteValue = true;
    Run v = runO(m, h, {"override", "verify"});
    CHECK_EQ(v.code, 6);
    CHECK_EQ(errorKind(v), std::string("rollback_failed"));
    CHECK(v.out.get("error").get("detail").has("restore"));
}

TEST(override_set_refusals_write_nothing) {
    auto expectRefused = [](std::function<void(MockBackend&, MockOverrideHost&)> setup,
                            std::vector<std::string> args, int code) {
        auto m = mock();
        auto h = host();
        setup(*m, *h);
        const auto before = h->key(0);
        Run r = runO(m, h, args);
        CHECK_EQ(r.code, code);
        CHECK(!hostWrote(*h));
        CHECK(h->files.empty());
        CHECK(h->key(0) == before);
    };
    const std::vector<std::string> set2000 = {"override", "set", "--core-max-mhz", "2000"};
    auto none = [](MockBackend&, MockOverrideHost&) {};
    expectRefused([](MockBackend&, MockOverrideHost& h) { h.key(0)["vbios"] = {kRegBinary, {1, 2, 3}}; }, set2000, 4);
    expectRefused([](MockBackend&, MockOverrideHost& h) { h.key(0)["romOverride00"] = {kRegBinary, {1}}; }, set2000, 4);
    expectRefused([](MockBackend&, MockOverrideHost& h) { h.key(0)["EnableGpuFirmware"] = {kRegDword, {0x11, 0, 0, 0}}; },
                  set2000, 4);
    expectRefused([](MockBackend& m, MockOverrideHost&) { m.devices[0].driverVersion = "621.01"; }, set2000, 8);
    expectRefused([](MockBackend& m, MockOverrideHost&) { m.devices[0].vbios = "98.02.2E.00.B2"; }, set2000, 8);
    expectRefused([](MockBackend& m, MockOverrideHost&) { m.devices[0].pciSubsystemId = 0x205710DE; }, set2000, 8);
    expectRefused([](MockBackend&, MockOverrideHost& h) { h.elevated = false; }, set2000, 3);
    expectRefused(none, {"override", "set", "--core-max-mhz", "2001"}, 4);
    expectRefused(none, {"override", "set", "--core-max-mhz", "-5"}, 4);
    expectRefused(none, {"override", "set", "--core-max-mhz", "2000", "--core-min-mhz", "10"}, 4);
    expectRefused(none, {"override", "set", "--core-max-mhz", "2000", "--core-min-mhz", "-2001"}, 4);
    expectRefused(none, {"override", "set"}, 2);
    expectRefused(none, {"override", "set", "--core-max-mhz", "1000"}, 4);  // already the range
    // NVML range differs from the image's (restart pending / unknown table).
    expectRefused([](MockBackend& m, MockOverrideHost&) { m.offsets[{0, 0}].maxMhz = 1200; }, set2000, 4);
    // Running image fails its own integrity check.
    expectRefused([](MockBackend& m, MockOverrideHost&) { m.vbiosImage[SyntheticVbiosOffsets::kClockTable + 20] ^= 1; },
                  set2000, 4);
    // Running image is not a GB20x layout nvtune knows.
    expectRefused([](MockBackend& m, MockOverrideHost&) { m.vbiosImage[SyntheticVbiosOffsets::kClockTable] = 0x40; },
                  set2000, 4);
    expectRefused([](MockBackend& m, MockOverrideHost&) { m.failReadVbios = true; }, set2000, 7);
    // The adapter cannot be found in SetupAPI.
    expectRefused([](MockBackend&, MockOverrideHost& h) { h.adapters[0].busNumber = 7; }, set2000, 8);
}

TEST(override_set_write_failure_rolls_back) {
    auto m = mock();
    auto h = host();
    h->failSetValue = true;
    h->failSetValueName = "vbios";
    Run r = runO(m, h, {"override", "set", "--core-max-mhz", "2000"});
    CHECK_EQ(r.code, 5);
    CHECK_EQ(errorKind(r), std::string("registry_write_failed"));
    CHECK(!hasValue(*h, "vbios"));
    CHECK(!hasValue(*h, kMarkerValueName));
}

TEST(override_set_readback_mismatch_rolls_back) {
    auto m = mock();
    auto h = host();
    h->corruptBinaryOnWrite = true;
    Run r = runO(m, h, {"override", "set", "--core-max-mhz", "2000"});
    CHECK_EQ(r.code, 5);
    CHECK_EQ(errorKind(r), std::string("readback_mismatch"));
    CHECK(!r.out.get("error").get("detail").get("vbios_matches").asBool());
    CHECK(!hasValue(*h, "vbios"));
    CHECK(!hasValue(*h, kMarkerValueName));
}

TEST(override_set_backup_failure_writes_no_registry) {
    auto m = mock();
    auto h = host();
    h->failWriteFile = true;
    Run r = runO(m, h, {"override", "set", "--core-max-mhz", "2000"});
    CHECK_EQ(r.code, 1);
    CHECK_EQ(errorKind(r), std::string("backup"));
    CHECK(!hostWrote(*h));
}

TEST(override_remove_offline_needs_no_driver) {
    auto m = mock();
    auto h = host();
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000"}).code, 0);
    restartWindows(*m, *h);
    h->adapters[0].present = false;  // e.g. the device failed to start
    int calls = 0;
    Run st = runO(m, h, {"override", "status", "--offline"}, &calls);
    CHECK_EQ(st.code, 0);
    CHECK_EQ(st.out.get("state").asString(), std::string("stored"));
    Run r = runO(m, h, {"override", "remove", "--offline"}, &calls);
    CHECK_EQ(r.code, 0);
    CHECK_EQ(calls, 0);  // never created a GPU backend
    CHECK_EQ(r.out.get("backend").asString(), std::string("none"));
    CHECK(!hasValue(*h, "vbios"));
    CHECK(!hasValue(*h, kMarkerValueName));
    // Idempotent.
    Run again = runO(m, h, {"override", "remove", "--offline"});
    CHECK_EQ(again.code, 0);
    CHECK(again.out.get("removed").items().empty());
    CHECK_EQ(runO(m, h, {"override", "remove", "--offline", "--gpu", "0"}).code, 2);
}

TEST(override_remove_offline_selects_by_instance) {
    auto m = mock();
    auto h = host();
    DisplayAdapter second = h->adapters[0];
    second.instanceId = "PCI\\VEN_10DE&DEV_2B85&SUBSYS_176119DA&REV_A1\\4&OTHER&0&0010";
    second.driverKey = "{4d36e968-e325-11ce-bfc1-08002be10318}\\0002";
    second.busNumber = 2;
    h->adapters.push_back(second);
    CHECK_EQ(runO(m, h, {"override", "remove", "--offline"}).code, 8);
    Run r = runO(m, h, {"override", "remove", "--offline", "--instance", second.instanceId});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out.get("adapter").get("instance_id").asString(), second.instanceId);
}

TEST(override_remove_refuses_values_it_did_not_write) {
    auto m = mock();
    auto h = host();
    h->key(0)["vbios"] = {kRegBinary, {1, 2, 3}};
    Run r = runO(m, h, {"override", "remove"});
    CHECK_EQ(r.code, 4);
    CHECK(hasValue(*h, "vbios"));
    CHECK_EQ(runO(m, h, {"override", "status"}).out.get("state").asString(), std::string("foreign_override"));

    auto h2 = host();
    CHECK_EQ(runO(m, h2, {"override", "set", "--core-max-mhz", "2000"}).code, 0);
    h2->key(0)["vbios"].data[100] ^= 1;  // another tool rewrote it
    Run r2 = runO(m, h2, {"override", "remove", "--offline"});
    CHECK_EQ(r2.code, 4);
    CHECK(hasValue(*h2, "vbios"));
    CHECK(hasValue(*h2, kMarkerValueName));
    CHECK_EQ(runO(m, h2, {"override", "verify"}).code, 4);
}

TEST(override_remove_cleans_marker_left_alone) {
    auto m = mock();
    auto h = host();
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000"}).code, 0);
    h->key(0).erase("vbios");  // interrupted between the two deletes
    CHECK_EQ(runO(m, h, {"override", "status"}).out.get("state").asString(), std::string("incomplete"));
    Run r = runO(m, h, {"override", "remove"});
    CHECK_EQ(r.code, 0);
    CHECK(!r.out.get("restart_required").asBool());
    CHECK(!hasValue(*h, kMarkerValueName));
}

// The driver's copy that NvAPI returns can end inside the last image (5090 /
// 617.42: 458,240 of 875,520 bytes). It identifies the image, but the
// override must be the whole chain, so set needs --rom.
static void partialReadoutCase(size_t cut, bool fillBuffer) {
    auto m = mock();
    auto h = host();
    const Bytes chain = buildSyntheticVbios();
    Bytes blob;
    size_t at = 0;
    if (fillBuffer) {
        at = kVbiosReadBufferSize - cut;
        blob.assign(kVbiosReadBufferSize, 0xFF);
        std::copy(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(cut),
                  blob.begin() + static_cast<std::ptrdiff_t>(at));
    } else {
        blob.assign(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(cut));
    }
    m->vbiosImage = blob;
    Run dump = runO(m, h, {"override", "dump", "--out", "d.rom"});
    CHECK_EQ(dump.code, 0);
    CHECK_EQ(dump.out.get("image").get("possibly_cut_short").asBool(), fillBuffer);
    CHECK(dump.out.get("image").get("parsed").asBool());
    CHECK(!dump.out.get("image").get("chain").get("complete").asBool());
    CHECK_EQ(dump.out.get("image").get("gpc_offset_range").get("max_mhz").asInt(), 1000);
    CHECK(dump.out.get("image").get("integrity").get("consistent_so_far").asBool());
    CHECK(!dump.out.get("image").get("integrity").get("valid").asBool());

    Run r = runO(m, h, {"override", "set", "--core-max-mhz", "2000"});
    CHECK_EQ(r.code, 4);
    CHECK_EQ(errorKind(r), std::string("rom_required"));
    CHECK(r.out.get("error").get("message").asString().find("--rom") != std::string::npos);

    // A ROM file that is not the running image.
    Bytes other = chain;
    other[0x800] = 1;
    other[SyntheticVbiosOffsets::kLegacyEnd - 1] = static_cast<uint8_t>(other[SyntheticVbiosOffsets::kLegacyEnd - 1] - 1);
    h->files["other.rom"] = other;
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000", "--rom", "other.rom"}).code, 4);
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000", "--rom", "missing.rom"}).code, 2);
    CHECK(!hostWrote(*h));

    Bytes card(0x400, 0xFF);  // a flash dump with a prefix
    card.insert(card.end(), chain.begin(), chain.end());
    card.resize(card.size() + 0x800, 0xFF);
    h->files["card.rom"] = card;
    Run ok = runO(m, h, {"override", "set", "--core-max-mhz", "2000", "--rom", "card.rom"});
    CHECK_EQ(ok.code, 0);
    CHECK(ok.out.get("base_image").get("source").asString().rfind("rom_file", 0) == 0);
    CHECK_EQ(ok.out.get("base_image").get("rom_check").get("compared_with_running_bytes").asInt(),
             static_cast<int64_t>(cut));
    CHECK(h->key(0)["vbios"].data.size() == chain.size());

    // After the restart the driver returns the override cut the same way.
    restartWindows(*m, *h);
    const Bytes& stored = h->key(0)["vbios"].data;
    Bytes running = blob;
    std::copy(stored.begin(), stored.begin() + static_cast<std::ptrdiff_t>(cut),
              running.begin() + static_cast<std::ptrdiff_t>(at));
    m->vbiosImage = running;
    Run v = runO(m, h, {"override", "verify"});
    CHECK_EQ(v.code, 0);
    CHECK_EQ(v.out.get("state").asString(), std::string("active"));
    // The card's own image under an otherwise matching NVML range is not the override.
    std::copy(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(cut),
              m->vbiosImage.begin() + static_cast<std::ptrdiff_t>(at));
    CHECK_EQ(runO(m, h, {"override", "verify"}).code, 5);
}

TEST(override_partial_readout_needs_rom) {
    partialReadoutCase(0x5000, false);
    partialReadoutCase(0x5000, true);
}

TEST(override_partial_readout_too_short_cannot_vouch_for_rom) {
    // Ends before the clock table's object: the prefix does not identify the image.
    auto m = mock();
    auto h = host();
    const Bytes chain = buildSyntheticVbios();
    m->vbiosImage.assign(chain.begin(), chain.begin() + 0x4800);
    h->files["card.rom"] = chain;
    Run r = runO(m, h, {"override", "set", "--core-max-mhz", "2000", "--rom", "card.rom"});
    CHECK_EQ(r.code, 4);
    CHECK(!hostWrote(*h));
    // Inside the signed-data image: not even a partial chain.
    m->vbiosImage.assign(chain.begin(), chain.begin() + 0x3000);
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000", "--rom", "card.rom"}).code, 4);
    CHECK(!hostWrote(*h));
}

TEST(vbios_partial_chain_parsing) {
    const Bytes chain = buildSyntheticVbios();
    Bytes part(chain.begin(), chain.begin() + 0x5000);
    CHECK(throwsFormat([&] { findImageChain(part, 0x2B85); }));
    ChainRange r = locateChain(part, 0x2B85);
    CHECK(!r.complete);
    CHECK_EQ(r.end, size_t(0x5000));
    CHECK_EQ(r.declaredEnd, chain.size());
    CHECK(throwsFormat([&] { parseGb20x(part); }));
    VbiosLayout l = parseGb20x(part, true);
    CHECK(l.partial);
    CHECK_EQ(l.gpc().maxMhz, 1000);
    CHECK_EQ(l.identifyingPrefix(), SyntheticVbiosOffsets::kObject3Data + SyntheticVbiosOffsets::kObject3Size);
    IntegrityReport ir = checkIntegrity(part, l);
    CHECK(ir.consistent());
    CHECK(!ir.valid());
    CHECK(ir.unavailableObjectIds.empty());
    Bytes shorter(chain.begin(), chain.begin() + 0x4800);
    VbiosLayout dummy;
    CHECK(throwsFormat([&] { dummy = parseGb20x(shorter, true); }));  // clock table not present
    CHECK(throwsFormat([&] { parseGb20x(chain, true); }));            // complete chains parse as complete
    CHECK(locateChain(chain, 0x2B85).complete);
}

TEST(override_inspect_rom_is_read_only) {
    auto m = mock();
    auto h = host();
    Bytes card(0x400, 0xFF);
    const Bytes chain = buildSyntheticVbios();
    card.insert(card.end(), chain.begin(), chain.end());
    h->files["card.rom"] = card;
    h->files["part.rom"] = Bytes(chain.begin(), chain.begin() + 0x5000);
    int calls = 0;
    Run r = runO(m, h, {"override", "inspect", "--rom", "card.rom", "--core-max-mhz", "2000"}, &calls);
    CHECK_EQ(r.code, 0);
    CHECK_EQ(calls, 0);
    CHECK_EQ(r.out.get("backend").asString(), std::string("none"));
    CHECK(r.out.get("image").get("chain").get("complete").asBool());
    CHECK(r.out.get("image").get("integrity").get("valid").asBool());
    CHECK_EQ(r.out.get("override_preview").get("gpc_offset_range").get("max_mhz").asInt(), 2000);
    CHECK(r.out.get("override_preview").get("integrity").get("valid").asBool());
    Run p = runO(m, h, {"override", "inspect", "--rom", "part.rom"});
    CHECK_EQ(p.code, 0);
    CHECK(!p.out.get("image").get("chain").get("complete").asBool());
    CHECK_EQ(runO(m, h, {"override", "inspect", "--rom", "part.rom", "--core-max-mhz", "2000"}).code, 4);
    CHECK_EQ(runO(m, h, {"override", "inspect"}).code, 2);
    CHECK_EQ(runO(m, h, {"override", "inspect", "--rom", "card.rom", "--dry-run"}).code, 2);
    CHECK(!hostWrote(*h));
    CHECK(h->files.size() == 2);
}

// Optional: the read-out from the target (set NVTUNE_REAL_ROM to its path).
TEST(vbios_target_readout_if_available) {
    char* env = nullptr;
    size_t envLen = 0;
    if (_dupenv_s(&env, &envLen, "NVTUNE_REAL_ROM") != 0 || !env) return;
    const std::string path(env);
    std::free(env);
    std::ifstream f(path, std::ios::binary);
    CHECK(static_cast<bool>(f));
    Bytes blob((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    Json j = analyzeVbios(blob, 0x2B85);
    std::printf("         %s\n", j.dump().c_str());
    CHECK(j.get("parsed").asBool());
}

TEST(override_command_line_errors) {
    auto m = mock();
    auto h = host();
    CHECK_EQ(runO(m, h, {"override"}).code, 2);
    CHECK_EQ(runO(m, h, {"override", "frobnicate"}).code, 2);
    CHECK_EQ(runO(m, h, {"override", "verify", "--dry-run"}).code, 2);
    CHECK_EQ(runO(m, h, {"override", "dump", "--dry-run"}).code, 2);
    CHECK_EQ(runO(m, h, {"override", "status", "--core-max-mhz", "1"}).code, 2);
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "x"}).code, 2);
    CHECK_EQ(runO(m, h, {"override", "set", "--core-max-mhz", "2000", "extra"}).code, 2);
    CHECK(!hostWrote(*h));
    // The two-argument runApp has no host: override commands fail cleanly.
    CHECK_EQ(run(m, {"override", "status"}).code, 7);
}

// ---- command line -----------------------------------------------------------------------------

TEST(command_line_errors) {
    auto m = mock();
    CHECK_EQ(run(m, {"curve"}).code, 2);
    CHECK_EQ(run(m, {"curve", "frobnicate"}).code, 2);
    CHECK_EQ(run(m, {"power", "--percent", "abc"}).code, 2);
    CHECK_EQ(run(m, {"power"}).code, 2);
    CHECK_EQ(run(m, {"power", "--percent", "90", "--mw", "1"}).code, 2);
    CHECK_EQ(run(m, {"status", "--release"}).code, 2);
    CHECK_EQ(run(m, {"lock"}).code, 2);
    CHECK_EQ(run(m, {"offset", "--bogus", "1"}).code, 2);
    CHECK_EQ(run(m, {"curve", "set", "--point", "850000"}).code, 2);
    CHECK_EQ(run(m, {"reset-stock"}).code, 2);
    CHECK_EQ(run(m, {}).code, 0);  // usage
    CHECK_EQ(m->writeCount, 0);
}

// ---- fabric clocks (XBAR / SYS) --------------------------------------------------------------

static int32_t fabricKhz(MockBackend& m, int entry) {
    return readS32(m.clkDomains, fabric::entryOffset(entry, fabric::kFreqField));
}

static bool problemContaining(const Run& r, const std::string& needle) {
    const Json* d = r.out.get("error").find("detail");
    if (!d || !d->find("problems")) return false;
    for (const auto& p : d->get("problems").items())
        if (p.asString().find(needle) != std::string::npos) return true;
    return false;
}

TEST(fabric_status_reports_pinned_layout) {
    auto m = mock();
    writeS32(m->clkDomains, fabric::entryOffset(fabric::kEntryXbar, fabric::kFreqField), 150000);
    Run r = run(m, {"fabric", "status"});
    CHECK_EQ(r.code, 0);
    const Json& clk = r.out.get("clk_domains");
    CHECK_EQ(clk.get("layout").asString(), std::string("v2 (pinned)"));
    CHECK_EQ(clk.get("xbar").get("offset_khz").asInt(), 150000);
    CHECK_EQ(clk.get("xbar").get("range").get("max_mhz").asInt(), 500);  // synthetic VBIOS row 1
    CHECK_EQ(clk.get("entries").size(), 8u);
    CHECK_EQ(r.out.get("voltage_demand").get("core").get("field").asString(), std::string("0x0000023C"));
    CHECK_EQ(r.out.get("voltage_demand").get("xbar").get("field").asString(), std::string("0x00000544"));
    CHECK_EQ(r.out.get("voltage_demand").get("sys").get("field").asString(), std::string("0x00000B4C"));
    CHECK_EQ(r.out.get("voltage_demand").get("core").get("uv").asInt(), 0);
    const Json& ratio = r.out.get("msvdd_clock_ratio");
    CHECK_EQ(ratio.get("raw").asString(), std::string("0x0000E660"));
    CHECK(std::fabs(ratio.get("value").asDouble() - 0.8999) < 1e-9);
    CHECK(ratio.get("is_default").asBool());
    CHECK_EQ(r.out.get("prop_rels").get("info").get("record0").get("dst").asInt(), 1);
    CHECK_EQ(r.out.get("measured").get("xbar_khz").asInt(), 1950000);
    // 'status' carries the same values (without the layout details).
    writeS32(m->clkDomains, fabric::entryOffset(fabric::kEntryXbar, fabric::kVoltField1), -20000);
    writeS32(m->propRelsControl, fabric::kPropRelsControlRatio, 55706);
    Run st = run(m, {"status"});
    const Json& f = st.out.get("fabric");
    CHECK_EQ(f.get("clk_domains").get("xbar").get("offset_khz").asInt(), 150000);
    CHECK(std::fabs(f.get("voltage_demand").get("xbar").get("mv").asDouble() + 20.0) < 1e-9);
    CHECK(!f.get("voltage_demand").get("xbar").has("field"));
    CHECK(std::fabs(f.get("msvdd_clock_ratio").get("value").asDouble() - 0.85001) < 1e-9);
    CHECK(!f.get("msvdd_clock_ratio").get("is_default").asBool());
    CHECK(!f.has("prop_rels"));
    CHECK_EQ(m->writeCount, 0);
}

TEST(fabric_set_xbar_sys_applied_and_verified) {
    auto m = mock();
    Run r = run(m, {"fabric", "set", "--xbar-mhz", "200", "--sys-mhz", "-150"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 200000);
    CHECK_EQ(fabricKhz(*m, fabric::kEntrySys), -150000);
    CHECK_EQ(m->writeCount, 1);
    const Json& st = r.out.get("steps").at(0);
    CHECK_EQ(st.get("name").asString(), std::string("fabric_clocks"));
    CHECK_EQ(st.get("readback").get("measured").get("xbar_khz").asInt(), 2000000);
    // Every other dword is as before.
    auto fresh = MockBackend();
    for (size_t off = 0; off + 4 <= m->clkDomains.size(); off += 4) {
        if (off == fabric::entryOffset(fabric::kEntryXbar, fabric::kFreqField) ||
            off == fabric::entryOffset(fabric::kEntrySys, fabric::kFreqField))
            continue;
        CHECK_EQ(readS32(m->clkDomains, off), readS32(fresh.clkDomains, off));
    }
}

TEST(fabric_dry_run_and_permission) {
    auto m = mock();
    Run d = run(m, {"--dry-run", "fabric", "set", "--xbar-mhz", "100"});
    CHECK_EQ(d.code, 0);
    CHECK_EQ(d.out.get("steps").at(0).get("status").asString(), std::string("planned"));
    CHECK_EQ(m->writeCount, 0);
    m->elevated = false;
    CHECK_EQ(run(m, {"fabric", "set", "--xbar-mhz", "100"}).code, 3);
    CHECK_EQ(m->writeCount, 0);
}

TEST(fabric_offset_out_of_range_rejected) {
    auto m = mock();
    Run r = run(m, {"fabric", "set", "--xbar-mhz", "600"});
    CHECK_EQ(r.code, 4);
    CHECK(problemContaining(r, "outside the allowed range -500..500"));
    CHECK_EQ(m->writeCount, 0);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 0);
}

TEST(fabric_range_falls_back_when_vbios_unreadable) {
    auto m = mock();
    m->failReadVbios = true;
    Run r = run(m, {"fabric", "set", "--sys-mhz", "800"});
    CHECK_EQ(r.code, 0);
    CHECK(hasWarningContaining(r, "stock table"));
    CHECK_EQ(fabricKhz(*m, fabric::kEntrySys), 800000);
    CHECK_EQ(run(m, {"fabric", "set", "--sys-mhz", "1001"}).code, 4);
}

TEST(fabric_unknown_layout_refused) {
    auto m = mock();
    writeS32(m->clkDomains, 0, 0x00016000);  // another version word
    Run r = run(m, {"fabric", "set", "--xbar-mhz", "100"});
    CHECK_EQ(r.code, 4);
    CHECK(problemContaining(r, "version word"));
    auto m2 = mock();
    writeS32(m2->clkDomains, fabric::entryOffset(fabric::kEntrySys, 0), 4);  // legacy typed record
    Run r2 = run(m2, {"fabric", "set", "--xbar-mhz", "100"});
    CHECK_EQ(r2.code, 4);
    CHECK(problemContaining(r2, "marker"));
    CHECK_EQ(m->writeCount + m2->writeCount, 0);
    // status still reports the block.
    CHECK(run(m, {"fabric", "status"}).out.get("clk_domains").has("layout_error"));
}

TEST(fabric_readback_mismatch_rolls_back) {
    auto m = mock();
    m->xbarClampMaxKhz = 100000;
    Run r = run(m, {"fabric", "set", "--xbar-mhz", "200", "--sys-mhz", "50"});
    CHECK_EQ(r.code, 5);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 0);
    CHECK_EQ(fabricKhz(*m, fabric::kEntrySys), 0);
    CHECK(r.out.get("error").get("detail").get("rollback").get("ok").asBool());
}

TEST(fabric_side_effect_on_other_dword_rolls_back) {
    auto m = mock();
    m->fabricWriteTouchesOtherDword = true;
    Run r = run(m, {"fabric", "set", "--xbar-mhz", "100"});
    CHECK_EQ(r.code, 5);
    CHECK(r.out.get("error").get("message").asString().find("other dword") != std::string::npos);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 0);
}

TEST(fabric_write_that_moves_curve_rolls_back) {
    auto m = mock();
    m->fabricWriteMovesCurve = true;
    Run r = run(m, {"fabric", "set", "--xbar-mhz", "100"});
    CHECK_EQ(r.code, 5);
    CHECK(r.out.get("error").get("message").asString().find("curve") != std::string::npos);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 0);
}

TEST(fabric_write_failure_leaves_block) {
    auto m = mock();
    m->failSetFabric = true;
    Run r = run(m, {"fabric", "set", "--xbar-mhz", "100"});
    CHECK_EQ(r.code, 7);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 0);
}

static int32_t clkField(MockBackend& m, int entry, size_t field) {
    return readS32(m.clkDomains, fabric::entryOffset(entry, field));
}

static uint32_t ratioRawOf(MockBackend& m) {
    return static_cast<uint32_t>(readS32(m.propRelsControl, fabric::kPropRelsControlRatio));
}

TEST(fabric_vdemand_range_checked) {
    auto m = mock();
    Run up = run(m, {"fabric", "set", "--core-vdemand-mv", "10"});
    CHECK_EQ(up.code, 4);
    CHECK(problemContaining(up, "only lowering"));
    Run low = run(m, {"fabric", "set", "--xbar-vdemand-mv", "-301"});
    CHECK_EQ(low.code, 4);
    CHECK(problemContaining(low, "-300..0"));
    // One bad value refuses the whole request, valid fields included.
    Run mixed = run(m, {"fabric", "set", "--sys-vdemand-mv", "-20", "--xbar-mhz", "100", "--core-vdemand-mv", "1"});
    CHECK_EQ(mixed.code, 4);
    CHECK_EQ(m->writeCount, 0);
}

TEST(fabric_vdemand_written_to_calibrated_fields) {
    auto m = mock();
    Run r = run(m, {"fabric", "set", "--core-vdemand-mv", "-10", "--xbar-vdemand-mv", "-20", "--sys-vdemand-mv",
                    "-30", "--xbar-mhz", "-15"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(m->writeCount, 1);  // one ClkDomains write for all four fields
    // The offsets mVolt+ changed on the target (docs/target_validation.md 10.2).
    CHECK_EQ(readS32(m->clkDomains, 0x23C), -10000);
    CHECK_EQ(readS32(m->clkDomains, 0x544), -20000);
    CHECK_EQ(readS32(m->clkDomains, 0xB4C), -30000);
    CHECK_EQ(readS32(m->clkDomains, 0x53C), -15000);
    // The other voltage fields of those entries are untouched.
    CHECK_EQ(clkField(*m, fabric::kEntryGpc, fabric::kVoltField1), 0);
    CHECK_EQ(clkField(*m, fabric::kEntryXbar, fabric::kVoltField0), 0);
    CHECK_EQ(clkField(*m, fabric::kEntrySys, fabric::kVoltField0), 0);
    const Json& st = r.out.get("steps").at(0);
    CHECK_EQ(st.get("name").asString(), std::string("fabric_clocks"));
    CHECK_EQ(st.get("readback").get("core_vdemand_uv").asInt(), -10000);
    CHECK_EQ(st.get("readback").get("sys_vdemand_uv").asInt(), -30000);
    CHECK_EQ(st.get("before").get("xbar_vdemand_uv").asInt(), 0);
    // Back to 0.
    CHECK_EQ(run(m, {"fabric", "set", "--core-vdemand-mv", "0", "--xbar-vdemand-mv", "0", "--sys-vdemand-mv", "0"})
                 .code,
             0);
    CHECK_EQ(readS32(m->clkDomains, 0x23C), 0);
    CHECK_EQ(readS32(m->clkDomains, 0xB4C), 0);
}

TEST(fabric_vdemand_readback_mismatch_rolls_back) {
    auto m = mock();
    m->coreVdemandClampMinUv = -50000;
    Run r = run(m, {"fabric", "set", "--core-vdemand-mv", "-100", "--xbar-mhz", "50"});
    CHECK_EQ(r.code, 5);
    CHECK(r.out.get("error").get("message").asString().find("core voltage demand") != std::string::npos);
    CHECK_EQ(readS32(m->clkDomains, 0x23C), 0);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 0);
    CHECK(r.out.get("error").get("detail").get("rollback").get("ok").asBool());
}

TEST(fabric_ratio_written_and_verified) {
    auto m = mock();
    Run r = run(m, {"fabric", "set", "--msvdd-clock-ratio", "0.85"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(ratioRawOf(*m), 55706u);  // what mVolt+ wrote for 0.85 on the target
    CHECK_EQ(m->writeCount, 1);
    const Json& st = r.out.get("steps").at(0);
    CHECK_EQ(st.get("name").asString(), std::string("fabric_ratio"));
    CHECK_EQ(st.get("before").get("ratio_raw").asString(), std::string("0x0000E660"));
    CHECK(std::fabs(st.get("readback").get("ratio").asDouble() - 0.85001) < 1e-9);
    // mVolt+'s stock value 0.8999 is the driver default 0xE660 exactly.
    CHECK_EQ(run(m, {"fabric", "set", "--msvdd-clock-ratio", "0.8999"}).code, 0);
    CHECK_EQ(ratioRawOf(*m), 0xE660u);
    // 0.9 is not the default.
    CHECK_EQ(run(m, {"fabric", "set", "--msvdd-clock-ratio", "0.9"}).code, 0);
    CHECK_EQ(ratioRawOf(*m), 58982u);
    CHECK_EQ(run(m, {"fabric", "set", "--msvdd-clock-ratio", "1.3"}).code, 0);
    CHECK_EQ(ratioRawOf(*m), 85197u);
    // The ClkDomains block and the info block are untouched.
    auto fresh = MockBackend();
    CHECK(m->clkDomains == fresh.clkDomains);
    CHECK(m->propRelsInfo == fresh.propRelsInfo);
}

TEST(fabric_ratio_range_and_layout_checked) {
    auto m = mock();
    CHECK(problemContaining(run(m, {"fabric", "set", "--msvdd-clock-ratio", "1.31"}), "outside 0.5..1.3"));
    CHECK(problemContaining(run(m, {"fabric", "set", "--msvdd-clock-ratio", "0.49"}), "outside 0.5..1.3"));
    auto m2 = mock();
    m2->propRelsInfo[fabric::kPropRelsInfoRecord0 + 5] = 3;  // relation 0 is not GPC->XBAR
    Run r2 = run(m2, {"fabric", "set", "--msvdd-clock-ratio", "0.85"});
    CHECK_EQ(r2.code, 4);
    CHECK(problemContaining(r2, "record 0"));
    CHECK(run(m2, {"fabric", "status"}).out.get("msvdd_clock_ratio").has("error"));
    auto m3 = mock();
    writeS32(m3->propRelsControl, 0, 0x00020760);
    Run r3 = run(m3, {"fabric", "set", "--msvdd-clock-ratio", "0.85"});
    CHECK_EQ(r3.code, 4);
    CHECK(problemContaining(r3, "version word"));
    CHECK_EQ(m->writeCount + m2->writeCount + m3->writeCount, 0);
}

TEST(fabric_ratio_mismatch_and_side_effects_roll_back) {
    auto m = mock();
    m->ratioClampMaxRaw = 0xE660;
    Run r = run(m, {"fabric", "set", "--msvdd-clock-ratio", "1.1"});
    CHECK_EQ(r.code, 5);
    CHECK_EQ(ratioRawOf(*m), 0xE660u);
    // A ratio write that also moved the XBAR offset: rolled back, both blocks restored.
    auto m2 = mock();
    m2->ratioWriteTouchesClkDomains = true;
    Run r2 = run(m2, {"fabric", "set", "--msvdd-clock-ratio", "0.85"});
    CHECK_EQ(r2.code, 5);
    CHECK(r2.out.get("error").get("message").asString().find("ClkDomains") != std::string::npos);
    CHECK_EQ(ratioRawOf(*m2), 0xE660u);
    CHECK_EQ(fabricKhz(*m2, fabric::kEntryXbar), 0);
    CHECK(r2.out.get("error").get("detail").get("rollback").get("ok").asBool());
    // Another dword of the control block.
    auto m3 = mock();
    m3->fabricWriteTouchesOtherDword = true;
    Run r3 = run(m3, {"fabric", "set", "--msvdd-clock-ratio", "0.85"});
    CHECK_EQ(r3.code, 5);
    CHECK(r3.out.get("error").get("message").asString().find("other dword") != std::string::npos);
    CHECK_EQ(ratioRawOf(*m3), 0xE660u);
    // The write call fails.
    auto m4 = mock();
    m4->failSetPropRels = true;
    CHECK_EQ(run(m4, {"fabric", "set", "--msvdd-clock-ratio", "0.85", "--xbar-mhz", "100"}).code, 7);
    CHECK_EQ(ratioRawOf(*m4), 0xE660u);
    CHECK_EQ(fabricKhz(*m4, fabric::kEntryXbar), 0);
}

TEST(apply_with_fabric_section) {
    auto m = mock();
    std::string path = writeTemp("fabric", R"({"nvtune_apply": 1, "offsets": {"mem_mhz": 1000},
        "fabric": {"xbar_mhz": 250, "sys_mhz": 100, "core_vdemand_mv": -10, "xbar_vdemand_mv": -20,
                   "sys_vdemand_mv": -30, "msvdd_clock_ratio": 0.85}})");
    Run r = run(m, {"apply", path});
    CHECK_EQ(r.code, 0);
    const Json& steps = r.out.get("steps");
    CHECK_EQ(steps.size(), 3u);
    CHECK_EQ(steps.at(1).get("name").asString(), std::string("fabric_clocks"));
    CHECK_EQ(steps.at(2).get("name").asString(), std::string("fabric_ratio"));
    CHECK_EQ(r.out.get("final_check").size(), 3u);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 250000);
    CHECK_EQ(readS32(m->clkDomains, 0x544), -20000);
    CHECK_EQ(ratioRawOf(*m), 55706u);
    // A failing later step rolls the fabric write back too (lock release is last).
    auto m2 = mock();
    m2->lockMax = 2500;
    m2->failSetLock = true;
    std::string p2 = writeTemp("fabric2", R"({"nvtune_apply": 1, "lock": "release", "fabric": {"xbar_mhz": 250}})");
    Run r2 = run(m2, {"apply", p2});
    CHECK_EQ(r2.code, 7);
    CHECK_EQ(fabricKhz(*m2, fabric::kEntryXbar), 0);
    // Unknown key in the fabric section.
    std::string p3 = writeTemp("fabric3", R"({"nvtune_apply": 1, "fabric": {"video_mhz": 10}})");
    CHECK_EQ(run(m, {"apply", p3}).code, 2);
}

TEST(reset_stock_resets_fabric_offsets) {
    auto m = mock();
    writeS32(m->clkDomains, fabric::entryOffset(fabric::kEntryXbar, fabric::kFreqField), 150000);
    writeS32(m->clkDomains, fabric::entryOffset(fabric::kEntrySys, fabric::kFreqField), -30000);
    writeS32(m->clkDomains, 0x23C, -10000);  // core vdemand
    writeS32(m->clkDomains, 0x544, -20000);  // xbar vdemand
    writeS32(m->clkDomains, 0xB4C, 15000);   // sys vdemand raised by another tool
    writeS32(m->clkDomains, fabric::entryOffset(fabric::kEntryGpc, fabric::kVoltField1), -5000);  // not owned
    writeS32(m->propRelsControl, fabric::kPropRelsControlRatio, 55706);
    Run r = run(m, {"reset-stock", "--power-default"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(fabricKhz(*m, fabric::kEntryXbar), 0);
    CHECK_EQ(fabricKhz(*m, fabric::kEntrySys), 0);
    CHECK_EQ(readS32(m->clkDomains, 0x23C), 0);
    CHECK_EQ(readS32(m->clkDomains, 0x544), 0);
    CHECK_EQ(readS32(m->clkDomains, 0xB4C), 0);
    CHECK_EQ(ratioRawOf(*m), 0xE660u);
    // The field nvtune does not own is reported and left as it is.
    CHECK_EQ(clkField(*m, fabric::kEntryGpc, fabric::kVoltField1), -5000);
    CHECK(r.out.get("reset_notes").at(0).asString().find("does not own") != std::string::npos);
    // Already stock: no fabric step.
    auto m2 = mock();
    Run r2 = run(m2, {"reset-stock", "--power-default"});
    CHECK_EQ(r2.code, 0);
    for (const auto& s : r2.out.get("steps").items()) {
        CHECK(s.get("name").asString() != "fabric_clocks");
        CHECK(s.get("name").asString() != "fabric_ratio");
    }
}

TEST(reset_stock_skips_unreadable_fabric) {
    auto m = mock();
    m->failReadFabric = true;
    off(*m, 0, 0) = 100;
    Run r = run(m, {"reset-stock", "--power-default"});
    CHECK_EQ(r.code, 0);
    CHECK(r.out.get("reset_notes").at(0).asString().find("fabric clocks and voltage demand not reset") !=
          std::string::npos);
    CHECK(r.out.get("reset_notes").at(1).asString().find("MSVDD clock ratio not reset") != std::string::npos);
    CHECK_EQ(off(*m, 0, 0), 0);
}

TEST(fabric_dump_saves_blocks_read_only) {
    auto m = mock();
    auto h = host();
    Run r = runO(m, h, {"fabric", "dump", "--out", "C:\\dumps\\f1"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(h->files.size(), 3u);
    const Json& clk = r.out.get("blocks").get("clk_domains_control");
    CHECK_EQ(clk.get("version_word").asString(), std::string("0x000261A4"));
    CHECK(clk.get("nonzero_dword_count").asInt() >= 9);
    CHECK_EQ(r.out.get("blocks").get("prop_rels_control").get("stock_ratio_offsets").at(0).asString(),
             std::string("0x00000068"));
    CHECK_EQ(m->writeCount, 0);
    // Default folder: under the backup root.
    auto h2 = host();
    Run d = runO(m, h2, {"fabric", "dump"});
    CHECK_EQ(d.code, 0);
    CHECK(d.out.get("saved_to").asString().find("fabric-dumps") != std::string::npos);
    CHECK_EQ(runO(m, h2, {"--dry-run", "fabric", "dump"}).code, 2);
}

TEST(fabric_usage_errors) {
    auto m = mock();
    CHECK_EQ(run(m, {"fabric"}).code, 2);
    CHECK_EQ(run(m, {"fabric", "bogus"}).code, 2);
    CHECK_EQ(run(m, {"fabric", "set"}).code, 2);
    CHECK_EQ(run(m, {"fabric", "set", "--xbar-mhz", "x"}).code, 2);
    CHECK_EQ(run(m, {"fabric", "status", "--xbar-mhz", "1"}).code, 2);
    CHECK_EQ(run(m, {"--dry-run", "fabric", "status"}).code, 2);
    CHECK_EQ(m->writeCount, 0);
}

// ---- main -----------------------------------------------------------------------------------

int main() {
    int failed = 0;
    for (const auto& t : registry()) {
        try {
            t.second();
            std::printf("[ PASS ] %s\n", t.first);
        } catch (const TestFailure& f) {
            ++failed;
            std::printf("[ FAIL ] %s\n         %s: %s\n", t.first, f.where.c_str(), f.what.c_str());
        } catch (const std::exception& e) {
            ++failed;
            std::printf("[ FAIL ] %s\n         unexpected exception: %s\n", t.first, e.what());
        }
    }
    std::printf("\n%zu tests, %d failed\n", registry().size(), failed);
    return failed ? 1 : 0;
}
