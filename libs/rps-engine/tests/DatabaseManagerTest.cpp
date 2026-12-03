#include <rps/core/AppPaths.hpp>
#include <rps/core/AuMetadataUtils.hpp>
#include <rps/engine/db/DatabaseManager.hpp>

#include <boost/filesystem.hpp>
#include <sqlite3.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdlib>
#endif

#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>

namespace bfs = boost::filesystem;

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        throw std::runtime_error(std::string("Assertion failed at line ") +
                                 std::to_string(line) + ": " + expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void runTest(const char* name, void (*fn)()) {
    std::printf("  [RUN] %s\n", name);
    std::fflush(stdout);
    try {
        fn();
        std::printf("  [PASS] %s\n", name);
        ++g_passed;
    } catch (const std::exception& e) {
        std::printf("  [FAIL] %s: %s\n", name, e.what());
        ++g_failed;
    }
}

struct TempDb {
    bfs::path path;
    explicit TempDb(const std::string& tag)
        : path(bfs::temp_directory_path() / ("rps_engine_test_" + tag + ".db")) {
        cleanup();
    }
    ~TempDb() { cleanup(); }
    void cleanup() {
        boost::system::error_code ec;
        bfs::remove(path, ec);
        bfs::remove(bfs::path(path.string() + "-wal"), ec);
        bfs::remove(bfs::path(path.string() + "-shm"), ec);
    }
};

int queryInt(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQL error: ") + sqlite3_errmsg(db));
    }
    int val = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        val = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return val;
}

void testSchemaAndPragmas() {
    TempDb tmp("pragmas");
    rps::engine::db::DatabaseManager db(tmp.path);
    db.initializeSchema();

    CHECK(queryInt(db.rawDb(), "PRAGMA foreign_keys;") == 1);

    sqlite3_stmt* stmt = nullptr;
    CHECK(sqlite3_prepare_v2(db.rawDb(), "PRAGMA journal_mode;", -1, &stmt, nullptr) == SQLITE_OK);
    std::string mode;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* txt = sqlite3_column_text(stmt, 0);
        if (txt) mode = reinterpret_cast<const char*>(txt);
    }
    sqlite3_finalize(stmt);
    CHECK(mode == "wal" || mode == "WAL");
}

void testUpsertClearAndPruneFormatIsolation() {
    TempDb tmp("formats");
    rps::engine::db::DatabaseManager db(tmp.path);
    db.initializeSchema();

    rps::ipc::ScanResult vst3;
    vst3.name = "TestVST3";
    vst3.vendor = "VendorA";
    vst3.format = "vst3";
    vst3.version = "1.0";
    vst3.uid = "uid-vst3";
    vst3.parameters.push_back({1, "Gain", 0.5});
    vst3.extraData["vst3_all_class_count"] = "1";
    vst3.extraData["vst3_all_c0_cid"] = "AABB";
    vst3.extraData["vst3_all_c0_name"] = "TestVST3";
    vst3.extraData["vst3_all_c0_category"] = "Audio Module Class";
    vst3.extraData["vst3_all_c0_subCategories"] = "Fx";
    vst3.extraData["vst3_all_c0_vendor"] = "VendorA";
    vst3.extraData["vst3_all_c0_version"] = "1.0";
    vst3.extraData["vst3_all_c0_sdkVersion"] = "3.7";
    vst3.extraData["vst3_all_c0_compat_count"] = "1";
    vst3.extraData["vst3_all_c0_compat_0_new"] = "AABB";
    vst3.extraData["vst3_all_c0_compat_0_old"] = "CCDD";

    rps::ipc::ScanResult clap;
    clap.name = "TestCLAP";
    clap.vendor = "VendorB";
    clap.format = "clap";
    clap.version = "2.0";
    clap.uid = "uid-clap";
    clap.parameters.push_back({10, "Mix", 1.0});

    db.upsertPluginResult("/plugins/a.vst3", vst3, 25, "1000", "hashA", "x86_64");
    db.upsertPluginResult("/plugins/b.clap", clap, 15, "2000", "hashB", "x86_64");

    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM plugins;") == 2);
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM parameters;") == 2);
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM vst3_classes;") == 1);
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM vst3_compat_uids;") == 1);

    auto vst3Cache = db.loadPluginCache({"vst3"});
    CHECK(vst3Cache.size() == 1);
    CHECK(vst3Cache.contains("/plugins/a.vst3"));

    // Clear only vst3: must cascade/clean vst3_classes, vst3_compat_uids, and vst3 parameters
    // while leaving clap completely intact.
    db.clearPluginsByFormats({"vst3"});
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM plugins;") == 1);
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM parameters;") == 1);
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM vst3_classes;") == 0);
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM vst3_compat_uids;") == 0);

    auto clapCache = db.loadPluginCache({"clap"});
    CHECK(clapCache.size() == 1);
    CHECK(clapCache.contains("/plugins/b.clap"));

    // Prune stale clap entries when disk has no clap files
    size_t pruned = db.removeStaleEntries({}, {"clap"});
    CHECK(pruned == 1);
    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM plugins;") == 0);
}

