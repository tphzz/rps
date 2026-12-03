#include <rps/engine/db/DatabaseManager.hpp>
#include <sqlite3.h>
#include <charconv>
#include <iostream>
#include <stdexcept>
#include <sstream>
#include <string_view>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100)
#pragma warning(disable: 4244)
#pragma warning(disable: 4245)
#endif
#include <boost/json.hpp>
#include <boost/crc.hpp>
#include <boost/filesystem.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include <fstream>

namespace rps::engine::db {

namespace {

/// RAII transaction guard: issues BEGIN TRANSACTION on construction and
/// automatically issues ROLLBACK on scope exit unless commit() succeeds.
class ScopedTransaction {
public:
    explicit ScopedTransaction(sqlite3* db) : m_db(db) {
        exec("BEGIN TRANSACTION;");
    }

    ~ScopedTransaction() {
        if (!m_committed && m_db) {
            char* errMsg = nullptr;
            sqlite3_exec(m_db, "ROLLBACK;", nullptr, nullptr, &errMsg);
            if (errMsg) sqlite3_free(errMsg);
        }
    }

    ScopedTransaction(const ScopedTransaction&) = delete;
    ScopedTransaction& operator=(const ScopedTransaction&) = delete;

    void commit() {
        exec("COMMIT;");
        m_committed = true;
    }

private:
    void exec(const char* sql) {
        char* errMsg = nullptr;
        if (sqlite3_exec(m_db, sql, nullptr, nullptr, &errMsg) != SQLITE_OK) {
            std::string errStr = errMsg ? errMsg : "Unknown SQLite error";
            if (errMsg) sqlite3_free(errMsg);
            throw std::runtime_error(std::string("SQLite transaction error: ") + errStr + " (Query: " + sql + ")");
        }
    }

    sqlite3* m_db = nullptr;
    bool m_committed = false;
};

} // namespace

namespace {

std::string pathToUtf8(const boost::filesystem::path& p) {
#ifdef _WIN32
    const std::wstring wide = p.wstring();
    if (wide.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return p.string();
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
#else
    return p.string();
#endif
}

bool isSpecialSqlitePath(std::string_view utf8Path) {
    return utf8Path.empty() || utf8Path == ":memory:" || utf8Path.starts_with("file:");
}

} // namespace

DatabaseManager::DatabaseManager(const boost::filesystem::path& dbPath) {
    const std::string utf8Path = pathToUtf8(dbPath);
    if (!isSpecialSqlitePath(utf8Path)) {
        const auto parentDir = dbPath.parent_path();
        if (!parentDir.empty()) {
            boost::system::error_code ec;
            boost::filesystem::create_directories(parentDir, ec);
            if (ec) {
                throw std::runtime_error("Failed to create database directory '" +
                                         pathToUtf8(parentDir) + "': " + ec.message());
            }
        }
    }

    if (sqlite3_open(utf8Path.c_str(), &m_db) != SQLITE_OK) {
        std::string errMsg = m_db ? sqlite3_errmsg(m_db) : "out of memory";
        if (m_db) {
            sqlite3_close(m_db);
            m_db = nullptr;
        }
        throw std::runtime_error("Failed to open SQLite database '" + utf8Path + "': " + errMsg);
    }
    // Retry on SQLITE_BUSY for up to 5 seconds instead of failing immediately.
    // Multiple worker threads and external processes may write concurrently.
    sqlite3_busy_timeout(m_db, 5000);
    // Enforce FOREIGN KEY constraints (including ON DELETE CASCADE) on this connection.
    executeQuery("PRAGMA foreign_keys = ON;");
}

DatabaseManager::~DatabaseManager() {
    if (m_db) {
        sqlite3_close(m_db);
    }
}

void DatabaseManager::executeQuery(const std::string& query) {
    char* errMsg = nullptr;
    if (sqlite3_exec(m_db, query.c_str(), nullptr, nullptr, &errMsg) != SQLITE_OK) {
        std::string errStr = errMsg ? errMsg : "Unknown SQLite error";
        if (errMsg) sqlite3_free(errMsg);
        throw std::runtime_error("SQLite query execution failed: " + errStr + " (Query: " + query + ")");
    }
}

void DatabaseManager::initializeSchema() {
    std::lock_guard<std::mutex> lock(m_dbMutex);

    const std::string createTablePlugins = R"(
        CREATE TABLE IF NOT EXISTS plugins (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            format TEXT,
            path TEXT UNIQUE NOT NULL,
            name TEXT,
            uid TEXT,
            vendor TEXT,
            version TEXT,
            description TEXT,
            url TEXT,
            category TEXT,
            num_inputs INTEGER DEFAULT 0,
            num_outputs INTEGER DEFAULT 0,
            status TEXT NOT NULL,
            error_message TEXT,
            scan_time_ms INTEGER DEFAULT 0,
            file_mtime TEXT,
            file_hash TEXT,
            factory_email TEXT,
            factory_flags INTEGER DEFAULT 0,
            architecture TEXT,
            latency_samples INTEGER DEFAULT -1,
            latency_sample_rate INTEGER DEFAULT 0,
            last_scanned TIMESTAMP DEFAULT CURRENT_TIMESTAMP
        );
    )";

    const std::string createTableParameters = R"(
        CREATE TABLE IF NOT EXISTS parameters (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            plugin_id INTEGER NOT NULL,
            param_index INTEGER NOT NULL,
            name TEXT NOT NULL,
            default_value REAL,
            FOREIGN KEY (plugin_id) REFERENCES plugins(id) ON DELETE CASCADE
        );
    )";

