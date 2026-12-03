#include <rps/server/RpsServiceImpl.hpp>
#include <rps/server/GrpcScanObserver.hpp>
#include <rps/core/AppPaths.hpp>
#include <rps/engine/db/DatabaseManager.hpp>
#include <rps/audio/IAudioDevice.hpp>
#include <rps/coordinator/GraphNode.hpp>
#include <rps/coordinator/GraphSerializer.hpp>
#include <rps/coordinator/ChannelFormat.hpp>
#include <host.pb.h>
#include <SDL3/SDL.h>
#include <sqlite3.h>
#include <spdlog/spdlog.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100)
#pragma warning(disable: 4244)
#endif
#include <boost/filesystem.hpp>
#include <boost/dll/runtime_symbol_info.hpp>
#include <boost/json.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace rps::server {

namespace {
/// High-resolution millisecond sleep that avoids Windows's default 15.6 ms timer quantum
/// (which otherwise throttles 1 ms ring-buffer backpressure waits to 64 blocks/sec).
void sleepShortMs(uint32_t ms) {
#ifdef _WIN32
    struct HighResTimer {
        HANDLE handle = nullptr;
        HighResTimer() {
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
            handle = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif
        }
        ~HighResTimer() {
            if (handle) CloseHandle(handle);
        }
    };
    static thread_local HighResTimer s_timer;
    if (s_timer.handle) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(ms) * 10000LL; // 100ns relative interval
        if (SetWaitableTimer(s_timer.handle, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(s_timer.handle, INFINITE);
            return;
        }
    }
#endif
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
} // namespace

RpsServiceImpl::RpsServiceImpl(const std::string& dbPath, const std::string& scannerBin)
    : m_guiManager(boost::filesystem::path(scannerBin).parent_path().string())
    , m_dbPath(rps::core::resolveDatabasePath(dbPath).string())
    , m_scannerBin(scannerBin)
    , m_startTime(std::chrono::steady_clock::now()) {
    // Resolve the pluginhost binary path for graph execution
    constexpr const char* kHostBinName =
#ifdef _WIN32
        "rps-pluginhost.exe";
#else
        "rps-pluginhost";
#endif
    auto hostBin = boost::filesystem::path(scannerBin).parent_path() / kHostBinName;
    if (!boost::filesystem::exists(hostBin)) {
        auto fallback = boost::dll::program_location().parent_path() / kHostBinName;
        if (boost::filesystem::exists(fallback)) {
            hostBin = fallback;
        }
    }
    m_coordinator.setHostBinaryPath(hostBin.string());
    m_guiManager.setLatencyLearnedCallback(
        [this](const std::string& path, const std::string& uid, uint32_t lat, uint32_t sr) {
            recordLearnedLatency(path, uid, lat, sr);
        });
}

void RpsServiceImpl::recordLearnedLatency(const std::string& pluginPath,
                                          const std::string& pluginUid,
                                          uint32_t latencySamples,
                                          uint32_t sampleRate) {
    if (pluginPath.empty() || sampleRate == 0) return;
    const std::string cacheKey = pluginUid.empty() ? pluginPath : (pluginPath + "#" + pluginUid);
    {
        std::lock_guard<std::mutex> lock(m_latencyCacheMutex);
        auto it = m_persistedLatency.find(cacheKey);
        if (it != m_persistedLatency.end() &&
            it->second.first == latencySamples &&
            it->second.second == sampleRate) {
            return;
        }
        m_persistedLatency[cacheKey] = {latencySamples, sampleRate};
    }
    try {
        rps::engine::db::DatabaseManager db(m_dbPath);
        db.initializeSchema();
        db.updatePluginLatency(pluginPath, static_cast<int32_t>(latencySamples), sampleRate, pluginUid);
        spdlog::debug("Persisted learned latency for '{}' (uid='{}'): {} samples @ {}Hz",
                      pluginPath, pluginUid, latencySamples, sampleRate);
    } catch (const std::exception& e) {
        spdlog::warn("Failed to persist learned latency for '{}': {}", pluginPath, e.what());
    }
}

void RpsServiceImpl::setServer(grpc::Server* server) {
    std::lock_guard<std::mutex> lock(m_serverMutex);
    m_server = server;
}

grpc::Status RpsServiceImpl::StartScan(grpc::ServerContext* /*context*/,
                                        const rps::v1::StartScanRequest* request,
                                        grpc::ServerWriter<rps::v1::ScanEvent>* writer) {
    if (m_engine.isScanning()) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "A scan is already running");
    }

    rps::engine::ScanConfig config;
    for (const auto& dir : request->scan_dirs()) {
        config.scanDirs.push_back(dir);
    }
    config.singlePlugin = request->single_plugin();
    config.mode = request->mode().empty() ? "incremental" : request->mode();
    config.formats = request->formats().empty() ? "all" : request->formats();
    config.filter = request->filter();
    config.limit = request->limit();
    config.jobs = request->jobs() == 0 ? 6 : request->jobs();
    config.retries = request->retries() == 0 ? 3 : request->retries();
    config.timeoutMs = request->timeout_ms() == 0 ? 120000 : static_cast<int>(request->timeout_ms());
    config.verbose = request->verbose();
    config.dbPath = m_dbPath;
    config.scannerBin = m_scannerBin;

    spdlog::info("StartScan: mode={} formats={} jobs={} timeout={}ms",
                 config.mode, config.formats, config.jobs, config.timeoutMs);

    GrpcScanObserver observer(writer);
    auto summary = m_engine.runScan(config, &observer);

    spdlog::info("Scan finished: {} success, {} fail, {} crash, {} timeout, {} skipped ({}ms)",
                 summary.success, summary.fail, summary.crash, summary.timeout,
                 summary.skipped, summary.totalMs);

    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::StopScan(grpc::ServerContext* /*context*/,
                                       const rps::v1::StopScanRequest* /*request*/,
                                       rps::v1::StopScanResponse* response) {
    bool wasRunning = m_engine.isScanning();
    response->set_was_running(wasRunning);
    if (wasRunning) {
        m_engine.stop();
    }
    spdlog::info("StopScan requested (was_running={})", wasRunning);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::GetStatus(grpc::ServerContext* /*context*/,
                                        const rps::v1::GetStatusRequest* /*request*/,
                                        rps::v1::GetStatusResponse* response) {
    auto now = std::chrono::steady_clock::now();
    auto uptimeMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_startTime).count();

    response->set_state(m_engine.isScanning()
        ? rps::v1::GetStatusResponse::SCANNING
        : rps::v1::GetStatusResponse::IDLE);
    response->set_uptime_ms(uptimeMs);
    response->set_db_path(m_dbPath);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::Shutdown(grpc::ServerContext* /*context*/,
                                       const rps::v1::ShutdownRequest* /*request*/,
                                       rps::v1::ShutdownResponse* /*response*/) {
    spdlog::info("Shutdown requested");
    m_engine.stop();
    m_guiManager.closeAll();
    std::lock_guard<std::mutex> lock(m_serverMutex);
    if (m_server) {
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard<std::mutex> lock(m_serverMutex);
            if (m_server) {
                auto deadline = std::chrono::system_clock::now() + std::chrono::seconds(2);
                m_server->Shutdown(deadline);
            }
        }).detach();
    }
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::ListPlugins(grpc::ServerContext* /*context*/,
                                          const rps::v1::ListPluginsRequest* request,
                                          rps::v1::ListPluginsResponse* response) {
    try {
        rps::engine::db::DatabaseManager db(m_dbPath);
        db.initializeSchema();

        std::string sql = R"(
            SELECT
                p.id,
                p.format,
                p.path,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN COALESCE(NULLIF(c.name, ''), p.name, '')
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.name, ''), p.name, '')
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.name, ''), p.name, '')
                    ELSE COALESCE(p.name, '')
                END AS eff_name,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN COALESCE(NULLIF(c.uid, ''), p.uid, '')
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.uid, ''), p.uid, '')
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.uid, ''), p.uid, '')
                    ELSE COALESCE(p.uid, '')
                END AS eff_uid,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN COALESCE(NULLIF(c.vendor, ''), p.vendor, '')
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.vendor, ''), p.vendor, '')
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.vendor, ''), p.vendor, '')
                    ELSE COALESCE(p.vendor, '')
                END AS eff_vendor,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN COALESCE(NULLIF(c.version, ''), p.version, '')
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.version, ''), p.version, '')
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.version, ''), p.version, '')
                    ELSE COALESCE(p.version, '')
                END AS eff_version,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN COALESCE(NULLIF(c.sub_categories, ''), NULLIF(c.category, ''), p.category, '')
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.category, ''), p.category, '')
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.category, ''), p.category, '')
                    ELSE COALESCE(p.category, '')
                END AS eff_category,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN
                        CASE WHEN COALESCE(c.num_inputs, 0) > 0 THEN c.num_inputs
                             WHEN lower(COALESCE(c.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.num_inputs, 0)
                             ELSE 0 END
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN
                        CASE WHEN COALESCE(cp.num_inputs, 0) > 0 THEN cp.num_inputs
                             WHEN lower(COALESCE(cp.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.num_inputs, 0)
                             ELSE 0 END
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN
                        CASE WHEN COALESCE(au.num_inputs, 0) > 0 THEN au.num_inputs
                             WHEN lower(COALESCE(au.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.num_inputs, 0)
                             ELSE 0 END
                    ELSE COALESCE(p.num_inputs, 0)
                END AS eff_inputs,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN
                        CASE WHEN COALESCE(c.num_outputs, 0) > 0 THEN c.num_outputs
                             WHEN lower(COALESCE(c.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.num_outputs, 0)
                             ELSE 0 END
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN
                        CASE WHEN COALESCE(cp.num_outputs, 0) > 0 THEN cp.num_outputs
                             WHEN lower(COALESCE(cp.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.num_outputs, 0)
                             ELSE 0 END
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN
                        CASE WHEN COALESCE(au.num_outputs, 0) > 0 THEN au.num_outputs
                             WHEN lower(COALESCE(au.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.num_outputs, 0)
                             ELSE 0 END
                    ELSE COALESCE(p.num_outputs, 0)
                END AS eff_outputs,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN
                        CASE WHEN COALESCE(c.latency_samples, -1) >= 0 THEN c.latency_samples
                             WHEN lower(COALESCE(c.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_samples, -1)
                             ELSE -1 END
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN
                        CASE WHEN COALESCE(cp.latency_samples, -1) >= 0 THEN cp.latency_samples
                             WHEN lower(COALESCE(cp.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_samples, -1)
                             ELSE -1 END
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN
                        CASE WHEN COALESCE(au.latency_samples, -1) >= 0 THEN au.latency_samples
                             WHEN lower(COALESCE(au.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_samples, -1)
                             ELSE -1 END
                    ELSE COALESCE(p.latency_samples, -1)
                END AS eff_latency_samples,
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN
                        CASE WHEN COALESCE(c.latency_samples, -1) >= 0 THEN COALESCE(c.latency_sample_rate, 0)
                             WHEN lower(COALESCE(c.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_sample_rate, 0)
                             ELSE 0 END
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN
                        CASE WHEN COALESCE(cp.latency_samples, -1) >= 0 THEN COALESCE(cp.latency_sample_rate, 0)
                             WHEN lower(COALESCE(cp.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_sample_rate, 0)
                             ELSE 0 END
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN
                        CASE WHEN COALESCE(au.latency_samples, -1) >= 0 THEN COALESCE(au.latency_sample_rate, 0)
                             WHEN lower(COALESCE(au.uid, '')) = lower(COALESCE(p.uid, '')) THEN COALESCE(p.latency_sample_rate, 0)
                             ELSE 0 END
                    ELSE COALESCE(p.latency_sample_rate, 0)
                END AS eff_latency_sr,
                CASE
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.description, ''), p.description, '')
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(NULLIF(au.description, ''), p.description, '')
                    ELSE COALESCE(p.description, '')
                END AS eff_description,
                CASE
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN COALESCE(NULLIF(cp.url, ''), p.url, '')
                    ELSE COALESCE(p.url, '')
                END AS eff_url,
                COALESCE(p.status, ''),
                COALESCE(p.error_message, ''),
                COALESCE(p.scan_time_ms, 0),
                COALESCE(p.file_mtime, ''),
                COALESCE(p.file_hash, ''),
                COALESCE(p.factory_email, ''),
                COALESCE(p.factory_flags, 0),
                COALESCE(p.architecture, ''),
                COALESCE(p.last_scanned, ''),
                COALESCE(pc.param_count, 0),
                CASE
                    WHEN p.format = 'vst3' AND c.id IS NOT NULL THEN c.class_index
                    WHEN p.format = 'clap' AND cp.id IS NOT NULL THEN cp.plugin_index
                    WHEN p.format = 'au' AND au.id IS NOT NULL THEN COALESCE(au.component_index, 0)
                    ELSE -1
                END AS eff_class_index,
                COALESCE(c.class_category, ''),
                COALESCE(c.sub_categories, ''),
                COALESCE(c.sdk_version, ''),
                COALESCE(c.class_flags, 0),
                COALESCE(c.cardinality, 0)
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
            LEFT JOIN (
                SELECT plugin_id, COUNT(*) AS param_count
                FROM parameters
                GROUP BY plugin_id
            ) pc ON pc.plugin_id = p.id
            WHERE p.status = 'SUCCESS'
        )";
        const auto& formatFilter = request->format_filter();
        if (!formatFilter.empty()) {
            sql += " AND p.format = ?";
        }
        sql += " ORDER BY eff_name COLLATE NOCASE";

        sqlite3* rawDb = db.rawDb();
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(rawDb, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            return grpc::Status(grpc::StatusCode::INTERNAL, "Failed to query plugins database");
        }

        if (!formatFilter.empty()) {
            sqlite3_bind_text(stmt, 1, formatFilter.c_str(), -1, SQLITE_TRANSIENT);
        }

        auto colStr = [&](int col) -> const char* {
            const auto* txt = sqlite3_column_text(stmt, col);
            return txt ? reinterpret_cast<const char*>(txt) : "";
        };

        while (sqlite3_step(stmt) == SQLITE_ROW) {
            auto* plugin = response->add_plugins();
            plugin->set_id(sqlite3_column_int64(stmt, 0));
            plugin->set_format(colStr(1));
            plugin->set_path(colStr(2));
            plugin->set_name(colStr(3));
            plugin->set_uid(colStr(4));
            plugin->set_vendor(colStr(5));
            plugin->set_version(colStr(6));
            plugin->set_category(colStr(7));
            plugin->set_num_inputs(static_cast<uint32_t>(sqlite3_column_int(stmt, 8)));
            plugin->set_num_outputs(static_cast<uint32_t>(sqlite3_column_int(stmt, 9)));
            plugin->set_latency_samples(sqlite3_column_int(stmt, 10));
            plugin->set_latency_sample_rate(static_cast<uint32_t>(sqlite3_column_int(stmt, 11)));
            plugin->set_description(colStr(12));
            plugin->set_url(colStr(13));
            plugin->set_status(colStr(14));
            plugin->set_error_message(colStr(15));
            plugin->set_scan_time_ms(sqlite3_column_int64(stmt, 16));
            plugin->set_file_mtime(colStr(17));
            plugin->set_file_hash(colStr(18));
            plugin->set_factory_email(colStr(19));
            plugin->set_factory_flags(sqlite3_column_int(stmt, 20));
            plugin->set_architecture(colStr(21));
            plugin->set_last_scanned(colStr(22));
            plugin->set_parameter_count(static_cast<uint32_t>(sqlite3_column_int(stmt, 23)));
            plugin->set_class_index(sqlite3_column_int(stmt, 24));
            plugin->set_class_category(colStr(25));
            plugin->set_sub_categories(colStr(26));
            plugin->set_sdk_version(colStr(27));
            plugin->set_class_flags(sqlite3_column_int64(stmt, 28));
            plugin->set_cardinality(sqlite3_column_int64(stmt, 29));
        }
        sqlite3_finalize(stmt);

        spdlog::info("ListPlugins: returned {} plugins", response->plugins_size());
        return grpc::Status::OK;

    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::INTERNAL,
                           std::string("Failed to list plugins: ") + e.what());
    }
}

grpc::Status RpsServiceImpl::OpenPluginGui(grpc::ServerContext* /*context*/,
                                            const rps::v1::OpenPluginGuiRequest* request,
                                            grpc::ServerWriter<rps::v1::PluginEvent>* writer) {
    auto pluginPath = request->plugin_path();
    auto format = request->format();

    if (pluginPath.empty() || format.empty()) {
        rps::v1::PluginEvent event;
        auto* err = event.mutable_gui_error();
        err->set_error("invalid_request");
        err->set_details("plugin_path and format are required");
        writer->Write(event);
        return grpc::Status::OK;
    }

    spdlog::info("OpenPluginGui: path={} uid='{}' format={} audio={}", pluginPath,
                 request->plugin_uid(), format, request->enable_audio());

    AudioConfig audioConfig;
    audioConfig.enabled = request->enable_audio();
    if (audioConfig.enabled) {
        audioConfig.sampleRate = request->sample_rate() > 0 ? request->sample_rate() : 48000;
        audioConfig.blockSize = request->block_size() > 0 ? request->block_size() : 128;
        audioConfig.numChannels = request->num_channels() > 0 ? request->num_channels() : 2;
        audioConfig.audioDevice = request->audio_device();
    }

    m_guiManager.openGui(pluginPath, format, writer, audioConfig, request->plugin_uid());
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::ClosePluginGui(grpc::ServerContext* /*context*/,
                                             const rps::v1::ClosePluginGuiRequest* request,
                                             rps::v1::ClosePluginGuiResponse* response) {
    auto pluginPath = request->plugin_path();
    bool wasOpen = m_guiManager.closeGui(pluginPath, request->plugin_uid());
    response->set_was_open(wasOpen);
    spdlog::info("ClosePluginGui: path={} uid='{}' was_open={}", pluginPath, request->plugin_uid(), wasOpen);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::ShowPluginGui(grpc::ServerContext* /*context*/,
                                            const rps::v1::ShowPluginGuiRequest* request,
                                            rps::v1::ShowPluginGuiResponse* response) {
    auto pluginPath = request->plugin_path();
    bool ok = m_guiManager.showGui(pluginPath, request->plugin_uid());
    response->set_success(ok);
    spdlog::info("ShowPluginGui: path={} uid='{}' success={}", pluginPath, request->plugin_uid(), ok);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::SetPluginGuiAlwaysOnTop(
        grpc::ServerContext* /*context*/,
        const rps::v1::SetPluginGuiAlwaysOnTopRequest* request,
        rps::v1::SetPluginGuiAlwaysOnTopResponse* response) {
    const auto& pluginPath = request->plugin_path();
    const bool alwaysOnTop = request->always_on_top();
    const bool ok = m_guiManager.setGuiAlwaysOnTop(pluginPath, alwaysOnTop, request->plugin_uid());
    response->set_success(ok);
    spdlog::debug("SetPluginGuiAlwaysOnTop: path={} uid='{}' always_on_top={} success={}",
                  pluginPath, request->plugin_uid(), alwaysOnTop, ok);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::ClosePluginSession(grpc::ServerContext* /*context*/,
                                                 const rps::v1::ClosePluginSessionRequest* request,
                                                 rps::v1::ClosePluginSessionResponse* response) {
    auto pluginPath = request->plugin_path();
    bool wasOpen = m_guiManager.closeSession(pluginPath, request->plugin_uid());
    response->set_was_open(wasOpen);
    spdlog::info("ClosePluginSession: path={} uid='{}' was_open={}", pluginPath, request->plugin_uid(), wasOpen);
    return grpc::Status::OK;
}

void RpsServiceImpl::stopScan() {
    m_engine.stop();
}

grpc::Status RpsServiceImpl::GetPluginState(grpc::ServerContext* /*context*/,
                                             const rps::v1::GetPluginStateRequest* request,
                                             rps::v1::GetPluginStateResponse* response) {
    auto pluginPath = request->plugin_path();
    spdlog::info("GetPluginState: path={} uid='{}'", pluginPath, request->plugin_uid());

    std::string sessionFormat;
    auto result = m_guiManager.getState(pluginPath, &sessionFormat, request->plugin_uid());
    response->set_state_data(result.state_data());
    response->set_success(result.success());
    if (!result.error().empty()) {
        response->set_error(result.error());
    }
    response->set_format(sessionFormat);

    spdlog::info("GetPluginState: success={} size={}", result.success(), result.state_data().size());
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::SetPluginState(grpc::ServerContext* /*context*/,
                                             const rps::v1::SetPluginStateRequest* request,
                                             rps::v1::SetPluginStateResponse* response) {
    auto pluginPath = request->plugin_path();
    spdlog::info("SetPluginState: path={} uid='{}' size={}", pluginPath, request->plugin_uid(), request->state_data().size());

    auto result = m_guiManager.setState(pluginPath, request->state_data(), request->plugin_uid());
    response->set_success(result.success());
    if (!result.error().empty()) {
        response->set_error(result.error());
    }

    spdlog::info("SetPluginState: success={}", result.success());
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::LoadPreset(grpc::ServerContext* /*context*/,
                                         const rps::v1::LoadPresetRequest* request,
                                         rps::v1::LoadPresetResponse* response) {
    auto pluginPath = request->plugin_path();
    auto presetId = request->preset_id();
    spdlog::info("LoadPreset: path={} uid='{}' preset_id={}", pluginPath, request->plugin_uid(), presetId);

    auto result = m_guiManager.loadPreset(pluginPath, presetId, request->plugin_uid());
    response->set_success(result.success());
    if (!result.error().empty()) {
        response->set_error(result.error());
    }

    spdlog::info("LoadPreset: success={}", result.success());
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::StreamAudio(
        grpc::ServerContext* /*context*/,
        grpc::ServerReaderWriter<rps::v1::AudioOutputBlock,
                                rps::v1::AudioInputBlock>* stream) {
    rps::v1::AudioInputBlock firstBlock;
    if (!stream->Read(&firstBlock)) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "No audio blocks received");
    }

    // ---------------------------------------------------------------------------
    // Graph mode: route audio through the graph worker's SharedAudioRing
    // ---------------------------------------------------------------------------
    if (!firstBlock.graph_id().empty()) {
        const auto& graphId = firstBlock.graph_id();
        auto* ring = m_coordinator.getAudioRing(graphId);
        if (!ring) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND,
                                "No active graph audio ring for: " + graphId);
        }
        if (!m_coordinator.isGraphRunning(graphId)) {
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                "Graph worker process is not running for: " + graphId);
        }

        const auto& hdr = ring->header();
        const uint32_t sampleRate = hdr.sampleRate;
        const uint32_t blockSize = hdr.blockSize;
        const uint32_t numChannels = hdr.numChannels;
        const uint32_t blockFloats = blockSize * numChannels;
        const uint32_t blockBytes = ring->blockSizeBytes();

        // --- Audio device for real-time playback (optional) ---
        // 64 blocks (~170 ms at 48 kHz / bs=128) absorbs heavy native plugin GUI open spikes.
        constexpr uint32_t kPlaybackRingBlocks = 64;
        struct PlaybackRing {
            std::vector<float> buffer;
            std::atomic<uint32_t> writePos{0};
            std::atomic<uint32_t> readPos{0};
            uint32_t blockFloats = 0;
            uint32_t blockSize = 0;
            uint32_t numChannels = 0;
        };
        auto playbackRing = std::make_unique<PlaybackRing>();
        playbackRing->blockFloats = blockFloats;
        playbackRing->blockSize = blockSize;
        playbackRing->numChannels = numChannels;
        playbackRing->buffer.resize(kPlaybackRingBlocks * blockFloats, 0.0f);

        // Audio device callback — reads from playback ring
        auto audioCallback = [](const float* /*input*/, float* output,
                                uint32_t numFrames, void* userData) {
            auto* pring = static_cast<PlaybackRing*>(userData);
            if (!pring || !output) return;

            uint32_t rd = pring->readPos.load(std::memory_order_acquire);
            uint32_t wr = pring->writePos.load(std::memory_order_acquire);

            if (rd != wr) {
                uint32_t slot = rd % kPlaybackRingBlocks;
                const float* src = pring->buffer.data() + slot * pring->blockFloats;
                uint32_t framesToCopy = std::min(numFrames, pring->blockSize);
                std::memcpy(output, src, framesToCopy * pring->numChannels * sizeof(float));
                if (framesToCopy < numFrames) {
                    std::memset(output + framesToCopy * pring->numChannels, 0,
                                (numFrames - framesToCopy) * pring->numChannels * sizeof(float));
                }
                pring->readPos.store(rd + 1, std::memory_order_release);
            } else {
                std::memset(output, 0, numFrames * pring->numChannels * sizeof(float));
            }
        };

        std::unique_ptr<rps::audio::IAudioDevice> audioDevice;
        const auto& audioDeviceBackend = firstBlock.audio_device();
        if (!audioDeviceBackend.empty()) {
            // Ensure SDL3 audio subsystem is initialized (safe to call multiple times)
            if (!SDL_WasInit(SDL_INIT_AUDIO)) {
                if (!SDL_Init(SDL_INIT_AUDIO)) {
                    spdlog::error("SDL_Init(AUDIO) failed: {}", SDL_GetError());
                } else {
                    spdlog::info("SDL3 audio subsystem initialized");
                }
            }
            audioDevice = rps::audio::createAudioDevice(audioDeviceBackend);
            if (audioDevice) {
                rps::audio::AudioDeviceConfig devCfg;
                devCfg.sampleRate = sampleRate;
                devCfg.blockSize = blockSize;
                devCfg.numOutputChannels = numChannels;
                devCfg.numInputChannels = 0;

                if (audioDevice->open(devCfg, audioCallback, playbackRing.get())) {
                    audioDevice->start();
                    spdlog::info("StreamAudio(graph): opened {} audio device for playback",
                                 audioDeviceBackend);
                } else {
                    spdlog::warn("StreamAudio(graph): failed to open {} audio device",
                                 audioDeviceBackend);
                    audioDevice.reset();
                }
            }
        }

        spdlog::info("StreamAudio (graph mode, SHM) started for: {} ({}Hz, bs={}, {}ch)",
                     graphId, sampleRate, blockSize, numChannels);

        std::atomic<uint64_t> blocksWritten{0};
        std::atomic<bool> inputComplete{false};
        std::atomic<bool> clientDisconnected{false};
        std::atomic<bool> workerFailed{false};

        std::thread readerThread([&]() {
            uint64_t blocksSent = 0;
            std::vector<float> buf(blockFloats);

            while (!clientDisconnected.load(std::memory_order_relaxed)) {
                if (inputComplete.load(std::memory_order_relaxed) &&
                    blocksSent >= blocksWritten.load(std::memory_order_relaxed)) {
                    break;
                }

                if (ring->waitForOutput(std::chrono::milliseconds(50))) {
                    while (ring->readOutputBlock(buf.data())) {
                        // Feed optional SDL3 audio output ring (backpressure instead of dropping blocks)
                        if (audioDevice) {
                            while (!clientDisconnected.load(std::memory_order_relaxed)) {
                                uint32_t wr = playbackRing->writePos.load(std::memory_order_relaxed);
                                uint32_t rd = playbackRing->readPos.load(std::memory_order_acquire);
                                if (wr - rd < kPlaybackRingBlocks) {
                                    uint32_t slot = wr % kPlaybackRingBlocks;
                                    std::memcpy(
                                        playbackRing->buffer.data() + slot * blockFloats,
                                        buf.data(),
                                        blockBytes);
                                    playbackRing->writePos.store(wr + 1, std::memory_order_release);
                                    break;
                                }
                                sleepShortMs(1);
                            }
                        }

                        rps::v1::AudioOutputBlock outBlock;
                        outBlock.set_audio_data(buf.data(), blockBytes);
                        outBlock.set_sequence(blocksSent);
                        if (!stream->Write(outBlock)) {
                            clientDisconnected.store(true, std::memory_order_relaxed);
                            break;
                        }
                        ++blocksSent;
                    }
                } else if (!m_coordinator.isGraphRunning(graphId)) {
                    spdlog::error("StreamAudio(graph): worker for '{}' exited unexpectedly", graphId);
                    workerFailed.store(true, std::memory_order_relaxed);
                    break;
                }
            }

            spdlog::info("StreamAudio(graph) reader: sent {} output blocks", blocksSent);
        });

        auto writeOneBlock = [&](const rps::v1::AudioInputBlock& block) -> bool {
            if (block.audio_data().size() != blockBytes) {
                spdlog::warn("StreamAudio(graph): wrong block size {} (expected {})",
                             block.audio_data().size(), blockBytes);
                return true; // skip malformed block
            }
            const auto* inData = reinterpret_cast<const float*>(block.audio_data().data());
            while (!ring->writeInputBlock(inData)) {
                if (clientDisconnected.load(std::memory_order_relaxed) ||
                    workerFailed.load(std::memory_order_relaxed)) {
                    return false;
                }
                if (!m_coordinator.isGraphRunning(graphId)) {
                    spdlog::error("StreamAudio(graph): worker for '{}' stopped while writing input", graphId);
                    workerFailed.store(true, std::memory_order_relaxed);
                    return false;
                }
                sleepShortMs(1);
            }
            blocksWritten.fetch_add(1, std::memory_order_relaxed);
            return true;
        };

        if (writeOneBlock(firstBlock)) {
            rps::v1::AudioInputBlock inBlock;
            while (stream->Read(&inBlock)) {
                if (!writeOneBlock(inBlock)) break;
            }
        }

        inputComplete.store(true, std::memory_order_relaxed);
        readerThread.join();

        // Clean up audio device
        if (audioDevice) {
            for (int i = 0; i < 50; ++i) {
                uint32_t rd = playbackRing->readPos.load(std::memory_order_acquire);
                uint32_t wr = playbackRing->writePos.load(std::memory_order_acquire);
                if (rd >= wr) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            audioDevice->stop();
            audioDevice->close();
            spdlog::info("StreamAudio(graph): audio device closed");
        }

        const uint64_t totalBlocks = blocksWritten.load(std::memory_order_relaxed);
        spdlog::info("StreamAudio (graph mode) ended for: {} ({} blocks)", graphId, totalBlocks);
        if (workerFailed.load(std::memory_order_relaxed)) {
            auto diag = m_coordinator.getSliceDiagnostics(graphId);
            if (!diag.empty()) {
                spdlog::error("StreamAudio(graph): slice diagnostics for '{}': {}", graphId, diag);
                return grpc::Status(grpc::StatusCode::INTERNAL,
                                    "Graph worker process exited unexpectedly: " + diag);
            }
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                "Graph worker process exited unexpectedly");
        }
        return grpc::Status::OK;
    }

    // ---------------------------------------------------------------------------
    // Plugin mode: route through GUI session's audio ring (existing behavior)
    // ---------------------------------------------------------------------------
    const auto& pluginPath = firstBlock.plugin_path();
    const auto& pluginUid = firstBlock.plugin_uid();
    auto* ring = m_guiManager.getAudioRing(pluginPath, pluginUid);
    if (!ring) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "No audio session for plugin: " + pluginPath);
    }

    spdlog::info("StreamAudio started for: {}", pluginPath);

    const uint32_t blockBytes = ring->blockSizeBytes();
    std::atomic<uint64_t> blocksWritten{0};
    std::atomic<bool> inputComplete{false};
    std::atomic<bool> clientDisconnected{false};

    std::thread readerThread([&]() {
        uint64_t blocksSent = 0;
        std::vector<float> buf(ring->header().blockSize * ring->header().numChannels);

        while (!clientDisconnected.load(std::memory_order_relaxed)) {
            if (inputComplete.load(std::memory_order_relaxed) &&
                blocksSent >= blocksWritten.load(std::memory_order_relaxed)) {
                break;
            }

            if (ring->waitForOutput(std::chrono::milliseconds(50))) {
                if (ring->readOutputBlock(buf.data())) {
                    rps::v1::AudioOutputBlock outBlock;
                    outBlock.set_audio_data(buf.data(), buf.size() * sizeof(float));
                    outBlock.set_sequence(blocksSent);
                    if (!stream->Write(outBlock)) {
                        clientDisconnected.store(true, std::memory_order_relaxed);
                        break;
                    }
                    ++blocksSent;
                }
            }
        }

        spdlog::info("StreamAudio reader: sent {} output blocks", blocksSent);
    });

    uint64_t totalWritten = 0;
    if (firstBlock.audio_data().size() == blockBytes) {
        const auto* data = reinterpret_cast<const float*>(firstBlock.audio_data().data());
        while (!ring->writeInputBlock(data)) {
            std::this_thread::yield();
        }
        ++totalWritten;
        blocksWritten.store(totalWritten, std::memory_order_relaxed);
    }

    rps::v1::AudioInputBlock inBlock;
    while (stream->Read(&inBlock)) {
        if (inBlock.audio_data().size() != blockBytes) {
            spdlog::warn("StreamAudio: wrong block size {} (expected {})",
                         inBlock.audio_data().size(), blockBytes);
            continue;
        }
        const auto* data = reinterpret_cast<const float*>(inBlock.audio_data().data());

        while (!ring->writeInputBlock(data)) {
            std::this_thread::yield();
        }
        ++totalWritten;
        blocksWritten.store(totalWritten, std::memory_order_relaxed);
    }

    inputComplete.store(true, std::memory_order_relaxed);
    spdlog::info("StreamAudio: all {} input blocks written, waiting for output drain", totalWritten);

    readerThread.join();

    spdlog::info("StreamAudio ended for: {}", pluginPath);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::ListAudioDevices(
        grpc::ServerContext* /*context*/,
        const rps::v1::ListAudioDevicesRequest* request,
        rps::v1::ListAudioDevicesResponse* response) {
    const auto& filterBackend = request->backend();
    auto backends = rps::audio::availableAudioBackends();

    for (const auto& backend : backends) {
        if (!filterBackend.empty() && filterBackend != backend) {
            continue;
        }

        auto device = rps::audio::createAudioDevice(backend);
        if (!device) continue;

        for (const auto& info : device->enumerateDevices()) {
            auto* entry = response->add_devices();
            entry->set_backend(backend);
            entry->set_device_id(info.id);
            entry->set_name(info.name);
            entry->set_max_input_channels(info.maxInputChannels);
            entry->set_max_output_channels(info.maxOutputChannels);
            entry->set_is_default(info.isDefault);
        }
    }

    spdlog::info("ListAudioDevices: {} devices found", response->devices_size());
    return grpc::Status::OK;
}

// ---------------------------------------------------------------------------
// Graph API handlers (Phase 8)
// ---------------------------------------------------------------------------

namespace {

/// Convert a proto ChannelLayoutMsg to coordinator::ChannelLayout.
coordinator::ChannelLayout protoToLayout(const rps::v1::ChannelLayoutMsg& msg) {
    coordinator::ChannelLayout layout;
    if (!msg.format().empty()) {
        layout.format = coordinator::channelFormatFromString(msg.format());
    }
    layout.channelCount = msg.channel_count();
    uint32_t named = coordinator::getChannelCount(layout.format);
    if (named > 0 && layout.channelCount == 0) {
        layout.channelCount = named;
    }
    return layout;
}

/// Convert a proto GraphNodeMsg to a coordinator::GraphNode.
coordinator::GraphNode protoNodeToGraphNode(const rps::v1::GraphNodeMsg& msg) {
    auto typeOpt = coordinator::nodeTypeFromString(msg.type());
    if (!typeOpt) {
        throw std::runtime_error(std::format("Unknown node type: '{}'", msg.type()));
    }

    coordinator::GraphNode node;
    switch (*typeOpt) {
        case coordinator::NodeType::Input: {
            coordinator::InputNodeConfig c;
            if (msg.has_io_layout()) c.layout = protoToLayout(msg.io_layout());
            c.shmName = msg.shm_name();
            node = coordinator::createInputNode(msg.id(), c);
            break;
        }
        case coordinator::NodeType::Output: {
            coordinator::OutputNodeConfig c;
            if (msg.has_io_layout()) c.layout = protoToLayout(msg.io_layout());
            c.shmName = msg.shm_name();
            node = coordinator::createOutputNode(msg.id(), c);
            break;
        }
        case coordinator::NodeType::Plugin: {
            coordinator::PluginNodeConfig c;
            c.pluginPath = msg.plugin_path();
            c.format = msg.plugin_format();
            c.pluginUid = msg.plugin_uid();
            coordinator::ChannelLayout ioLayout;
            if (msg.has_plugin_io_layout()) {
                ioLayout = protoToLayout(msg.plugin_io_layout());
            } else {
                ioLayout = {coordinator::ChannelFormat::Stereo, 2};
            }
            node = coordinator::createPluginNode(msg.id(), c, ioLayout);
            break;
        }
        case coordinator::NodeType::Gain: {
            coordinator::GainNodeConfig c;
            if (msg.has_gain_layout()) c.layout = protoToLayout(msg.gain_layout());
            c.gain = msg.gain_value();
            c.mute = msg.gain_mute();
            c.bypass = msg.gain_bypass();
            node = coordinator::createGainNode(msg.id(), c);
            break;
        }
        case coordinator::NodeType::Mixer: {
            coordinator::MixerNodeConfig c;
            if (msg.has_mixer_output_layout()) c.outputLayout = protoToLayout(msg.mixer_output_layout());
            c.numInputs = msg.mixer_num_inputs();
            for (float g : msg.mixer_input_gains()) {
                c.inputGains.push_back(g);
            }
            node = coordinator::createMixerNode(msg.id(), c);
            break;
        }
        case coordinator::NodeType::ChannelRouter: {
            coordinator::ChannelRouterNodeConfig c;
            if (msg.has_router_input_layout()) c.inputLayout = protoToLayout(msg.router_input_layout());
            if (msg.has_router_output_layout()) c.outputLayout = protoToLayout(msg.router_output_layout());
            for (uint32_t r : msg.router_routing()) {
                c.routing.push_back(r);
            }
            node = coordinator::createChannelRouterNode(msg.id(), c);
            break;
        }
        case coordinator::NodeType::Downmix: {
            coordinator::DownmixNodeConfig c;
            if (msg.has_downmix_input_layout()) c.inputLayout = protoToLayout(msg.downmix_input_layout());
            if (msg.has_downmix_output_layout()) c.outputLayout = protoToLayout(msg.downmix_output_layout());
            node = coordinator::createDownmixNode(msg.id(), c);
            break;
        }
        case coordinator::NodeType::SidechainInput: {
            coordinator::SidechainInputNodeConfig c;
            if (msg.has_io_layout()) c.layout = protoToLayout(msg.io_layout());
            c.shmName = msg.shm_name();
            node = coordinator::createSidechainInputNode(msg.id(), c);
            break;
        }
        case coordinator::NodeType::Delay: {
            coordinator::DelayNodeConfig c;
            if (msg.has_delay_layout()) {
                c.layout = protoToLayout(msg.delay_layout());
            } else {
                c.layout = {coordinator::ChannelFormat::Stereo, 2};
            }
            c.delaySamples = msg.delay_samples();
            node = coordinator::createDelayNode(msg.id(), c);
            break;
        }
        default:
            throw std::runtime_error(std::format("Node type '{}' not supported via gRPC yet", msg.type()));
    }

    if (msg.latency_samples() > 0 || node.type != coordinator::NodeType::Delay) {
        node.latencySamples = msg.latency_samples();
    }
    node.sliceHint = msg.slice_hint();
    if (msg.bypassed()) {
        node.bypassed = true;
        if (node.type == coordinator::NodeType::Gain && node.gainConfig) {
            node.gainConfig->bypass = true;
        }
    }
    return node;
}

} // anonymous namespace

grpc::Status RpsServiceImpl::CreateGraph(grpc::ServerContext* /*context*/,
                                          const rps::v1::CreateGraphRequest* request,
                                          rps::v1::CreateGraphResponse* response) {
    try {
        uint32_t sampleRate = request->sample_rate() > 0 ? request->sample_rate() : 48000;
        uint32_t blockSize = request->block_size() > 0 ? request->block_size() : 128;

        auto graphId = m_coordinator.createGraph({sampleRate, blockSize});
        if (!request->name().empty()) {
            m_coordinator.setGraphName(graphId, request->name());
        }
        response->set_graph_id(graphId);
        spdlog::info("CreateGraph: id={} sr={} bs={}", graphId, sampleRate, blockSize);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
}

grpc::Status RpsServiceImpl::DestroyGraph(grpc::ServerContext* /*context*/,
                                           const rps::v1::DestroyGraphRequest* request,
                                           rps::v1::DestroyGraphResponse* /*response*/) {
    try {
        m_coordinator.destroyGraph(request->graph_id());
        spdlog::info("DestroyGraph: id={}", request->graph_id());
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, e.what());
    }
}

grpc::Status RpsServiceImpl::AddNode(grpc::ServerContext* /*context*/,
                                      const rps::v1::AddNodeRequest* request,
                                      rps::v1::AddNodeResponse* response) {
    try {
        auto node = protoNodeToGraphNode(request->node());
        auto nodeId = m_coordinator.addNode(request->graph_id(), std::move(node));
        response->set_node_id(nodeId);
        spdlog::info("AddNode: graph={} node={}", request->graph_id(), nodeId);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, e.what());
    }
}

grpc::Status RpsServiceImpl::ConnectNodes(grpc::ServerContext* /*context*/,
                                           const rps::v1::ConnectNodesRequest* request,
                                           rps::v1::ConnectNodesResponse* response) {
    try {
        auto edgeId = m_coordinator.connectNodes(
            request->graph_id(),
            request->source_node_id(), request->source_port(),
            request->dest_node_id(), request->dest_port(),
            request->replace_existing());
        response->set_edge_id(edgeId);
        spdlog::info("ConnectNodes: graph={} {}:{} -> {}:{} (replace={})",
                     request->graph_id(),
                     request->source_node_id(), request->source_port(),
                     request->dest_node_id(), request->dest_port(),
                     request->replace_existing());
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, e.what());
    }
}

grpc::Status RpsServiceImpl::ValidateGraph(grpc::ServerContext* /*context*/,
                                            const rps::v1::ValidateGraphRequest* request,
                                            rps::v1::ValidateGraphResponse* response) {
    try {
        auto result = m_coordinator.validateGraph(request->graph_id());
        response->set_valid(result.valid);
        for (const auto& err : result.errors) {
            response->add_errors(err.message);
        }
        spdlog::info("ValidateGraph: graph={} valid={}", request->graph_id(), result.valid);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, e.what());
    }
}

grpc::Status RpsServiceImpl::ActivateGraph(grpc::ServerContext* /*context*/,
                                            const rps::v1::ActivateGraphRequest* request,
                                            rps::v1::ActivateGraphResponse* response) {
    try {
        auto strategyStr = request->strategy();
        coordinator::SlicingStrategy strategy = coordinator::SlicingStrategy::Performance;
        if (strategyStr == "default") {
            strategy = coordinator::SlicingStrategy::Default;
        } else if (strategyStr == "crash_isolation") {
            strategy = coordinator::SlicingStrategy::CrashIsolation;
        }

        coordinator::SliceRecoveryPolicy policy;
        policy.autoRestartOnCrash = request->auto_restart_on_crash();
        if (request->max_restarts() > 0) {
            policy.maxRestarts = request->max_restarts();
        }
        m_coordinator.setSliceRecoveryPolicy(request->graph_id(), policy);

        m_coordinator.activateGraph(request->graph_id(), strategy);
        auto info = m_coordinator.getGraphInfo(request->graph_id());
        response->set_success(true);
        response->set_slice_count(info.sliceCount);
        spdlog::info("ActivateGraph: graph={} strategy={} slices={} auto_restart={}",
                     request->graph_id(), strategyStr.empty() ? "performance" : strategyStr,
                     info.sliceCount, policy.autoRestartOnCrash);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::DeactivateGraph(grpc::ServerContext* /*context*/,
                                              const rps::v1::DeactivateGraphRequest* request,
                                              rps::v1::DeactivateGraphResponse* /*response*/) {
    try {
        m_coordinator.deactivateGraph(request->graph_id());
        spdlog::info("DeactivateGraph: graph={}", request->graph_id());
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, e.what());
    }
}

grpc::Status RpsServiceImpl::GetGraphInfo(grpc::ServerContext* /*context*/,
                                           const rps::v1::GetGraphInfoRequest* request,
                                           rps::v1::GetGraphInfoResponse* response) {
    try {
        auto info = m_coordinator.getGraphInfo(request->graph_id());
        response->set_graph_id(info.graphId);
        response->set_name(info.name);
        response->set_state(info.state == coordinator::GraphState::Active ? "active" : "inactive");
        response->set_node_count(info.nodeCount);
        response->set_edge_count(info.edgeCount);
        response->set_slice_count(info.sliceCount);
        switch (info.strategy) {
            case coordinator::SlicingStrategy::Performance: response->set_strategy("performance"); break;
            case coordinator::SlicingStrategy::Default: response->set_strategy("default"); break;
            case coordinator::SlicingStrategy::CrashIsolation: response->set_strategy("crash_isolation"); break;
        }
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, e.what());
    }
}

grpc::Status RpsServiceImpl::ListGraphs(grpc::ServerContext* /*context*/,
                                         const rps::v1::ListGraphsRequest* /*request*/,
                                         rps::v1::ListGraphsResponse* response) {
    auto graphs = m_coordinator.listGraphs();
    for (const auto& info : graphs) {
        auto* g = response->add_graphs();
        g->set_graph_id(info.graphId);
        g->set_name(info.name);
        g->set_state(info.state == coordinator::GraphState::Active ? "active" : "inactive");
        g->set_node_count(info.nodeCount);
        g->set_edge_count(info.edgeCount);
        g->set_slice_count(info.sliceCount);
        switch (info.strategy) {
            case coordinator::SlicingStrategy::Performance: g->set_strategy("performance"); break;
            case coordinator::SlicingStrategy::Default: g->set_strategy("default"); break;
            case coordinator::SlicingStrategy::CrashIsolation: g->set_strategy("crash_isolation"); break;
        }
    }
    return grpc::Status::OK;
}

// ---------------------------------------------------------------------------
// Chain API handlers (Phase 8)
// ---------------------------------------------------------------------------

grpc::Status RpsServiceImpl::CreateChain(grpc::ServerContext* /*context*/,
                                          const rps::v1::CreateChainRequest* request,
                                          rps::v1::CreateChainResponse* response) {
    std::string graphId;
    try {
        if (request->plugins_size() == 0) {
            response->set_success(false);
            response->set_error("At least one plugin is required");
            return grpc::Status::OK;
        }

        uint32_t sampleRate = request->sample_rate() > 0 ? request->sample_rate() : 48000;
        uint32_t blockSize = request->block_size() > 0 ? request->block_size() : 128;
        uint32_t numChannels = request->num_channels() > 0 ? request->num_channels() : 2;

        coordinator::ChannelFormat chanFmt = coordinator::ChannelFormat::Stereo;
        if (numChannels == 1) chanFmt = coordinator::ChannelFormat::Mono;
        coordinator::ChannelLayout layout{chanFmt, numChannels};

        graphId = m_coordinator.createGraph({sampleRate, blockSize});

        // Store user-provided name if any
        if (!request->name().empty()) {
            m_coordinator.setGraphName(graphId, request->name());
        }

        // Add input node
        m_coordinator.addNode(graphId, coordinator::createInputNode("chain_in", {layout, ""}));

        // Add plugin nodes
        std::vector<std::string> nodeIds;
        nodeIds.push_back("chain_in");
        for (int i = 0; i < request->plugins_size(); ++i) {
            const auto& entry = request->plugins(i);
            std::string nodeId = std::format("plugin_{}", i);
            coordinator::PluginNodeConfig pc;
            pc.pluginPath = entry.plugin_path();
            pc.format = entry.format();
            pc.pluginUid = entry.plugin_uid();
            m_coordinator.addNode(graphId, coordinator::createPluginNode(nodeId, pc, layout));
            nodeIds.push_back(nodeId);
        }

        // Add output node
        m_coordinator.addNode(graphId, coordinator::createOutputNode("chain_out", {layout, ""}));
        nodeIds.push_back("chain_out");

        // Connect linearly: in -> plugin_0 -> plugin_1 -> ... -> out
        for (size_t i = 0; i + 1 < nodeIds.size(); ++i) {
            m_coordinator.connectNodes(graphId, nodeIds[i], 0, nodeIds[i + 1], 0);
        }

        // Activate unless caller explicitly passed auto_activate=false
        const bool shouldActivate = !request->has_auto_activate() || request->auto_activate();
        if (shouldActivate) {
            m_coordinator.activateGraph(graphId, coordinator::SlicingStrategy::Performance);
        }

        response->set_graph_id(graphId);
        response->set_success(true);
        spdlog::info("CreateChain: graph={} plugins={} sr={} bs={} ch={} activated={}",
                     graphId, request->plugins_size(), sampleRate, blockSize, numChannels, shouldActivate);
        return grpc::Status::OK;

    } catch (const std::exception& e) {
        if (!graphId.empty()) {
            try { m_coordinator.destroyGraph(graphId); } catch (...) {}
        }
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::DestroyChain(grpc::ServerContext* /*context*/,
                                           const rps::v1::DestroyChainRequest* request,
                                           rps::v1::DestroyChainResponse* /*response*/) {
    try {
        m_coordinator.destroyGraph(request->graph_id());
        spdlog::info("DestroyChain: graph={}", request->graph_id());
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, e.what());
    }
}

// ---------------------------------------------------------------------------
// Phase 11: Graph detail & mutation handlers
// ---------------------------------------------------------------------------

grpc::Status RpsServiceImpl::GetGraphDetail(grpc::ServerContext* /*context*/,
                                             const rps::v1::GetGraphDetailRequest* request,
                                             rps::v1::GetGraphDetailResponse* response) {
    try {
        auto info = m_coordinator.getGraphInfo(request->graph_id());
        auto* graph = m_coordinator.getGraph(request->graph_id());
        if (!graph) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND,
                                std::format("Graph '{}' not found", request->graph_id()));
        }

        std::optional<coordinator::SlicingStrategy> previewStrat;
        if (!request->preview_strategy().empty()) {
            if (request->preview_strategy() == "default") {
                previewStrat = coordinator::SlicingStrategy::Default;
            } else if (request->preview_strategy() == "crash_isolation") {
                previewStrat = coordinator::SlicingStrategy::CrashIsolation;
            } else if (request->preview_strategy() == "performance") {
                previewStrat = coordinator::SlicingStrategy::Performance;
            }
        }
        auto telemetry = m_coordinator.getGraphTelemetry(request->graph_id(), previewStrat);

        response->set_graph_id(info.graphId);
        response->set_name(info.name);
        response->set_state(info.state == coordinator::GraphState::Active ? "active" : "inactive");
        switch (info.strategy) {
            case coordinator::SlicingStrategy::Performance: response->set_strategy("performance"); break;
            case coordinator::SlicingStrategy::Default: response->set_strategy("default"); break;
            case coordinator::SlicingStrategy::CrashIsolation: response->set_strategy("crash_isolation"); break;
        }
        response->set_sample_rate(telemetry.sampleRate);
        response->set_block_size(telemetry.blockSize);
        response->set_total_output_latency_samples(telemetry.totalOutputLatencySamples);
        response->set_audio_shm_name(telemetry.audioShmName);
        response->set_telemetry_generation(telemetry.telemetryGeneration);

        // Populate nodes (with live latency, cumulative latency, slice index, and node configs)
        for (const auto& [nodeId, node] : graph->nodes()) {
            auto* nd = response->add_nodes();
            nd->set_node_id(nodeId);
            nd->set_type(std::string(coordinator::nodeTypeToString(node.type)));
            nd->set_slice_hint(node.sliceHint);

            if (auto it = telemetry.nodeOwnLatency.find(nodeId); it != telemetry.nodeOwnLatency.end()) {
                nd->set_latency_samples(it->second);
                if (info.state == coordinator::GraphState::Active &&
                    node.type == coordinator::NodeType::Plugin &&
                    node.pluginConfig) {
                    recordLearnedLatency(node.pluginConfig->pluginPath,
                                         node.pluginConfig->pluginUid,
                                         it->second,
                                         telemetry.sampleRate);
                }
            } else {
                nd->set_latency_samples(node.latencySamples);
            }
            if (auto it = telemetry.nodeCumulativeLatency.find(nodeId);
                it != telemetry.nodeCumulativeLatency.end()) {
                nd->set_cumulative_latency_samples(it->second);
            }
            if (auto it = telemetry.nodeSliceIndex.find(nodeId); it != telemetry.nodeSliceIndex.end()) {
                nd->set_slice_index(it->second);
            } else {
                nd->set_slice_index(-1);
            }

            if (node.pluginConfig) {
                nd->set_plugin_path(node.pluginConfig->pluginPath);
                nd->set_format(node.pluginConfig->format);
                nd->set_plugin_uid(node.pluginConfig->pluginUid);
            }
            if (node.inputConfig) {
                nd->set_shm_name(node.inputConfig->shmName);
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.inputConfig->layout.format)));
            } else if (node.outputConfig) {
                nd->set_shm_name(node.outputConfig->shmName);
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.outputConfig->layout.format)));
            } else if (node.sidechainInputConfig) {
                nd->set_shm_name(node.sidechainInputConfig->shmName);
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.sidechainInputConfig->layout.format)));
            } else if (node.gainConfig) {
                nd->set_gain_value(node.gainConfig->gain);
                nd->set_gain_mute(node.gainConfig->mute);
                nd->set_gain_bypass(node.gainConfig->bypass);
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.gainConfig->layout.format)));
            } else if (node.delayConfig) {
                nd->set_delay_samples(node.delayConfig->delaySamples);
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.delayConfig->layout.format)));
            } else if (node.mixerConfig) {
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.mixerConfig->outputLayout.format)));
                for (float g : node.mixerConfig->inputGains) {
                    nd->add_mixer_input_gains(g);
                }
            } else if (node.downmixConfig) {
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.downmixConfig->outputLayout.format)));
            } else if (node.channelRouterConfig) {
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.channelRouterConfig->outputLayout.format)));
            } else if (!node.outputPorts.empty()) {
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.outputPorts[0].layout.format)));
            } else if (!node.inputPorts.empty()) {
                nd->set_channel_format(std::string(coordinator::channelFormatToString(node.inputPorts[0].layout.format)));
            }

            const bool isBypassed = telemetry.nodeBypassed.contains(nodeId)
                ? telemetry.nodeBypassed.at(nodeId)
                : (node.bypassed || (node.gainConfig && node.gainConfig->bypass));
            nd->set_bypassed(isBypassed);
            if (node.gainConfig) {
                nd->set_gain_bypass(isBypassed);
            }
            const bool isDelta = telemetry.nodeDelta.contains(nodeId)
                ? telemetry.nodeDelta.at(nodeId)
                : node.delta;
            nd->set_delta(isDelta && !isBypassed);

            nd->set_input_channels(static_cast<uint32_t>(
                !node.inputPorts.empty() ? node.inputPorts[0].layout.effectiveChannelCount() : 0));
            nd->set_output_channels(static_cast<uint32_t>(
                !node.outputPorts.empty() ? node.outputPorts[0].layout.effectiveChannelCount() : 0));
            nd->set_input_port_count(static_cast<uint32_t>(node.inputPorts.size()));
            nd->set_output_port_count(static_cast<uint32_t>(node.outputPorts.size()));
        }

        // Populate edges (with per-edge PDC compensation and cross-slice bridge info)
        for (const auto& edge : graph->edges()) {
            auto* ed = response->add_edges();
            ed->set_edge_id(edge.id);
            ed->set_source_node_id(edge.sourceNodeId);
            ed->set_source_port(edge.sourcePort);
            ed->set_dest_node_id(edge.destNodeId);
            ed->set_dest_port(edge.destPort);
            if (auto it = telemetry.edgeTelemetry.find(edge.id); it != telemetry.edgeTelemetry.end()) {
                ed->set_pdc_delay_samples(it->second.pdcDelaySamples);
                ed->set_pdc_node_id(it->second.pdcNodeId);
                ed->set_is_cross_slice(it->second.isCrossSlice);
                ed->set_bridge_shm_name(it->second.bridgeShmName);
                ed->set_bridge_latency_samples(it->second.bridgeLatencySamples);
            }
        }

        // Populate slices
        for (const auto& s : telemetry.slices) {
            auto* sd = response->add_slices();
            sd->set_slice_index(s.sliceIndex);
            sd->set_slice_id(s.sliceId);
            sd->set_state(s.state);
            sd->set_pid(s.pid);
            for (const auto& nid : s.nodeIds) {
                sd->add_node_ids(nid);
            }
            sd->set_recent_stderr(s.recentStderr);
            sd->set_restart_count(s.restartCount);
        }

        // Populate cross-slice bridges
        for (const auto& b : telemetry.bridges) {
            auto* bd = response->add_bridges();
            bd->set_shm_name(b.shmName);
            bd->set_source_slice_index(b.sourceSliceIndex);
            bd->set_dest_slice_index(b.destSliceIndex);
            bd->set_source_node_id(b.sourceNodeId);
            bd->set_source_port(b.sourcePort);
            bd->set_dest_node_id(b.destNodeId);
            bd->set_dest_port(b.destPort);
            bd->set_channel_count(b.channelCount);
            bd->set_latency_samples(b.latencySamples);
        }

        // Populate synthetic PDC nodes
        for (const auto& p : telemetry.pdcNodes) {
            auto* pd = response->add_pdc_nodes();
            pd->set_pdc_node_id(p.pdcNodeId);
            pd->set_delay_samples(p.delaySamples);
            pd->set_source_node_id(p.sourceNodeId);
            pd->set_source_port(p.sourcePort);
            pd->set_dest_node_id(p.destNodeId);
            pd->set_dest_port(p.destPort);
            pd->set_slice_index(p.sliceIndex);
        }

        spdlog::debug("GetGraphDetail: graph={} nodes={} edges={} slices={} pdc={} totalLat={}",
                       request->graph_id(), graph->nodeCount(), graph->edges().size(),
                       telemetry.slices.size(), telemetry.pdcNodes.size(),
                       telemetry.totalOutputLatencySamples);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, e.what());
    }
}