void testSkippedAndBlockedCaches() {
    TempDb tmp("skip_block");
    rps::engine::db::DatabaseManager db(tmp.path);
    db.initializeSchema();

    db.recordPluginSkip("/plugins/empty.vst3", "vst3", "empty bundle", "111");
    db.recordPluginBlocked("/plugins/crasher.clap", "clap", "crash x3", "222");

    auto skippedVst3 = db.loadSkippedCache({"vst3"});
    CHECK(skippedVst3.size() == 1);
    CHECK(skippedVst3["/plugins/empty.vst3"] == "111");
    CHECK(db.loadSkippedCache({"clap"}).empty());

    auto blockedClap = db.loadBlockedCache({"clap"});
    CHECK(blockedClap.size() == 1);
    CHECK(blockedClap["/plugins/crasher.clap"] == "222");
    CHECK(db.loadBlockedCache({"vst3"}).empty());

    db.clearPluginsByFormats({"clap"});
    CHECK(db.loadBlockedCache({"clap"}).empty());
    CHECK(db.loadSkippedCache({"vst3"}).size() == 1);
}

struct ScopedEnvVar {
    std::string name;
    std::optional<std::string> original;

    explicit ScopedEnvVar(std::string varName) : name(std::move(varName)) {
#ifdef _WIN32
        DWORD required = GetEnvironmentVariableA(name.c_str(), nullptr, 0);
        if (required > 0) {
            std::string buf(required, '\0');
            DWORD written = GetEnvironmentVariableA(name.c_str(), buf.data(), required);
            if (written > 0 && written < required) {
                buf.resize(written);
                original = std::move(buf);
            }
        }
#else
        if (const char* val = std::getenv(name.c_str())) {
            original = std::string(val);
        }
#endif
    }

    ~ScopedEnvVar() {
        if (original.has_value()) {
            set(*original);
        } else {
            unset();
        }
    }

    void set(const std::string& val) {
#ifdef _WIN32
        SetEnvironmentVariableA(name.c_str(), val.c_str());
#else
        setenv(name.c_str(), val.c_str(), 1);
#endif
    }

    void unset() {
#ifdef _WIN32
        SetEnvironmentVariableA(name.c_str(), nullptr);
#else
        unsetenv(name.c_str());
#endif
    }
};

