#include <rps/coordinator/GraphWorkerMain.hpp>
#include <rps/coordinator/GraphSerializer.hpp>
#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/coordinator/AudioBuffer.hpp>
#include <rps/coordinator/ChannelFormat.hpp>
#include <rps/coordinator/LatencyCalculator.hpp>
#include <rps/audio/SharedAudioRing.hpp>
#include <rps/core/CpuTopology.hpp>
#include <rps/core/LoggingInit.hpp>

#include <fstream>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100)
#pragma warning(disable: 4244)
#endif
#include <boost/program_options.hpp>
#include <boost/filesystem.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <iostream>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#include <csignal>
#endif

namespace po = boost::program_options;

namespace rps::coordinator {

static std::atomic<bool> g_shutdown{false};

#ifndef _WIN32
static void signalHandler(int) {
    g_shutdown.store(true, std::memory_order_relaxed);
}
#endif

#ifdef _WIN32
/// Thread-local storage for exception info copied during SEH filter phase.
struct CapturedExceptionInfo {
    DWORD code = 0;
    ULONG_PTR instruction = 0;
    ULONG_PTR accessType = 0; // 0=read, 1=write (for ACCESS_VIOLATION)
    ULONG_PTR faultAddress = 0;
    DWORD numParams = 0;
};
static thread_local CapturedExceptionInfo s_capturedEx;

/// SEH filter that copies exception data during filter phase (before unwinding).
static LONG captureExceptionFilter(EXCEPTION_POINTERS* ep) {
    auto* rec = ep->ExceptionRecord;
    s_capturedEx.code = rec->ExceptionCode;
    s_capturedEx.instruction = reinterpret_cast<ULONG_PTR>(rec->ExceptionAddress);
    s_capturedEx.numParams = rec->NumberParameters;
    if (rec->NumberParameters >= 1) s_capturedEx.accessType = rec->ExceptionInformation[0];
    if (rec->NumberParameters >= 2) s_capturedEx.faultAddress = rec->ExceptionInformation[1];
    return EXCEPTION_EXECUTE_HANDLER;
}

/// Format a captured SEH exception into a human-readable string.
static std::string formatSehException() {
    if (s_capturedEx.code == 0xC0000005 && s_capturedEx.numParams >= 2) {
        return fmt::format("ACCESS_VIOLATION: {} at 0x{:016X}, instruction at 0x{:016X}",
                           s_capturedEx.accessType == 0 ? "READ" : "WRITE",
                           s_capturedEx.faultAddress,
                           s_capturedEx.instruction);
    }
    return fmt::format("SEH exception 0x{:08X} at instruction 0x{:016X}",
                       s_capturedEx.code, s_capturedEx.instruction);
}

/// Generic SEH-protected call. Callback + context pattern ensures ZERO C++
/// objects in this function body (MSVC C2712).
typedef void (*SehCallback)(void*);
static bool sehProtectedCall(SehCallback fn, void* ctx) {
    __try {
        fn(ctx);
        return true;
    } __except(captureExceptionFilter(GetExceptionInformation())) {
        return false;
    }
}
#endif

/// Print to both stderr (visible to user) and spdlog (log file).
template <typename... Args>
static void report(spdlog::level::level_enum level, fmt::format_string<Args...> fmt, Args&&... args) {
    auto msg = fmt::format(fmt, std::forward<Args>(args)...);
    spdlog::log(level, "{}", msg);

    const char* prefix = "";
    if (level == spdlog::level::err) prefix = "[ERROR] ";
    else if (level == spdlog::level::warn) prefix = "[WARN]  ";
    else if (level == spdlog::level::info) prefix = "[graph] ";
    std::cerr << prefix << msg << "\n";
}

/// Safely release all plugin hosts, catching SEH crashes per-plugin.
static void safeReleasePlugins(
    std::unordered_map<std::string, std::unique_ptr<rps::gui::IPluginGuiHost>>& hosts) {
    for (auto it = hosts.begin(); it != hosts.end(); ) {
        auto nodeId = it->first;
#ifdef _WIN32
        auto* rawHost = it->second.get();
        bool ok = sehProtectedCall([](void* p) {
            static_cast<rps::gui::IPluginGuiHost*>(p)->teardownAudioProcessing();
        }, rawHost);
        if (ok) {
            it->second.reset();
        } else {
            report(spdlog::level::warn, "Plugin '{}' crashed during teardown: {}", 
                   nodeId, formatSehException());
            (void)it->second.release();
        }
#else
        it->second->teardownAudioProcessing();
        it->second.reset();
#endif
        it = hosts.erase(it);
    }
}

int GraphWorkerMain::run(int argc, char* argv[], HostFactory factory) {
    // Parse command-line arguments
    po::options_description desc("Plugin Graph Host Worker");
    desc.add_options()
        ("graph", po::value<std::string>(), "Graph definition (JSON string)")
        ("graph-file", po::value<std::string>(), "Path to graph definition JSON file")
        ("audio-shm", po::value<std::string>(), "Shared memory segment name for main audio I/O")
        ("slice-id", po::value<std::string>(), "Optional slice identifier for per-slice logging")
        ("validate-only", "Load graph and plugins, report status, then exit (no audio processing)")
        ("help,h", "Show help");

    po::variables_map vm;
    try {
        po::store(po::parse_command_line(argc, argv, desc), vm);
        po::notify(vm);
    } catch (const std::exception& e) {
        std::cerr << "Error parsing arguments: " << e.what() << "\n";
        return 1;
    }

    if (vm.count("help")) {
        std::cout << desc << "\n";
        return 0;
    }

    const bool validateOnly = vm.count("validate-only") > 0;

    // Set up logging — honor RPS_PLUGINHOST_GRAPH_LOGGING if set, else RPS_PLUGINHOST_LOGGING
    std::string logFilename = "rps-pluginhost.graph.log";
    if (vm.count("slice-id")) {
        std::string sid = vm["slice-id"].as<std::string>();
        for (char& ch : sid) {
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '-') {
                ch = '_';
            }
        }
        if (!sid.empty()) {
            logFilename = "rps-pluginhost.graph." + sid + ".log";
        }
    }
    const char* logPrefix = std::getenv("RPS_PLUGINHOST_GRAPH_LOGGING")
        ? "PLUGINHOST_GRAPH" : "PLUGINHOST";
    rps::core::initLogging(logPrefix, logFilename);
    if (spdlog::default_logger()->level() != spdlog::level::off) {
        spdlog::default_logger()->flush_on(spdlog::level::debug);
    }

