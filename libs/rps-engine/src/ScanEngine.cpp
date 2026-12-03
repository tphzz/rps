#include <rps/engine/ScanEngine.hpp>
#include <rps/engine/db/DatabaseManager.hpp>
#include <rps/core/AppPaths.hpp>
#include <rps/core/PluginDiscovery.hpp>
#include <rps/core/FormatTraits.hpp>
#include <boost/filesystem.hpp>
#include <boost/dll/runtime_symbol_info.hpp>
#include <iostream>
#include <set>
#include <algorithm>
#include <cctype>
#include <chrono>

namespace rps::engine {

ScanEngine::ScanEngine() {}

bool ScanEngine::isScanning() const {
    return m_scanning.load();
}

std::vector<std::string> ScanEngine::availableFormats() const {
    rps::core::FormatRegistry reg;
    std::vector<std::string> names;
    for (const auto& t : reg.getAllTraits()) {
        names.push_back(t->getName());
    }
    return names;
}

ScanSummary ScanEngine::runScan(const ScanConfig& config, ScanObserver* observer) {
    namespace fs = boost::filesystem;

    // Prevent concurrent scans
    bool expected = false;
    if (!m_scanning.compare_exchange_strong(expected, true)) {
        return {}; // Already scanning
    }

    // RAII guard to reset m_scanning on exit
    struct ScanGuard {
        std::atomic<bool>& flag;
        ~ScanGuard() { flag.store(false); }
    } guard{m_scanning};

    ScanSummary summary;
    auto startTime = std::chrono::steady_clock::now();

    // --- Parse formats ---
    rps::core::FormatRegistry formatRegistry;
    auto formatsToScan = formatRegistry.parseFormats(config.formats);
    if (formatsToScan.empty()) {
        std::cerr << "No valid formats specified to scan.\n";
        return summary;
    }

    const bool isLatencyProbeMode =
        (config.mode == "scan-latencies" || config.mode == "scan-latencies-all");

    // --- Resolve scanner binary ---
    auto resolveScannerBin = [&]() -> fs::path {
        fs::path scannerPath(config.scannerBin);
        if (!scannerPath.is_absolute()) {
            fs::path exeDir = boost::dll::program_location().parent_path();
            std::vector<fs::path> candidates = {
                fs::current_path() / scannerPath,
                exeDir / scannerPath
            };

            bool found = false;
            for (auto& c : candidates) {
                if (fs::exists(c) && fs::is_regular_file(c)) {
                    scannerPath = fs::canonical(c);
                    found = true;
                    break;
                }
            }

            if (!found) {
                throw std::runtime_error("Cannot find scanner binary: " + config.scannerBin);
            }
        }
        return scannerPath;
    };

    // --- Special mode: probe default 48 kHz latency on already-scanned plugins ---
    if (isLatencyProbeMode) {
        fs::path scannerPath = resolveScannerBin();
        const auto resolvedDbPath = rps::core::resolveDatabasePath(config.dbPath);
        db::DatabaseManager db(resolvedDbPath);
        db.initializeSchema();

        std::vector<std::string> probeFormats;
        for (const auto* traits : formatsToScan) {
            const std::string name = traits->getName();
            if (name == "vst3" || name == "clap" || name == "au") {
                probeFormats.push_back(name);
            }
        }

        std::vector<db::DatabaseManager::LatencyProbeTarget> targets;
        if (!config.singlePlugin.empty()) {
            fs::path p(config.singlePlugin);
            if (fs::exists(p)) {
                std::string fmt;
                for (const auto* traits : formatsToScan) {
                    if (traits->isPluginPath(p)) {
                        fmt = traits->getName();
                        break;
                    }
                }
                if (fmt == "vst3" || fmt == "clap" || fmt == "au") {
                    targets.push_back({ p.string(), fmt, "", p.stem().string(), -1 });
                }
            }
        } else if (!probeFormats.empty()) {
            const bool onlyUnknown = (config.mode == "scan-latencies");
            targets = db.loadPluginsForLatencyProbe(probeFormats, onlyUnknown);
        }

        // Filter out missing files & apply optional filename/plugin-name filter / limit
        auto containsIcase = [](const std::string& haystack, const std::string& needle) {
            auto it = std::search(
                haystack.begin(), haystack.end(),
                needle.begin(), needle.end(),
                [](char ch1, char ch2) {
                    return std::tolower(static_cast<unsigned char>(ch1)) ==
                           std::tolower(static_cast<unsigned char>(ch2));
                }
            );
            return it != haystack.end();
        };
        std::vector<db::DatabaseManager::LatencyProbeTarget> filtered;
        filtered.reserve(targets.size());
        for (auto& t : targets) {
            fs::path p(t.path);
            boost::system::error_code ec;
            if (!fs::exists(p, ec)) continue;
            if (!config.filter.empty()) {
                std::string filename = p.filename().string();
                if (!containsIcase(filename, config.filter) && !containsIcase(t.name, config.filter)) {
                    continue;
                }
            }
            filtered.push_back(std::move(t));
            if (config.limit > 0 && filtered.size() >= config.limit) break;
        }

        if (filtered.empty()) {
            auto endTime = std::chrono::steady_clock::now();
            summary.totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count();
            if (observer) {
                observer->onScanStarted(0, config.jobs);
                observer->onScanCompleted(0, 0, 0, 0, 0, summary.totalMs, {});
            }
            return summary;
        }

        std::string nativeArch;
#if defined(__APPLE__) && defined(__aarch64__)
        nativeArch = "arm64";
#elif defined(__APPLE__) && defined(__x86_64__)
        nativeArch = "x86_64";
#elif defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
        nativeArch = "arm64";
#else
        nativeArch = "x86_64";
#endif
#elif defined(__aarch64__)
        nativeArch = "arm64";
#else
        nativeArch = "x86_64";
#endif

        const size_t totalPlugins = filtered.size();
        std::vector<ScanJob> jobs;
        jobs.reserve(totalPlugins);
        for (size_t i = 0; i < totalPlugins; ++i) {
            jobs.push_back({
                fs::path(filtered[i].path),
                scannerPath.string(),
                config.timeoutMs,
                config.verbose,
                i,
                totalPlugins,
                std::min<size_t>(config.retries, 1),
                0,
                filtered[i].format,
                nativeArch,
                true,               // probeLatency
                48000,              // latencySampleRate
                filtered[i].uid,    // pluginUid
                filtered[i].name    // displayName
            });
        }

        if (observer) {
            observer->onScanStarted(totalPlugins, config.jobs);
        }
        {
            std::lock_guard<std::mutex> lock(m_poolMutex);
            m_pool = std::make_unique<ProcessPool>(config.jobs, &db, observer);
        }
        m_pool->runJobs(jobs);

        auto endTime = std::chrono::steady_clock::now();
        summary.totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count();
        auto s = m_pool->stats();
        summary.success = s.success;
        summary.fail = s.fail;
        summary.crash = s.crash;
        summary.timeout = s.timeout;
        summary.skipped += s.skipped;
        summary.failures = m_pool->failures();

        if (observer) {
            observer->onScanCompleted(s.success, s.fail, s.crash, s.timeout, s.skipped,
                                       summary.totalMs, summary.failures);
        }
        {
            std::lock_guard<std::mutex> lock(m_poolMutex);
            m_pool.reset();
        }
        return summary;
    }

    // --- Discover plugins ---
    std::vector<fs::path> pluginsToScan;

    if (!config.scanDirs.empty()) {
        auto found = rps::core::PluginDiscovery::findPlugins(config.scanDirs, formatsToScan);
        pluginsToScan.insert(pluginsToScan.end(), found.begin(), found.end());
    }

    if (!config.singlePlugin.empty()) {
        fs::path p(config.singlePlugin);
        if (p.string() == "CRASH_ME" || p.string() == "HANG_ME" || fs::exists(p)) {
            pluginsToScan.push_back(p);
        } else {
            std::cerr << "Warning: Single scan file does not exist: " << p << "\n";
        }
    }

    // If neither scan dirs nor single plugin, use OS default directories
    if (pluginsToScan.empty() && config.scanDirs.empty() && config.singlePlugin.empty()) {
        std::vector<std::string> dirStrings;
        for (const auto* traits : formatsToScan) {
            auto defaultDirs = traits->getDefaultPaths();
            for (const auto& d : defaultDirs) {
                auto dStr = d.string();
                if (std::find(dirStrings.begin(), dirStrings.end(), dStr) == dirStrings.end()) {
                    dirStrings.push_back(dStr);
                }
            }
        }

        if (!dirStrings.empty()) {
            auto found = rps::core::PluginDiscovery::findPlugins(dirStrings, formatsToScan);
            pluginsToScan.insert(pluginsToScan.end(), found.begin(), found.end());
        }
    }

    if (pluginsToScan.empty()) {
        std::cerr << "No plugins found to scan.\n";
        return summary;
    }

    // --- Apply filter ---
    if (!config.filter.empty()) {
        std::vector<fs::path> filtered;
        for (const auto& p : pluginsToScan) {
            std::string filename = p.filename().string();
            auto it = std::search(
                filename.begin(), filename.end(),
                config.filter.begin(), config.filter.end(),
                [](char ch1, char ch2) { return std::tolower(ch1) == std::tolower(ch2); }
            );
            if (it != filename.end()) {
                filtered.push_back(p);
            }
        }
        pluginsToScan = std::move(filtered);
    }

    // --- Apply limit ---
    if (config.limit > 0 && pluginsToScan.size() > config.limit) {
        pluginsToScan.resize(config.limit);
    }

    // --- Resolve scanner binary ---
    fs::path scannerPath = resolveScannerBin();

    // --- Database setup ---
    const auto resolvedDbPath = rps::core::resolveDatabasePath(config.dbPath);
    db::DatabaseManager db(resolvedDbPath);
    db.initializeSchema();

    // --- Collect format names ---
    std::vector<std::string> formatNames;
    for (const auto* traits : formatsToScan) {
        formatNames.push_back(traits->getName());
    }

    // --- Scan mode logic ---
    bool singleScan = !config.singlePlugin.empty();

    if (singleScan) {
        // No DB clearing, no stale pruning, no cache comparison — always scan.
    } else if (config.mode == "full") {
        db.clearPluginsByFormats(formatNames);
    } else {
        // Incremental mode
        std::set<std::string> discoveredPaths;
        for (const auto& p : pluginsToScan) {
            discoveredPaths.insert(p.string());
        }

        size_t staleRemoved = db.removeStaleEntries(discoveredPaths, formatNames);
        (void)staleRemoved;

        auto cache = db.loadPluginCache(formatNames);
        auto skippedCache = db.loadSkippedCache(formatNames);
        auto blockedCache = db.loadBlockedCache(formatNames);
        std::vector<fs::path> filtered;

        for (const auto& p : pluginsToScan) {
            std::string pathStr = p.string();
            std::string currentMtime = db::DatabaseManager::getFileMtime(p);

            // Check if previously blocked and file unchanged
            auto blockIt = blockedCache.find(pathStr);
            if (blockIt != blockedCache.end()) {
                if (currentMtime == blockIt->second) {
                    summary.skippedBlocked++;
                    continue;
                }
            }

            // Check if previously skipped and file unchanged
            auto skipIt = skippedCache.find(pathStr);
            if (skipIt != skippedCache.end()) {
                if (currentMtime == skipIt->second) {
                    summary.skippedUnchanged++;
                    continue;
                }
            }

            auto it = cache.find(pathStr);
            if (it == cache.end()) {
                filtered.push_back(p);
                continue;
            }

            const auto& entry = it->second;
            if (currentMtime != entry.fileMtime) {
                filtered.push_back(p);
                continue;
            }

            summary.skippedUnchanged++;
        }

        pluginsToScan = std::move(filtered);

        if (pluginsToScan.empty()) {
            auto endTime = std::chrono::steady_clock::now();
            summary.totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count();
            if (observer) {
                observer->onScanStarted(0, config.jobs);
                observer->onScanCompleted(0, 0, 0, 0, 0, summary.totalMs, {});
            }
            return summary;
        }
    }

    // --- Build job list ---
    size_t totalPlugins = pluginsToScan.size();
    std::vector<ScanJob> jobs;
    std::string nativeArch;
#if defined(__APPLE__) && defined(__aarch64__)
    nativeArch = "arm64";
#elif defined(__APPLE__) && defined(__x86_64__)
    nativeArch = "x86_64";
#elif defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    nativeArch = "arm64";
#else
    nativeArch = "x86_64";
#endif
#elif defined(__aarch64__)
    nativeArch = "arm64";
#else
    nativeArch = "x86_64";
#endif

    for (size_t i = 0; i < pluginsToScan.size(); ++i) {
        std::string fmt;
        for (const auto* traits : formatsToScan) {
            if (traits->isPluginPath(pluginsToScan[i])) {
                fmt = traits->getName();
                break;
            }
        }
        jobs.push_back({ pluginsToScan[i], scannerPath.string(), config.timeoutMs, config.verbose,
                          i, totalPlugins, config.retries, 0, fmt, nativeArch });
    }

    // --- Notify observer ---
    if (observer) {
        observer->onScanStarted(totalPlugins, config.jobs);
    }

    // --- Run ---
    {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        m_pool = std::make_unique<ProcessPool>(config.jobs, &db, observer);
    }
    
    m_pool->runJobs(jobs);

    auto endTime = std::chrono::steady_clock::now();
    summary.totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count();

    auto s = m_pool->stats();
    summary.success = s.success;
    summary.fail = s.fail;
    summary.crash = s.crash;
    summary.timeout = s.timeout;
    summary.skipped += s.skipped;
    summary.failures = m_pool->failures();

    if (observer) {
        observer->onScanCompleted(s.success, s.fail, s.crash, s.timeout, s.skipped,
                                   summary.totalMs, summary.failures);
    }

    {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        m_pool.reset();
    }

    return summary;
}

void ScanEngine::stop() {
    std::lock_guard<std::mutex> lock(m_poolMutex);
    if (m_pool) {
        m_pool->stop();
    }
}

} // namespace rps::engine