void testAppPathsDefaultAndPrecedence() {
    ScopedEnvVar envGuard{std::string{rps::core::kDbPathEnvVar}};

    // Platform default path structure
    const auto dataDir = rps::core::defaultDataDir();
    const auto defaultDb = rps::core::defaultDatabasePath();
    CHECK(defaultDb.filename() == "rps-plugins.db");
    if (!dataDir.empty()) {
        CHECK(dataDir.filename() == "rps");
        CHECK(dataDir.parent_path().filename() == "tphzz");
        CHECK(defaultDb == dataDir / "rps-plugins.db");
    }

    // Precedence 3: neither CLI nor RPS_DB_PATH set -> platform default
    envGuard.unset();
    CHECK(rps::core::resolveDatabasePath("") == defaultDb);

    // Empty RPS_DB_PATH behaves as unset -> platform default
    envGuard.set("");
    CHECK(rps::core::resolveDatabasePath("") == defaultDb);

    // Precedence 2: RPS_DB_PATH set, no CLI override -> env var wins over default
    const auto envOverride = (bfs::temp_directory_path() / "rps_env_override.db").string();
    envGuard.set(envOverride);
    CHECK(rps::core::resolveDatabasePath("") == bfs::path(envOverride));

    // Precedence 1: CLI override set alongside RPS_DB_PATH -> CLI wins over env var
    const auto cliOverride = (bfs::temp_directory_path() / "rps_cli_override.db").string();
    CHECK(rps::core::resolveDatabasePath(cliOverride) == bfs::path(cliOverride));
}

void testCreatesParentDirectories() {
    const auto root = bfs::temp_directory_path() / "rps_engine_nested_parent_test";
    const auto nestedDb = root / "sub1" / "sub2" / "rps-plugins.db";
    boost::system::error_code ec;
    bfs::remove_all(root, ec);

    {
        rps::engine::db::DatabaseManager db(nestedDb);
        db.initializeSchema();
        CHECK(bfs::exists(nestedDb.parent_path()));
        CHECK(bfs::exists(nestedDb));
    }

    bfs::remove_all(root, ec);
}

void testLatencyPersistenceAndProbeQuery() {
    TempDb tmp("latency");
    rps::engine::db::DatabaseManager db(tmp.path);
    db.initializeSchema();

    rps::ipc::ScanResult p1;
    p1.name = "ZeroLat";
    p1.vendor = "VendorA";
    p1.format = "vst3";
    p1.version = "1.0.0";
    p1.uid = "u1";
    db.upsertPluginResult("/plugins/ZeroLat.vst3", p1, 10, "100", "AA");

    rps::ipc::ScanResult p2;
    p2.name = "Lookahead";
    p2.vendor = "VendorB";
    p2.format = "clap";
    p2.version = "2.1.0";
    p2.uid = "u2";
    db.upsertPluginResult("/plugins/Lookahead.clap", p2, 10, "100", "BB");

    // Initially both plugins have unknown latency (-1)
    auto unknown = db.loadPluginsForLatencyProbe({"vst3", "clap"}, /*onlyUnknown=*/true);
    CHECK(unknown.size() == 2);
    CHECK(unknown[0].latencySamples == -1);
    CHECK(unknown[1].latencySamples == -1);

    // Learn latency for Lookahead and verified 0 latency for ZeroLat
    db.updatePluginLatency("/plugins/Lookahead.clap", 512, 48000);
    db.updatePluginLatency("/plugins/ZeroLat.vst3", 0, 48000);

    CHECK(db.loadPluginsForLatencyProbe({"vst3", "clap"}, /*onlyUnknown=*/true).empty());
    auto allTargets = db.loadPluginsForLatencyProbe({"vst3", "clap"}, /*onlyUnknown=*/false);
    CHECK(allTargets.size() == 2);

    // Re-running a normal metadata scan (latencySamples == -1) must preserve learned latencies
    db.upsertPluginResult("/plugins/Lookahead.clap", p2, 12, "101", "CC");
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM plugins WHERE path = '/plugins/Lookahead.clap';") == 512);
    CHECK(queryInt(db.rawDb(), "SELECT latency_sample_rate FROM plugins WHERE path = '/plugins/Lookahead.clap';") == 48000);
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM plugins WHERE path = '/plugins/ZeroLat.vst3';") == 0);
}

