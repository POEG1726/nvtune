// Unit tests: whole commands run against the mock backend. No GPU is touched.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../src/core/app.h"
#include "../src/core/core.h"
#include "../src/core/json.h"
#include "../src/mock/mock_backend.h"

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