grpc::Status RpsServiceImpl::RemoveNode(grpc::ServerContext* /*context*/,
                                         const rps::v1::RemoveNodeRequest* request,
                                         rps::v1::RemoveNodeResponse* /*response*/) {
    try {
        m_coordinator.removeNode(request->graph_id(), request->node_id(), request->heal_bypass());
        spdlog::info("RemoveNode: graph={} node={} heal={}",
                     request->graph_id(), request->node_id(), request->heal_bypass());
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        const auto code = (msg.find("not found") != std::string::npos)
            ? grpc::StatusCode::NOT_FOUND
            : grpc::StatusCode::INVALID_ARGUMENT;
        return grpc::Status(code, msg);
    }
}

grpc::Status RpsServiceImpl::DisconnectNodes(grpc::ServerContext* /*context*/,
                                              const rps::v1::DisconnectNodesRequest* request,
                                              rps::v1::DisconnectNodesResponse* /*response*/) {
    try {
        m_coordinator.disconnectNodes(request->graph_id(), request->edge_id());
        spdlog::info("DisconnectNodes: graph={} edge={}", request->graph_id(), request->edge_id());
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        const auto code = (msg.find("not found") != std::string::npos)
            ? grpc::StatusCode::NOT_FOUND
            : grpc::StatusCode::INVALID_ARGUMENT;
        return grpc::Status(code, msg);
    }
}