void testMultiClassVst3AndClapLatencyPersistence() {
    TempDb tmp("multiclass");
    rps::engine::db::DatabaseManager db(tmp.path);
    db.initializeSchema();

    // Multi-class VST3 bundle (like WaveShell) with 2 audio classes + 1 controller class
    rps::ipc::ScanResult shell;
    shell.name = "CLA-76 Mono";
    shell.vendor = "Waves";
    shell.format = "vst3";
    shell.version = "17.1.0";
    shell.uid = "5653543736434D636C612D3736206D6F";
    shell.extraData["vst3_all_class_count"] = "3";
    shell.extraData["vst3_all_c0_name"] = "CLA-76 Mono";
    shell.extraData["vst3_all_c0_cid"] = "5653543736434D636C612D3736206D6F";
    shell.extraData["vst3_all_c0_category"] = "Audio Module Class";
    shell.extraData["vst3_all_c0_subCategories"] = "Fx|Dynamics";
    shell.extraData["vst3_all_c0_vendor"] = "Waves";
    shell.extraData["vst3_all_c0_version"] = "17.1.0";
    shell.extraData["vst3_all_c1_name"] = "API-2500 Stereo";
    shell.extraData["vst3_all_c1_cid"] = "565354415043536170692D3235303020";
    shell.extraData["vst3_all_c1_category"] = "Audio Module Class";
    shell.extraData["vst3_all_c1_subCategories"] = "Fx|Dynamics";
    shell.extraData["vst3_all_c1_vendor"] = "Waves";
    shell.extraData["vst3_all_c1_version"] = "17.1.0";
    shell.extraData["vst3_all_c2_name"] = "Controller";
    shell.extraData["vst3_all_c2_cid"] = "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC";
    shell.extraData["vst3_all_c2_category"] = "Component Controller Class";
    db.upsertPluginResult("/plugins/WaveShell.vst3", shell, 42, "100", "DD");

    // Multi-plugin CLAP bundle with 2 sub-plugins
    rps::ipc::ScanResult clapBundle;
    clapBundle.name = "MultiSynth";
    clapBundle.vendor = "BundleCo";
    clapBundle.format = "clap";
    clapBundle.version = "2.0";
    clapBundle.uid = "com.bundle.synth";
    clapBundle.extraData["clap_plugin_count"] = "2";
    clapBundle.extraData["clap_p0_name"] = "MultiSynth";
    clapBundle.extraData["clap_p0_uid"] = "com.bundle.synth";
    clapBundle.extraData["clap_p0_vendor"] = "BundleCo";
    clapBundle.extraData["clap_p0_version"] = "2.0";
    clapBundle.extraData["clap_p0_category"] = "instrument, synthesizer";
    clapBundle.extraData["clap_p1_name"] = "MultiFX";
    clapBundle.extraData["clap_p1_uid"] = "com.bundle.fx";
    clapBundle.extraData["clap_p1_vendor"] = "BundleCo";
    clapBundle.extraData["clap_p1_version"] = "2.0";
    clapBundle.extraData["clap_p1_category"] = "audio-effect";
    db.upsertPluginResult("/plugins/MultiBundle.clap", clapBundle, 20, "100", "EE");

    // loadPluginsForLatencyProbe must return 2 VST3 audio classes (not controller) + 2 CLAP sub-plugins = 4 targets
    auto targets = db.loadPluginsForLatencyProbe({"vst3", "clap"}, /*onlyUnknown=*/true);
    CHECK(targets.size() == 4);

    // Update each class independently by UID
    db.updatePluginLatency("/plugins/WaveShell.vst3", 0, 48000, "5653543736434D636C612D3736206D6F");
    db.updatePluginLatency("/plugins/WaveShell.vst3", 128, 48000, "565354415043536170692D3235303020");
    db.updatePluginLatency("/plugins/MultiBundle.clap", 64, 48000, "com.bundle.fx");

    auto stillUnknown = db.loadPluginsForLatencyProbe({"vst3", "clap"}, /*onlyUnknown=*/true);
    CHECK(stillUnknown.size() == 1);
    CHECK(stillUnknown[0].uid == "com.bundle.synth");

    // Re-running a metadata scan must preserve per-class latencies in both vst3_classes and clap_plugins
    db.upsertPluginResult("/plugins/WaveShell.vst3", shell, 45, "101", "D2");
    db.upsertPluginResult("/plugins/MultiBundle.clap", clapBundle, 22, "101", "E2");
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM vst3_classes WHERE uid = '5653543736434D636C612D3736206D6F';") == 0);
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM vst3_classes WHERE uid = '565354415043536170692D3235303020';") == 128);
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM clap_plugins WHERE uid = 'com.bundle.fx';") == 64);
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM clap_plugins WHERE uid = 'com.bundle.synth';") == -1);
}

