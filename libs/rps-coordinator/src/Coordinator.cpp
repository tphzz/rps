#include <rps/coordinator/Coordinator.hpp>
#include <rps/coordinator/GraphSerializer.hpp>
#include <rps/coordinator/LatencyCalculator.hpp>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100)
#pragma warning(disable: 4244)
#pragma warning(disable: 4245)
#endif
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <stdexcept>

namespace rps::coordinator {

namespace {

/// Build a compact, collision-resistant SHM prefix so POSIX semaphore names
/// ("/rps-audio-<prefix>_io-output", "/rps-audio-<prefix>_b0-output") stay
/// within macOS's 31-character PSEMNAMLEN limit.
std::string makeCompactShmPrefix(const std::string& graphId) {
    auto u = boost::uuids::random_generator()();
    uint32_t rand24 = (static_cast<uint32_t>(u.data[0]) << 16)
                    | (static_cast<uint32_t>(u.data[1]) << 8)
                    | static_cast<uint32_t>(u.data[2]);
    std::string shortId = graphId;
    if (shortId.starts_with("graph_")) {
        shortId = "g" + shortId.substr(6);
    } else if (shortId.size() > 4) {
        shortId.resize(4);
    }
    return std::format("{}_{:06x}", shortId, rand24);
}

/// Stamp the external I/O SHM name onto Input/Output nodes that have no explicit shmName.
void stampExternalIoShm(Graph& slice, const std::string& ioShmName) {
    std::vector<std::string> ids;
    ids.reserve(slice.nodeCount());
    for (const auto& [id, _] : slice.nodes()) {
        ids.push_back(id);
    }
    for (const auto& id : ids) {
        auto* node = slice.findNodeMut(id);
        if (!node) continue;
        if (node->type == NodeType::Input && node->inputConfig && node->inputConfig->shmName.empty()) {
            node->inputConfig->shmName = ioShmName;
        } else if (node->type == NodeType::Output && node->outputConfig && node->outputConfig->shmName.empty()) {
            node->outputConfig->shmName = ioShmName;
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

Coordinator::ManagedGraph& Coordinator::findGraph(const std::string& graphId) {
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end()) {
        throw std::runtime_error(std::format("Graph '{}' not found", graphId));
    }
    return it->second;
}

const Coordinator::ManagedGraph& Coordinator::findGraph(const std::string& graphId) const {
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end()) {
        throw std::runtime_error(std::format("Graph '{}' not found", graphId));
    }
    return it->second;
}

void Coordinator::teardownManagedGraph(ManagedGraph& mg) {
    mg.executor.reset();
    for (auto& slice : mg.slices) {
        if (slice) slice->terminate();
    }
    mg.slices.clear();
    mg.nodeToSlice.clear();

    mg.audioRing.reset();
    if (!mg.audioShmName.empty()) {
        rps::audio::SharedAudioRing::remove(mg.audioShmName);
        mg.audioShmName.clear();
    }

    auto bridges = std::move(mg.sliceResult.bridges);
    mg.bridges.clear();
    for (const auto& bridge : bridges) {
        if (!bridge.shmName.empty()) {
            rps::audio::SharedAudioRing::remove(bridge.shmName);
        }
    }
    mg.sliceResult = {};
    mg.state = GraphState::Inactive;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

Coordinator::~Coordinator() {
    // Deactivate all active graphs
    std::lock_guard lock(m_mutex);
    for (auto& [id, mg] : m_graphs) {
        if (mg.state == GraphState::Active) {
            teardownManagedGraph(mg);
        }
    }
}

std::string Coordinator::createGraph(const Graph::Config& config) {
    std::lock_guard lock(m_mutex);
    std::string id = std::format("graph_{}", m_nextGraphId++);

    ManagedGraph mg;
    mg.graph = Graph(config);
    m_graphs.emplace(id, std::move(mg));

    spdlog::info("Coordinator: created graph '{}'", id);
    return id;
}

void Coordinator::destroyGraph(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end()) {
        throw std::runtime_error(std::format("Graph '{}' not found", graphId));
    }

    // Deactivate first if active
    if (it->second.state == GraphState::Active) {
        teardownManagedGraph(it->second);
    }

    m_graphs.erase(it);
    spdlog::info("Coordinator: destroyed graph '{}'", graphId);
}

void Coordinator::setGraphName(const std::string& graphId, const std::string& name) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);
    mg.name = name;
}

// ---------------------------------------------------------------------------
// Node management
// ---------------------------------------------------------------------------

std::string Coordinator::addNode(const std::string& graphId, GraphNode node) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);

    if (mg.state == GraphState::Active) {
        throw std::runtime_error("Cannot add nodes to an active graph");
    }

    std::string nodeId = node.id;
    mg.graph.addNode(std::move(node));
    return nodeId;
}