    report(spdlog::level::info, "=== rps-pluginhost [graph mode] ===");

    // Load graph definition
    std::string graphJson;
    if (vm.count("graph")) {
        graphJson = vm["graph"].as<std::string>();
        report(spdlog::level::info, "Graph source: inline JSON ({} bytes)", graphJson.size());
    } else if (vm.count("graph-file")) {
        auto path = vm["graph-file"].as<std::string>();
        std::ifstream f(path);
        if (!f) {
            report(spdlog::level::err, "Cannot open graph file: {}", path);
            return 1;
        }
        graphJson.assign(std::istreambuf_iterator<char>(f),
                         std::istreambuf_iterator<char>());
        report(spdlog::level::info, "Graph source: {} ({} bytes)", path, graphJson.size());
    } else {
        report(spdlog::level::err, "No graph definition provided (use --graph or --graph-file)");
        return 1;
    }

    // Parse graph
    Graph graph;
    try {
        graph = GraphSerializer::fromJson(graphJson);
        report(spdlog::level::info, "Graph parsed: {} nodes, {} edges",
               graph.nodeCount(), graph.edges().size());
    } catch (const std::exception& e) {
        report(spdlog::level::err, "Failed to parse graph JSON: {}", e.what());
        return 1;
    }

    // Validate
    auto validation = graph.validate();
    if (!validation.valid) {
        report(spdlog::level::err, "Graph validation FAILED:");
        for (const auto& err : validation.errors) {
            report(spdlog::level::err, "  - {}", err.message);
        }
        return 1;
    }
    report(spdlog::level::info, "Graph validation: OK");