void testAuMetadataUtils() {
    namespace au = rps::core::au;

    // Standard 4-char ASCII FourCCs
    CHECK(au::parseAuFourCC("aufx") == 0x61756678u);
    CHECK(au::parseAuFourCC("aumu") == 0x61756D75u);
    CHECK(au::parseAuFourCC("LPX ") == 0x4C505820u);
    CHECK(au::formatAuFourCC(0x61756678u) == "aufx");
    CHECK(au::makeAuComponentUid(0x61756678u, 0x64656C79u, 0x6170706Cu) == "aufx-dely-appl");

    // Non-ASCII MacRoman byte (0xA9 copyright sign): must NOT sign-extend!
    const std::string macRoman = std::string(1, static_cast<char>(0xA9)) + "123";
    auto macParsed = au::parseAuFourCC(macRoman);
    CHECK(macParsed.has_value());
    CHECK(*macParsed == 0xA9313233u);
    CHECK(au::formatAuFourCC(*macParsed) == "0xA9313233");

    // Numeric base-10 and 0x-hex fallbacks (TODO #5)
    CHECK(au::parseAuFourCC("1635083896") == 0x61756678u);
    CHECK(au::parseAuFourCC("0x61756D75") == 0x61756D75u);
    CHECK(au::parseAuFourCC("0X4150504C") == 0x4150504Cu);
    // preferNumeric distinguishes NSNumber(1234) from NSString("1234")
    CHECK(au::parseAuFourCC("1234", /*preferNumeric=*/false) == 0x31323334u);
    CHECK(au::parseAuFourCC("1234", /*preferNumeric=*/true) == 1234u);
    // Signed 32-bit negative representation (e.g. high-bit FourCC stored as signed int)
    CHECK(au::parseAuFourCC("-1456393677", /*preferNumeric=*/true) == 0xA9313233u);
    // Invalid strings return nullopt
    CHECK(!au::parseAuFourCC("").has_value());
    CHECK(!au::parseAuFourCC("abc").has_value());
    CHECK(!au::parseAuFourCC("0x1FFFFFFFF").has_value());
    CHECK(!au::parseAuFourCC("not_a_number").has_value());

    // Version parsing & formatting
    CHECK(au::parseAuVersion("65536") == 0x00010000u);
    CHECK(au::parseAuVersion("0x00020304") == 0x00020304u);
    CHECK(au::parseAuVersion("1.2.3") == 0x00010203u);
    CHECK(au::parseAuVersion("v2.10") == 0x00020A00u);
    CHECK(au::formatAuVersion(0x00010203u) == "1.2.3");

    // Category mapping & non-audio view filtering
    CHECK(au::auCategoryFromType(au::kAuTypeMusicDevice) == "Instrument");
    CHECK(au::auCategoryFromType(au::kAuTypeEffect) == "Effect");
    CHECK(au::auCategoryFromType(au::kAuTypeMusicEffect) == "Effect|Instrument");
    CHECK(au::auCategoryFromType(au::kAuTypeGenerator) == "Generator");
    CHECK(au::auCategoryFromType(au::kAuTypeMixer) == "Mixer");
    CHECK(au::auCategoryFromType(au::kAuTypeMidiProcessor) == "MIDI Processor");
    CHECK(au::isAuScanRelevantType(au::kAuTypeEffect));
    CHECK(au::isAuScanRelevantType(au::kAuTypeRemoteInstrument));
    CHECK(!au::isAuScanRelevantType(au::kAuTypeCocoaView));
    CHECK(!au::isAuScanRelevantType(au::parseAuFourCC("afil").value_or(0)));
    CHECK(!au::isAuScanRelevantType(au::parseAuFourCC("aenc").value_or(0)));
    CHECK(!au::isAuScanRelevantType(au::parseAuFourCC("adec").value_or(0)));
    CHECK(!au::isAuScanRelevantType(0));

    // Name splitting
    auto sp1 = au::splitAuComponentName("Apple: AUDynamicsProcessor", "Fallback");
    CHECK(sp1.vendor == "Apple" && sp1.name == "AUDynamicsProcessor");
    auto sp2 = au::splitAuComponentName("Acme:Reverb", "Fallback");
    CHECK(sp2.vendor == "Acme" && sp2.name == "Reverb");
    auto sp3 = au::splitAuComponentName("StandaloneUnit", "Fallback");
    CHECK(sp3.vendor == "Unknown Vendor" && sp3.name == "StandaloneUnit");

    // Scoped parameter formatting (TODO #3)
    CHECK(au::formatScopedAuParamName(au::AuParamScope::Global, 0, 1, "Cutoff") == "Cutoff");
    CHECK(au::formatScopedAuParamName(au::AuParamScope::Input, 0, 1, "Gain") == "[Input] Gain");
    CHECK(au::formatScopedAuParamName(au::AuParamScope::Input, 1, 2, "Gain") == "[Input 1] Gain");
    CHECK(au::formatScopedAuParamName(au::AuParamScope::Output, 0, 1, "Pan") == "[Output] Pan");
    CHECK(au::formatScopedAuParamName(au::AuParamScope::Output, 2, 4, "Pan") == "[Output 2] Pan");
}