namespace {

std::string base64Encode(const std::string& input) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= input.size()) {
        uint32_t v = (static_cast<uint8_t>(input[i]) << 16)
                   | (static_cast<uint8_t>(input[i + 1]) << 8)
                   | static_cast<uint8_t>(input[i + 2]);
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
        out.push_back(kAlphabet[(v >> 6) & 0x3F]);
        out.push_back(kAlphabet[v & 0x3F]);
        i += 3;
    }
    if (i < input.size()) {
        uint32_t v = static_cast<uint8_t>(input[i]) << 16;
        if (i + 1 < input.size()) v |= static_cast<uint8_t>(input[i + 1]) << 8;
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
        out.push_back(i + 1 < input.size() ? kAlphabet[(v >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

std::string base64Decode(const std::string& input) {
    static constexpr auto kTable = []() {
        std::array<int8_t, 256> t{};
        t.fill(-1);
        const char* alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) {
            t[static_cast<unsigned char>(alpha[i])] = static_cast<int8_t>(i);
        }
        return t;
    }();
    std::string out;
    out.reserve((input.size() / 4) * 3);
    uint32_t val = 0;
    int bits = -8;
    for (unsigned char c : input) {
        if (c == '=') break;
        int8_t d = kTable[c];
        if (d < 0) continue;
        val = (val << 6) | static_cast<uint32_t>(d);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

coordinator::SlicingStrategy parseStrategy(const std::string& s) {
    if (s == "default") return coordinator::SlicingStrategy::Default;
    if (s == "crash_isolation") return coordinator::SlicingStrategy::CrashIsolation;
    return coordinator::SlicingStrategy::Performance;
}

std::string strategyToString(coordinator::SlicingStrategy st) {
    switch (st) {
        case coordinator::SlicingStrategy::Performance: return "performance";
        case coordinator::SlicingStrategy::Default: return "default";
        case coordinator::SlicingStrategy::CrashIsolation: return "crash_isolation";
    }
    return "performance";
}

} // namespace

grpc::Status RpsServiceImpl::OpenGraphNodeGui(grpc::ServerContext* context,
                                               const rps::v1::OpenGraphNodeGuiRequest* request,
                                               grpc::ServerWriter<rps::v1::PluginEvent>* writer) {
    const auto& graphId = request->graph_id();
    const auto& nodeId = request->node_id();

    auto slice = m_coordinator.getSliceForNode(graphId, nodeId);
    if (!slice) {
        rps::v1::PluginEvent errEvt;
        errEvt.mutable_gui_error()->set_error("not_found");
        errEvt.mutable_gui_error()->set_details(
            std::format("Active node '{}' not found in graph '{}'", nodeId, graphId));
        writer->Write(errEvt);
        return grpc::Status::OK;
    }

    struct GuiEventQueue {
        std::mutex mtx;
        std::condition_variable cv;
        std::deque<rps::host::HostEvent> events;
        bool done = false;
    };
    auto queue = std::make_shared<GuiEventQueue>();

    slice->subscribeNodeEvents(nodeId, [queue](const rps::host::HostEvent& evt) {
        std::lock_guard<std::mutex> lock(queue->mtx);
        queue->events.push_back(evt);
        if (evt.has_gui_closed() || evt.has_gui_error()) {
            queue->done = true;
        }
        queue->cv.notify_one();
    });

    rps::host::HostCommand showCmd;
    showCmd.set_node_id(nodeId);
    showCmd.mutable_show_gui();
    if (!slice->sendCommand(showCmd)) {
        slice->unsubscribeNodeEvents(nodeId);
        rps::v1::PluginEvent errEvt;
        errEvt.mutable_gui_error()->set_error("send_failed");
        errEvt.mutable_gui_error()->set_details("Failed to send ShowGuiCommand to graph slice");
        writer->Write(errEvt);
        return grpc::Status::OK;
    }

    spdlog::info("OpenGraphNodeGui: streaming events for graph={} node={}", graphId, nodeId);

    bool finished = false;
    while (!finished && !context->IsCancelled()) {
        std::deque<rps::host::HostEvent> batch;
        {
            std::unique_lock<std::mutex> lock(queue->mtx);
            queue->cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
                return !queue->events.empty() || queue->done;
            });
            batch.swap(queue->events);
            finished = queue->done && batch.empty();
        }

        for (const auto& evt : batch) {
            rps::v1::PluginEvent out;
            if (evt.has_gui_opened()) {
                *out.mutable_gui_opened() = evt.gui_opened();
            } else if (evt.has_gui_closed()) {
                *out.mutable_gui_closed() = evt.gui_closed();
                finished = true;
            } else if (evt.has_parameter_list()) {
                *out.mutable_parameter_list() = evt.parameter_list();
            } else if (evt.has_parameter_updates()) {
                *out.mutable_parameter_updates() = evt.parameter_updates();
            } else if (evt.has_preset_list()) {
                *out.mutable_preset_list() = evt.preset_list();
            } else if (evt.has_preset_loaded()) {
                *out.mutable_preset_loaded() = evt.preset_loaded();
            } else if (evt.has_gui_error()) {
                *out.mutable_gui_error() = evt.gui_error();
                finished = true;
            } else {
                continue;
            }

            if (!writer->Write(out)) {
                finished = true;
                break;
            }
        }

        if (!slice->isRunning()) {
            rps::v1::PluginEvent closed;
            closed.mutable_gui_closed()->set_reason("crash");
            writer->Write(closed);
            break;
        }
    }

    if (context->IsCancelled()) {
        rps::host::HostCommand closeCmd;
        closeCmd.set_node_id(nodeId);
        closeCmd.mutable_close_gui();
        slice->sendCommand(closeCmd);
    }
    slice->unsubscribeNodeEvents(nodeId);
    // Snapshot latest plugin state on clean GUI close so slice auto-restarts preserve user edits
    if (slice->isRunning()) {
        rps::host::HostCommand stateCmd;
        stateCmd.mutable_get_state();
        auto stateReply = m_coordinator.sendNodeRequest(graphId, nodeId, std::move(stateCmd), 2000);
        if (stateReply && stateReply->has_get_state_result() &&
            stateReply->get_state_result().success()) {
            m_coordinator.cacheNodePluginState(
                graphId, nodeId, stateReply->get_state_result().state_data());
        }
    }
    spdlog::info("OpenGraphNodeGui: ended for graph={} node={}", graphId, nodeId);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::CloseGraphNodeGui(grpc::ServerContext* /*context*/,
                                                const rps::v1::CloseGraphNodeGuiRequest* request,
                                                rps::v1::CloseGraphNodeGuiResponse* /*response*/) {
    rps::host::HostCommand cmd;
    cmd.mutable_close_gui();
    if (!m_coordinator.sendNodeCommand(request->graph_id(), request->node_id(), std::move(cmd))) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            std::format("Active node '{}' not found in graph '{}'",
                                        request->node_id(), request->graph_id()));
    }
    spdlog::info("CloseGraphNodeGui: graph={} node={}", request->graph_id(), request->node_id());
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::SetGraphNodeGuiAlwaysOnTop(
        grpc::ServerContext* /*context*/,
        const rps::v1::SetGraphNodeGuiAlwaysOnTopRequest* request,
        rps::v1::SetGraphNodeGuiAlwaysOnTopResponse* response) {
    rps::host::HostCommand cmd;
    cmd.mutable_set_gui_always_on_top()->set_always_on_top(request->always_on_top());
    const bool ok = m_coordinator.sendNodeCommand(
        request->graph_id(), request->node_id(), std::move(cmd));
    response->set_success(ok);
    spdlog::debug("SetGraphNodeGuiAlwaysOnTop: graph={} node={} always_on_top={} success={}",
                  request->graph_id(), request->node_id(), request->always_on_top(), ok);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::GetGraphNodeState(grpc::ServerContext* /*context*/,
                                                const rps::v1::GetGraphNodeStateRequest* request,
                                                rps::v1::GetPluginStateResponse* response) {
    const auto* graph = m_coordinator.getGraph(request->graph_id());
    if (!graph) {
        response->set_success(false);
        response->set_error(std::format("Graph '{}' not found", request->graph_id()));
        return grpc::Status::OK;
    }
    const auto* node = graph->findNode(request->node_id());
    std::string fmt = (node && node->pluginConfig) ? node->pluginConfig->format : "";

    rps::host::HostCommand cmd;
    cmd.mutable_get_state();
    auto reply = m_coordinator.sendNodeRequest(request->graph_id(), request->node_id(), std::move(cmd));
    if (!reply || !reply->has_get_state_result()) {
        response->set_success(false);
        response->set_error("Failed to query plugin state from active graph slice");
        return grpc::Status::OK;
    }
    const auto& res = reply->get_state_result();
    response->set_state_data(res.state_data());
    response->set_format(fmt);
    response->set_success(res.success());
    response->set_error(res.error());
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::SetGraphNodeState(grpc::ServerContext* /*context*/,
                                                const rps::v1::SetGraphNodeStateRequest* request,
                                                rps::v1::SetPluginStateResponse* response) {
    rps::host::HostCommand cmd;
    cmd.mutable_set_state()->set_state_data(request->state_data());
    auto reply = m_coordinator.sendNodeRequest(request->graph_id(), request->node_id(), std::move(cmd));
    if (!reply || !reply->has_set_state_result()) {
        response->set_success(false);
        response->set_error("Failed to restore plugin state in active graph slice");
        return grpc::Status::OK;
    }
    response->set_success(reply->set_state_result().success());
    response->set_error(reply->set_state_result().error());
    if (reply->set_state_result().success()) {
        m_coordinator.cacheNodePluginState(
            request->graph_id(), request->node_id(), request->state_data());
    }
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::LoadGraphNodePreset(grpc::ServerContext* /*context*/,
                                                  const rps::v1::LoadGraphNodePresetRequest* request,
                                                  rps::v1::LoadPresetResponse* response) {
    rps::host::HostCommand cmd;
    cmd.mutable_load_preset()->set_preset_id(request->preset_id());
    auto reply = m_coordinator.sendNodeRequest(request->graph_id(), request->node_id(), std::move(cmd));
    if (!reply || !reply->has_load_preset_result()) {
        response->set_success(false);
        response->set_error("Failed to load preset in active graph slice");
        return grpc::Status::OK;
    }
    response->set_success(reply->load_preset_result().success());
    response->set_error(reply->load_preset_result().error());
    if (reply->load_preset_result().success()) {
        rps::host::HostCommand stateCmd;
        stateCmd.mutable_get_state();
        auto stateReply = m_coordinator.sendNodeRequest(
            request->graph_id(), request->node_id(), std::move(stateCmd), 2000);
        if (stateReply && stateReply->has_get_state_result() &&
            stateReply->get_state_result().success()) {
            m_coordinator.cacheNodePluginState(
                request->graph_id(), request->node_id(), stateReply->get_state_result().state_data());
        }
    }
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::GetGraphNodeParameters(grpc::ServerContext* /*context*/,
                                                     const rps::v1::GetGraphNodeParametersRequest* request,
                                                     rps::v1::ParameterList* response) {
    rps::host::HostCommand cmd;
    cmd.mutable_get_parameters();
    auto reply = m_coordinator.sendNodeRequest(request->graph_id(), request->node_id(), std::move(cmd));
    if (!reply || !reply->has_parameter_list()) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            std::format("Failed to query parameters for node '{}' in graph '{}'",
                                        request->node_id(), request->graph_id()));
    }
    *response = reply->parameter_list();
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::GetGraphNodePresets(grpc::ServerContext* /*context*/,
                                                  const rps::v1::GetGraphNodePresetsRequest* request,
                                                  rps::v1::PresetList* response) {
    rps::host::HostCommand cmd;
    cmd.mutable_get_presets();
    auto reply = m_coordinator.sendNodeRequest(request->graph_id(), request->node_id(), std::move(cmd));
    if (!reply || !reply->has_preset_list()) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            std::format("Failed to query presets for node '{}' in graph '{}'",
                                        request->node_id(), request->graph_id()));
    }
    *response = reply->preset_list();
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::SaveGraph(grpc::ServerContext* /*context*/,
                                        const rps::v1::SaveGraphRequest* request,
                                        rps::v1::SaveGraphResponse* response) {
    namespace json = boost::json;
    try {
        const auto& graphId = request->graph_id();
        auto info = m_coordinator.getGraphInfo(graphId);
        auto topoJsonStr = m_coordinator.serializeGraph(graphId);
        auto topoVal = json::parse(topoJsonStr);

        json::object root;
        root["version"] = 1;
        root["name"] = info.name;
        root["strategy"] = strategyToString(info.strategy);
        root["graph"] = topoVal.as_object().at("graph");

        json::object pluginStates;
        uint32_t savedCount = 0;

        if (info.state == coordinator::GraphState::Active) {
            if (const auto* graph = m_coordinator.getGraph(graphId)) {
                std::vector<std::pair<std::string, std::string>> pluginNodes;
                for (const auto& [nid, node] : graph->nodes()) {
                    if (node.type == coordinator::NodeType::Plugin && node.pluginConfig) {
                        pluginNodes.emplace_back(nid, node.pluginConfig->format);
                    }
                }
                for (const auto& [nid, fmt] : pluginNodes) {
                    rps::host::HostCommand cmd;
                    cmd.mutable_get_state();
                    auto reply = m_coordinator.sendNodeRequest(graphId, nid, std::move(cmd));
                    if (reply && reply->has_get_state_result() && reply->get_state_result().success()) {
                        m_coordinator.cacheNodePluginState(
                            graphId, nid, reply->get_state_result().state_data());
                        json::object stObj;
                        stObj["format"] = fmt;
                        stObj["stateBase64"] = base64Encode(reply->get_state_result().state_data());
                        pluginStates[nid] = std::move(stObj);
                        ++savedCount;
                    }
                }
            }
        }
        root["pluginStates"] = std::move(pluginStates);

        std::string serialized = json::serialize(root);
        if (!request->file_path().empty()) {
            std::ofstream ofs(request->file_path(), std::ios::binary | std::ios::trunc);
            if (!ofs) {
                response->set_success(false);
                response->set_error("Failed to open file for writing: " + request->file_path());
                return grpc::Status::OK;
            }
            ofs << serialized;
        }

        response->set_success(true);
        response->set_graph_json(std::move(serialized));
        response->set_saved_plugin_states(savedCount);
        spdlog::info("SaveGraph: graph={} saved_plugin_states={}", graphId, savedCount);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::LoadGraph(grpc::ServerContext* /*context*/,
                                        const rps::v1::LoadGraphRequest* request,
                                        rps::v1::LoadGraphResponse* response) {
    namespace json = boost::json;
    std::string graphId;
    try {
        std::string payload = request->graph_json();
        if (payload.empty() && !request->file_path().empty()) {
            std::ifstream ifs(request->file_path(), std::ios::binary);
            if (!ifs) {
                response->set_success(false);
                response->set_error("Failed to open file for reading: " + request->file_path());
                return grpc::Status::OK;
            }
            payload.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }
        if (payload.empty()) {
            response->set_success(false);
            response->set_error("No graph_json or file_path provided");
            return grpc::Status::OK;
        }

        auto rootVal = json::parse(payload);
        const auto& root = rootVal.as_object();

        graphId = m_coordinator.deserializeGraph(payload);
        if (root.contains("name") && root.at("name").is_string()) {
            m_coordinator.setGraphName(graphId, json::value_to<std::string>(root.at("name")));
        }

        std::string stratStr = request->strategy();
        if (stratStr.empty() && root.contains("strategy") && root.at("strategy").is_string()) {
            stratStr = json::value_to<std::string>(root.at("strategy"));
        }

        uint32_t restoredStates = 0;
        uint32_t sliceCount = 0;
        if (request->activate()) {
            m_coordinator.activateGraph(graphId, parseStrategy(stratStr));
            sliceCount = m_coordinator.getGraphInfo(graphId).sliceCount;

            if (root.contains("pluginStates") && root.at("pluginStates").is_object()) {
                for (const auto& kv : root.at("pluginStates").as_object()) {
                    std::string nodeId(kv.key().data(), kv.key().size());
                    if (!kv.value().is_object()) continue;
                    const auto& stObj = kv.value().as_object();
                    if (!stObj.contains("stateBase64") || !stObj.at("stateBase64").is_string()) continue;
                    std::string rawState = base64Decode(
                        json::value_to<std::string>(stObj.at("stateBase64")));

                    rps::host::HostCommand cmd;
                    cmd.mutable_set_state()->set_state_data(rawState);
                    auto reply = m_coordinator.sendNodeRequest(graphId, nodeId, std::move(cmd));
                    if (reply && reply->has_set_state_result() && reply->set_state_result().success()) {
                        m_coordinator.cacheNodePluginState(graphId, nodeId, std::move(rawState));
                        ++restoredStates;
                    } else {
                        spdlog::warn("LoadGraph: failed to restore state for node '{}'", nodeId);
                    }
                }
            }
        }

        response->set_graph_id(graphId);
        response->set_success(true);
        response->set_slice_count(sliceCount);
        response->set_restored_plugin_states(restoredStates);
        spdlog::info("LoadGraph: graph={} activated={} slices={} restored_states={}",
                     graphId, request->activate(), sliceCount, restoredStates);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        if (!graphId.empty()) {
            try { m_coordinator.destroyGraph(graphId); } catch (...) {}
        }
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::SwapGraphLive(grpc::ServerContext* /*context*/,
                                            const rps::v1::SwapGraphLiveRequest* request,
                                            rps::v1::SwapGraphLiveResponse* response) {
    try {
        auto updated = coordinator::GraphSerializer::fromJson(request->graph_json());
        m_coordinator.swapActiveGraph(request->graph_id(), std::move(updated));
        response->set_success(true);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::SetNodeGain(grpc::ServerContext* /*context*/,
                                          const rps::v1::SetNodeGainRequest* request,
                                          rps::v1::SetNodeGainResponse* response) {
    try {
        const auto& graphId = request->graph_id();
        const auto& nodeId = request->node_id();
        auto info = m_coordinator.getGraphInfo(graphId);
        auto* graph = m_coordinator.getGraph(graphId);
        if (!graph) {
            response->set_success(false);
            response->set_error(std::format("Graph '{}' not found", graphId));
            return grpc::Status::OK;
        }

        if (info.state == coordinator::GraphState::Active) {
            // Clone graph, mutate GainNode off-RT, and hot-swap atomically
            auto updated = coordinator::GraphSerializer::fromJson(m_coordinator.serializeGraph(graphId));
            auto* node = updated.findNodeMut(nodeId);
            if (!node || node->type != coordinator::NodeType::Gain || !node->gainConfig) {
                response->set_success(false);
                response->set_error(std::format("Gain node '{}' not found in graph '{}'", nodeId, graphId));
                return grpc::Status::OK;
            }
            node->gainConfig->gain = request->gain();
            node->gainConfig->mute = request->mute();
            node->gainConfig->bypass = request->bypass();
            node->bypassed = request->bypass();
            m_coordinator.swapActiveGraph(graphId, std::move(updated));
        } else {
            auto* node = graph->findNodeMut(nodeId);
            if (!node || node->type != coordinator::NodeType::Gain || !node->gainConfig) {
                response->set_success(false);
                response->set_error(std::format("Gain node '{}' not found in graph '{}'", nodeId, graphId));
                return grpc::Status::OK;
            }
            node->gainConfig->gain = request->gain();
            node->gainConfig->mute = request->mute();
            node->gainConfig->bypass = request->bypass();
            node->bypassed = request->bypass();
        }
        response->set_success(true);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::SetNodeBypass(grpc::ServerContext* /*context*/,
                                             const rps::v1::SetNodeBypassRequest* request,
                                             rps::v1::SetNodeBypassResponse* response) {
    try {
        m_coordinator.setNodeBypass(request->graph_id(), request->node_id(), request->bypassed());
        response->set_success(true);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::SetNodeDelta(grpc::ServerContext* /*context*/,
                                            const rps::v1::SetNodeDeltaRequest* request,
                                            rps::v1::SetNodeDeltaResponse* response) {
    try {
        m_coordinator.setNodeDelta(request->graph_id(), request->node_id(), request->delta());
        response->set_success(true);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::SetNodeDelay(grpc::ServerContext* /*context*/,
                                            const rps::v1::SetNodeDelayRequest* request,
                                            rps::v1::SetNodeDelayResponse* response) {
    try {
        m_coordinator.setNodeDelay(request->graph_id(), request->node_id(), request->delay_samples());
        response->set_success(true);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::SetNodeMixerGains(grpc::ServerContext* /*context*/,
                                                 const rps::v1::SetNodeMixerGainsRequest* request,
                                                 rps::v1::SetNodeMixerGainsResponse* response) {
    try {
        std::vector<float> gains(request->input_gains().begin(), request->input_gains().end());
        m_coordinator.setNodeMixerGains(request->graph_id(), request->node_id(), gains);
        response->set_success(true);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::InsertNodeOnEdge(grpc::ServerContext* /*context*/,
                                               const rps::v1::InsertNodeOnEdgeRequest* request,
                                               rps::v1::InsertNodeOnEdgeResponse* response) {
    try {
        auto node = protoNodeToGraphNode(request->node());
        auto res = m_coordinator.insertNodeOnEdge(
            request->graph_id(),
            std::move(node),
            request->edge_id(),
            request->node_input_port(),
            request->node_output_port());
        response->set_success(true);
        response->set_node_id(res.nodeId);
        response->set_in_edge_id(res.inEdgeId);
        response->set_out_edge_id(res.outEdgeId);
        spdlog::info("InsertNodeOnEdge: graph={} edge={} -> node={} (in={}, out={})",
                     request->graph_id(), request->edge_id(),
                     res.nodeId, res.inEdgeId, res.outEdgeId);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

grpc::Status RpsServiceImpl::WatchGraphEvents(grpc::ServerContext* context,
                                               const rps::v1::WatchGraphEventsRequest* request,
                                               grpc::ServerWriter<rps::v1::GraphEvent>* writer) {
    const auto& graphId = request->graph_id();

    struct HealthQueue {
        std::mutex mtx;
        std::condition_variable cv;
        std::deque<coordinator::GraphHealthEvent> events;
        bool done = false;
    };
    auto queue = std::make_shared<HealthQueue>();

    uint64_t subId = 0;
    try {
        subId = m_coordinator.subscribeGraphEvents(
            graphId, [queue](const coordinator::GraphHealthEvent& ev) {
                std::lock_guard<std::mutex> lk(queue->mtx);
                queue->events.push_back(ev);
                if (ev.type == coordinator::GraphHealthEventType::GraphDeactivated) {
                    queue->done = true;
                }
                queue->cv.notify_one();
            });
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, e.what());
    }

    spdlog::info("WatchGraphEvents: started stream for graph={} sub={}", graphId, subId);

    bool finished = false;
    while (!finished && !context->IsCancelled()) {
        std::deque<coordinator::GraphHealthEvent> batch;
        {
            std::unique_lock<std::mutex> lk(queue->mtx);
            queue->cv.wait_for(lk, std::chrono::milliseconds(100), [&]() {
                return !queue->events.empty() || queue->done;
            });
            batch.swap(queue->events);
            finished = queue->done && batch.empty();
        }

        for (const auto& ev : batch) {
            rps::v1::GraphEvent out;
            out.set_graph_id(ev.graphId);
            out.set_timestamp_ms(ev.timestampMs);
            switch (ev.type) {
                case coordinator::GraphHealthEventType::SliceCrashed: {
                    auto* c = out.mutable_slice_crashed();
                    c->set_slice_id(ev.sliceId);
                    c->set_slice_index(ev.sliceIndex);
                    c->set_exit_code(ev.exitCode);
                    c->set_stderr_summary(ev.stderrSummary);
                    for (const auto& nid : ev.affectedNodeIds) {
                        c->add_affected_node_ids(nid);
                    }
                    break;
                }
                case coordinator::GraphHealthEventType::SliceRestarting: {
                    auto* r = out.mutable_slice_restarting();
                    r->set_slice_id(ev.sliceId);
                    r->set_slice_index(ev.sliceIndex);
                    r->set_attempt(ev.attempt);
                    r->set_max_attempts(ev.maxAttempts);
                    r->set_backoff_ms(ev.backoffMs);
                    break;
                }
                case coordinator::GraphHealthEventType::SliceRestarted: {
                    auto* r = out.mutable_slice_restarted();
                    r->set_slice_id(ev.sliceId);
                    r->set_slice_index(ev.sliceIndex);
                    r->set_new_pid(ev.newPid);
                    r->set_restored_plugin_states(ev.restoredPluginStates);
                    break;
                }
                case coordinator::GraphHealthEventType::SliceFailedPermanently: {
                    auto* f = out.mutable_slice_failed_permanently();
                    f->set_slice_id(ev.sliceId);
                    f->set_slice_index(ev.sliceIndex);
                    f->set_reason(ev.reason);
                    break;
                }
                case coordinator::GraphHealthEventType::GraphDeactivated: {
                    out.mutable_graph_deactivated();
                    finished = true;
                    break;
                }
            }

            if (!writer->Write(out)) {
                finished = true;
                break;
            }
        }
    }

    m_coordinator.unsubscribeGraphEvents(graphId, subId);
    spdlog::info("WatchGraphEvents: ended stream for graph={} sub={}", graphId, subId);
    return grpc::Status::OK;
}

grpc::Status RpsServiceImpl::RestartGraphSlice(grpc::ServerContext* /*context*/,
                                                const rps::v1::RestartGraphSliceRequest* request,
                                                rps::v1::RestartGraphSliceResponse* response) {
    try {
        auto res = m_coordinator.restartSlice(request->graph_id(), request->slice_id());
        response->set_success(true);
        response->set_new_pid(res.newPid);
        response->set_restored_plugin_states(res.restoredPluginStates);
        return grpc::Status::OK;
    } catch (const std::exception& e) {
        response->set_success(false);
        response->set_error(e.what());
        return grpc::Status::OK;
    }
}

} // namespace rps::server