    // Print graph summary
    report(spdlog::level::info, "Audio config: {}Hz, blockSize={}", 
           graph.config().sampleRate, graph.config().blockSize);
    for (const auto& [id, node] : graph.nodes()) {
        std::string typeStr(nodeTypeToString(node.type));
        if (node.type == NodeType::Plugin && node.pluginConfig) {
            report(spdlog::level::info, "  Node '{}': {} ({})", id, typeStr,
                   node.pluginConfig->pluginPath);
        } else {
            report(spdlog::level::info, "  Node '{}': {}", id, typeStr);
        }
    }
    for (const auto& edge : graph.edges()) {
        report(spdlog::level::info, "  Edge {}: {}:{} -> {}:{}", edge.id,
               edge.sourceNodeId, edge.sourcePort, edge.destNodeId, edge.destPort);
    }

    // Load plugins for each PluginNode
    std::unordered_map<std::string, std::unique_ptr<rps::gui::IPluginGuiHost>> pluginHosts;
    for (const auto& [nodeId, node] : graph.nodes()) {
        if (node.type != NodeType::Plugin) continue;
        if (!node.pluginConfig) {
            report(spdlog::level::err, "PluginNode '{}' has no plugin config", nodeId);
            return 1;
        }

        auto& cfg = *node.pluginConfig;
        report(spdlog::level::info, "Loading plugin for node '{}': {} ({})",
               nodeId, cfg.pluginPath, cfg.format);

        auto host = factory(cfg.format);
        if (!host) {
            report(spdlog::level::err, "No host available for format '{}'", cfg.format);
            return 1;
        }

        bool loadOk = true;
        try {
#ifdef _WIN32
            // Wrap plugin loading in SEH — plugins can crash during init
            struct LoadCtx { rps::gui::IPluginGuiHost* h; const char* path; };
            LoadCtx lctx{host.get(), cfg.pluginPath.c_str()};
            if (!sehProtectedCall([](void* p) {
                auto* c = static_cast<LoadCtx*>(p);
                c->h->loadPlugin(boost::filesystem::path(c->path));
            }, &lctx)) {
                report(spdlog::level::err, "  CRASH during loadPlugin: {}", formatSehException());
                loadOk = false;
            }
#else
            host->loadPlugin(boost::filesystem::path(cfg.pluginPath));
#endif
            if (!loadOk) {
                report(spdlog::level::err, "Plugin for node '{}' crashed during loading — skipping", nodeId);
                continue;
            }

            report(spdlog::level::info, "  Loaded: '{}'", host->getPluginName());

            // Set up audio processing for this plugin
            uint32_t channels = 2;
            if (!node.inputPorts.empty()) {
                channels = node.inputPorts[0].layout.effectiveChannelCount();
            }
            if (channels == 0) channels = 2;

#ifdef _WIN32
            std::optional<rps::gui::AudioBusLayout> layoutOpt;
            struct SetupCtx { rps::gui::IPluginGuiHost* h; uint32_t sr, bs, ch; std::optional<rps::gui::AudioBusLayout>* out; };
            SetupCtx sctx{host.get(), graph.config().sampleRate, graph.config().blockSize, channels, &layoutOpt};
            if (!sehProtectedCall([](void* p) {
                auto* c = static_cast<SetupCtx*>(p);
                *c->out = c->h->setupAudioProcessing(c->sr, c->bs, c->ch);
            }, &sctx)) {
                report(spdlog::level::err, "  CRASH during setupAudioProcessing: {}", formatSehException());
                loadOk = false;
            }
#else
            auto layoutOpt = host->setupAudioProcessing(
                graph.config().sampleRate,
                graph.config().blockSize,
                channels);
#endif
            if (!loadOk) {
                report(spdlog::level::err, "Plugin for node '{}' crashed during audio setup — skipping", nodeId);
                continue;
            }

            if (layoutOpt) {
                uint32_t pluginLatency = host->getLatencySamples();
                if (auto* mutableNode = graph.findNodeMut(nodeId)) {
                    mutableNode->latencySamples = pluginLatency;
                }
                report(spdlog::level::info, "  Audio: {} in -> {} out (latency: {} samples)",
                       layoutOpt->numInputChannels, layoutOpt->numOutputChannels, pluginLatency);
            } else {
                report(spdlog::level::warn, "  Plugin does not support audio processing");
            }

            pluginHosts[nodeId] = std::move(host);
        } catch (const std::exception& e) {
            report(spdlog::level::err, "Failed to load plugin for node '{}': {}", nodeId, e.what());
            return 1;
        }
    }

