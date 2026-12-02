#include <rps/engine/db/DatabaseManager.hpp>

#include <boost/filesystem.hpp>
#include <sqlite3.h>

#include <cstdio>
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

} // namespace

int main() {
    std::printf("=== rps-engine unit tests ===\n\n");
    runTest("DatabaseManager_SchemaAndPragmas", testSchemaAndPragmas);
    runTest("DatabaseManager_UpsertClearAndPruneFormatIsolation", testUpsertClearAndPruneFormatIsolation);
    runTest("DatabaseManager_SkippedAndBlockedCaches", testSkippedAndBlockedCaches);
    std::printf("\n  Results: %d passed, %d failed, %d total\n",
                g_passed, g_failed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