void Coordinator::removeNode(const std::string& graphId, const std::string& nodeId) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);

    if (mg.state == GraphState::Active) {
        throw std::runtime_error("Cannot remove nodes from an active graph");
    }

    mg.graph.removeNode(nodeId);
}

// ---------------------------------------------------------------------------
// Edge management
// ---------------------------------------------------------------------------

std::string Coordinator::connectNodes(const std::string& graphId,
                                       const std::string& sourceNodeId, uint32_t sourcePort,
                                       const std::string& destNodeId, uint32_t destPort) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);

    if (mg.state == GraphState::Active) {
        throw std::runtime_error("Cannot connect nodes in an active graph");
    }

    return mg.graph.addEdge(sourceNodeId, sourcePort, destNodeId, destPort);
}

void Coordinator::disconnectNodes(const std::string& graphId, const std::string& edgeId) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);

    if (mg.state == GraphState::Active) {
        throw std::runtime_error("Cannot disconnect nodes in an active graph");
    }

    mg.graph.removeEdge(edgeId);
}

// ---------------------------------------------------------------------------
// Validation & Activation
// ---------------------------------------------------------------------------

ValidationResult Coordinator::validateGraph(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    const auto& mg = findGraph(graphId);
    return mg.graph.validate();
}

void Coordinator::activateGraph(const std::string& graphId,
                                 SlicingStrategy strategy,
                                 PluginProcessCallback pluginCallback) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);

    if (mg.state == GraphState::Active) {
        throw std::runtime_error("Graph is already active");
    }

    // Validate first
    auto validation = mg.graph.validate();
    if (!validation.valid) {
        std::string errors;
        for (const auto& e : validation.errors) {
            errors += e.message + "; ";
        }
        throw std::runtime_error(std::format("Graph validation failed: {}", errors));
    }

    mg.strategy = strategy;

    // Generate compact unique SHM prefix for this activation
    const auto shmPrefix = makeCompactShmPrefix(graphId);

    // Slice the graph with prefix-scoped bridge names
    mg.sliceResult = sliceGraph(mg.graph, strategy, shmPrefix);
    if (mg.sliceResult.hasSliceCycle()) {
        mg.sliceResult = {};
        throw std::runtime_error(
            "Graph slicing produced a cycle between slices; check sliceHint assignments");
    }

    // Inspect graph-wide plugin presence and external I/O channel counts
    bool hasPlugins = false;
    uint32_t inChannels = 0;
    uint32_t outChannels = 0;
    for (const auto& [_, node] : mg.graph.nodes()) {
        if (node.type == NodeType::Plugin) {
            hasPlugins = true;
        } else if (node.type == NodeType::Input && inChannels == 0 && !node.outputPorts.empty()) {
            inChannels = node.outputPorts[0].layout.effectiveChannelCount();
        } else if (node.type == NodeType::Output && outChannels == 0 && !node.inputPorts.empty()) {
            outChannels = node.inputPorts[0].layout.effectiveChannelCount();
        }
    }
    uint32_t ringChannels = std::max(inChannels, outChannels);
    if (ringChannels == 0) ringChannels = 2;

    const auto& config = mg.graph.config();

    if (mg.sliceResult.isSingleSlice()) {
        if (!m_hostBinaryPath.empty() && !pluginCallback) {
            // Crash-isolated out-of-process single-slice mode: spawn rps-pluginhost
            const auto ioShmName = std::format("{}_io", shmPrefix);

            spdlog::info("Coordinator: activating graph '{}' out-of-process (single slice, shm='{}', {}ch)",
                         graphId, ioShmName, ringChannels);

            try {
                mg.audioRing = rps::audio::SharedAudioRing::create(
                    ioShmName, config.sampleRate, config.blockSize, ringChannels);
                mg.audioShmName = ioShmName;
            } catch (const std::exception& e) {
                teardownManagedGraph(mg);
                throw std::runtime_error(std::format(
                    "Failed to create shared memory audio ring '{}' for graph '{}': {}",
                    ioShmName, graphId, e.what()));
            }

            stampExternalIoShm(mg.sliceResult.slices[0], ioShmName);
            auto graphJson = GraphSerializer::toJson(mg.sliceResult.slices[0]);
            auto ps = std::make_shared<ProcessSlice>();
            ps->setSliceId(std::format("{}_0", graphId));
            if (!ps->launch(m_hostBinaryPath, graphJson, {ioShmName}, /*enableControlPlane=*/true)) {
                auto diag = ps->recentStderrSummary();
                teardownManagedGraph(mg);
                if (!diag.empty()) {
                    throw std::runtime_error(std::format(
                        "Failed to launch rps-pluginhost for graph '{}': {}", graphId, diag));
                }
                throw std::runtime_error(std::format(
                    "Failed to launch rps-pluginhost for graph '{}'", graphId));
            }
            for (const auto& [nid, _] : mg.sliceResult.slices[0].nodes()) {
                mg.nodeToSlice[nid] = 0;
            }
            mg.slices.push_back(std::move(ps));
        } else if (hasPlugins && !pluginCallback) {
            mg.sliceResult = {};
            throw std::runtime_error(
                "Cannot activate graph containing plugins: host binary path not set. "
                "Call setHostBinaryPath() first.");
        } else {
            // In-process mode (pure-DSP graphs or explicit plugin callback in tests)
            spdlog::info("Coordinator: activating graph '{}' in single-slice in-process mode", graphId);
            mg.executor = std::make_unique<GraphExecutor>();
            mg.executor->prepare(mg.graph, std::move(pluginCallback));
        }
    } else {
        // Multi-slice mode: spawn rps-pluginhost processes with SHM bridges + external I/O ring
        spdlog::info("Coordinator: graph '{}' sliced into {} subgraphs with {} bridges",
                     graphId, mg.sliceResult.slices.size(), mg.sliceResult.bridges.size());

        if (m_hostBinaryPath.empty()) {
            mg.sliceResult = {};
            throw std::runtime_error(
                "Cannot activate multi-slice graph: host binary path not set. "
                "Call setHostBinaryPath() first.");
        }

        // Create external audio I/O ring (InputNode slice reads inputRing; OutputNode slice writes outputRing)
        const auto ioShmName = std::format("{}_io", shmPrefix);
        try {
            mg.audioRing = rps::audio::SharedAudioRing::create(
                ioShmName, config.sampleRate, config.blockSize, ringChannels);
            mg.audioShmName = ioShmName;
        } catch (const std::exception& e) {
            teardownManagedGraph(mg);
            throw std::runtime_error(std::format(
                "Failed to create external audio ring '{}' for graph '{}': {}",
                ioShmName, graphId, e.what()));
        }

        // Stamp external I/O SHM name onto Input/Output nodes across all slices before serializing
        for (auto& slice : mg.sliceResult.slices) {
            stampExternalIoShm(slice, ioShmName);
        }

        // Create SharedAudioRing bridges for inter-slice communication
        for (const auto& bridge : mg.sliceResult.bridges) {
            uint32_t channelCount = 2; // default to stereo
            const auto& sourceSlice = mg.sliceResult.slices[bridge.sourceSlice];
            const auto* sendNode = sourceSlice.findNode(bridge.sendNodeId);
            if (sendNode && sendNode->sendConfig) {
                channelCount = sendNode->sendConfig->layout.effectiveChannelCount();
                if (channelCount == 0) channelCount = 2;
            }

            try {
                auto ring = rps::audio::SharedAudioRing::create(
                    bridge.shmName, config.sampleRate, config.blockSize, channelCount);
                mg.bridges.push_back(std::move(ring));
                spdlog::info("  Bridge: slice {} -> slice {} via '{}' ({}ch)",
                             bridge.sourceSlice, bridge.destSlice,
                             bridge.shmName, channelCount);
            } catch (const std::exception& e) {
                spdlog::error("  Failed to create bridge '{}': {}",
                              bridge.shmName, e.what());
                teardownManagedGraph(mg);
                throw std::runtime_error(std::format(
                    "Failed to create shared memory bridge '{}': {}",
                    bridge.shmName, e.what()));
            }
        }

        // Spawn a ProcessSlice for each subgraph
        for (size_t i = 0; i < mg.sliceResult.slices.size(); ++i) {
            const auto& slice = mg.sliceResult.slices[i];
            spdlog::info("  Slice {}: {} nodes, {} edges",
                         i, slice.nodeCount(), slice.edges().size());

            // Serialize the subgraph to JSON (every Input/Output/Send/Receive node carries its shmName)
            auto sliceJson = GraphSerializer::toJson(slice);

            auto ps = std::make_shared<ProcessSlice>();
            ps->setSliceId(std::format("{}_{}", graphId, i));
            if (!ps->launch(m_hostBinaryPath, sliceJson, {}, /*enableControlPlane=*/true)) {
                auto diag = ps->recentStderrSummary();
                spdlog::error("  Failed to launch slice {}: {}", i, diag);
                teardownManagedGraph(mg);
                if (!diag.empty()) {
                    throw std::runtime_error(std::format(
                        "Failed to launch process for slice {}: {}", i, diag));
                }
                throw std::runtime_error(std::format(
                    "Failed to launch process for slice {}", i));
            }

            for (const auto& [nid, _] : slice.nodes()) {
                mg.nodeToSlice[nid] = i;
            }
            mg.slices.push_back(std::move(ps));
        }

        spdlog::info("Coordinator: {} slices spawned for graph '{}' (io='{}')",
                     mg.slices.size(), graphId, ioShmName);
    }

    mg.state = GraphState::Active;
    spdlog::info("Coordinator: graph '{}' activated", graphId);
}

