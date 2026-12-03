#include <rps/coordinator/GraphWorkerMain.hpp>
#include <rps/coordinator/GraphSerializer.hpp>
#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/coordinator/AudioBuffer.hpp>
#include <rps/coordinator/ChannelFormat.hpp>
#include <rps/coordinator/LatencyCalculator.hpp>
#include <rps/coordinator/PdcInserter.hpp>
#include <rps/audio/SharedAudioRing.hpp>
#include <rps/gui/SdlWindow.hpp>
#include <rps/ipc/StdioPipeConnection.hpp>
#include <rps/core/CpuTopology.hpp>
#include <rps/core/LoggingInit.hpp>

#include <host.pb.h>
#include <rps.pb.h>
#include <SDL3/SDL.h>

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
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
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

/// Fail-fast termination after logging an SEH hardware fault in third-party plugin code.
/// Continuing after an access violation risks running with corrupted process memory;
/// terminating immediately lets Coordinator isolate the fault and optionally restart a clean slice.
[[noreturn]] static void terminateOnFatalSeh() {
    if (auto logger = spdlog::default_logger()) {
        logger->flush();
    }
    std::cerr.flush();
    const UINT exitCode = (s_capturedEx.code != 0) ? static_cast<UINT>(s_capturedEx.code) : 1u;
    TerminateProcess(GetCurrentProcess(), exitCode);
    std::abort();
}
#endif

/// Print to both stderr (visible to user / ProcessSlice drainer) and spdlog (log file).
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

/// Safely release a single plugin host, catching SEH crashes on Windows.
static void safeReleaseOnePlugin(const std::string& nodeId,
                                 std::unique_ptr<rps::gui::IPluginGuiHost>& host) {
    if (!host) return;
#ifdef _WIN32
    auto* rawHost = host.get();
    bool ok = sehProtectedCall([](void* p) {
        static_cast<rps::gui::IPluginGuiHost*>(p)->teardownAudioProcessing();
    }, rawHost);
    if (ok) {
        host.reset();
    } else {
        report(spdlog::level::warn, "Plugin '{}' crashed during teardown: {}",
               nodeId, formatSehException());
        (void)host.release();
    }
#else
    (void)nodeId;
    host->teardownAudioProcessing();
    host.reset();
#endif
}

/// Safely release all plugin hosts, catching SEH crashes per-plugin.
static void safeReleasePlugins(
    std::unordered_map<std::string, std::unique_ptr<rps::gui::IPluginGuiHost>>& hosts) {
    for (auto it = hosts.begin(); it != hosts.end(); ) {
        safeReleaseOnePlugin(it->first, it->second);
        it = hosts.erase(it);
    }
}

namespace {

struct PluginScratch {
    std::vector<float> interleavedIn;
    std::vector<float> interleavedOut;
};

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
    uint32_t publishedLatency = 0;
};

/// Immutable prepared execution plan swapped atomically at audio block boundaries.
struct LiveAudioPlan {
    Graph graph;
    GraphExecutor executor;
    std::unordered_map<std::string, PluginScratch> pluginScratch;
    std::vector<InputEndpoint> inputEndpoints;
    std::vector<OutputEndpoint> outputEndpoints;
    std::unordered_map<std::string, AudioBuffer> inputs;
    std::unordered_map<std::string, AudioBuffer> outputs;
    uint32_t maxOutputLatency = 0;
    rps::host::SliceMetricsResult metricsSnapshot;
};

/// Load a single PluginNode's plugin binary and initialize audio processing.
std::unique_ptr<rps::gui::IPluginGuiHost> loadPluginForNode(
    const std::string& nodeId,
    const GraphNode& node,
    const Graph::Config& config,
    const HostFactory& factory,
    uint32_t& outLatencySamples) {

    outLatencySamples = 0;
    if (!node.pluginConfig) {
        throw std::runtime_error(fmt::format("PluginNode '{}' has no plugin config", nodeId));
    }

    const auto& cfg = *node.pluginConfig;
    report(spdlog::level::info, "Loading plugin for node '{}': {} ({}, uid='{}')",
           nodeId, cfg.pluginPath, cfg.format, cfg.pluginUid);

    auto host = factory(cfg.format);
    if (!host) {
        throw std::runtime_error(fmt::format("No host available for format '{}'", cfg.format));
    }

#ifdef _WIN32
    struct LoadCtx { rps::gui::IPluginGuiHost* h; const char* path; const char* uid; };
    LoadCtx lctx{host.get(), cfg.pluginPath.c_str(), cfg.pluginUid.c_str()};
    if (!sehProtectedCall([](void* p) {
        auto* c = static_cast<LoadCtx*>(p);
        c->h->loadPlugin(boost::filesystem::path(c->path), c->uid);
    }, &lctx)) {
        report(spdlog::level::err, "  CRASH during loadPlugin: {}", formatSehException());
        terminateOnFatalSeh();
    }
#else
    host->loadPlugin(boost::filesystem::path(cfg.pluginPath), cfg.pluginUid);
#endif

    report(spdlog::level::info, "  Loaded: '{}'", host->getPluginName());

    uint32_t channels = 2;
    if (!node.inputPorts.empty()) {
        channels = node.inputPorts[0].layout.effectiveChannelCount();
    }
    if (channels == 0) channels = 2;

#ifdef _WIN32
    std::optional<rps::gui::AudioBusLayout> layoutOpt;
    struct SetupCtx {
        rps::gui::IPluginGuiHost* h;
        uint32_t sr, bs, ch;
        std::optional<rps::gui::AudioBusLayout>* out;
    };
    SetupCtx sctx{host.get(), config.sampleRate, config.blockSize, channels, &layoutOpt};
    if (!sehProtectedCall([](void* p) {
        auto* c = static_cast<SetupCtx*>(p);
        *c->out = c->h->setupAudioProcessing(c->sr, c->bs, c->ch);
    }, &sctx)) {
        report(spdlog::level::err, "  CRASH during setupAudioProcessing: {}", formatSehException());
        terminateOnFatalSeh();
    }
#else
    auto layoutOpt = host->setupAudioProcessing(config.sampleRate, config.blockSize, channels);
#endif

    if (layoutOpt) {
        outLatencySamples = host->getLatencySamples();
        report(spdlog::level::info, "  Audio: {} in -> {} out (latency: {} samples)",
               layoutOpt->numInputChannels, layoutOpt->numOutputChannels, outLatencySamples);
    } else {
        report(spdlog::level::warn, "  Plugin does not support audio processing");
    }

    return host;
}

std::unordered_map<std::string, rps::gui::IPluginGuiHost*> makeHostPtrMap(
    const std::unordered_map<std::string, std::unique_ptr<rps::gui::IPluginGuiHost>>& owned) {
    std::unordered_map<std::string, rps::gui::IPluginGuiHost*> ptrs;
    ptrs.reserve(owned.size());
    for (const auto& [nid, h] : owned) {
        if (h) ptrs.emplace(nid, h.get());
    }
    return ptrs;
}

