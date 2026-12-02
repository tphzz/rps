#include <rps/core/AppPaths.hpp>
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

} // namespace

int main() {
    std::printf("=== rps-engine unit tests ===\n\n");
    runTest("DatabaseManager_SchemaAndPragmas", testSchemaAndPragmas);
    runTest("DatabaseManager_UpsertClearAndPruneFormatIsolation", testUpsertClearAndPruneFormatIsolation);
    runTest("DatabaseManager_SkippedAndBlockedCaches", testSkippedAndBlockedCaches);
    runTest("AppPaths_DefaultAndPrecedence", testAppPathsDefaultAndPrecedence);
    runTest("DatabaseManager_CreatesParentDirectories", testCreatesParentDirectories);
    std::printf("\n  Results: %d passed, %d failed, %d total\n",
                g_passed, g_failed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