void Coordinator::deactivateGraph(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);

    if (mg.state != GraphState::Active) {
        throw std::runtime_error("Graph is not active");
    }

    // Tear down executor, slices, and shared memory rings
    teardownManagedGraph(mg);
    spdlog::info("Coordinator: graph '{}' deactivated", graphId);
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

GraphInfo Coordinator::getGraphInfo(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    const auto& mg = findGraph(graphId);

    GraphInfo info;
    info.graphId = graphId;
    info.name = mg.name;
    info.state = mg.state;
    info.nodeCount = static_cast<uint32_t>(mg.graph.nodeCount());
    info.edgeCount = static_cast<uint32_t>(mg.graph.edges().size());
    info.sliceCount = static_cast<uint32_t>(mg.sliceResult.slices.size());
    info.strategy = mg.strategy;
    return info;
}

uint32_t Coordinator::getOutputLatency(const std::string& graphId,
                                        const std::string& outputNodeId) {
    std::lock_guard lock(m_mutex);
    const auto& mg = findGraph(graphId);
    if (mg.state == GraphState::Active && mg.audioRing) {
        uint32_t publishedLat = 0;
        uint32_t gen = 0;
        if (mg.audioRing->readPublishedLatency(publishedLat, gen)) {
            return publishedLat;
        }
    }
    auto latencies = LatencyCalculator::compute(mg.graph);
    auto it = latencies.find(outputNodeId);
    if (it == latencies.end()) return 0;
    return it->second;
}