    // Compute and report latencies (now populated with actual plugin-reported values)
    auto latencies = LatencyCalculator::compute(graph);
    uint32_t maxOutputLatency = 0;
    for (const auto& [outputId, samples] : latencies) {
        maxOutputLatency = std::max(maxOutputLatency, samples);
        report(spdlog::level::info, "Output '{}' latency: {} samples ({:.1f} ms at {}Hz)",
               outputId, samples,
               static_cast<double>(samples) * 1000.0 / graph.config().sampleRate,
               graph.config().sampleRate);
    }

    // Pre-allocate per-node interleaved scratch buffers for plugin callbacks.
    // These are allocated once here and reused every audio block — zero allocations
    // in the hot path. (Phase 4: Real-Time Audio Path Hardening)
    struct PluginScratch {
        std::vector<float> interleavedIn;
        std::vector<float> interleavedOut;
    };
    std::unordered_map<std::string, PluginScratch> pluginScratch;
    for (const auto& [nodeId, host] : pluginHosts) {
        const auto* node = graph.findNode(nodeId);
        if (!node) continue;
        uint32_t inCh = 2, outCh = 2;
        if (!node->inputPorts.empty())
            inCh = node->inputPorts[0].layout.effectiveChannelCount();
        if (!node->outputPorts.empty())
            outCh = node->outputPorts[0].layout.effectiveChannelCount();
        if (inCh == 0) inCh = 2;
        if (outCh == 0) outCh = 2;
        uint32_t bs = graph.config().blockSize;
        pluginScratch[nodeId] = {
            std::vector<float>(inCh * bs),
            std::vector<float>(outCh * bs)
        };
    }

    // Set up the graph executor with plugin callbacks
    GraphExecutor executor;
    executor.prepare(graph, [&pluginHosts, &pluginScratch](
        const std::string& nodeId,
        const AudioBuffer& input,
        AudioBuffer& output) -> bool {

        auto it = pluginHosts.find(nodeId);
        if (it == pluginHosts.end()) return false;

        auto& host = it->second;
        uint32_t inCh = input.numChannels();
        uint32_t outCh = output.numChannels();
        uint32_t bs = input.blockSize();

        // Use pre-allocated scratch buffers (no allocation in hot path)
        auto scratchIt = pluginScratch.find(nodeId);
        if (scratchIt == pluginScratch.end()) return false;
        auto& scratch = scratchIt->second;
        if (scratch.interleavedIn.size() < static_cast<size_t>(inCh) * bs ||
            scratch.interleavedOut.size() < static_cast<size_t>(outCh) * bs) {
            return false;
        }
        input.interleaveTo(scratch.interleavedIn.data());
        std::fill(scratch.interleavedOut.begin(), scratch.interleavedOut.end(), 0.0f);

        // Process through the plugin (with SEH protection)
        bool processOk = false;
#ifdef _WIN32
        struct ProcCtx {
            rps::gui::IPluginGuiHost* h;
            const float* in;
            float* out;
            uint32_t ic;
            uint32_t oc;
            uint32_t bs;
            bool ok;
        };
        ProcCtx pctx{host.get(), scratch.interleavedIn.data(), scratch.interleavedOut.data(), inCh, outCh, bs, false};
        if (!sehProtectedCall([](void* p) {
            auto* c = static_cast<ProcCtx*>(p);
            c->ok = c->h->processAudioBlock(c->in, c->out, c->ic, c->oc, c->bs);
        }, &pctx)) {
            spdlog::error("Plugin '{}' CRASH during process: {}", nodeId, formatSehException());
            return false;
        }
        processOk = pctx.ok;
#else
        processOk = host->processAudioBlock(scratch.interleavedIn.data(), scratch.interleavedOut.data(),
                                            inCh, outCh, bs);
#endif
        if (!processOk) return false; // Fallback to passthrough

        // Convert back to deinterleaved
        output.deinterleaveFrom(scratch.interleavedOut.data(), outCh, bs);
        return true;
    });

    report(spdlog::level::info, "Graph executor ready (processing order: {} nodes)",
           executor.processingOrder().size());
    for (const auto& id : executor.processingOrder()) {
        spdlog::info("  -> {}", id);
    }

    // --- Validate-only mode: report success and exit ---
    if (validateOnly) {
        report(spdlog::level::info, "");
        report(spdlog::level::info, "=== VALIDATE-ONLY: All checks passed, {} plugin(s) loaded ===",
               pluginHosts.size());
        safeReleasePlugins(pluginHosts);
        return 0;
    }