    const std::string createTableAaxPlugins = R"(
        CREATE TABLE IF NOT EXISTS aax_plugins (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            plugin_id INTEGER NOT NULL,
            plugin_index INTEGER NOT NULL,
            manufacturer_id TEXT,
            manufacturer_id_num INTEGER,
            product_id TEXT,
            product_id_num INTEGER,
            aax_plugin_id TEXT,
            aax_plugin_id_num INTEGER,
            effect_id TEXT,
            plugin_type INTEGER,
            stem_format_input INTEGER,
            stem_format_output INTEGER,
            stem_format_sidechain INTEGER,
            FOREIGN KEY (plugin_id) REFERENCES plugins(id) ON DELETE CASCADE
        );
    )";

    const std::string createTablePluginsSkipped = R"(
        CREATE TABLE IF NOT EXISTS plugins_skipped (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            path TEXT UNIQUE NOT NULL,
            format TEXT,
            reason TEXT,
            file_mtime TEXT,
            last_scanned TIMESTAMP DEFAULT CURRENT_TIMESTAMP
        );
    )";

    const std::string createTablePluginsBlocked = R"(
        CREATE TABLE IF NOT EXISTS plugins_blocked (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            path TEXT UNIQUE NOT NULL,
            format TEXT,
            reason TEXT,
            file_mtime TEXT,
            last_scanned TIMESTAMP DEFAULT CURRENT_TIMESTAMP
        );
    )";

    const std::string createTableVst3Classes = R"(
        CREATE TABLE IF NOT EXISTS vst3_classes (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            plugin_id INTEGER NOT NULL,
            class_index INTEGER NOT NULL,
            name TEXT,
            uid TEXT,
            category TEXT,
            class_category TEXT,
            cardinality INTEGER,
            class_flags INTEGER,
            sub_categories TEXT,
            sdk_version TEXT,
            vendor TEXT,
            version TEXT,
            num_inputs INTEGER DEFAULT 0,
            num_outputs INTEGER DEFAULT 0,
            latency_samples INTEGER DEFAULT -1,
            latency_sample_rate INTEGER DEFAULT 0,
            FOREIGN KEY (plugin_id) REFERENCES plugins(id) ON DELETE CASCADE
        );
    )";

    const std::string createTableClapPlugins = R"(
        CREATE TABLE IF NOT EXISTS clap_plugins (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            plugin_id INTEGER NOT NULL,
            plugin_index INTEGER NOT NULL,
            name TEXT,
            uid TEXT,
            vendor TEXT,
            version TEXT,
            description TEXT,
            url TEXT,
            category TEXT,
            num_inputs INTEGER DEFAULT 0,
            num_outputs INTEGER DEFAULT 0,
            latency_samples INTEGER DEFAULT -1,
            latency_sample_rate INTEGER DEFAULT 0,
            FOREIGN KEY (plugin_id) REFERENCES plugins(id) ON DELETE CASCADE
        );
    )";

    const std::string createTableVst3CompatUids = R"(
        CREATE TABLE IF NOT EXISTS vst3_compat_uids (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            class_id INTEGER NOT NULL,
            new_uid TEXT NOT NULL,
            old_uid TEXT NOT NULL,
            FOREIGN KEY (class_id) REFERENCES vst3_classes(id) ON DELETE CASCADE
        );
    )";

    const std::string createTableAuPlugins = R"(
        CREATE TABLE IF NOT EXISTS au_plugins (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            plugin_id INTEGER NOT NULL,
            component_index INTEGER DEFAULT 0,
            name TEXT,
            uid TEXT,
            vendor TEXT,
            version TEXT,
            category TEXT,
            description TEXT,
            au_type TEXT,
            au_subtype TEXT,
            au_manufacturer TEXT,
            au_type_num INTEGER DEFAULT 0,
            au_subtype_num INTEGER DEFAULT 0,
            au_manufacturer_num INTEGER DEFAULT 0,
            au_flags INTEGER DEFAULT 0,
            num_inputs INTEGER DEFAULT 0,
            num_outputs INTEGER DEFAULT 0,
            latency_samples INTEGER DEFAULT -1,
            latency_sample_rate INTEGER DEFAULT 0,
            scan_method TEXT,
            registration_mode TEXT,
            FOREIGN KEY (plugin_id) REFERENCES plugins(id) ON DELETE CASCADE
        );
    )";

    executeQuery(createTablePlugins);
    
    // Migration: add architecture column if it doesn't exist
    try {
        executeQuery("ALTER TABLE plugins ADD COLUMN architecture TEXT;");
    } catch (...) {
        // Column likely already exists
    }
    executeQuery(createTableParameters);
    executeQuery(createTableAaxPlugins);
    executeQuery(createTableVst3Classes);
    executeQuery(createTableVst3CompatUids);
    executeQuery(createTableClapPlugins);
    executeQuery(createTableAuPlugins);
    executeQuery(createTablePluginsSkipped);
    executeQuery(createTablePluginsBlocked);

    // Enable WAL mode for better concurrent write performance.
    // WAL allows readers and writers to operate simultaneously.
    // PRAGMA returns a result row, so we use sqlite3_exec directly.
    {
        char* errMsg = nullptr;
        sqlite3_exec(m_db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, &errMsg);
        if (errMsg) sqlite3_free(errMsg);
    }

    // Migrate existing databases: add columns if they don't exist.
    // SQLite ALTER TABLE ADD COLUMN is safe if column already exists (we catch the error).
    auto tryAddColumn = [this](const std::string& sql) {
        char* errMsg = nullptr;
        sqlite3_exec(m_db, sql.c_str(), nullptr, nullptr, &errMsg);
        if (errMsg) sqlite3_free(errMsg); // Ignore "duplicate column" errors
    };
    tryAddColumn("ALTER TABLE plugins ADD COLUMN format TEXT;");
    tryAddColumn("ALTER TABLE plugins ADD COLUMN file_mtime TEXT;");
    tryAddColumn("ALTER TABLE plugins ADD COLUMN file_hash TEXT;");
    tryAddColumn("ALTER TABLE plugins ADD COLUMN factory_email TEXT;");
    tryAddColumn("ALTER TABLE plugins ADD COLUMN factory_flags INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE plugins ADD COLUMN latency_samples INTEGER DEFAULT -1;");
    tryAddColumn("ALTER TABLE plugins ADD COLUMN latency_sample_rate INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN class_category TEXT;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN cardinality INTEGER;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN class_flags INTEGER;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN sub_categories TEXT;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN sdk_version TEXT;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN num_inputs INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN num_outputs INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN latency_samples INTEGER DEFAULT -1;");
    tryAddColumn("ALTER TABLE vst3_classes ADD COLUMN latency_sample_rate INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN component_index INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN name TEXT;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN uid TEXT;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN vendor TEXT;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN version TEXT;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN category TEXT;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN description TEXT;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN au_type_num INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN au_subtype_num INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN au_manufacturer_num INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN num_inputs INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN num_outputs INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN latency_samples INTEGER DEFAULT -1;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN latency_sample_rate INTEGER DEFAULT 0;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN scan_method TEXT;");
    tryAddColumn("ALTER TABLE au_plugins ADD COLUMN registration_mode TEXT;");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_vst3_classes_plugin_uid "
                 "ON vst3_classes(plugin_id, uid COLLATE NOCASE);");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_clap_plugins_plugin_uid "
                 "ON clap_plugins(plugin_id, uid COLLATE NOCASE);");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_au_plugins_plugin_uid "
                 "ON au_plugins(plugin_id, uid COLLATE NOCASE);");

    // -----------------------------------------------------------------------
    // Indexes — CREATE INDEX IF NOT EXISTS is safe for incremental migration.
    // -----------------------------------------------------------------------

    // plugins: covering index for ListPlugins gRPC query
    // (WHERE status = 'SUCCESS' AND format = ? ORDER BY name)
    // This serves the query as an index-only scan — no table access needed.
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_status_format_name "
                 "ON plugins(status, format, name);");

    // plugins: format-only index for cache loading and format-filtered deletes
    // (WHERE format IN (...))
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_format "
                 "ON plugins(format);");

    // plugins: NOCASE name index for future autocomplete / fuzzy search
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_name_nocase "
                 "ON plugins(name COLLATE NOCASE);");

    // plugins: vendor index for future vendor-based filtering / autocomplete
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_vendor "
                 "ON plugins(vendor COLLATE NOCASE);");

    // plugins: uid index for direct UID lookups (hosting / graph references)
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_uid "
                 "ON plugins(uid);");

    // plugins: latency index for tracking/low-latency filtering
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_latency "
                 "ON plugins(latency_samples);");

    // Child table FK indexes: SQLite does NOT auto-create indexes for
    // FOREIGN KEY columns. Without these, every DELETE FROM parameters
    // WHERE plugin_id = ? does a full table scan.
    executeQuery("CREATE INDEX IF NOT EXISTS idx_parameters_plugin_id "
                 "ON parameters(plugin_id);");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_aax_plugins_plugin_id "
                 "ON aax_plugins(plugin_id);");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_vst3_classes_plugin_id "
                 "ON vst3_classes(plugin_id);");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_vst3_compat_class_id "
                 "ON vst3_compat_uids(class_id);");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_au_plugins_plugin_id "
                 "ON au_plugins(plugin_id);");

    // Skipped/blocked: format index for incremental cache loading
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_skipped_format "
                 "ON plugins_skipped(format);");
    executeQuery("CREATE INDEX IF NOT EXISTS idx_plugins_blocked_format "
                 "ON plugins_blocked(format);");

    // -----------------------------------------------------------------------
    // FTS5 Full-Text Search — enables fast fuzzy/autocomplete search over
    // plugin names, vendors, and categories. The virtual table is kept in
    // sync by triggers so callers never need to update it manually.
    //
    // Usage:  SELECT * FROM plugins_fts WHERE plugins_fts MATCH 'pro*'
    //         ORDER BY rank;
    //
    // The content= and content_rowid= options make this a "content-sync"
    // (external content) FTS table backed by the plugins table. The triggers
    // keep it perfectly in sync.
    // -----------------------------------------------------------------------
    executeQuery(R"(
        CREATE VIRTUAL TABLE IF NOT EXISTS plugins_fts USING fts5(
            name, vendor, category, format,
            content='plugins',
            content_rowid='id',
            tokenize='unicode61 remove_diacritics 2'
        );
    )");

    // Triggers: automatically mirror plugins INSERT/UPDATE/DELETE to the FTS index.
    // Only index successful plugins to keep the index lean and relevant.

    // After INSERT: add to FTS if status is SUCCESS
    executeQuery(R"(
        CREATE TRIGGER IF NOT EXISTS plugins_fts_insert AFTER INSERT ON plugins
        WHEN new.status = 'SUCCESS'
        BEGIN
            INSERT INTO plugins_fts(rowid, name, vendor, category, format)
            VALUES (new.id, new.name, new.vendor, new.category, new.format);
        END;
    )");

    // After UPDATE: remove old entry, add new one if SUCCESS
    executeQuery(R"(
        CREATE TRIGGER IF NOT EXISTS plugins_fts_update AFTER UPDATE ON plugins
        BEGIN
            INSERT INTO plugins_fts(plugins_fts, rowid, name, vendor, category, format)
            VALUES ('delete', old.id, old.name, old.vendor, old.category, old.format);
            INSERT INTO plugins_fts(rowid, name, vendor, category, format)
            SELECT new.id, new.name, new.vendor, new.category, new.format
            WHERE new.status = 'SUCCESS';
        END;
    )");

    // After DELETE: remove from FTS
    executeQuery(R"(
        CREATE TRIGGER IF NOT EXISTS plugins_fts_delete AFTER DELETE ON plugins
        BEGIN
            INSERT INTO plugins_fts(plugins_fts, rowid, name, vendor, category, format)
            VALUES ('delete', old.id, old.name, old.vendor, old.category, old.format);
        END;
    )");

    // Rebuild FTS index from current plugins table contents.
    // This handles migration from pre-FTS databases and repairs any drift.
    // The 'rebuild' command is idempotent and fast for small tables (~3000 plugins ≈ 5ms).
    executeQuery("INSERT INTO plugins_fts(plugins_fts) VALUES ('rebuild');");
}