/// Build an immutable, pre-allocated LiveAudioPlan off the audio thread.
/// Reuses existing loaded plugins from @p pluginHosts and already-opened rings from @p rings.
/// Seeds ReceiveNodes with @p bridgeLatencies (cross-slice PDC), runs PdcInserter,
/// and publishes exact per-endpoint cumulative latencies to every Output and Send ring.
std::shared_ptr<LiveAudioPlan> buildAudioPlan(
    Graph graph,
    const std::string& fallbackShm,
    const std::unordered_map<std::string, rps::gui::IPluginGuiHost*>& pluginHosts,
    std::unordered_map<std::string, std::unique_ptr<rps::audio::SharedAudioRing>>& rings,
    const std::unordered_map<std::string, uint32_t>& bridgeLatencies) {

    auto plan = std::make_shared<LiveAudioPlan>();
    plan->graph = std::move(graph);

    // Strip any stale __pdc_* nodes defensively before recomputing PDC
    PdcInserter::stripPdcNodes(plan->graph);

    // Stamp live plugin latencies onto PluginNodes before PDC insertion
    for (const auto& [nodeId, host] : pluginHosts) {
        if (!host) continue;
        if (auto* mutableNode = plan->graph.findNodeMut(nodeId);
            mutableNode && mutableNode->type == NodeType::Plugin) {
            mutableNode->latencySamples = host->getLatencySamples();
        }
    }

    // Stamp upstream cross-slice latencies onto ReceiveNodes before PDC insertion
    for (const auto& [nodeId, lat] : bridgeLatencies) {
        if (auto* mutableNode = plan->graph.findNodeMut(nodeId);
            mutableNode && mutableNode->type == NodeType::Receive) {
            mutableNode->latencySamples = lat;
        }
    }

    // Insert PDC DelayNodes on shorter parallel branches AND align multi-output graphs
    auto pdcResult = PdcInserter::insert(plan->graph, /*alignOutputs=*/true);
    if (pdcResult.insertedCount > 0) {
        report(spdlog::level::info,
               "PDC inserted {} compensating DelayNode(s) (max output latency: {} samples)",
               pdcResult.insertedCount, pdcResult.maxOutputLatency);
    }

    // Compute and report cumulative latencies (covers both OutputNode and SendNode endpoints)
    auto latencies = LatencyCalculator::compute(plan->graph);
    uint32_t maxOutputLatency = 0;
    for (const auto& [outputId, samples] : latencies) {
        maxOutputLatency = std::max(maxOutputLatency, samples);
        report(spdlog::level::info, "Endpoint '{}' latency: {} samples ({:.1f} ms at {}Hz)",
               outputId, samples,
               static_cast<double>(samples) * 1000.0 / plan->graph.config().sampleRate,
               plan->graph.config().sampleRate);
    }
    plan->maxOutputLatency = maxOutputLatency;

    // Pre-allocate per-plugin interleaved scratch buffers
    const uint32_t bs = plan->graph.config().blockSize;
    for (const auto& [nodeId, node] : plan->graph.nodes()) {
        if (node.type != NodeType::Plugin) continue;
        if (!pluginHosts.contains(nodeId)) continue;
        uint32_t inCh = 2, outCh = 2;
        if (!node.inputPorts.empty())
            inCh = node.inputPorts[0].layout.effectiveChannelCount();
        if (!node.outputPorts.empty())
            outCh = node.outputPorts[0].layout.effectiveChannelCount();
        if (inCh == 0) inCh = 2;
        if (outCh == 0) outCh = 2;
        plan->pluginScratch[nodeId] = {
            std::vector<float>(static_cast<size_t>(inCh) * bs),
            std::vector<float>(static_cast<size_t>(outCh) * bs)
        };
    }

    // Prepare executor with raw pointer to plan->pluginScratch (valid for lifetime of plan)
    auto* scratchMap = &plan->pluginScratch;
    // Snapshot raw host pointers for nodes present in THIS plan so control-thread
    // map insertions during future hot-swaps never race with the RT audio thread!
    auto planHosts = std::make_shared<std::unordered_map<std::string, rps::gui::IPluginGuiHost*>>();
    for (const auto& [nodeId, _] : plan->pluginScratch) {
        auto it = pluginHosts.find(nodeId);
        if (it != pluginHosts.end() && it->second) {
            planHosts->emplace(nodeId, it->second);
        }
    }

    plan->executor.prepare(plan->graph, [planHosts, scratchMap](
        const std::string& nodeId,
        const AudioBuffer& input,
        AudioBuffer& output) -> bool {

        auto it = planHosts->find(nodeId);
        if (it == planHosts->end() || !it->second) return false;
        auto* host = it->second;

        uint32_t inCh = input.numChannels();
        uint32_t outCh = output.numChannels();
        uint32_t blockSize = input.blockSize();

        auto scratchIt = scratchMap->find(nodeId);
        if (scratchIt == scratchMap->end()) return false;
        auto& scratch = scratchIt->second;
        if (scratch.interleavedIn.size() < static_cast<size_t>(inCh) * blockSize ||
            scratch.interleavedOut.size() < static_cast<size_t>(outCh) * blockSize) {
            return false;
        }
        input.interleaveTo(scratch.interleavedIn.data());
        std::fill(scratch.interleavedOut.begin(), scratch.interleavedOut.end(), 0.0f);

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
        ProcCtx pctx{host, scratch.interleavedIn.data(), scratch.interleavedOut.data(),
                     inCh, outCh, blockSize, false};
        if (!sehProtectedCall([](void* p) {
            auto* c = static_cast<ProcCtx*>(p);
            c->ok = c->h->processAudioBlock(c->in, c->out, c->ic, c->oc, c->bs);
        }, &pctx)) {
            report(spdlog::level::err, "Plugin '{}' CRASH during process: {}", nodeId, formatSehException());
            terminateOnFatalSeh();
        }
        processOk = pctx.ok;
#else
        processOk = host->processAudioBlock(
            scratch.interleavedIn.data(), scratch.interleavedOut.data(),
            inCh, outCh, blockSize);
#endif
        if (!processOk) return false;

        output.deinterleaveFrom(scratch.interleavedOut.data(), outCh, blockSize);
        return true;
    });

    // Discover sorted audio endpoints
    std::vector<std::string> sortedNodeIds;
    sortedNodeIds.reserve(plan->graph.nodeCount());
    for (const auto& [id, _] : plan->graph.nodes()) {
        sortedNodeIds.push_back(id);
    }
    std::sort(sortedNodeIds.begin(), sortedNodeIds.end());

    for (const auto& id : sortedNodeIds) {
        const auto* node = plan->graph.findNode(id);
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
                    plan->inputEndpoints.push_back({id, std::move(shm), nullptr, ch, ch, {}, nullptr});
                }
                break;
            }
            case NodeType::Receive: {
                std::string shm = node->receiveConfig ? node->receiveConfig->shmName : std::string{};
                if (shm.empty()) {
                    throw std::runtime_error(
                        fmt::format("ReceiveNode '{}' has no shared memory bridge name", id));
                }
                uint32_t ch = 2;
                if (!node->outputPorts.empty()) {
                    uint32_t ec = node->outputPorts[0].layout.effectiveChannelCount();
                    if (ec > 0) ch = ec;
                }
                plan->inputEndpoints.push_back({id, std::move(shm), nullptr, ch, ch, {}, nullptr});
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
                    plan->inputEndpoints.push_back({id, std::move(shm), nullptr, ch, ch, {}, nullptr});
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
                    plan->outputEndpoints.push_back({id, std::move(shm), nullptr, true, ch, ch, {}, nullptr});
                }
                break;
            }
            case NodeType::Send: {
                std::string shm = node->sendConfig ? node->sendConfig->shmName : std::string{};
                if (shm.empty()) {
                    throw std::runtime_error(
                        fmt::format("SendNode '{}' has no shared memory bridge name", id));
                }
                uint32_t ch = 2;
                if (!node->inputPorts.empty()) {
                    uint32_t ec = node->inputPorts[0].layout.effectiveChannelCount();
                    if (ec > 0) ch = ec;
                }
                plan->outputEndpoints.push_back({id, std::move(shm), nullptr, false, ch, ch, {}, nullptr});
                break;
            }
            default:
                break;
        }
    }

    // Open each unique SharedAudioRing once (reusing existing open rings across live swaps)
    auto openRing = [&](const std::string& shmName) -> rps::audio::SharedAudioRing* {
        auto it = rings.find(shmName);
        if (it != rings.end()) return it->second.get();

        report(spdlog::level::info, "Opening audio shared memory: {}", shmName);
        auto ring = rps::audio::SharedAudioRing::open(shmName);
        if (ring->header().blockSize != bs) {
            throw std::runtime_error(fmt::format(
                "SharedAudioRing '{}' blockSize ({}) does not match graph blockSize ({})",
                shmName, ring->header().blockSize, bs));
        }
        auto* raw = ring.get();
        rings.emplace(shmName, std::move(ring));
        return raw;
    };

    for (auto& ep : plan->inputEndpoints) {
        ep.ring = openRing(ep.shmName);
        ep.ringChannels = ep.ring->header().numChannels;
    }
    for (auto& ep : plan->outputEndpoints) {
        ep.ring = openRing(ep.shmName);
        ep.ringChannels = ep.ring->header().numChannels;
        // Record exact cumulative latency for both OutputNodes and SendNode bridges;
        // published to SHM only once this plan is active on the RT audio thread.
        auto latIt = latencies.find(ep.nodeId);
        ep.publishedLatency = (latIt != latencies.end()) ? latIt->second : maxOutputLatency;
    }

    // Pre-allocate all I/O AudioBuffers & interleaved scratch buffers ONCE
    plan->inputs.reserve(plan->inputEndpoints.size());
    plan->outputs.reserve(plan->outputEndpoints.size());
    for (auto& ep : plan->inputEndpoints) {
        ep.interleaved.assign(static_cast<size_t>(ep.ringChannels) * bs, 0.0f);
        plan->inputs.emplace(ep.nodeId, AudioBuffer(ep.nodeChannels, bs));
    }
    for (auto& ep : plan->outputEndpoints) {
        ep.interleaved.assign(static_cast<size_t>(ep.ringChannels) * bs, 0.0f);
        plan->outputs.emplace(ep.nodeId, AudioBuffer(ep.nodeChannels, bs));
    }
    for (auto& ep : plan->inputEndpoints) {
        ep.buffer = &plan->inputs.at(ep.nodeId);
    }
    for (auto& ep : plan->outputEndpoints) {
        ep.buffer = &plan->outputs.at(ep.nodeId);
    }

    // Build off-RT telemetry snapshot of per-node latencies, cumulative latencies,
    // inserted __pdc_* DelayNodes, and per-endpoint published latencies.
    {
        std::unordered_map<std::string, uint32_t> cumLat;
        const auto topoOrder = plan->graph.topologicalSort();
        for (const auto& nid : topoOrder) {
            const auto* node = plan->graph.findNode(nid);
            if (!node) continue;

            uint32_t maxIn = 0;
            for (const auto* edge : plan->graph.edgesTo(nid)) {
                auto it = cumLat.find(edge->sourceNodeId);
                if (it != cumLat.end()) {
                    maxIn = std::max(maxIn, it->second);
                }
            }

            uint32_t ownLat = 0;
            switch (node->type) {
                case NodeType::Plugin:
                    ownLat = node->latencySamples;
                    break;
                case NodeType::Delay:
                    ownLat = node->delayConfig ? node->delayConfig->delaySamples : node->latencySamples;
                    break;
                case NodeType::Receive:
                    ownLat = node->latencySamples;
                    break;
                default:
                    ownLat = 0;
                    break;
            }

            const uint32_t nodeCum = (node->type == NodeType::Receive) ? ownLat : (maxIn + ownLat);
            cumLat[nid] = nodeCum;

            const bool isPdc = nid.starts_with("__pdc_");
            auto* nm = plan->metricsSnapshot.add_nodes();
            nm->set_node_id(nid);
            nm->set_own_latency_samples(ownLat);
            nm->set_cumulative_latency_samples(nodeCum);
            nm->set_is_pdc_node(isPdc);
            nm->set_bypassed(node->bypassed ||
                             (node->type == NodeType::Gain && node->gainConfig && node->gainConfig->bypass));
            nm->set_delta(node->delta);

            if (isPdc && node->delayConfig) {
                const auto inEdges = plan->graph.edgesTo(nid);
                const auto outEdges = plan->graph.edgesFrom(nid);
                if (!inEdges.empty() && !outEdges.empty()) {
                    auto* pdc = plan->metricsSnapshot.add_pdc_insertions();
                    pdc->set_pdc_node_id(nid);
                    pdc->set_source_node_id(inEdges[0]->sourceNodeId);
                    pdc->set_source_port(inEdges[0]->sourcePort);
                    pdc->set_dest_node_id(outEdges[0]->destNodeId);
                    pdc->set_dest_port(outEdges[0]->destPort);
                    pdc->set_delay_samples(node->delayConfig->delaySamples);
                }
            }
        }

        for (const auto& ep : plan->outputEndpoints) {
            auto* em = plan->metricsSnapshot.add_endpoints();
            em->set_node_id(ep.nodeId);
            em->set_shm_name(ep.shmName);
            em->set_latency_samples(ep.publishedLatency);
        }
    }

    return plan;
}

} // namespace