    // --- Audio processing ---

    // Set up signal handling for graceful shutdown
#ifndef _WIN32
    signal(SIGINT, signalHandler);
    signal(SIGTERM, signalHandler);
#else
    SetConsoleCtrlHandler([](DWORD) -> BOOL {
        g_shutdown.store(true, std::memory_order_relaxed);
        return TRUE;
    }, TRUE);
#endif

    // Discover audio I/O and inter-slice bridge endpoints from the graph
    // (falling back to --audio-shm for Input/Output nodes without explicit shmName)
    const std::string fallbackShm = vm.count("audio-shm")
        ? vm["audio-shm"].as<std::string>()
        : std::string{};

    struct InputEndpoint {
        std::string nodeId;
        std::string shmName;
        rps::audio::SharedAudioRing* ring = nullptr;
        uint32_t nodeChannels = 2;
        uint32_t ringChannels = 2;
        std::vector<float> interleaved;
        AudioBuffer* buffer = nullptr;
    };
    struct OutputEndpoint {
        std::string nodeId;
        std::string shmName;
        rps::audio::SharedAudioRing* ring = nullptr;
        bool useOutputRing = true; // true = OutputNode (outputRing), false = SendNode (bridge inputRing)
        uint32_t nodeChannels = 2;
        uint32_t ringChannels = 2;
        std::vector<float> interleaved;
        AudioBuffer* buffer = nullptr;
    };

    std::vector<std::string> sortedNodeIds;
    sortedNodeIds.reserve(graph.nodeCount());
    for (const auto& [id, _] : graph.nodes()) {
        sortedNodeIds.push_back(id);
    }
    std::sort(sortedNodeIds.begin(), sortedNodeIds.end());

    std::vector<InputEndpoint> inputEndpoints;
    std::vector<OutputEndpoint> outputEndpoints;

    for (const auto& id : sortedNodeIds) {
        const auto* node = graph.findNode(id);
        if (!node) continue;

        switch (node->type) {
            case NodeType::Input: {
                std::string shm = (node->inputConfig && !node->inputConfig->shmName.empty())
                    ? node->inputConfig->shmName : fallbackShm;
                if (!shm.empty()) {
                    uint32_t ch = 2;
                    if (!node->outputPorts.empty()) {
                        uint32_t ec = node->outputPorts[0].layout.effectiveChannelCount();
                        if (ec > 0) ch = ec;
                    }
                    inputEndpoints.push_back({id, std::move(shm), nullptr, ch, ch, {}, nullptr});
                }
                break;
            }
            case NodeType::Receive: {
                std::string shm = node->receiveConfig ? node->receiveConfig->shmName : std::string{};
                if (shm.empty()) {
                    report(spdlog::level::err, "ReceiveNode '{}' has no shared memory bridge name", id);
                    safeReleasePlugins(pluginHosts);
                    return 1;
                }
                uint32_t ch = 2;
                if (!node->outputPorts.empty()) {
                    uint32_t ec = node->outputPorts[0].layout.effectiveChannelCount();
                    if (ec > 0) ch = ec;
                }
                inputEndpoints.push_back({id, std::move(shm), nullptr, ch, ch, {}, nullptr});
                break;
            }
            case NodeType::SidechainInput: {
                std::string shm = node->sidechainInputConfig
                    ? node->sidechainInputConfig->shmName : std::string{};
                if (!shm.empty()) {
                    uint32_t ch = 2;
                    if (!node->outputPorts.empty()) {
                        uint32_t ec = node->outputPorts[0].layout.effectiveChannelCount();
                        if (ec > 0) ch = ec;
                    }
                    inputEndpoints.push_back({id, std::move(shm), nullptr, ch, ch, {}, nullptr});
                }
                break;
            }
            case NodeType::Output: {
                std::string shm = (node->outputConfig && !node->outputConfig->shmName.empty())
                    ? node->outputConfig->shmName : fallbackShm;
                if (!shm.empty()) {
                    uint32_t ch = 2;
                    if (!node->inputPorts.empty()) {
                        uint32_t ec = node->inputPorts[0].layout.effectiveChannelCount();
                        if (ec > 0) ch = ec;
                    }
                    outputEndpoints.push_back({id, std::move(shm), nullptr, true, ch, ch, {}, nullptr});
                }
                break;
            }
            case NodeType::Send: {
                std::string shm = node->sendConfig ? node->sendConfig->shmName : std::string{};
                if (shm.empty()) {
                    report(spdlog::level::err, "SendNode '{}' has no shared memory bridge name", id);
                    safeReleasePlugins(pluginHosts);
                    return 1;
                }
                uint32_t ch = 2;
                if (!node->inputPorts.empty()) {
                    uint32_t ec = node->inputPorts[0].layout.effectiveChannelCount();
                    if (ec > 0) ch = ec;
                }
                outputEndpoints.push_back({id, std::move(shm), nullptr, false, ch, ch, {}, nullptr});
                break;
            }
            default:
                break;
        }
    }