// ---------------------------------------------------------------------------
// Serialization
// ---------------------------------------------------------------------------

std::string Coordinator::serializeGraph(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    const auto& mg = findGraph(graphId);
    return GraphSerializer::toJson(mg.graph);
}

std::string Coordinator::deserializeGraph(const std::string& jsonData) {
    Graph graph = GraphSerializer::fromJson(jsonData);

    std::lock_guard lock(m_mutex);
    std::string id = std::format("graph_{}", m_nextGraphId++);

    ManagedGraph mg;
    mg.graph = std::move(graph);
    m_graphs.emplace(id, std::move(mg));

    spdlog::info("Coordinator: deserialized graph '{}' from JSON", id);
    return id;
}

// ---------------------------------------------------------------------------
// Direct access
// ---------------------------------------------------------------------------

Graph* Coordinator::getGraph(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    return it != m_graphs.end() ? &it->second.graph : nullptr;
}

const Graph* Coordinator::getGraph(const std::string& graphId) const {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    return it != m_graphs.end() ? &it->second.graph : nullptr;
}

GraphExecutor* Coordinator::getExecutor(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end() || !it->second.executor) return nullptr;
    return it->second.executor.get();
}

rps::audio::SharedAudioRing* Coordinator::getAudioRing(const std::string& graphId) {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end() || it->second.state != GraphState::Active || !it->second.audioRing) {
        return nullptr;
    }
    return it->second.audioRing.get();
}

std::string Coordinator::getAudioShmName(const std::string& graphId) const {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end() || it->second.state != GraphState::Active) {
        return {};
    }
    return it->second.audioShmName;
}

bool Coordinator::isGraphRunning(const std::string& graphId) const {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end() || it->second.state != GraphState::Active) {
        return false;
    }
    if (!it->second.slices.empty()) {
        for (const auto& slice : it->second.slices) {
            if (!slice || !slice->isRunning()) {
                return false;
            }
        }
        return true;
    }
    return it->second.executor != nullptr;
}

std::string Coordinator::getSliceDiagnostics(const std::string& graphId) const {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end()) {
        return {};
    }
    std::string summary;
    for (const auto& slice : it->second.slices) {
        if (!slice || !slice->isRunning()) {
            if (!summary.empty()) summary += "; ";
            if (slice) {
                summary += std::format("slice '{}' stopped", slice->sliceId());
                auto err = slice->recentStderrSummary();
                if (!err.empty()) {
                    summary += std::format(" (stderr: {})", err);
                }
            }
        }
    }
    return summary;
}