int GraphWorkerMain::run(int argc, char* argv[], HostFactory factory) {
    g_shutdown.store(false, std::memory_order_relaxed);

    // Parse command-line arguments
    po::options_description desc("Plugin Graph Host Worker");
    desc.add_options()
        ("graph", po::value<std::string>(), "Graph definition (JSON string)")
        ("graph-file", po::value<std::string>(), "Path to graph definition JSON file")
        ("audio-shm", po::value<std::string>(), "Shared memory segment name for main audio I/O")
        ("slice-id", po::value<std::string>(), "Optional slice identifier for per-slice logging")
        ("control-pipe", "Enable bidirectional Protobuf control plane over stdin/stdout pipes")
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
    const bool useControlPipe = vm.count("control-pipe") > 0 && !validateOnly;

    // Protect stdout IPC stream BEFORE any plugin or log code runs
    std::unique_ptr<rps::ipc::StdioPipeConnection> ipcConn;
    std::mutex ipcSendMutex;
    if (useControlPipe) {
#ifdef _WIN32
        int savedStdoutFd = _dup(1);
        _dup2(2, 1); // Redirect stdout -> stderr so plugin printf never corrupts IPC
        _setmode(savedStdoutFd, _O_BINARY);
        _setmode(0, _O_BINARY);
#else
        int savedStdoutFd = ::dup(STDOUT_FILENO);
        ::dup2(STDERR_FILENO, STDOUT_FILENO);
#endif
        ipcConn = rps::ipc::StdioPipeConnection::fromStdio(savedStdoutFd);
    }

    auto sendEvent = [&](const rps::host::HostEvent& evt) {
        if (!ipcConn) return;
        std::lock_guard<std::mutex> lock(ipcSendMutex);
        ipcConn->sendProto(evt);
    };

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

    // Validate (LiveSlice permits dormant/unwired nodes and isolated slices awaiting live wiring)
    auto validation = graph.validate(ValidationMode::LiveSlice);
    if (!validation.valid) {
        report(spdlog::level::err, "Graph validation FAILED:");
        for (const auto& err : validation.errors) {
            report(spdlog::level::err, "  - {}", err.message);
        }
        return 1;
    }
    report(spdlog::level::info, "Graph validation: OK");

    report(spdlog::level::info, "Audio config: {}Hz, blockSize={}",
           graph.config().sampleRate, graph.config().blockSize);

    // Load plugins for each PluginNode
    std::unordered_map<std::string, std::unique_ptr<rps::gui::IPluginGuiHost>> pluginHosts;
    std::unordered_map<std::string, std::string> pluginPaths;
    std::unordered_map<std::string, std::string> pluginUids;
    for (const auto& [nodeId, node] : graph.nodes()) {
        if (node.type != NodeType::Plugin) continue;
        try {
            uint32_t lat = 0;
            auto host = loadPluginForNode(nodeId, node, graph.config(), factory, lat);
            if (!host) {
                report(spdlog::level::err, "Plugin for node '{}' crashed during loading — skipping", nodeId);
                continue;
            }
            if (auto* mutableNode = graph.findNodeMut(nodeId)) {
                mutableNode->latencySamples = lat;
            }
            if (node.pluginConfig.has_value()) {
                pluginPaths[nodeId] = node.pluginConfig->pluginPath;
                pluginUids[nodeId] = node.pluginConfig->pluginUid;
            }
            pluginHosts[nodeId] = std::move(host);
        } catch (const std::exception& e) {
            report(spdlog::level::err, "Failed to load plugin for node '{}': {}", nodeId, e.what());
            safeReleasePlugins(pluginHosts);
            return 1;
        }
    }

    // Validate-only mode
    if (validateOnly) {
        auto pdc = PdcInserter::insert(graph);
        (void)pdc;
        GraphExecutor testExec;
        testExec.prepare(graph);
        report(spdlog::level::info,
               "=== VALIDATE-ONLY: All checks passed, {} plugin(s) loaded ===",
               pluginHosts.size());
        safeReleasePlugins(pluginHosts);
        return 0;
    }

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

    // Keep the clean pre-PDC base graph for runtime latency re-compensation & live swaps
    Graph baseGraph = graph;
    PdcInserter::stripPdcNodes(baseGraph);

    // Build initial audio plan & open shared memory rings
    const std::string fallbackShm = vm.count("audio-shm")
        ? vm["audio-shm"].as<std::string>()
        : std::string{};
    std::unordered_map<std::string, std::unique_ptr<rps::audio::SharedAudioRing>> rings;
    std::unordered_map<std::string, uint32_t> lastPluginLatencies;
    for (const auto& [nid, host] : pluginHosts) {
        lastPluginLatencies[nid] = host->getLatencySamples();
    }

    // Cross-slice PDC startup handshake:
    // Pre-open any ReceiveNode bridge rings and wait briefly for upstream slices in
    // the DAG to publish their cumulative latencies (or break immediately if audio
    // data is already queued on a bridge ring, avoiding stalls in synthetic tests).
    std::unordered_map<std::string, uint32_t> lastBridgeLatencies;
    std::unordered_map<std::string, uint32_t> lastBridgeGens;
    std::vector<std::pair<std::string, rps::audio::SharedAudioRing*>> receiveBridgeRings;
    try {
        for (const auto& [nid, node] : baseGraph.nodes()) {
            if (node.type != NodeType::Receive || !node.receiveConfig || node.receiveConfig->shmName.empty()) {
                continue;
            }
            const auto& shmName = node.receiveConfig->shmName;
            auto it = rings.find(shmName);
            rps::audio::SharedAudioRing* raw = nullptr;
            if (it == rings.end()) {
                report(spdlog::level::info, "Pre-opening bridge ring '{}' for cross-slice PDC", shmName);
                auto ring = rps::audio::SharedAudioRing::open(shmName);
                if (ring->header().blockSize != baseGraph.config().blockSize) {
                    throw std::runtime_error(fmt::format(
                        "SharedAudioRing '{}' blockSize ({}) does not match graph blockSize ({})",
                        shmName, ring->header().blockSize, baseGraph.config().blockSize));
                }
                raw = ring.get();
                rings.emplace(shmName, std::move(ring));
            } else {
                raw = it->second.get();
            }
            receiveBridgeRings.emplace_back(nid, raw);
            lastBridgeLatencies[nid] = node.latencySamples;
            lastBridgeGens[nid] = 0;
        }
    } catch (const std::exception& e) {
        report(spdlog::level::err, "Failed to open bridge shared memory: {}", e.what());
        safeReleasePlugins(pluginHosts);
        return 1;
    }

    if (!receiveBridgeRings.empty()) {
        const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_shutdown.load(std::memory_order_relaxed) &&
               std::chrono::steady_clock::now() < waitDeadline) {
            bool allReady = true;
            bool anyAudioQueued = false;
            for (const auto& [nid, ring] : receiveBridgeRings) {
                uint32_t lat = 0;
                uint32_t gen = 0;
                if (ring->readPublishedLatency(lat, gen)) {
                    lastBridgeLatencies[nid] = lat;
                    lastBridgeGens[nid] = gen;
                } else {
                    allReady = false;
                    if (ring->hasPendingInput()) {
                        anyAudioQueued = true;
                    }
                }
            }
            if (allReady || anyAudioQueued) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    std::shared_ptr<LiveAudioPlan> activePlan;
    try {
        activePlan = buildAudioPlan(baseGraph, fallbackShm, makeHostPtrMap(pluginHosts), rings, lastBridgeLatencies);
    } catch (const std::exception& e) {
        report(spdlog::level::err, "Failed to prepare audio plan: {}", e.what());
        safeReleasePlugins(pluginHosts);
        return 1;
    }

    if (!useControlPipe && !activePlan->outputEndpoints.empty() && activePlan->inputEndpoints.empty()) {
        report(spdlog::level::err, "Graph slice has output/send endpoints but no input/receive endpoints");
        safeReleasePlugins(pluginHosts);
        return 1;
    }

    // Initial plan is about to become active on the RT thread — publish its endpoint latencies now.
    for (const auto& ep : activePlan->outputEndpoints) {
        if (ep.ring) {
            ep.ring->publishLatency(ep.publishedLatency);
        }
    }

    // Atomic live plan-swap coordination (zero-lock fast path on RT thread)
    std::atomic<bool> hasPendingPlan{false};
    std::mutex planSwapMutex;
    std::shared_ptr<LiveAudioPlan> pendingPlan;
    std::vector<std::shared_ptr<LiveAudioPlan>> retiredPlans;
    std::atomic<uint64_t> swapGeneration{0};
    uint64_t targetSwapGen = 0;

    // Dedicated RT audio thread (pinned to P-cores + MMCSS/QoS/SCHED_FIFO).
    // Always launched when --control-pipe is active so dormant slices can be live-wired later.
    const bool hasAudioEndpoints = !activePlan->inputEndpoints.empty() || !activePlan->outputEndpoints.empty();
    const bool startAudioThread = useControlPipe || hasAudioEndpoints;
    std::thread audioThread;

    if (startAudioThread) {
        report(spdlog::level::info,
               "Starting audio processing loop ({}Hz, bs={}, {} in-endpoints, {} out-endpoints, {} unique rings)",
               activePlan->graph.config().sampleRate, activePlan->graph.config().blockSize,
               activePlan->inputEndpoints.size(), activePlan->outputEndpoints.size(), rings.size());

        audioThread = std::thread([&, initialPlan = activePlan]() mutable {
            auto topo = rps::core::discoverTopology();
            report(spdlog::level::info, "CPU topology: {}", rps::core::topologySummary(topo));
            if (topo.isHybrid) {
                if (rps::core::pinThreadToPerformanceCores(topo)) {
                    report(spdlog::level::info, "Audio thread pinned to {} P-cores", topo.pCoreCount);
                }
            }
            if (rps::core::setRealtimeThreadPriority()) {
                report(spdlog::level::info, "Audio thread set to real-time priority");
            }

            std::shared_ptr<LiveAudioPlan> current = std::move(initialPlan);
            // Small linear crossfade buffer (pre-allocated on swap, zero alloc in steady state)
            std::vector<float> prevOutBlock;
            bool doCrossfade = false;

            while (!g_shutdown.load(std::memory_order_relaxed)) {
                // Single atomic load fast path: swap plan cleanly at block boundary when staged
                if (hasPendingPlan.load(std::memory_order_acquire)) {
                    std::shared_ptr<LiveAudioPlan> next;
                    {
                        std::lock_guard<std::mutex> lock(planSwapMutex);
                        next = std::move(pendingPlan);
                        hasPendingPlan.store(false, std::memory_order_release);
                        if (next) {
                            retiredPlans.push_back(std::move(current));
                            current = std::move(next);
                            swapGeneration.fetch_add(1, std::memory_order_release);
                            doCrossfade = !prevOutBlock.empty();
                        }
                    }
                }

                // Dormant slice (no input/receive endpoints yet): sleep cleanly until a live swap wires us
                if (!current || current->inputEndpoints.empty()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }

                const uint32_t blockSize = current->graph.config().blockSize;

                bool allInputsRead = true;
                for (auto& ep : current->inputEndpoints) {
                    bool gotBlock = false;
                    while (!g_shutdown.load(std::memory_order_relaxed)) {
                        if (ep.ring->readInputBlock(ep.interleaved.data())) {
                            gotBlock = true;
                            break;
                        }
                        if (hasPendingPlan.load(std::memory_order_acquire)) {
                            break; // Allow idle live-swap to take effect without waiting for audio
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
                if (!allInputsRead) continue;

                for (auto& ep : current->outputEndpoints) {
                    ep.buffer->clear();
                }

                current->executor.processBlock(current->inputs, current->outputs);

                for (size_t oi = 0; oi < current->outputEndpoints.size(); ++oi) {
                    auto& ep = current->outputEndpoints[oi];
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

                    // Apply short linear crossfade on first block after a live graph swap
                    if (doCrossfade && oi == 0 && prevOutBlock.size() == ep.interleaved.size() && blockSize > 0) {
                        const uint32_t fadeFrames = std::min<uint32_t>(blockSize, 64);
                        const uint32_t chCount = ep.ringChannels;
                        for (uint32_t s = 0; s < fadeFrames; ++s) {
                            const float t = static_cast<float>(s + 1) / static_cast<float>(fadeFrames + 1);
                            const float inv = 1.0f - t;
                            for (uint32_t ch = 0; ch < chCount; ++ch) {
                                const size_t idx = static_cast<size_t>(s) * chCount + ch;
                                ep.interleaved[idx] = prevOutBlock[idx] * inv + ep.interleaved[idx] * t;
                            }
                        }
                        doCrossfade = false;
                    }
                    if (oi == 0) {
                        if (prevOutBlock.size() == ep.interleaved.size()) {
                            std::memcpy(prevOutBlock.data(), ep.interleaved.data(),
                                        ep.interleaved.size() * sizeof(float));
                        } else if (prevOutBlock.empty()) {
                            // One-time init on very first block (before steady state)
                            prevOutBlock = ep.interleaved;
                        }
                    }

                    while (!g_shutdown.load(std::memory_order_relaxed)) {
                        const bool written = ep.useOutputRing
                            ? ep.ring->writeOutputBlock(ep.interleaved.data())
                            : ep.ring->writeInputBlock(ep.interleaved.data());
                        if (written) break;
                        if (hasPendingPlan.load(std::memory_order_acquire)) {
                            break; // Allow live swap to detach from a full bridge ring without deadlocking
                        }
                        std::this_thread::yield();
                    }
                }
            }

            report(spdlog::level::info, "Audio processing loop ended");
        });
    }

    std::mutex controlOpMutex;

    // Helper: reclaim retired plans & close unreferenced bridge rings safely off the RT thread.
    // Must be called with controlOpMutex held.
    auto reclaimRetiredPlansLocked = [&]() {
        std::vector<std::shared_ptr<LiveAudioPlan>> toDrop;
        bool canPruneRings = false;
        {
            std::lock_guard<std::mutex> lock(planSwapMutex);
            toDrop.swap(retiredPlans);
            canPruneRings = (!startAudioThread) ||
                            (pendingPlan == nullptr &&
                             swapGeneration.load(std::memory_order_acquire) >= targetSwapGen);
        }
        toDrop.clear();

        if (canPruneRings && activePlan) {
            std::unordered_set<std::string> activeShms;
            for (const auto& ep : activePlan->inputEndpoints) {
                activeShms.insert(ep.shmName);
            }
            for (const auto& ep : activePlan->outputEndpoints) {
                activeShms.insert(ep.shmName);
            }
            for (auto it = rings.begin(); it != rings.end(); ) {
                if (!activeShms.contains(it->first)) {
                    report(spdlog::level::info, "Closing retired audio shared memory: {}", it->first);
                    it = rings.erase(it);
                } else {
                    ++it;
                }
            }
        }
    };

    auto reclaimRetiredPlans = [&]() {
        std::lock_guard<std::mutex> opLock(controlOpMutex);
        reclaimRetiredPlansLocked();
    };

    // Latest off-RT metrics snapshot and per-node parameter/preset caches
    // (all guarded by controlOpMutex, populated on the main thread so guiIpcThread
    // never invokes main-thread-only plugin APIs concurrently with runEventLoop).
    rps::host::SliceMetricsResult latestMetrics = activePlan->metricsSnapshot;
    latestMetrics.set_plan_generation(1);
    std::unordered_map<std::string, rps::v1::ParameterList> cachedNodeParams;
    std::unordered_map<std::string, rps::v1::PresetList> cachedNodePresets;

    // Helper: stage a newly built LiveAudioPlan, wait for the RT thread to swap it in,
    // and only THEN publish its updated endpoint latencies to downstream/external rings.
    // Must be called with controlOpMutex held.
    auto commitPlanSwap = [&](std::shared_ptr<LiveAudioPlan> nextPlan) {
        std::vector<std::pair<rps::audio::SharedAudioRing*, uint32_t>> toPublish;
        rps::host::SliceMetricsResult nextMetrics;
        if (nextPlan) {
            nextMetrics = nextPlan->metricsSnapshot;
            toPublish.reserve(nextPlan->outputEndpoints.size());
            for (const auto& ep : nextPlan->outputEndpoints) {
                if (ep.ring) {
                    toPublish.emplace_back(ep.ring, ep.publishedLatency);
                }
            }
        }
        auto keptPlan = nextPlan;
        uint64_t expectedGen = targetSwapGen;
        {
            std::lock_guard<std::mutex> lock(planSwapMutex);
            if (startAudioThread && !pendingPlan) {
                ++targetSwapGen;
            }
            expectedGen = targetSwapGen;
            pendingPlan = std::move(nextPlan);
            hasPendingPlan.store(true, std::memory_order_release);
        }
        if (startAudioThread) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            while (swapGeneration.load(std::memory_order_acquire) < expectedGen &&
                   std::chrono::steady_clock::now() < deadline &&
                   !g_shutdown.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        activePlan = std::move(keptPlan);
        for (const auto& [ring, lat] : toPublish) {
            ring->publishLatency(lat);
        }
        nextMetrics.set_plan_generation(swapGeneration.load(std::memory_order_acquire) + 1);
        latestMetrics = std::move(nextMetrics);
        reclaimRetiredPlansLocked();
    };

    // Helper: detect runtime plugin latency changes (VST3 kLatencyChanged / CLAP latency.changed()
    // or silent getLatencySamples() changes) and upstream cross-slice bridge latency updates,
    // then rebuild PDC + hot-swap atomically off the audio thread.
    // Must be called with controlOpMutex held (or via checkAndRecompensateLatency()).
    // When allowDirectPluginQuery == false (e.g. from guiIpcThread while a native GUI runs on
    // the main thread), only inspect lock-free consumeLatencyChanged() atomics and SHM bridges
    // to avoid calling main-thread-only plugin APIs concurrently with GUI rendering.
    auto checkAndRecompensateLatencyLocked = [&](bool allowDirectPluginQuery = true) {
        bool changed = false;

        for (auto& [nid, host] : pluginHosts) {
            const bool signaled = host->consumeLatencyChanged();
            if (!signaled && !allowDirectPluginQuery) {
                continue;
            }
            const uint32_t currentLat = host->getLatencySamples();
            auto it = lastPluginLatencies.find(nid);
            const uint32_t prevLat = (it != lastPluginLatencies.end()) ? it->second : 0;
            if (signaled || currentLat != prevLat) {
                report(spdlog::level::info,
                       "Runtime latency change on plugin '{}': {} -> {} samples — recomputing PDC",
                       nid, prevLat, currentLat);
                lastPluginLatencies[nid] = currentLat;
                changed = true;
            }
        }

        // Check every ReceiveNode in baseGraph against its bridge ring's published latency
        for (const auto& [nid, node] : baseGraph.nodes()) {
            if (node.type != NodeType::Receive || !node.receiveConfig || node.receiveConfig->shmName.empty()) {
                continue;
            }
            auto ringIt = rings.find(node.receiveConfig->shmName);
            if (ringIt == rings.end() || !ringIt->second) continue;

            uint32_t lat = 0;
            uint32_t gen = 0;
            if (ringIt->second->readPublishedLatency(lat, gen)) {
                const uint32_t prevLat = lastBridgeLatencies.contains(nid) ? lastBridgeLatencies[nid] : 0;
                const uint32_t prevGen = lastBridgeGens.contains(nid) ? lastBridgeGens[nid] : 0;
                if (gen != prevGen && lat != prevLat) {
                    report(spdlog::level::info,
                           "Cross-slice latency change on ReceiveNode '{}': {} -> {} samples — recomputing PDC",
                           nid, prevLat, lat);
                    lastBridgeLatencies[nid] = lat;
                    lastBridgeGens[nid] = gen;
                    changed = true;
                } else if (gen != prevGen) {
                    lastBridgeGens[nid] = gen;
                }
            }
        }

        if (!changed) return;

        try {
            auto nextPlan = buildAudioPlan(baseGraph, fallbackShm, makeHostPtrMap(pluginHosts), rings, lastBridgeLatencies);
            commitPlanSwap(std::move(nextPlan));
        } catch (const std::exception& e) {
            report(spdlog::level::warn, "Runtime PDC re-compensation failed: {}", e.what());
        }
    };

    auto checkAndRecompensateLatency = [&](bool allowDirectPluginQuery = true) {
        std::lock_guard<std::mutex> opLock(controlOpMutex);
        checkAndRecompensateLatencyLocked(allowDirectPluginQuery);
    };

    struct PendingGuiSwap {
        uint64_t requestId = 0;
        std::string graphJson;
    };
    std::mutex pendingSwapMutex;
    std::vector<PendingGuiSwap> pendingGuiSwaps;

    // Helper: lock-free instant RT bypass toggle for a single node (no graph rebuild or swap).
    // Must be called with controlOpMutex held. Returns empty string on success, or error message.
    auto applyNodeBypassLocked = [&](const std::string& targetNodeId, bool bypassed) -> std::string {
        auto* node = baseGraph.findNodeMut(targetNodeId);
        if (!node) {
            return fmt::format("Node '{}' not found in slice", targetNodeId);
        }
        if (!nodeSupportsBypass(*node)) {
            return fmt::format("Node '{}' ({}) does not support bypass",
                               targetNodeId, nodeTypeToString(node->type));
        }
        node->bypassed = bypassed;
        if (bypassed) {
            node->delta = false;
        }
        if (node->type == NodeType::Gain && node->gainConfig) {
            node->gainConfig->bypass = bypassed;
        }
        if (activePlan) {
            activePlan->executor.setNodeBypass(targetNodeId, bypassed);
        }
        for (int i = 0; i < latestMetrics.nodes_size(); ++i) {
            auto* nm = latestMetrics.mutable_nodes(i);
            if (nm->node_id() == targetNodeId) {
                nm->set_bypassed(bypassed);
                if (bypassed) {
                    nm->set_delta(false);
                }
                break;
            }
        }
        latestMetrics.set_plan_generation(latestMetrics.plan_generation() + 1);
        return {};
    };

    // Helper: lock-free instant RT Delta (wet - dry_delayed) toggle for a PluginNode.
    // Must be called with controlOpMutex held. Returns empty string on success, or error message.
    auto applyNodeDeltaLocked = [&](const std::string& targetNodeId, bool delta) -> std::string {
        auto* node = baseGraph.findNodeMut(targetNodeId);
        if (!node) {
            return fmt::format("Node '{}' not found in slice", targetNodeId);
        }
        if (!nodeSupportsDelta(*node)) {
            return fmt::format("Node '{}' ({}) does not support Delta monitoring",
                               targetNodeId, nodeTypeToString(node->type));
        }
        node->delta = delta;
        if (delta) {
            node->bypassed = false;
        }
        if (activePlan) {
            activePlan->executor.setNodeDelta(targetNodeId, delta);
        }
        for (int i = 0; i < latestMetrics.nodes_size(); ++i) {
            auto* nm = latestMetrics.mutable_nodes(i);
            if (nm->node_id() == targetNodeId) {
                nm->set_delta(delta);
                if (delta) {
                    nm->set_bypassed(false);
                }
                break;
            }
        }
        latestMetrics.set_plan_generation(latestMetrics.plan_generation() + 1);
        return {};
    };

    // Helper: execute a live SwapGraphCommand strictly on the main thread (COM STA / Cocoa / X11 safe).
    // Must be called with controlOpMutex held.
    auto executeSwapGraphLocked = [&](const std::string& graphJson) -> rps::host::SwapGraphResult {
        rps::host::SwapGraphResult res;
        std::unordered_map<std::string, std::unique_ptr<rps::gui::IPluginGuiHost>> stagedHosts;
        std::unordered_map<std::string, std::string> stagedPaths;
        std::unordered_map<std::string, std::string> stagedUids;
        std::unordered_map<std::string, uint32_t> stagedLatencies;
        try {
            Graph newGraph = GraphSerializer::fromJson(graphJson);
            auto val = newGraph.validate(ValidationMode::LiveSlice);
            if (!val.valid) {
                std::string errs;
                for (const auto& e : val.errors) errs += e.message + "; ";
                throw std::runtime_error("Live swap validation failed: " + errs);
            }

            PdcInserter::stripPdcNodes(newGraph);
            Graph nextBase = std::move(newGraph);

            // Preserve session-only Delta flags across live topology swaps for surviving PluginNodes
            for (const auto& [nid, prevNode] : baseGraph.nodes()) {
                if (prevNode.delta && !prevNode.bypassed) {
                    if (auto* nextNode = nextBase.findNodeMut(nid);
                        nextNode && nodeSupportsDelta(*nextNode) && !nextNode->bypassed) {
                        nextNode->delta = true;
                    }
                }
            }

            // Stage any newly added or replaced PluginNodes off the audio thread (rollback-safe)
            std::unordered_set<std::string> keepPlugins;
            for (const auto& [nid, n] : nextBase.nodes()) {
                if (n.type != NodeType::Plugin) continue;
                keepPlugins.insert(nid);
                const std::string wantPath = n.pluginConfig ? n.pluginConfig->pluginPath : std::string{};
                const std::string wantUid = n.pluginConfig ? n.pluginConfig->pluginUid : std::string{};
                const bool needLoad = !pluginHosts.contains(nid) ||
                    (pluginPaths[nid] != wantPath || pluginUids[nid] != wantUid);
                if (needLoad) {
                    uint32_t lat = 0;
                    auto newHost = loadPluginForNode(nid, n, nextBase.config(), factory, lat);
                    if (!newHost) {
                        throw std::runtime_error(fmt::format("Failed to load plugin for '{}'", nid));
                    }
                    if (auto* mut = nextBase.findNodeMut(nid)) {
                        mut->latencySamples = lat;
                    }
                    stagedPaths[nid] = wantPath;
                    stagedUids[nid] = wantUid;
                    stagedLatencies[nid] = lat;
                    stagedHosts[nid] = std::move(newHost);
                }
            }

            // Build merged host pointer view (staged replacements override existing hosts)
            std::unordered_map<std::string, rps::gui::IPluginGuiHost*> mergedHostPtrs;
            mergedHostPtrs.reserve(keepPlugins.size());
            for (const auto& nid : keepPlugins) {
                if (auto sit = stagedHosts.find(nid); sit != stagedHosts.end() && sit->second) {
                    mergedHostPtrs.emplace(nid, sit->second.get());
                } else if (auto pit = pluginHosts.find(nid); pit != pluginHosts.end() && pit->second) {
                    mergedHostPtrs.emplace(nid, pit->second.get());
                }
            }

            // Prepare bridge latencies for ReceiveNodes in the new slice (pre-opening any new bridge ring
            // so already-published upstream latencies feed straight into the first swapped PDC calculation)
            std::unordered_map<std::string, uint32_t> nextBridgeLatencies;
            std::unordered_map<std::string, uint32_t> nextBridgeGens;
            for (const auto& [nid, n] : nextBase.nodes()) {
                if (n.type != NodeType::Receive || !n.receiveConfig || n.receiveConfig->shmName.empty()) {
                    continue;
                }
                const auto& shmName = n.receiveConfig->shmName;
                auto ringIt = rings.find(shmName);
                rps::audio::SharedAudioRing* rawRing = nullptr;
                if (ringIt == rings.end()) {
                    report(spdlog::level::info, "Opening bridge audio shared memory for live swap: {}", shmName);
                    auto ring = rps::audio::SharedAudioRing::open(shmName);
                    if (ring->header().blockSize != nextBase.config().blockSize) {
                        throw std::runtime_error(fmt::format(
                            "SharedAudioRing '{}' blockSize ({}) does not match graph blockSize ({})",
                            shmName, ring->header().blockSize, nextBase.config().blockSize));
                    }
                    rawRing = ring.get();
                    rings.emplace(shmName, std::move(ring));
                } else {
                    rawRing = ringIt->second.get();
                }

                uint32_t lat = n.latencySamples;
                uint32_t gen = 0;
                if (rawRing && rawRing->readPublishedLatency(lat, gen)) {
                    nextBridgeLatencies[nid] = lat;
                    nextBridgeGens[nid] = gen;
                } else if (auto prevIt = lastBridgeLatencies.find(nid); prevIt != lastBridgeLatencies.end()) {
                    nextBridgeLatencies[nid] = prevIt->second;
                    nextBridgeGens[nid] = lastBridgeGens.contains(nid) ? lastBridgeGens[nid] : 0;
                } else {
                    nextBridgeLatencies[nid] = lat;
                    nextBridgeGens[nid] = 0;
                }
            }

            auto nextPlan = buildAudioPlan(nextBase, fallbackShm, mergedHostPtrs, rings, nextBridgeLatencies);
            baseGraph = std::move(nextBase);
            lastBridgeLatencies = std::move(nextBridgeLatencies);
            lastBridgeGens = std::move(nextBridgeGens);
            commitPlanSwap(std::move(nextPlan));

            // Now that the RT thread has switched to nextPlan and retiredPlans have been dropped,
            // move replaced/removed PluginNodes out of pluginHosts and release them safely on main thread.
            std::vector<std::pair<std::string, std::unique_ptr<rps::gui::IPluginGuiHost>>> retiredHosts;
            for (auto& [nid, newHost] : stagedHosts) {
                if (auto oldIt = pluginHosts.find(nid); oldIt != pluginHosts.end()) {
                    retiredHosts.emplace_back(nid, std::move(oldIt->second));
                    oldIt->second = std::move(newHost);
                } else {
                    pluginHosts.emplace(nid, std::move(newHost));
                }
                pluginPaths[nid] = std::move(stagedPaths[nid]);
                pluginUids[nid] = std::move(stagedUids[nid]);
                lastPluginLatencies[nid] = stagedLatencies[nid];
                cachedNodeParams.erase(nid);
                cachedNodePresets.erase(nid);
            }
            for (auto it = pluginHosts.begin(); it != pluginHosts.end(); ) {
                if (!keepPlugins.contains(it->first)) {
                    pluginPaths.erase(it->first);
                    pluginUids.erase(it->first);
                    lastPluginLatencies.erase(it->first);
                    cachedNodeParams.erase(it->first);
                    cachedNodePresets.erase(it->first);
                    retiredHosts.emplace_back(it->first, std::move(it->second));
                    it = pluginHosts.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto& [nid, oldHost] : retiredHosts) {
                safeReleaseOnePlugin(nid, oldHost);
            }

            res.set_success(true);
        } catch (const std::exception& e) {
            safeReleasePlugins(stagedHosts);
            reclaimRetiredPlansLocked();
            res.set_success(false);
            res.set_error(e.what());
        }
        return res;
    };

    // Helper: handle synchronous control commands (safe from main thread or guiIpcThread)
    auto handleControlCommand = [&](const rps::host::HostCommand& cmd,
                                    rps::gui::IPluginGuiHost* activeGuiHost,
                                    const std::string& activeGuiNodeId,
                                    bool& outBreakGuiIpc) -> bool {
        const std::string& nodeId = cmd.node_id();
        const uint64_t reqId = cmd.request_id();

        // Handle SwapGraphCommand BEFORE taking controlOpMutex so main-thread marshaling
        // from guiIpcThread never deadlocks against controlOpMutex.
        if (cmd.has_swap_graph()) {
            const std::string& swapJson = cmd.swap_graph().graph_json();
            if (activeGuiHost == nullptr) {
                // Already on the main thread
                rps::host::HostEvent evt;
                evt.set_request_id(reqId);
                {
                    std::lock_guard<std::mutex> opLock(controlOpMutex);
                    *evt.mutable_swap_graph_result() = executeSwapGraphLocked(swapJson);
                }
                sendEvent(evt);
                return true;
            }

            // Running on guiIpcThread while a native plugin GUI event loop runs on the main thread.
            // Determine whether the node owning the open GUI survives unchanged.
            bool guiNodeSurvives = false;
            try {
                Graph parsed = GraphSerializer::fromJson(swapJson);
                if (const auto* n = parsed.findNode(activeGuiNodeId);
                    n && n->type == NodeType::Plugin && n->pluginConfig.has_value()) {
                    std::lock_guard<std::mutex> opLock(controlOpMutex);
                    const auto pit = pluginPaths.find(activeGuiNodeId);
                    const auto uit = pluginUids.find(activeGuiNodeId);
                    const std::string curUid = (uit != pluginUids.end()) ? uit->second : std::string{};
                    if (pit != pluginPaths.end() &&
                        pit->second == n->pluginConfig->pluginPath &&
                        curUid == n->pluginConfig->pluginUid) {
                        guiNodeSurvives = true;
                    }
                }
            } catch (const std::exception& e) {
                rps::host::HostEvent evt;
                evt.set_request_id(reqId);
                auto* r = evt.mutable_swap_graph_result();
                r->set_success(false);
                r->set_error(e.what());
                sendEvent(evt);
                return true;
            }

            if (guiNodeSurvives) {
                // Case A: Open GUI node survives — marshal swap onto the main thread safely
                auto prom = std::make_shared<std::promise<rps::host::SwapGraphResult>>();
                auto fut = prom->get_future();
                std::string jsonCopy = swapJson;
                const bool posted = activeGuiHost->postMainThreadTask(
                    [&, prom, jsonCopy = std::move(jsonCopy)]() {
                        std::lock_guard<std::mutex> opLock(controlOpMutex);
                        prom->set_value(executeSwapGraphLocked(jsonCopy));
                    });
                if (posted) {
                    rps::host::HostEvent evt;
                    evt.set_request_id(reqId);
                    *evt.mutable_swap_graph_result() = fut.get();
                    sendEvent(evt);
                    return true;
                }
                // Window closed concurrently before accepting task — fall through to Case B
            }

            // Case B: Open GUI node is being removed/replaced (or window just closed).
            // Stash the swap, close the GUI cleanly on the main thread, then run swap after destroyGui().
            {
                std::lock_guard<std::mutex> lock(pendingSwapMutex);
                pendingGuiSwaps.push_back(PendingGuiSwap{reqId, swapJson});
            }
            activeGuiHost->requestClose();
            outBreakGuiIpc = true;
            return true;
        }

        std::lock_guard<std::mutex> opLock(controlOpMutex);

        if (cmd.has_close_session()) {
            report(spdlog::level::info, "Received CloseSessionCommand — shutting down gracefully");
            g_shutdown.store(true, std::memory_order_release);
            if (activeGuiHost) activeGuiHost->requestClose();
            return true;
        }

        if (cmd.has_get_state()) {
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            auto it = pluginHosts.find(nodeId);
            if (it == pluginHosts.end()) {
                auto* r = evt.mutable_get_state_result();
                r->set_success(false);
                r->set_error(fmt::format("Plugin node '{}' not found in slice", nodeId));
            } else {
                auto resp = it->second->saveState();
                *evt.mutable_get_state_result() = std::move(resp);
            }
            sendEvent(evt);
            return true;
        }

        if (cmd.has_set_state()) {
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            auto it = pluginHosts.find(nodeId);
            if (it == pluginHosts.end()) {
                auto* r = evt.mutable_set_state_result();
                r->set_success(false);
                r->set_error(fmt::format("Plugin node '{}' not found in slice", nodeId));
                sendEvent(evt);
            } else {
                auto resp = it->second->loadState(std::string(cmd.set_state().state_data()));
                const bool ok = resp.success();
                *evt.mutable_set_state_result() = std::move(resp);
                sendEvent(evt);
                if (ok) {
                    checkAndRecompensateLatencyLocked(/*allowDirectPluginQuery=*/activeGuiHost == nullptr);
                }
                if (ok && activeGuiHost == it->second.get()) {
                    rps::host::HostEvent paramEvt;
                    paramEvt.set_node_id(nodeId);
                    *paramEvt.mutable_parameter_list() = it->second->getParameters();
                    sendEvent(paramEvt);
                }
            }
            return true;
        }

        if (cmd.has_load_preset()) {
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            auto it = pluginHosts.find(nodeId);
            if (it == pluginHosts.end()) {
                auto* r = evt.mutable_load_preset_result();
                r->set_success(false);
                r->set_error(fmt::format("Plugin node '{}' not found in slice", nodeId));
                sendEvent(evt);
            } else {
                const auto& presetId = cmd.load_preset().preset_id();
                auto resp = it->second->loadPreset(presetId);
                const bool ok = resp.success();
                *evt.mutable_load_preset_result() = std::move(resp);
                sendEvent(evt);
                if (ok) {
                    checkAndRecompensateLatencyLocked(/*allowDirectPluginQuery=*/activeGuiHost == nullptr);
                    rps::host::HostEvent loadedEvt;
                    loadedEvt.set_node_id(nodeId);
                    loadedEvt.mutable_preset_loaded()->set_preset_id(presetId);
                    sendEvent(loadedEvt);
                }
            }
            return true;
        }

        if (cmd.has_get_parameters()) {
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            auto it = pluginHosts.find(nodeId);
            if (it != pluginHosts.end()) {
                if (activeGuiHost != nullptr) {
                    // Running on guiIpcThread: never call main-thread-only plugin parameter APIs
                    // concurrently with runEventLoop(). Return cached snapshot populated on main thread.
                    auto cit = cachedNodeParams.find(nodeId);
                    if (cit != cachedNodeParams.end()) {
                        *evt.mutable_parameter_list() = cit->second;
                    } else {
                        evt.mutable_parameter_list();
                    }
                } else {
                    auto plist = it->second->getParameters();
                    cachedNodeParams[nodeId] = plist;
                    *evt.mutable_parameter_list() = std::move(plist);
                }
            } else {
                evt.mutable_parameter_list();
            }
            sendEvent(evt);
            return true;
        }

        if (cmd.has_get_slice_metrics()) {
            checkAndRecompensateLatencyLocked(/*allowDirectPluginQuery=*/activeGuiHost == nullptr);
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            *evt.mutable_slice_metrics() = latestMetrics;
            sendEvent(evt);
            return true;
        }

        if (cmd.has_set_node_bypass()) {
            const bool bypassed = cmd.set_node_bypass().bypassed();
            const std::string err = applyNodeBypassLocked(nodeId, bypassed);
            if (err.empty() && activeGuiHost != nullptr && activeGuiNodeId == nodeId) {
                activeGuiHost->setBypassState(bypassed);
            }
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            auto* r = evt.mutable_set_node_bypass_result();
            r->set_success(err.empty());
            if (!err.empty()) {
                r->set_error(err);
            }
            sendEvent(evt);
            return true;
        }

        if (cmd.has_set_node_delta()) {
            const bool delta = cmd.set_node_delta().delta();
            const std::string err = applyNodeDeltaLocked(nodeId, delta);
            if (err.empty() && activeGuiHost != nullptr && activeGuiNodeId == nodeId) {
                activeGuiHost->setDeltaState(delta);
            }
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            auto* r = evt.mutable_set_node_delta_result();
            r->set_success(err.empty());
            if (!err.empty()) {
                r->set_error(err);
            }
            sendEvent(evt);
            return true;
        }

        if (cmd.has_get_presets()) {
            rps::host::HostEvent evt;
            evt.set_node_id(nodeId);
            evt.set_request_id(reqId);
            auto it = pluginHosts.find(nodeId);
            if (it != pluginHosts.end()) {
                if (activeGuiHost != nullptr) {
                    auto cit = cachedNodePresets.find(nodeId);
                    if (cit != cachedNodePresets.end()) {
                        *evt.mutable_preset_list() = cit->second;
                    } else {
                        evt.mutable_preset_list();
                    }
                } else {
                    auto prl = it->second->getPresets();
                    cachedNodePresets[nodeId] = prl;
                    *evt.mutable_preset_list() = std::move(prl);
                }
            } else {
                evt.mutable_preset_list();
            }
            sendEvent(evt);
            return true;
        }

        return false;
    };

    // Main thread: run control/GUI loop if --control-pipe is active, else wait for shutdown
    if (useControlPipe && ipcConn) {
        // Pin main control/GUI thread to E-cores on hybrid CPUs (Phase 11F)
        auto topo = rps::core::discoverTopology();
        if (topo.isHybrid) {
            rps::core::pinThreadToEfficiencyCores(topo);
        }

        report(spdlog::level::info, "Entering graph worker control plane loop...");
        while (!g_shutdown.load(std::memory_order_relaxed)) {
            reclaimRetiredPlans();
            checkAndRecompensateLatency();

            rps::host::HostCommand cmd;
            if (!ipcConn->receiveProto(cmd, 100)) {
                continue;
            }

            bool unusedBreak = false;
            if (handleControlCommand(cmd, nullptr, "", unusedBreak)) {
                continue;
            }

            if (cmd.has_show_gui()) {
                const std::string& nodeId = cmd.node_id();
                auto hostIt = pluginHosts.find(nodeId);
                auto pathIt = pluginPaths.find(nodeId);
                if (hostIt == pluginHosts.end() || pathIt == pluginPaths.end()) {
                    rps::host::HostEvent errEvt;
                    errEvt.set_node_id(nodeId);
                    errEvt.mutable_gui_error()->set_error("not_found");
                    errEvt.mutable_gui_error()->set_details(
                        fmt::format("Plugin node '{}' not found in slice", nodeId));
                    sendEvent(errEvt);
                    continue;
                }

                auto* guiHost = hostIt->second.get();
                const std::string& plugPath = pathIt->second;
                const std::string plugUid = pluginUids.contains(nodeId) ? pluginUids[nodeId] : "";

                if (!SDL_WasInit(SDL_INIT_VIDEO)) {
#ifdef __linux__
                    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11");
#endif
                    if (!SDL_Init(SDL_INIT_VIDEO)) {
                        rps::host::HostEvent errEvt;
                        errEvt.set_node_id(nodeId);
                        errEvt.mutable_gui_error()->set_error("sdl_init_failed");
                        errEvt.mutable_gui_error()->set_details(SDL_GetError());
                        sendEvent(errEvt);
                        continue;
                    }
                }

                try {
                    auto openRes = guiHost->open(boost::filesystem::path(plugPath), plugUid);
                    report(spdlog::level::info, "Node '{}' GUI opened: '{}' ({}x{})",
                           nodeId, openRes.name, openRes.width, openRes.height);

                    // Sync initial toolbar bypass & delta visual states & wire callbacks two-way
                    {
                        bool initBypassed = false;
                        bool initDelta = false;
                        {
                            std::lock_guard<std::mutex> opLock(controlOpMutex);
                            if (const auto* n = baseGraph.findNode(nodeId)) {
                                initBypassed = n->bypassed;
                                initDelta = n->delta && !n->bypassed;
                            }
                        }
                        guiHost->setBypassState(initBypassed);
                        guiHost->setDeltaState(initDelta);
                        guiHost->setToolbarCallbacks(rps::gui::ToolbarCallbacks{
                            .onBypassChanged = [&, nodeId](bool active) {
                                std::lock_guard<std::mutex> opLock(controlOpMutex);
                                (void)applyNodeBypassLocked(nodeId, active);
                                report(spdlog::level::info, "Node '{}' toolbar bypass {}",
                                       nodeId, active ? "ON" : "OFF");
                            },
                            .onDeltaChanged = [&, nodeId](bool active) {
                                std::lock_guard<std::mutex> opLock(controlOpMutex);
                                (void)applyNodeDeltaLocked(nodeId, active);
                                report(spdlog::level::info, "Node '{}' toolbar delta {}",
                                       nodeId, active ? "ON" : "OFF");
                            },
                        });
                    }

                    {
                        rps::host::HostEvent openEvt;
                        openEvt.set_node_id(nodeId);
                        openEvt.mutable_gui_opened()->set_plugin_name(openRes.name);
                        openEvt.mutable_gui_opened()->set_width(openRes.width);
                        openEvt.mutable_gui_opened()->set_height(openRes.height);
                        sendEvent(openEvt);
                    }
                    {
                        rps::host::HostEvent paramEvt;
                        paramEvt.set_node_id(nodeId);
                        auto plist = guiHost->getParameters();
                        {
                            std::lock_guard<std::mutex> opLock(controlOpMutex);
                            cachedNodeParams[nodeId] = plist;
                        }
                        *paramEvt.mutable_parameter_list() = std::move(plist);
                        sendEvent(paramEvt);
                    }
                    {
                        rps::host::HostEvent presetEvt;
                        presetEvt.set_node_id(nodeId);
                        auto prl = guiHost->getPresets();
                        {
                            std::lock_guard<std::mutex> opLock(controlOpMutex);
                            cachedNodePresets[nodeId] = prl;
                        }
                        *presetEvt.mutable_preset_list() = std::move(prl);
                        sendEvent(presetEvt);
                    }

                    // Keep serving IPC commands while GUI event loop blocks on main thread
                    std::atomic<bool> guiDone{false};
                    std::thread guiIpcThread([&]() {
                        while (!guiDone.load(std::memory_order_acquire) &&
                               !g_shutdown.load(std::memory_order_relaxed)) {
                            checkAndRecompensateLatency(/*allowDirectPluginQuery=*/false);
                            rps::host::HostCommand guiCmd;
                            if (!ipcConn->receiveProto(guiCmd, 100)) continue;
                            bool breakIpc = false;
                            if (guiCmd.has_close_gui()) {
                                if (guiCmd.node_id().empty() || guiCmd.node_id() == nodeId) {
                                    guiHost->requestClose();
                                    break;
                                }
                            } else if (guiCmd.has_set_gui_always_on_top()) {
                                if (guiCmd.node_id().empty() || guiCmd.node_id() == nodeId) {
                                    guiHost->setAlwaysOnTop(guiCmd.set_gui_always_on_top().always_on_top());
                                }
                            } else if (!handleControlCommand(guiCmd, guiHost, nodeId, breakIpc)) {
                                if (guiCmd.has_show_gui()) {
                                    rps::host::HostEvent errEvt;
                                    errEvt.set_node_id(guiCmd.node_id());
                                    errEvt.mutable_gui_error()->set_error("busy");
                                    errEvt.mutable_gui_error()->set_details(
                                        "Another plugin GUI is currently open in this slice");
                                    sendEvent(errEvt);
                                }
                            }
                            if (breakIpc) {
                                break;
                            }
                        }
                    });

                    guiHost->runEventLoop(
                        [&](const std::string& reason) {
                            rps::host::HostEvent closedEvt;
                            closedEvt.set_node_id(nodeId);
                            closedEvt.mutable_gui_closed()->set_reason(reason);
                            sendEvent(closedEvt);
                        },
                        [&](std::vector<rps::gui::ParameterValueUpdate> updates) {
                            if (updates.empty()) return;
                            rps::host::HostEvent updEvt;
                            updEvt.set_node_id(nodeId);
                            auto* list = updEvt.mutable_parameter_updates();
                            for (auto& u : updates) {
                                auto* p = list->add_updates();
                                p->set_param_id(std::move(u.paramId));
                                p->set_value(u.value);
                                p->set_display_text(std::move(u.displayText));
                            }
                            sendEvent(updEvt);
                        });

                    guiDone.store(true, std::memory_order_release);
                    if (guiIpcThread.joinable()) guiIpcThread.join();
                    guiHost->destroyGui();
                    report(spdlog::level::info, "Node '{}' GUI closed (audio continues)", nodeId);
                } catch (const std::exception& e) {
                    rps::host::HostEvent errEvt;
                    errEvt.set_node_id(nodeId);
                    errEvt.mutable_gui_error()->set_error("gui_open_failed");
                    errEvt.mutable_gui_error()->set_details(e.what());
                    sendEvent(errEvt);
                }

                // Drain any deferred SwapGraphCommands (e.g. removing the node whose GUI was just closed)
                // strictly on the main thread AFTER destroyGui() has completed.
                std::vector<PendingGuiSwap> deferredSwaps;
                {
                    std::lock_guard<std::mutex> lock(pendingSwapMutex);
                    deferredSwaps.swap(pendingGuiSwaps);
                }
                for (const auto& swap : deferredSwaps) {
                    rps::host::HostEvent evt;
                    evt.set_request_id(swap.requestId);
                    {
                        std::lock_guard<std::mutex> opLock(controlOpMutex);
                        *evt.mutable_swap_graph_result() = executeSwapGraphLocked(swap.graphJson);
                    }
                    sendEvent(evt);
                }
            }
        }
    } else {
        if (!hasAudioEndpoints) {
            report(spdlog::level::warn, "No audio rings configured (no --audio-shm or node shmName).");
        }
        report(spdlog::level::info, "Waiting for shutdown... (Ctrl+C to stop)");
        while (!g_shutdown.load(std::memory_order_relaxed)) {
            checkAndRecompensateLatency();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    // Clean shutdown
    g_shutdown.store(true, std::memory_order_release);
    if (audioThread.joinable()) {
        audioThread.join();
    }
    reclaimRetiredPlans();
    activePlan.reset();
    pendingPlan.reset();

    report(spdlog::level::info, "Graph worker shutting down...");
    safeReleasePlugins(pluginHosts);
    report(spdlog::level::info, "Graph worker exiting");

    return 0;
}

} // namespace rps::coordinator