    // Open each unique SharedAudioRing once
    std::unordered_map<std::string, std::unique_ptr<rps::audio::SharedAudioRing>> rings;
    auto openRing = [&](const std::string& shmName) -> rps::audio::SharedAudioRing* {
        auto it = rings.find(shmName);
        if (it != rings.end()) return it->second.get();

        report(spdlog::level::info, "Opening audio shared memory: {}", shmName);
        auto ring = rps::audio::SharedAudioRing::open(shmName);
        if (ring->header().blockSize != graph.config().blockSize) {
            throw std::runtime_error(fmt::format(
                "SharedAudioRing '{}' blockSize ({}) does not match graph blockSize ({})",
                shmName, ring->header().blockSize, graph.config().blockSize));
        }
        auto* raw = ring.get();
        rings.emplace(shmName, std::move(ring));
        return raw;
    };

    try {
        for (auto& ep : inputEndpoints) {
            ep.ring = openRing(ep.shmName);
            ep.ringChannels = ep.ring->header().numChannels;
        }
        for (auto& ep : outputEndpoints) {
            ep.ring = openRing(ep.shmName);
            ep.ringChannels = ep.ring->header().numChannels;
        }
    } catch (const std::exception& e) {
        report(spdlog::level::err, "Failed to open audio shared memory: {}", e.what());
        safeReleasePlugins(pluginHosts);
        return 1;
    }