// ---------------------------------------------------------------------------
// Per-node control plane
// ---------------------------------------------------------------------------

std::shared_ptr<ProcessSlice> Coordinator::getSliceForNode(
    const std::string& graphId, const std::string& nodeId) const {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end() || it->second.state != GraphState::Active) {
        return nullptr;
    }
    auto mapIt = it->second.nodeToSlice.find(nodeId);
    if (mapIt == it->second.nodeToSlice.end()) {
        return nullptr;
    }
    const size_t idx = mapIt->second;
    if (idx >= it->second.slices.size()) {
        return nullptr;
    }
    return it->second.slices[idx];
}

bool Coordinator::sendNodeCommand(const std::string& graphId,
                                   const std::string& nodeId,
                                   rps::host::HostCommand cmd) {
    auto slice = getSliceForNode(graphId, nodeId);
    if (!slice) return false;
    cmd.set_node_id(nodeId);
    return slice->sendCommand(cmd);
}

std::optional<rps::host::HostEvent> Coordinator::sendNodeRequest(
    const std::string& graphId,
    const std::string& nodeId,
    rps::host::HostCommand cmd,
    uint32_t timeoutMs) {
    auto slice = getSliceForNode(graphId, nodeId);
    if (!slice) return std::nullopt;
    cmd.set_node_id(nodeId);
    return slice->sendRequest(std::move(cmd), timeoutMs);
}

bool Coordinator::subscribeNodeEvents(const std::string& graphId,
                                       const std::string& nodeId,
                                       ProcessSlice::EventCallback cb) {
    auto slice = getSliceForNode(graphId, nodeId);
    if (!slice) return false;
    slice->subscribeNodeEvents(nodeId, std::move(cb));
    return true;
}

void Coordinator::unsubscribeNodeEvents(const std::string& graphId,
                                         const std::string& nodeId) {
    auto slice = getSliceForNode(graphId, nodeId);
    if (slice) {
        slice->unsubscribeNodeEvents(nodeId);
    }
}

// ---------------------------------------------------------------------------
// Live dynamic mutation (Slice 5)
// ---------------------------------------------------------------------------

void Coordinator::swapActiveGraph(const std::string& graphId, Graph updatedGraph) {
    auto val = updatedGraph.validate();
    if (!val.valid) {
        std::string errors;
        for (const auto& e : val.errors) errors += e.message + "; ";
        throw std::runtime_error(std::format("Live graph swap validation failed: {}", errors));
    }

    std::shared_ptr<ProcessSlice> targetSlice;
    std::string ioShmName;

    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        if (mg.state != GraphState::Active) {
            throw std::runtime_error("Cannot live-swap an inactive graph");
        }
        if (mg.executor) {
            mg.graph = std::move(updatedGraph);
            auto newExec = std::make_unique<GraphExecutor>();
            newExec->prepare(mg.graph);
            mg.executor = std::move(newExec);
            return;
        }
        if (mg.slices.size() != 1) {
            throw std::runtime_error(
                "Live graph swap is currently supported on single-slice active graphs; "
                "deactivate and reactivate for multi-slice topology changes");
        }
        targetSlice = mg.slices[0];
        ioShmName = mg.audioShmName;
    }

    Graph wireGraph = updatedGraph;
    stampExternalIoShm(wireGraph, ioShmName);

    rps::host::HostCommand cmd;
    cmd.mutable_swap_graph()->set_graph_json(GraphSerializer::toJson(wireGraph));
    auto reply = targetSlice->sendRequest(std::move(cmd), 15000);
    if (!reply || !reply->has_swap_graph_result() || !reply->swap_graph_result().success()) {
        std::string err = (reply && reply->has_swap_graph_result())
            ? reply->swap_graph_result().error()
            : "worker did not respond to swap request";
        throw std::runtime_error(std::format("Live graph swap failed: {}", err));
    }

    // Commit updated graph & node-to-slice map under mutex
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it != m_graphs.end() && it->second.state == GraphState::Active) {
        it->second.graph = std::move(updatedGraph);
        it->second.nodeToSlice.clear();
        for (const auto& [nid, _] : it->second.graph.nodes()) {
            it->second.nodeToSlice[nid] = 0;
        }
    }
    spdlog::info("Coordinator: live-swapped active graph '{}'", graphId);
}

} // namespace rps::coordinator