void DatabaseManager::upsertPluginResult(const boost::filesystem::path& pluginPath, const rps::ipc::ScanResult& result,
                                          int64_t scanTimeMs, const std::string& fileMtime, const std::string& fileHash,
                                          const std::string& architecture) {
    std::lock_guard<std::mutex> lock(m_dbMutex);

    // Wrap the entire operation in a single transaction. Without this, each
    // INSERT is an implicit transaction with its own fsync — 30-50s for a
    // plugin with thousands of parameters. With an explicit transaction,
    // all writes share a single fsync at COMMIT (or ROLLBACK on error).
    ScopedTransaction txn(m_db);

    sqlite3_stmt* stmt = nullptr;
    
    // 1. Upsert into plugins table (preserve previously learned latency when normal scan doesn't probe it)
    const std::string upsertPluginSql = R"(
        INSERT INTO plugins (format, path, name, uid, vendor, version, description, url, category, num_inputs, num_outputs, status, error_message, scan_time_ms, file_mtime, file_hash, factory_email, factory_flags, architecture, latency_samples, latency_sample_rate, last_scanned)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'SUCCESS', NULL, ?, ?, ?, ?, ?, ?, ?, ?, CURRENT_TIMESTAMP)
        ON CONFLICT(path) DO UPDATE SET
            format=excluded.format,
            name=excluded.name,
            uid=excluded.uid,
            vendor=excluded.vendor,
            version=excluded.version,
            description=excluded.description,
            url=excluded.url,
            category=excluded.category,
            num_inputs=excluded.num_inputs,
            num_outputs=excluded.num_outputs,
            status=excluded.status,
            error_message=excluded.error_message,
            scan_time_ms=excluded.scan_time_ms,
            file_mtime=excluded.file_mtime,
            file_hash=excluded.file_hash,
            factory_email=excluded.factory_email,
            factory_flags=excluded.factory_flags,
            architecture=excluded.architecture,
            latency_samples=CASE WHEN excluded.latency_samples >= 0 THEN excluded.latency_samples ELSE plugins.latency_samples END,
            latency_sample_rate=CASE WHEN excluded.latency_samples >= 0 THEN excluded.latency_sample_rate ELSE plugins.latency_sample_rate END,
            last_scanned=excluded.last_scanned;
    )";

    if (sqlite3_prepare_v2(m_db, upsertPluginSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare plugin upsert statement.\n";
        return;
    }

    std::string pathStr = pluginPath.string();
    sqlite3_bind_text(stmt, 1, result.format.c_str(), -1, SQLITE_TRANSIENT);     // format
    sqlite3_bind_text(stmt, 2, pathStr.c_str(), -1, SQLITE_TRANSIENT);            // path
    sqlite3_bind_text(stmt, 3, result.name.c_str(), -1, SQLITE_TRANSIENT);        // name
    sqlite3_bind_text(stmt, 4, result.uid.c_str(), -1, SQLITE_TRANSIENT);         // uid
    sqlite3_bind_text(stmt, 5, result.vendor.c_str(), -1, SQLITE_TRANSIENT);      // vendor
    sqlite3_bind_text(stmt, 6, result.version.c_str(), -1, SQLITE_TRANSIENT);     // version
    sqlite3_bind_text(stmt, 7, result.description.c_str(), -1, SQLITE_TRANSIENT); // description
    sqlite3_bind_text(stmt, 8, result.url.c_str(), -1, SQLITE_TRANSIENT);         // url
    sqlite3_bind_text(stmt, 9, result.category.c_str(), -1, SQLITE_TRANSIENT);    // category
    sqlite3_bind_int(stmt, 10, result.numInputs);                                 // num_inputs
    sqlite3_bind_int(stmt, 11, result.numOutputs);                                // num_outputs
    // 'SUCCESS' and NULL are literals in the SQL                                  // status, error_message
    sqlite3_bind_int64(stmt, 12, scanTimeMs);                                     // scan_time_ms
    sqlite3_bind_text(stmt, 13, fileMtime.c_str(), -1, SQLITE_TRANSIENT);         // file_mtime
    sqlite3_bind_text(stmt, 14, fileHash.c_str(), -1, SQLITE_TRANSIENT);          // file_hash

    // Extract factory_email and factory_flags from extraData (set by Vst3Scanner)
    auto emailIt = result.extraData.find("vst3_factory_email");
    std::string factoryEmail = (emailIt != result.extraData.end()) ? emailIt->second : "";
    auto flagsIt = result.extraData.find("vst3_factory_flags");
    int factoryFlags = 0;
    if (flagsIt != result.extraData.end() && !flagsIt->second.empty()) {
        int parsed = 0;
        const auto* begin = flagsIt->second.data();
        const auto* end = begin + flagsIt->second.size();
        if (std::from_chars(begin, end, parsed).ec == std::errc{}) {
            factoryFlags = parsed;
        }
    }
    sqlite3_bind_text(stmt, 15, factoryEmail.c_str(), -1, SQLITE_TRANSIENT);      // factory_email
    sqlite3_bind_int(stmt, 16, factoryFlags);                                     // factory_flags
    sqlite3_bind_text(stmt, 17, architecture.c_str(), -1, SQLITE_TRANSIENT);      // architecture
    sqlite3_bind_int(stmt, 18, result.latencySamples);                            // latency_samples
    sqlite3_bind_int(stmt, 19, static_cast<int>(result.latencySampleRate));       // latency_sample_rate

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "Failed to execute plugin upsert.\n";
    }
    sqlite3_finalize(stmt);

    // 2. Get the plugin ID we just inserted/updated
    sqlite3_int64 pluginId = sqlite3_last_insert_rowid(m_db);

    // If it was an update, last_insert_rowid() might not return the correct ID. 
    // Let's fetch it explicitly.
    const std::string selectIdSql = "SELECT id FROM plugins WHERE path = ?";
    if (sqlite3_prepare_v2(m_db, selectIdSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, pathStr.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            pluginId = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }

    // 3. Clear old parameters and insert new ones
    const std::string deleteParamsSql = "DELETE FROM parameters WHERE plugin_id = ?";
    if (sqlite3_prepare_v2(m_db, deleteParamsSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    const std::string insertParamSql = R"(
        INSERT INTO parameters (plugin_id, param_index, name, default_value)
        VALUES (?, ?, ?, ?)
    )";

    if (sqlite3_prepare_v2(m_db, insertParamSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        for (const auto& param : result.parameters) {
            sqlite3_bind_int64(stmt, 1, pluginId);
            sqlite3_bind_int(stmt, 2, param.id);
            sqlite3_bind_text(stmt, 3, param.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_double(stmt, 4, param.defaultValue);
            
            sqlite3_step(stmt);
            sqlite3_reset(stmt); // Reset for next iteration
        }
        sqlite3_finalize(stmt);
    }

    // If this is an AAX plugin, store variant data in aax_plugins table
    if (result.format == "aax" && !result.extraData.empty()) {
        upsertAaxPluginVariants(pluginId, result);
    }

    // If this is a VST3 plugin, store class entries in vst3_classes table
    if (result.format == "vst3" && !result.extraData.empty()) {
        upsertVst3Classes(pluginId, result);
    }

    // If this is a CLAP plugin, store sub-plugin entries in clap_plugins table
    if (result.format == "clap" && !result.extraData.empty()) {
        upsertClapPlugins(pluginId, result);
    }

    // If this is an AU plugin, store data in au_plugins table
    if (result.format == "au" && !result.extraData.empty()) {
        upsertAuPlugins(pluginId, result);
    }

    txn.commit();
}

void DatabaseManager::upsertAaxPluginVariants(int64_t pluginId, const rps::ipc::ScanResult& result) {
    // Delete old AAX variants for this plugin
    sqlite3_stmt* stmt = nullptr;
    const std::string deleteOldSql = "DELETE FROM aax_plugins WHERE plugin_id = ?";
    if (sqlite3_prepare_v2(m_db, deleteOldSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // Parse variant count from extraData
    auto it = result.extraData.find("aax_variant_count");
    if (it == result.extraData.end()) return;
    int variantCount = std::stoi(it->second);

    const std::string insertSql = R"(
        INSERT INTO aax_plugins (plugin_id, plugin_index, manufacturer_id, manufacturer_id_num,
            product_id, product_id_num, aax_plugin_id, aax_plugin_id_num,
            effect_id, plugin_type, stem_format_input, stem_format_output, stem_format_sidechain)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )";

    if (sqlite3_prepare_v2(m_db, insertSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare AAX variant insert.\n";
        return;
    }

    for (int i = 0; i < variantCount; ++i) {
        std::string prefix = "aax_v" + std::to_string(i) + "_";
        auto getStr = [&](const std::string& key) -> std::string {
            auto found = result.extraData.find(prefix + key);
            return (found != result.extraData.end()) ? found->second : "";
        };
        auto getInt = [&](const std::string& key) -> int64_t {
            auto found = result.extraData.find(prefix + key);
            if (found != result.extraData.end() && !found->second.empty()) {
                try { return std::stoll(found->second); } catch (...) {}
            }
            return 0;
        };

        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_bind_int(stmt, 2, i + 1);

        std::string mfgId = getStr("manufacturer_id");
        sqlite3_bind_text(stmt, 3, mfgId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 4, getInt("manufacturer_id_num"));

        std::string prodId = getStr("product_id");
        sqlite3_bind_text(stmt, 5, prodId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 6, getInt("product_id_num"));

        std::string plgId = getStr("plugin_id");
        sqlite3_bind_text(stmt, 7, plgId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 8, getInt("plugin_id_num"));

        std::string effectId = getStr("effect_id");
        sqlite3_bind_text(stmt, 9, effectId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 10, getInt("plugin_type"));
        sqlite3_bind_int64(stmt, 11, getInt("stem_format_input"));
        sqlite3_bind_int64(stmt, 12, getInt("stem_format_output"));
        sqlite3_bind_int64(stmt, 13, getInt("stem_format_sidechain"));

        sqlite3_step(stmt);
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
}

void DatabaseManager::upsertVst3Classes(int64_t pluginId, const rps::ipc::ScanResult& result) {
    // Snapshot previously learned/probed per-class latencies & I/O counts before replacing rows
    struct PreservedClassAudio {
        int32_t latencySamples = -1;
        int32_t latencySampleRate = 0;
        int32_t numInputs = 0;
        int32_t numOutputs = 0;
    };
    std::map<std::string, PreservedClassAudio> preservedByUid;
    sqlite3_stmt* stmt = nullptr;
    const char* snapSql =
        "SELECT lower(COALESCE(uid, '')), COALESCE(latency_samples, -1), "
        "COALESCE(latency_sample_rate, 0), COALESCE(num_inputs, 0), COALESCE(num_outputs, 0) "
        "FROM vst3_classes WHERE plugin_id = ?;";
    if (sqlite3_prepare_v2(m_db, snapSql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            if (const auto* u = sqlite3_column_text(stmt, 0)) {
                std::string key = reinterpret_cast<const char*>(u);
                if (!key.empty()) {
                    PreservedClassAudio info;
                    info.latencySamples = sqlite3_column_int(stmt, 1);
                    info.latencySampleRate = sqlite3_column_int(stmt, 2);
                    info.numInputs = sqlite3_column_int(stmt, 3);
                    info.numOutputs = sqlite3_column_int(stmt, 4);
                    preservedByUid[std::move(key)] = info;
                }
            }
        }
        sqlite3_finalize(stmt);
    }

    // Delete old VST3 compat UIDs (cascade would handle this, but be explicit)
    const std::string deleteCompatSql = "DELETE FROM vst3_compat_uids WHERE class_id IN (SELECT id FROM vst3_classes WHERE plugin_id = ?)";
    if (sqlite3_prepare_v2(m_db, deleteCompatSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // Delete old VST3 classes for this plugin
    const std::string deleteOldSql = "DELETE FROM vst3_classes WHERE plugin_id = ?";
    if (sqlite3_prepare_v2(m_db, deleteOldSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // Use vst3_all_c{N}_ prefix (ALL classes) if available, fall back to vst3_c{N}_ (processors only)
    auto allIt = result.extraData.find("vst3_all_class_count");
    auto procIt = result.extraData.find("vst3_class_count");
    bool useAllClasses = (allIt != result.extraData.end());
    int classCount = 0;
    std::string prefixBase;
    if (useAllClasses) {
        classCount = std::stoi(allIt->second);
        prefixBase = "vst3_all_c";
    } else if (procIt != result.extraData.end()) {
        classCount = std::stoi(procIt->second);
        prefixBase = "vst3_c";
    } else {
        return;
    }

    const std::string insertSql = R"(
        INSERT INTO vst3_classes (plugin_id, class_index, name, uid, category, class_category,
            cardinality, class_flags, sub_categories, sdk_version, vendor, version,
            num_inputs, num_outputs, latency_samples, latency_sample_rate)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )";

    if (sqlite3_prepare_v2(m_db, insertSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare VST3 class insert.\n";
        return;
    }

    auto toLowerCopy = [](const std::string& s) {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };
    const std::string mainUidLower = toLowerCopy(result.uid);

    for (int i = 0; i < classCount; ++i) {
        std::string prefix = prefixBase + std::to_string(i) + "_";
        auto getStr = [&](const std::string& key) -> std::string {
            auto found = result.extraData.find(prefix + key);
            return (found != result.extraData.end()) ? found->second : "";
        };
        auto getInt = [&](const std::string& key) -> int64_t {
            auto found = result.extraData.find(prefix + key);
            if (found != result.extraData.end() && !found->second.empty()) {
                try { return std::stoll(found->second); } catch (...) {}
            }
            return 0;
        };

        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_bind_int(stmt, 2, i);

        std::string name = getStr("name");
        std::string uid = getStr(useAllClasses ? "cid" : "uid");
        // For vst3_all_ prefix: 'category' is class category (e.g. "Audio Module Class")
        // and 'subCategories' is pipe-delimited subcats.
        // For vst3_c_ prefix: 'category' is actually subCategories (legacy).
        std::string subCats = useAllClasses ? getStr("subCategories") : getStr("category");
        std::string classCategory = useAllClasses ? getStr("category") : "";
        std::string vendor = getStr("vendor");
        std::string version = getStr("version");
        std::string sdkVersion = getStr("sdkVersion");
        int64_t cardinality = getInt("cardinality");
        int64_t classFlags = getInt("classFlags");

        const std::string uidLower = toLowerCopy(uid);
        int32_t numIn = 0;
        int32_t numOut = 0;
        int32_t latSamples = -1;
        int32_t latSr = 0;
        if (auto pit = preservedByUid.find(uidLower); pit != preservedByUid.end()) {
            numIn = pit->second.numInputs;
            numOut = pit->second.numOutputs;
            latSamples = pit->second.latencySamples;
            latSr = pit->second.latencySampleRate;
        }
        if (!mainUidLower.empty() && uidLower == mainUidLower) {
            if (result.numInputs > 0) numIn = static_cast<int32_t>(result.numInputs);
            if (result.numOutputs > 0) numOut = static_cast<int32_t>(result.numOutputs);
            if (result.latencySamples >= 0) {
                latSamples = result.latencySamples;
                latSr = static_cast<int32_t>(result.latencySampleRate);
            }
        }

        sqlite3_bind_text(stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, uid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, subCats.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, classCategory.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 7, cardinality);
        sqlite3_bind_int64(stmt, 8, classFlags);
        sqlite3_bind_text(stmt, 9, subCats.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 10, sdkVersion.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 11, vendor.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 12, version.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 13, numIn);
        sqlite3_bind_int(stmt, 14, numOut);
        sqlite3_bind_int(stmt, 15, latSamples);
        sqlite3_bind_int(stmt, 16, latSr);

        sqlite3_step(stmt);
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);

    // Insert compatibility UIDs
    if (!useAllClasses) return; // compat UIDs only available with vst3_all_ prefix

    // We need to retrieve the inserted class IDs to link compat UIDs.
    // Re-query the class IDs we just inserted.
    const std::string selectClassesSql = "SELECT id, class_index FROM vst3_classes WHERE plugin_id = ? ORDER BY class_index";
    std::map<int, int64_t> classIdMap; // class_index -> DB id
    if (sqlite3_prepare_v2(m_db, selectClassesSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            int64_t dbId = sqlite3_column_int64(stmt, 0);
            int classIdx = sqlite3_column_int(stmt, 1);
            classIdMap[classIdx] = dbId;
        }
        sqlite3_finalize(stmt);
    }

    const std::string insertCompatSql = "INSERT INTO vst3_compat_uids (class_id, new_uid, old_uid) VALUES (?, ?, ?)";
    if (sqlite3_prepare_v2(m_db, insertCompatSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return;
    }

    for (int i = 0; i < classCount; ++i) {
        std::string prefix = prefixBase + std::to_string(i) + "_";
        auto compatCountIt = result.extraData.find(prefix + "compat_count");
        if (compatCountIt == result.extraData.end()) continue;
        int compatCount = std::stoi(compatCountIt->second);
        auto classDbIt = classIdMap.find(i);
        if (classDbIt == classIdMap.end()) continue;
        int64_t classDbId = classDbIt->second;

        for (int j = 0; j < compatCount; ++j) {
            std::string cPrefix = prefix + "compat_" + std::to_string(j) + "_";
            auto newIt = result.extraData.find(cPrefix + "new");
            auto oldIt = result.extraData.find(cPrefix + "old");
            if (newIt == result.extraData.end() || oldIt == result.extraData.end()) continue;

            sqlite3_bind_int64(stmt, 1, classDbId);
            sqlite3_bind_text(stmt, 2, newIt->second.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, oldIt->second.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_reset(stmt);
        }
    }
    sqlite3_finalize(stmt);
}

void DatabaseManager::upsertClapPlugins(int64_t pluginId, const rps::ipc::ScanResult& result) {
    auto countIt = result.extraData.find("clap_plugin_count");
    if (countIt == result.extraData.end()) return;
    int pluginCount = 0;
    try {
        pluginCount = std::stoi(countIt->second);
    } catch (...) {
        return;
    }
    if (pluginCount <= 0) return;

    struct PreservedClapLatency {
        int32_t latencySamples = -1;
        int32_t latencySampleRate = 0;
    };
    std::map<std::string, PreservedClapLatency> preservedByUid;
    sqlite3_stmt* stmt = nullptr;
    const char* snapSql =
        "SELECT lower(COALESCE(uid, '')), COALESCE(latency_samples, -1), COALESCE(latency_sample_rate, 0) "
        "FROM clap_plugins WHERE plugin_id = ?;";
    if (sqlite3_prepare_v2(m_db, snapSql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            if (const auto* u = sqlite3_column_text(stmt, 0)) {
                std::string key = reinterpret_cast<const char*>(u);
                if (!key.empty()) {
                    preservedByUid[std::move(key)] = {
                        sqlite3_column_int(stmt, 1),
                        sqlite3_column_int(stmt, 2),
                    };
                }
            }
        }
        sqlite3_finalize(stmt);
    }

    const char* deleteOldSql = "DELETE FROM clap_plugins WHERE plugin_id = ?;";
    if (sqlite3_prepare_v2(m_db, deleteOldSql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    const char* insertSql =
        "INSERT INTO clap_plugins (plugin_id, plugin_index, name, uid, vendor, version, "
        "description, url, category, num_inputs, num_outputs, latency_samples, latency_sample_rate) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
    if (sqlite3_prepare_v2(m_db, insertSql, -1, &stmt, nullptr) != SQLITE_OK) {
        return;
    }

    auto toLowerCopy = [](const std::string& s) {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };
    const std::string mainUidLower = toLowerCopy(result.uid);

    for (int i = 0; i < pluginCount; ++i) {
        const std::string prefix = "clap_p" + std::to_string(i) + "_";
        auto getStr = [&](const std::string& key) -> std::string {
            auto found = result.extraData.find(prefix + key);
            return (found != result.extraData.end()) ? found->second : "";
        };
        auto getInt = [&](const std::string& key) -> int32_t {
            auto found = result.extraData.find(prefix + key);
            if (found != result.extraData.end() && !found->second.empty()) {
                int32_t parsed = 0;
                const auto* begin = found->second.data();
                const auto* end = begin + found->second.size();
                if (std::from_chars(begin, end, parsed).ec == std::errc{}) {
                    return parsed;
                }
            }
            return 0;
        };

        std::string name = getStr("name");
        std::string uid = getStr("uid");
        std::string vendor = getStr("vendor");
        std::string version = getStr("version");
        std::string description = getStr("description");
        std::string url = getStr("url");
        std::string category = getStr("category");
        int32_t numIn = getInt("num_inputs");
        int32_t numOut = getInt("num_outputs");

        int32_t latSamples = -1;
        int32_t latSr = 0;
        const std::string uidLower = toLowerCopy(uid);
        if (auto pit = preservedByUid.find(uidLower); pit != preservedByUid.end()) {
            latSamples = pit->second.latencySamples;
            latSr = pit->second.latencySampleRate;
        }
        if (!mainUidLower.empty() && uidLower == mainUidLower && result.latencySamples >= 0) {
            latSamples = result.latencySamples;
            latSr = static_cast<int32_t>(result.latencySampleRate);
        }

        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_bind_int(stmt, 2, i);
        sqlite3_bind_text(stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, uid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, vendor.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, version.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 7, description.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 8, url.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 9, category.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 10, numIn);
        sqlite3_bind_int(stmt, 11, numOut);
        sqlite3_bind_int(stmt, 12, latSamples);
        sqlite3_bind_int(stmt, 13, latSr);

        sqlite3_step(stmt);
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
}

void DatabaseManager::upsertAuPlugins(int64_t pluginId, const rps::ipc::ScanResult& result) {
    struct PreservedAuLatency {
        int32_t latencySamples = -1;
        int32_t latencySampleRate = 0;
    };
    std::map<std::string, PreservedAuLatency> preservedByUid;
    sqlite3_stmt* stmt = nullptr;
    const char* snapSql =
        "SELECT lower(COALESCE(uid, '')), COALESCE(latency_samples, -1), COALESCE(latency_sample_rate, 0) "
        "FROM au_plugins WHERE plugin_id = ?;";
    if (sqlite3_prepare_v2(m_db, snapSql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            if (const auto* u = sqlite3_column_text(stmt, 0)) {
                std::string key = reinterpret_cast<const char*>(u);
                if (!key.empty()) {
                    preservedByUid[std::move(key)] = {
                        sqlite3_column_int(stmt, 1),
                        sqlite3_column_int(stmt, 2),
                    };
                }
            }
        }
        sqlite3_finalize(stmt);
    }

    const char* deleteOldSql = "DELETE FROM au_plugins WHERE plugin_id = ?;";
    if (sqlite3_prepare_v2(m_db, deleteOldSql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    const char* insertSql =
        "INSERT INTO au_plugins ("
        "plugin_id, component_index, name, uid, vendor, version, category, description, "
        "au_type, au_subtype, au_manufacturer, au_type_num, au_subtype_num, au_manufacturer_num, "
        "au_flags, num_inputs, num_outputs, latency_samples, latency_sample_rate, "
        "scan_method, registration_mode"
        ") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";

    if (sqlite3_prepare_v2(m_db, insertSql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare AU insert.\n";
        return;
    }

    auto toLowerCopy = [](const std::string& s) {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };

    auto getStrFrom = [&](const std::string& key) -> std::string {
        auto found = result.extraData.find(key);
        return (found != result.extraData.end()) ? found->second : "";
    };

    auto getInt64From = [&](const std::string& key, int64_t defVal = 0) -> int64_t {
        auto found = result.extraData.find(key);
        if (found != result.extraData.end() && !found->second.empty()) {
            int64_t parsed = defVal;
            const auto* begin = found->second.data();
            const auto* end = begin + found->second.size();
            if (std::from_chars(begin, end, parsed).ec == std::errc{}) {
                return parsed;
            }
        }
        return defVal;
    };

    int componentCount = 0;
    if (auto countIt = result.extraData.find("au_component_count"); countIt != result.extraData.end()) {
        int parsed = 0;
        const auto* begin = countIt->second.data();
        const auto* end = begin + countIt->second.size();
        if (std::from_chars(begin, end, parsed).ec == std::errc{} && parsed > 0) {
            componentCount = parsed;
        }
    }

    const std::string mainUidLower = toLowerCopy(result.uid);

    if (componentCount > 0) {
        for (int i = 0; i < componentCount; ++i) {
            const std::string pfx = "au_c" + std::to_string(i) + "_";
            std::string name = getStrFrom(pfx + "name");
            std::string uid = getStrFrom(pfx + "uid");
            std::string vendor = getStrFrom(pfx + "vendor");
            std::string version = getStrFrom(pfx + "version");
            std::string category = getStrFrom(pfx + "category");
            std::string description = getStrFrom(pfx + "description");
            std::string auType = getStrFrom(pfx + "au_type");
            std::string auSubtype = getStrFrom(pfx + "au_subtype");
            std::string auManufacturer = getStrFrom(pfx + "au_manufacturer");
            int64_t auTypeNum = getInt64From(pfx + "au_type_num", 0);
            int64_t auSubtypeNum = getInt64From(pfx + "au_subtype_num", 0);
            int64_t auManufNum = getInt64From(pfx + "au_manufacturer_num", 0);
            int64_t auFlags = getInt64From(pfx + "au_flags", 0);
            int32_t numIn = static_cast<int32_t>(getInt64From(pfx + "num_inputs", 0));
            int32_t numOut = static_cast<int32_t>(getInt64From(pfx + "num_outputs", 0));
            int32_t latSamples = static_cast<int32_t>(getInt64From(pfx + "latency_samples", -1));
            int32_t latSr = static_cast<int32_t>(getInt64From(pfx + "latency_sample_rate", 0));
            std::string scanMethod = getStrFrom(pfx + "scan_method");
            std::string regMode = getStrFrom(pfx + "registration_mode");

            const std::string uidLower = toLowerCopy(uid);
            if (latSamples < 0) {
                if (auto pit = preservedByUid.find(uidLower); pit != preservedByUid.end()) {
                    latSamples = pit->second.latencySamples;
                    latSr = pit->second.latencySampleRate;
                }
            }
            if (latSamples < 0 && !mainUidLower.empty() && uidLower == mainUidLower &&
                result.latencySamples >= 0) {
                latSamples = result.latencySamples;
                latSr = static_cast<int32_t>(result.latencySampleRate);
            }

            sqlite3_bind_int64(stmt, 1, pluginId);
            sqlite3_bind_int(stmt, 2, i);
            sqlite3_bind_text(stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, uid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, vendor.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, version.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 7, category.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 8, description.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 9, auType.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 10, auSubtype.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 11, auManufacturer.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 12, auTypeNum);
            sqlite3_bind_int64(stmt, 13, auSubtypeNum);
            sqlite3_bind_int64(stmt, 14, auManufNum);
            sqlite3_bind_int64(stmt, 15, auFlags);
            sqlite3_bind_int(stmt, 16, numIn);
            sqlite3_bind_int(stmt, 17, numOut);
            sqlite3_bind_int(stmt, 18, latSamples);
            sqlite3_bind_int(stmt, 19, latSr);
            sqlite3_bind_text(stmt, 20, scanMethod.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 21, regMode.c_str(), -1, SQLITE_TRANSIENT);

            sqlite3_step(stmt);
            sqlite3_reset(stmt);
        }
    } else {
        // Legacy single-component ScanResult fallback
        int32_t latSamples = result.latencySamples;
        int32_t latSr = static_cast<int32_t>(result.latencySampleRate);
        if (latSamples < 0 && !mainUidLower.empty()) {
            if (auto pit = preservedByUid.find(mainUidLower); pit != preservedByUid.end()) {
                latSamples = pit->second.latencySamples;
                latSr = pit->second.latencySampleRate;
            }
        }
        std::string auType = getStrFrom("au_type");
        std::string auSubtype = getStrFrom("au_subtype");
        std::string auManufacturer = getStrFrom("au_manufacturer");
        int64_t auTypeNum = getInt64From("au_type_num", 0);
        int64_t auSubtypeNum = getInt64From("au_subtype_num", 0);
        int64_t auManufNum = getInt64From("au_manufacturer_num", 0);
        int64_t auFlags = getInt64From("au_flags", 0);
        std::string regMode = getStrFrom("au_registration_mode");

        sqlite3_bind_int64(stmt, 1, pluginId);
        sqlite3_bind_int(stmt, 2, 0);
        sqlite3_bind_text(stmt, 3, result.name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, result.uid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, result.vendor.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, result.version.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 7, result.category.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 8, result.description.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 9, auType.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 10, auSubtype.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 11, auManufacturer.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 12, auTypeNum);
        sqlite3_bind_int64(stmt, 13, auSubtypeNum);
        sqlite3_bind_int64(stmt, 14, auManufNum);
        sqlite3_bind_int64(stmt, 15, auFlags);
        sqlite3_bind_int(stmt, 16, static_cast<int>(result.numInputs));
        sqlite3_bind_int(stmt, 17, static_cast<int>(result.numOutputs));
        sqlite3_bind_int(stmt, 18, latSamples);
        sqlite3_bind_int(stmt, 19, latSr);
        sqlite3_bind_text(stmt, 20, result.scanMethod.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 21, regMode.c_str(), -1, SQLITE_TRANSIENT);

        sqlite3_step(stmt);
    }

    sqlite3_finalize(stmt);
}

void DatabaseManager::recordPluginFailure(const boost::filesystem::path& pluginPath, const std::string& errorMsg,
                                           int64_t scanTimeMs, const std::string& fileMtime, const std::string& fileHash) {
    std::lock_guard<std::mutex> lock(m_dbMutex);

    ScopedTransaction txn(m_db);
    sqlite3_stmt* stmt = nullptr;
    
    const std::string upsertFailureSql = R"(
        INSERT INTO plugins (path, status, error_message, scan_time_ms, file_mtime, file_hash, last_scanned)
        VALUES (?, 'ERROR', ?, ?, ?, ?, CURRENT_TIMESTAMP)
        ON CONFLICT(path) DO UPDATE SET
            status=excluded.status,
            error_message=excluded.error_message,
            scan_time_ms=excluded.scan_time_ms,
            file_mtime=excluded.file_mtime,
            file_hash=excluded.file_hash,
            last_scanned=excluded.last_scanned;
    )";

    if (sqlite3_prepare_v2(m_db, upsertFailureSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare plugin failure statement.\n";
        return;
    }

    std::string pathStr = pluginPath.string();
    sqlite3_bind_text(stmt, 1, pathStr.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, errorMsg.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, scanTimeMs);
    sqlite3_bind_text(stmt, 4, fileMtime.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, fileHash.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "Failed to execute plugin failure update.\n";
    }
    sqlite3_finalize(stmt);
    txn.commit();
}

void DatabaseManager::recordPluginSkip(const boost::filesystem::path& pluginPath, const std::string& format,
                                        const std::string& reason, const std::string& fileMtime) {
    std::lock_guard<std::mutex> lock(m_dbMutex);

    ScopedTransaction txn(m_db);
    sqlite3_stmt* stmt = nullptr;

    const std::string upsertSql = R"(
        INSERT INTO plugins_skipped (path, format, reason, file_mtime, last_scanned)
        VALUES (?, ?, ?, ?, CURRENT_TIMESTAMP)
        ON CONFLICT(path) DO UPDATE SET
            format=excluded.format,
            reason=excluded.reason,
            file_mtime=excluded.file_mtime,
            last_scanned=excluded.last_scanned;
    )";

    if (sqlite3_prepare_v2(m_db, upsertSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare plugin skip statement.\n";
        return;
    }

    std::string pathStr = pluginPath.string();
    sqlite3_bind_text(stmt, 1, pathStr.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, format.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, reason.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, fileMtime.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "Failed to execute plugin skip upsert.\n";
    }
    sqlite3_finalize(stmt);
    txn.commit();
}

std::map<std::string, std::string> DatabaseManager::loadSkippedCache(const std::vector<std::string>& formats) {
    std::lock_guard<std::mutex> lock(m_dbMutex);
    std::map<std::string, std::string> cache;

    std::string sql = "SELECT path, file_mtime FROM plugins_skipped";
    if (!formats.empty()) {
        std::string inClause;
        for (size_t i = 0; i < formats.size(); ++i) {
            if (i > 0) inClause += ",";
            inClause += "'" + formats[i] + "'";
        }
        sql += " WHERE format IN (" + inClause + ")";
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return cache;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        std::string path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const char* mt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        cache[path] = mt ? mt : "";
    }
    sqlite3_finalize(stmt);
    return cache;
}

void DatabaseManager::recordPluginBlocked(const boost::filesystem::path& pluginPath, const std::string& format,
                                           const std::string& reason, const std::string& fileMtime) {
    std::lock_guard<std::mutex> lock(m_dbMutex);

    ScopedTransaction txn(m_db);
    sqlite3_stmt* stmt = nullptr;

    const std::string upsertSql = R"(
        INSERT INTO plugins_blocked (path, format, reason, file_mtime, last_scanned)
        VALUES (?, ?, ?, ?, CURRENT_TIMESTAMP)
        ON CONFLICT(path) DO UPDATE SET
            format=excluded.format,
            reason=excluded.reason,
            file_mtime=excluded.file_mtime,
            last_scanned=excluded.last_scanned;
    )";

    if (sqlite3_prepare_v2(m_db, upsertSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare plugin blocked statement.\n";
        return;
    }

    std::string pathStr = pluginPath.string();
    sqlite3_bind_text(stmt, 1, pathStr.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, format.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, reason.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, fileMtime.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "Failed to execute plugin blocked upsert.\n";
    }
    sqlite3_finalize(stmt);
    txn.commit();
}

std::map<std::string, std::string> DatabaseManager::loadBlockedCache(const std::vector<std::string>& formats) {
    std::lock_guard<std::mutex> lock(m_dbMutex);
    std::map<std::string, std::string> cache;

    std::string sql = "SELECT path, file_mtime FROM plugins_blocked";
    if (!formats.empty()) {
        std::string inClause;
        for (size_t i = 0; i < formats.size(); ++i) {
            if (i > 0) inClause += ",";
            inClause += "'" + formats[i] + "'";
        }
        sql += " WHERE format IN (" + inClause + ")";
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return cache;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        std::string path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const char* mt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        cache[path] = mt ? mt : "";
    }
    sqlite3_finalize(stmt);
    return cache;
}

std::map<std::string, DatabaseManager::PluginCacheEntry> DatabaseManager::loadPluginCache(const std::vector<std::string>& formats) {
    std::lock_guard<std::mutex> lock(m_dbMutex);
    std::map<std::string, PluginCacheEntry> cache;

    std::string sql = "SELECT path, file_mtime, file_hash, status FROM plugins";
    if (!formats.empty()) {
        std::string inClause;
        for (size_t i = 0; i < formats.size(); ++i) {
            if (i > 0) inClause += ",";
            inClause += "'" + formats[i] + "'";
        }
        sql += " WHERE format IN (" + inClause + ")";
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return cache;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        PluginCacheEntry entry;
        std::string path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const char* mt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const char* fh = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        const char* st = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        entry.fileMtime = mt ? mt : "";
        entry.fileHash = fh ? fh : "";
        entry.status = st ? st : "";
        cache[path] = entry;
    }
    sqlite3_finalize(stmt);
    return cache;
}

void DatabaseManager::clearPluginsByFormats(const std::vector<std::string>& formats) {
    std::lock_guard<std::mutex> lock(m_dbMutex);

    if (formats.empty()) return;

    // Build IN clause: ('vst2','vst3',...)
    std::string inClause;
    for (size_t i = 0; i < formats.size(); ++i) {
        if (i > 0) inClause += ",";
        inClause += "'" + formats[i] + "'";
    }

    ScopedTransaction txn(m_db);
    // Delete child rows for matching plugins first (FK)
    executeQuery("DELETE FROM aax_plugins WHERE plugin_id IN (SELECT id FROM plugins WHERE format IN (" + inClause + "));");
    executeQuery("DELETE FROM vst3_compat_uids WHERE class_id IN (SELECT id FROM vst3_classes WHERE plugin_id IN (SELECT id FROM plugins WHERE format IN (" + inClause + ")));");
    executeQuery("DELETE FROM vst3_classes WHERE plugin_id IN (SELECT id FROM plugins WHERE format IN (" + inClause + "));");
    executeQuery("DELETE FROM clap_plugins WHERE plugin_id IN (SELECT id FROM plugins WHERE format IN (" + inClause + "));");
    executeQuery("DELETE FROM au_plugins WHERE plugin_id IN (SELECT id FROM plugins WHERE format IN (" + inClause + "));");
    executeQuery("DELETE FROM parameters WHERE plugin_id IN (SELECT id FROM plugins WHERE format IN (" + inClause + "));");
    executeQuery("DELETE FROM plugins WHERE format IN (" + inClause + ");");
    executeQuery("DELETE FROM plugins_skipped WHERE format IN (" + inClause + ");");
    executeQuery("DELETE FROM plugins_blocked WHERE format IN (" + inClause + ");");
    txn.commit();
}

size_t DatabaseManager::removeStaleEntries(const std::set<std::string>& validPaths, const std::vector<std::string>& formats) {
    std::lock_guard<std::mutex> lock(m_dbMutex);
    size_t removed = 0;

    // Collect paths in DB (filtered by formats if provided)
    std::vector<std::string> dbPaths;
    std::string sql = "SELECT path FROM plugins";
    if (!formats.empty()) {
        std::string inClause;
        for (size_t i = 0; i < formats.size(); ++i) {
            if (i > 0) inClause += ",";
            inClause += "'" + formats[i] + "'";
        }
        sql += " WHERE format IN (" + inClause + ")";
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            dbPaths.push_back(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
        }
        sqlite3_finalize(stmt);
    }

    // Also collect stale skipped and blocked paths
    auto collectAuxPaths = [&](const std::string& table) {
        std::vector<std::string> paths;
        std::string auxSql = "SELECT path FROM " + table;
        if (!formats.empty()) {
            std::string inClause;
            for (size_t i = 0; i < formats.size(); ++i) {
                if (i > 0) inClause += ",";
                inClause += "'" + formats[i] + "'";
            }
            auxSql += " WHERE format IN (" + inClause + ")";
        }
        if (sqlite3_prepare_v2(m_db, auxSql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                paths.push_back(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
            }
            sqlite3_finalize(stmt);
        }
        return paths;
    };
    auto dbSkippedPaths = collectAuxPaths("plugins_skipped");
    auto dbBlockedPaths = collectAuxPaths("plugins_blocked");

    // Prepare statements once, reuse in loop
    sqlite3_stmt* stmtDelAax = nullptr;
    sqlite3_stmt* stmtDelVst3Compat = nullptr;
    sqlite3_stmt* stmtDelParams = nullptr;
    sqlite3_stmt* stmtDelPlugin = nullptr;
    sqlite3_stmt* stmtDelSkip = nullptr;
    sqlite3_stmt* stmtDelBlock = nullptr;
    sqlite3_stmt* stmtDelVst3 = nullptr;
    sqlite3_stmt* stmtDelAu = nullptr;
    sqlite3_prepare_v2(m_db, "DELETE FROM aax_plugins WHERE plugin_id IN (SELECT id FROM plugins WHERE path = ?)", -1, &stmtDelAax, nullptr);
    sqlite3_prepare_v2(m_db, "DELETE FROM vst3_compat_uids WHERE class_id IN (SELECT id FROM vst3_classes WHERE plugin_id IN (SELECT id FROM plugins WHERE path = ?))", -1, &stmtDelVst3Compat, nullptr);
    sqlite3_prepare_v2(m_db, "DELETE FROM vst3_classes WHERE plugin_id IN (SELECT id FROM plugins WHERE path = ?)", -1, &stmtDelVst3, nullptr);
    sqlite3_prepare_v2(m_db, "DELETE FROM au_plugins WHERE plugin_id IN (SELECT id FROM plugins WHERE path = ?)", -1, &stmtDelAu, nullptr);
    sqlite3_prepare_v2(m_db, "DELETE FROM parameters WHERE plugin_id IN (SELECT id FROM plugins WHERE path = ?)", -1, &stmtDelParams, nullptr);
    sqlite3_prepare_v2(m_db, "DELETE FROM plugins WHERE path = ?", -1, &stmtDelPlugin, nullptr);
    sqlite3_prepare_v2(m_db, "DELETE FROM plugins_skipped WHERE path = ?", -1, &stmtDelSkip, nullptr);
    sqlite3_prepare_v2(m_db, "DELETE FROM plugins_blocked WHERE path = ?", -1, &stmtDelBlock, nullptr);

    auto deleteByPath = [&](sqlite3_stmt* s, const std::string& p) {
        if (s) {
            sqlite3_bind_text(s, 1, p.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(s);
            sqlite3_reset(s);
        }
    };

    {
        ScopedTransaction txn(m_db);
        for (const auto& p : dbPaths) {
            if (validPaths.find(p) == validPaths.end()) {
                deleteByPath(stmtDelAax, p);
                deleteByPath(stmtDelVst3Compat, p);
                deleteByPath(stmtDelVst3, p);
                deleteByPath(stmtDelAu, p);
                deleteByPath(stmtDelParams, p);
                deleteByPath(stmtDelPlugin, p);
                removed++;
            }
        }
        for (const auto& p : dbSkippedPaths) {
            if (validPaths.find(p) == validPaths.end()) {
                deleteByPath(stmtDelSkip, p);
                removed++;
            }
        }
        for (const auto& p : dbBlockedPaths) {
            if (validPaths.find(p) == validPaths.end()) {
                deleteByPath(stmtDelBlock, p);
                removed++;
            }
        }
        txn.commit();
    }

    if (stmtDelAax) sqlite3_finalize(stmtDelAax);
    if (stmtDelVst3Compat) sqlite3_finalize(stmtDelVst3Compat);
    if (stmtDelVst3) sqlite3_finalize(stmtDelVst3);
    if (stmtDelAu) sqlite3_finalize(stmtDelAu);
    if (stmtDelParams) sqlite3_finalize(stmtDelParams);
    if (stmtDelPlugin) sqlite3_finalize(stmtDelPlugin);
    if (stmtDelSkip) sqlite3_finalize(stmtDelSkip);
    if (stmtDelBlock) sqlite3_finalize(stmtDelBlock);

    return removed;
}

void DatabaseManager::updatePluginLatency(const std::string& pluginPath,
                                          int32_t latencySamples,
                                          uint32_t sampleRate,
                                          const std::string& pluginUid) {
    if (!m_db || pluginPath.empty() || latencySamples < 0) return;
    std::lock_guard<std::mutex> lock(m_dbMutex);

    ScopedTransaction txn(m_db);
    sqlite3_stmt* stmt = nullptr;

    // Look up parent plugin_id & primary uid
    int64_t pluginId = -1;
    std::string primaryUid;
    const char* findSql = "SELECT id, COALESCE(uid, '') FROM plugins WHERE path = ?;";
    if (sqlite3_prepare_v2(m_db, findSql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, pluginPath.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            pluginId = sqlite3_column_int64(stmt, 0);
            if (const auto* u = sqlite3_column_text(stmt, 1)) {
                primaryUid = reinterpret_cast<const char*>(u);
            }
        }
        sqlite3_finalize(stmt);
    }
    if (pluginId < 0) {
        txn.commit();
        return;
    }

    auto iequals = [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return true;
    };

    const std::string effectiveUid = pluginUid.empty() ? primaryUid : pluginUid;

    // 1. Update matching sub-plugin rows in vst3_classes and clap_plugins (if present)
    if (!effectiveUid.empty()) {
        const char* updVst3 =
            "UPDATE vst3_classes SET latency_samples = ?, latency_sample_rate = ? "
            "WHERE plugin_id = ? AND lower(COALESCE(uid, '')) = lower(?);";
        if (sqlite3_prepare_v2(m_db, updVst3, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(stmt, 1, latencySamples);
            sqlite3_bind_int(stmt, 2, static_cast<int>(sampleRate));
            sqlite3_bind_int64(stmt, 3, pluginId);
            sqlite3_bind_text(stmt, 4, effectiveUid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }

        const char* updClap =
            "UPDATE clap_plugins SET latency_samples = ?, latency_sample_rate = ? "
            "WHERE plugin_id = ? AND lower(COALESCE(uid, '')) = lower(?);";
        if (sqlite3_prepare_v2(m_db, updClap, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(stmt, 1, latencySamples);
            sqlite3_bind_int(stmt, 2, static_cast<int>(sampleRate));
            sqlite3_bind_int64(stmt, 3, pluginId);
            sqlite3_bind_text(stmt, 4, effectiveUid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }

        const char* updAu =
            "UPDATE au_plugins SET latency_samples = ?, latency_sample_rate = ? "
            "WHERE plugin_id = ? AND lower(COALESCE(uid, '')) = lower(?);";
        if (sqlite3_prepare_v2(m_db, updAu, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(stmt, 1, latencySamples);
            sqlite3_bind_int(stmt, 2, static_cast<int>(sampleRate));
            sqlite3_bind_int64(stmt, 3, pluginId);
            sqlite3_bind_text(stmt, 4, effectiveUid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    // 2. Update parent plugins row when no specific non-primary sub-plugin UID was targeted
    if (pluginUid.empty() || primaryUid.empty() || iequals(pluginUid, primaryUid)) {
        const char* updPlugin =
            "UPDATE plugins SET latency_samples = ?, latency_sample_rate = ? "
            "WHERE id = ?;";
        if (sqlite3_prepare_v2(m_db, updPlugin, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(stmt, 1, latencySamples);
            sqlite3_bind_int(stmt, 2, static_cast<int>(sampleRate));
            sqlite3_bind_int64(stmt, 3, pluginId);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }
    txn.commit();
}

std::vector<DatabaseManager::LatencyProbeTarget> DatabaseManager::loadPluginsForLatencyProbe(
    const std::vector<std::string>& formats,
    bool onlyUnknown) {
    std::vector<LatencyProbeTarget> targets;
    if (!m_db) return targets;
    std::lock_guard<std::mutex> lock(m_dbMutex);

    // Expand VST3 audio module classes from vst3_classes, CLAP sub-plugins from clap_plugins,
    // and AU components from au_plugins, falling back seamlessly to the parent plugins row
    // when no sub-entries exist.
    std::string sql = R"(
        SELECT
            p.path,
            p.format,
            CASE
                WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN COALESCE(c.uid, p.uid, '')
                WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(cp.uid, p.uid, '')
                WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.uid, ''), p.uid, '')
                ELSE COALESCE(p.uid, '')
            END AS eff_uid,
            CASE
                WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN COALESCE(NULLIF(c.name, ''), p.name, '')
                WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.name, ''), p.name, '')
                WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.name, ''), p.name, '')
                ELSE COALESCE(p.name, '')
            END AS eff_name,
            CASE
                WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN
                    CASE
                        WHEN COALESCE(c.latency_samples, -1) >= 0 THEN c.latency_samples
                        WHEN lower(COALESCE(c.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_samples, -1)
                        ELSE -1
                    END
                WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN
                    CASE
                        WHEN COALESCE(cp.latency_samples, -1) >= 0 THEN cp.latency_samples
                        WHEN lower(COALESCE(cp.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_samples, -1)
                        ELSE -1
                    END
                WHEN p.format = 'au' AND au.id IS NOT NULL THEN
                    CASE
                        WHEN COALESCE(au.latency_samples, -1) >= 0 THEN au.latency_samples
                        WHEN lower(COALESCE(au.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_samples, -1)
                        ELSE -1
                    END
                ELSE COALESCE(p.latency_samples, -1)
            END AS eff_latency
        FROM plugins p
        LEFT JOIN vst3_classes c
            ON p.format = 'vst3'
            AND c.plugin_id = p.id
            AND c.class_category IN ('Audio Module Class', 'Audio Mix Processor', '')
        LEFT JOIN clap_plugins cp
            ON p.format = 'clap'
            AND cp.plugin_id = p.id
        LEFT JOIN au_plugins au
            ON p.format = 'au'
            AND au.plugin_id = p.id
        WHERE p.status = 'SUCCESS'
    )";

    if (!formats.empty()) {
        sql += " AND p.format IN (";
        for (size_t i = 0; i < formats.size(); ++i) {
            if (i > 0) sql += ", ";
            sql += "?";
        }
        sql += ")";
    }
    if (onlyUnknown) {
        sql = "SELECT path, format, eff_uid, eff_name, eff_latency FROM (" + sql +
              ") WHERE eff_latency < 0 ORDER BY eff_name;";
    } else {
        sql += " ORDER BY eff_name;";
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return targets;
    }

    for (size_t i = 0; i < formats.size(); ++i) {
        sqlite3_bind_text(stmt, static_cast<int>(i + 1), formats[i].c_str(), -1, SQLITE_TRANSIENT);
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        LatencyProbeTarget t;
        if (const auto* p = sqlite3_column_text(stmt, 0)) {
            t.path = reinterpret_cast<const char*>(p);
        }
        if (const auto* f = sqlite3_column_text(stmt, 1)) {
            t.format = reinterpret_cast<const char*>(f);
        }
        if (const auto* u = sqlite3_column_text(stmt, 2)) {
            t.uid = reinterpret_cast<const char*>(u);
        }
        if (const auto* n = sqlite3_column_text(stmt, 3)) {
            t.name = reinterpret_cast<const char*>(n);
        }
        t.latencySamples = sqlite3_column_int(stmt, 4);
        if (!t.path.empty()) {
            targets.push_back(std::move(t));
        }
    }
    sqlite3_finalize(stmt);
    return targets;
}

std::string DatabaseManager::computeFileHash(const boost::filesystem::path& filePath) {
    std::ifstream file(filePath.string(), std::ios::binary);
    if (!file.is_open()) return "";

    boost::crc_32_type crc;
    char buf[8192];
    while (file.read(buf, sizeof(buf))) {
        crc.process_bytes(buf, file.gcount());
    }
    if (file.gcount() > 0) {
        crc.process_bytes(buf, file.gcount());
    }

    std::ostringstream oss;
    oss << std::hex << std::uppercase << crc.checksum();
    return oss.str();
}

std::string DatabaseManager::getFileMtime(const boost::filesystem::path& filePath) {
    try {
        auto mtime = boost::filesystem::last_write_time(filePath);
        return std::to_string(mtime);
    } catch (...) {
        return "";
    }
}

} // namespace rps::engine::db