    // Audio processing loop
    if (!inputEndpoints.empty() || !outputEndpoints.empty()) {
        if (inputEndpoints.empty()) {
            report(spdlog::level::err, "Graph slice has output/send endpoints but no input/receive endpoints");
            safeReleasePlugins(pluginHosts);
            return 1;
        }

        const uint32_t blockSize = graph.config().blockSize;

        // Publish computed max output latency into external Output ring headers
        for (auto& ep : outputEndpoints) {
            if (ep.useOutputRing && ep.ring) {
                ep.ring->headerMut().latencySamples = maxOutputLatency;
            }
        }

        report(spdlog::level::info,
               "Starting audio processing loop ({}Hz, bs={}, {} in-endpoints, {} out-endpoints, {} unique rings)",
               graph.config().sampleRate, blockSize,
               inputEndpoints.size(), outputEndpoints.size(), rings.size());
        for (const auto& ep : inputEndpoints) {
            report(spdlog::level::info, "  IN  '{}' <- shm '{}' ({}ch ring -> {}ch node)",
                   ep.nodeId, ep.shmName, ep.ringChannels, ep.nodeChannels);
        }
        for (const auto& ep : outputEndpoints) {
            report(spdlog::level::info, "  OUT '{}' -> shm '{}' [{}] ({}ch node -> {}ch ring)",
                   ep.nodeId, ep.shmName, ep.useOutputRing ? "output" : "bridge",
                   ep.nodeChannels, ep.ringChannels);
        }

        // Pin audio thread to P-cores and set real-time priority (Phase 6)
        {
            auto topo = rps::core::discoverTopology();
            report(spdlog::level::info, "CPU topology: {}", rps::core::topologySummary(topo));
            if (topo.isHybrid) {
                if (rps::core::pinThreadToPerformanceCores(topo)) {
                    report(spdlog::level::info, "Audio thread pinned to {} P-cores", topo.pCoreCount);
                }
            }
            if (rps::core::setRealtimeThreadPriority()) {
                report(spdlog::level::info, "Audio thread set to real-time priority (MMCSS Pro Audio)");
            }
        }

        report(spdlog::level::info, "Processing... (Ctrl+C to stop)");

        // Pre-allocate all I/O buffers and maps ONCE (Phase 4: zero allocations in hot path)
        std::unordered_map<std::string, AudioBuffer> inputs;
        std::unordered_map<std::string, AudioBuffer> outputs;
        inputs.reserve(inputEndpoints.size());
        outputs.reserve(outputEndpoints.size());

        for (auto& ep : inputEndpoints) {
            ep.interleaved.assign(static_cast<size_t>(ep.ringChannels) * blockSize, 0.0f);
            inputs.emplace(ep.nodeId, AudioBuffer(ep.nodeChannels, blockSize));
        }
        for (auto& ep : outputEndpoints) {
            ep.interleaved.assign(static_cast<size_t>(ep.ringChannels) * blockSize, 0.0f);
            outputs.emplace(ep.nodeId, AudioBuffer(ep.nodeChannels, blockSize));
        }
        // Bind stable pointers after all insertions complete (safe against rehash)
        for (auto& ep : inputEndpoints) {
            ep.buffer = &inputs.at(ep.nodeId);
        }
        for (auto& ep : outputEndpoints) {
            ep.buffer = &outputs.at(ep.nodeId);
        }

        while (!g_shutdown.load(std::memory_order_relaxed)) {
            bool allInputsRead = true;
            for (auto& ep : inputEndpoints) {
                bool gotBlock = false;
                while (!g_shutdown.load(std::memory_order_relaxed)) {
                    if (ep.ring->readInputBlock(ep.interleaved.data())) {
                        gotBlock = true;
                        break;
                    }
                    ep.ring->waitForInput(std::chrono::milliseconds(10));
                }
                if (!gotBlock) {
                    allInputsRead = false;
                    break;
                }

                if (ep.nodeChannels == ep.ringChannels) {
                    ep.buffer->deinterleaveFrom(ep.interleaved.data(), ep.nodeChannels, blockSize);
                } else {
                    ep.buffer->clear();
                    const uint32_t copyCh = std::min(ep.nodeChannels, ep.ringChannels);
                    for (uint32_t s = 0; s < blockSize; ++s) {
                        for (uint32_t ch = 0; ch < copyCh; ++ch) {
                            ep.buffer->channel(ch)[s] = ep.interleaved[s * ep.ringChannels + ch];
                        }
                    }
                }
            }
            if (!allInputsRead) break;

            // Clear output buffers for reuse
            for (auto& ep : outputEndpoints) {
                ep.buffer->clear();
            }

            // Process the graph
            executor.processBlock(inputs, outputs);

            // Interleave and publish every output/bridge endpoint
            for (auto& ep : outputEndpoints) {
                if (ep.nodeChannels == ep.ringChannels) {
                    ep.buffer->interleaveTo(ep.interleaved.data());
                } else {
                    std::fill(ep.interleaved.begin(), ep.interleaved.end(), 0.0f);
                    const uint32_t copyCh = std::min(ep.nodeChannels, ep.ringChannels);
                    for (uint32_t s = 0; s < blockSize; ++s) {
                        for (uint32_t ch = 0; ch < copyCh; ++ch) {
                            ep.interleaved[s * ep.ringChannels + ch] = ep.buffer->channel(ch)[s];
                        }
                    }
                }

                while (!g_shutdown.load(std::memory_order_relaxed)) {
                    const bool written = ep.useOutputRing
                        ? ep.ring->writeOutputBlock(ep.interleaved.data())
                        : ep.ring->writeInputBlock(ep.interleaved.data());
                    if (written) break;
                    std::this_thread::yield();
                }
            }
        }

        report(spdlog::level::info, "Audio processing loop ended");
    } else {
        report(spdlog::level::warn, "No audio rings configured (no --audio-shm or node shmName). "
               "Use --validate-only to test without audio, or configure SHM rings for live processing.");
        report(spdlog::level::info, "Waiting for shutdown... (Ctrl+C to stop)");
        while (!g_shutdown.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    // Cleanup
    report(spdlog::level::info, "Graph worker shutting down...");
    safeReleasePlugins(pluginHosts);
    report(spdlog::level::info, "Graph worker exiting");

    return 0;
}

} // namespace rps::coordinator