void testMultiComponentAuPersistenceAndLatency() {
    TempDb tmp("au_multicomp");
    rps::engine::db::DatabaseManager db(tmp.path);
    db.initializeSchema();

    // Multi-component AU bundle (e.g. synth + effect inside one .component)
    rps::ipc::ScanResult multiAu;
    multiAu.name = "ProSynth";
    multiAu.vendor = "AudioCo";
    multiAu.format = "au";
    multiAu.version = "2.1.0";
    multiAu.uid = "aumu-psyn-auco";
    multiAu.category = "Instrument";
    multiAu.numInputs = 0;
    multiAu.numOutputs = 2;
    multiAu.latencySamples = 64;
    multiAu.latencySampleRate = 48000;
    multiAu.scanMethod = "audiounit";
    multiAu.extraData["au_component_count"] = "2";

    multiAu.extraData["au_c0_name"] = "ProSynth";
    multiAu.extraData["au_c0_uid"] = "aumu-psyn-auco";
    multiAu.extraData["au_c0_vendor"] = "AudioCo";
    multiAu.extraData["au_c0_version"] = "2.1.0";
    multiAu.extraData["au_c0_category"] = "Instrument";
    multiAu.extraData["au_c0_au_type"] = "aumu";
    multiAu.extraData["au_c0_au_subtype"] = "psyn";
    multiAu.extraData["au_c0_au_manufacturer"] = "auco";
    multiAu.extraData["au_c0_au_type_num"] = "1635085685";
    multiAu.extraData["au_c0_num_inputs"] = "0";
    multiAu.extraData["au_c0_num_outputs"] = "2";
    multiAu.extraData["au_c0_latency_samples"] = "64";
    multiAu.extraData["au_c0_latency_sample_rate"] = "48000";
    multiAu.extraData["au_c0_scan_method"] = "audiounit";
    multiAu.extraData["au_c0_registration_mode"] = "system";

    multiAu.extraData["au_c1_name"] = "ProSynth FX";
    multiAu.extraData["au_c1_uid"] = "aufx-psfx-auco";
    multiAu.extraData["au_c1_vendor"] = "AudioCo";
    multiAu.extraData["au_c1_version"] = "2.1.0";
    multiAu.extraData["au_c1_category"] = "Effect";
    multiAu.extraData["au_c1_au_type"] = "aufx";
    multiAu.extraData["au_c1_au_subtype"] = "psfx";
    multiAu.extraData["au_c1_au_manufacturer"] = "auco";
    multiAu.extraData["au_c1_au_type_num"] = "1635083896";
    multiAu.extraData["au_c1_num_inputs"] = "2";
    multiAu.extraData["au_c1_num_outputs"] = "2";
    multiAu.extraData["au_c1_latency_samples"] = "-1";
    multiAu.extraData["au_c1_latency_sample_rate"] = "0";
    multiAu.extraData["au_c1_scan_method"] = "audiounit";
    multiAu.extraData["au_c1_registration_mode"] = "dynamic";

    // Legacy single-component AU payload (no au_component_count)
    rps::ipc::ScanResult legacyAu;
    legacyAu.name = "LegacyEQ";
    legacyAu.vendor = "OldCo";
    legacyAu.format = "au";
    legacyAu.version = "1.0.0";
    legacyAu.uid = "aufx-leq1-oldc";
    legacyAu.category = "Effect";
    legacyAu.numInputs = 2;
    legacyAu.numOutputs = 2;
    legacyAu.extraData["au_type"] = "aufx";
    legacyAu.extraData["au_subtype"] = "leq1";
    legacyAu.extraData["au_manufacturer"] = "oldc";

    db.upsertPluginResult("/Library/Audio/Plug-Ins/Components/ProSynth.component", multiAu, 30, "100", "A1");
    db.upsertPluginResult("/Library/Audio/Plug-Ins/Components/LegacyEQ.component", legacyAu, 15, "100", "A2");

    CHECK(queryInt(db.rawDb(), "SELECT COUNT(*) FROM au_plugins;") == 3);

    // Only the 2 unknown-latency AU components should appear when onlyUnknown=true
    auto unknownTargets = db.loadPluginsForLatencyProbe({"au"}, /*onlyUnknown=*/true);
    CHECK(unknownTargets.size() == 2);
    auto allTargets = db.loadPluginsForLatencyProbe({"au"}, /*onlyUnknown=*/false);
    CHECK(allTargets.size() == 3);

    // Update secondary AU component latency independently by UID
    db.updatePluginLatency(
        "/Library/Audio/Plug-Ins/Components/ProSynth.component", 256, 48000, "aufx-psfx-auco");
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM au_plugins WHERE uid = 'aufx-psfx-auco';") == 256);
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM au_plugins WHERE uid = 'aumu-psyn-auco';") == 64);

    // Re-running a metadata scan with latency_samples=-1 on c1 must preserve its learned latency 256
    db.upsertPluginResult("/Library/Audio/Plug-Ins/Components/ProSynth.component", multiAu, 32, "101", "A3");
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM au_plugins WHERE uid = 'aufx-psfx-auco';") == 256);
    CHECK(queryInt(db.rawDb(), "SELECT latency_samples FROM au_plugins WHERE uid = 'aumu-psyn-auco';") == 64);
}

} // namespace

int main() {
    std::printf("=== rps-engine unit tests ===\n\n");
    runTest("DatabaseManager_SchemaAndPragmas", testSchemaAndPragmas);
    runTest("DatabaseManager_UpsertClearAndPruneFormatIsolation", testUpsertClearAndPruneFormatIsolation);
    runTest("DatabaseManager_SkippedAndBlockedCaches", testSkippedAndBlockedCaches);
    runTest("AppPaths_DefaultAndPrecedence", testAppPathsDefaultAndPrecedence);
    runTest("DatabaseManager_CreatesParentDirectories", testCreatesParentDirectories);
    runTest("DatabaseManager_LatencyPersistenceAndProbeQuery", testLatencyPersistenceAndProbeQuery);
    runTest("DatabaseManager_MultiClassVst3AndClapLatencyPersistence", testMultiClassVst3AndClapLatencyPersistence);
    runTest("AuMetadataUtils_FourCC_Version_Category_And_Scope", testAuMetadataUtils);
    runTest("DatabaseManager_MultiComponentAuPersistenceAndLatency", testMultiComponentAuPersistenceAndLatency);
    std::printf("\n  Results: %d passed, %d failed, %d total\n",
                g_passed, g_failed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
