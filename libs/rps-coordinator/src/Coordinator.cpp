#include <rps/coordinator/Coordinator.hpp>
#include <rps/coordinator/ChannelFormat.hpp>
#include <rps/coordinator/GraphSerializer.hpp>
#include <rps/coordinator/LatencyCalculator.hpp>
#include <rps/coordinator/PdcInserter.hpp>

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
#include <cmath>
#include <format>
#include <future>
#include <stdexcept>
#include <unordered_set>

namespace rps::coordinator {

namespace {

constexpr uint32_t kMaxDelaySamples = 480000;

int64_t nowEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

/// Build a compact, collision-resistant SHM prefix so POSIX semaphore names
/// ("/rps-audio-<prefix>_io-output", "/rps-audio-<prefix>_b999-output") stay
/// within macOS's 31-character PSEMNAMLEN limit across live-swap bridge generations.
std::string makeCompactShmPrefix(const std::string& graphId) {
    auto u = boost::uuids::random_generator()();
    uint32_t rand20 = ((static_cast<uint32_t>(u.data[0]) << 12)
                     | (static_cast<uint32_t>(u.data[1]) << 4)
                     | (static_cast<uint32_t>(u.data[2]) >> 4)) & 0xFFFFFu;
    std::string shortId = graphId;
    if (shortId.starts_with("graph_")) {
        shortId = "g" + shortId.substr(6);
    } else if (shortId.size() > 4) {
        shortId.resize(4);
    }
    return std::format("{}_{:05x}", shortId, rand20);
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

/// Identify which slice keys own the external inputRing and outputRing for @p ioShmName.
std::pair<std::string, std::string> findExternalIoOwners(
    const SliceResult& sr, const std::string& ioShmName) {
    std::string inputOwner;
    std::string outputOwner;
    for (size_t i = 0; i < sr.slices.size() && i < sr.sliceKeys.size(); ++i) {
        const auto& slice = sr.slices[i];
        const auto& key = sr.sliceKeys[i];
        for (const auto& [_, node] : slice.nodes()) {
            if (node.type == NodeType::Input && node.inputConfig &&
                (node.inputConfig->shmName.empty() || node.inputConfig->shmName == ioShmName)) {
                if (inputOwner.empty()) inputOwner = key;
            } else if (node.type == NodeType::Output && node.outputConfig &&
                       (node.outputConfig->shmName.empty() || node.outputConfig->shmName == ioShmName)) {
                if (outputOwner.empty()) outputOwner = key;
            }
        }
    }
    return {std::move(inputOwner), std::move(outputOwner)};
}

/// Build a dormant seed subgraph containing only non-endpoint nodes (e.g. PluginNodes)
/// so a newly spawned worker can load plugins off-RT without touching external I/O rings yet.
std::optional<Graph> makeDormantSeedGraph(const Graph& slice) {
    Graph seed(slice.config());
    for (const auto& [_, node] : slice.nodes()) {
        if (node.type == NodeType::Input || node.type == NodeType::Output ||
            node.type == NodeType::SidechainInput ||
            node.type == NodeType::Send || node.type == NodeType::Receive) {
            continue;
        }
        seed.addNode(node);
    }
    if (seed.nodeCount() == 0) {
        return std::nullopt;
    }
    return seed;
}

/// Build a temporary copy of @p slice with external OutputNodes stripped (used only for
/// mutual Input<->Output SPSC handoffs between two surviving slices).
std::optional<Graph> makeOutputStrippedGraph(const Graph& slice, const std::string& ioShmName) {
    Graph copy = slice;
    std::vector<std::string> toRemove;
    for (const auto& [id, node] : copy.nodes()) {
        if (node.type == NodeType::Output && node.outputConfig &&
            (node.outputConfig->shmName.empty() || node.outputConfig->shmName == ioShmName)) {
            toRemove.push_back(id);
        }
    }
    for (const auto& id : toRemove) {
        copy.removeNode(id);
    }
    if (copy.nodeCount() == 0) {
        return std::nullopt;
    }
    return copy;
}

std::string sendSwapToSlice(const std::shared_ptr<ProcessSlice>& slice,
                            const std::string& sliceJson) {
    if (!slice) {
        return "target slice process is null";
    }
    rps::host::HostCommand cmd;
    cmd.mutable_swap_graph()->set_graph_json(sliceJson);
    auto reply = slice->sendRequest(std::move(cmd), 15000);
    if (!reply || !reply->has_swap_graph_result() || !reply->swap_graph_result().success()) {
        return (reply && reply->has_swap_graph_result())
            ? reply->swap_graph_result().error()
            : "worker did not respond to swap request";
    }
    return {};
}

void applyRemoveNode(Graph& g, const std::string& nodeId, bool healBypass) {
    if (!g.findNode(nodeId)) {
        throw std::invalid_argument(std::format("Node '{}' not found in graph", nodeId));
    }

    if (healBypass) {
        auto inEdges = g.edgesTo(nodeId);
        auto outEdges = g.edgesFrom(nodeId);
        if (inEdges.size() == 1 && !outEdges.empty()) {
            Edge inCopy = *inEdges[0];
            std::vector<Edge> outCopies;
            outCopies.reserve(outEdges.size());
            for (const auto* oe : outEdges) {
                outCopies.push_back(*oe);
            }

            std::optional<ChannelLayout> srcLayout;
            if (const auto* srcNode = g.findNode(inCopy.sourceNodeId);
                srcNode && inCopy.sourcePort < srcNode->outputPorts.size()) {
                srcLayout = srcNode->outputPorts[inCopy.sourcePort].layout;
            }

            g.removeNode(nodeId);

            bool srcStillFansOut = false;
            for (const auto* existing : g.edgesFrom(inCopy.sourceNodeId)) {
                if (existing->sourcePort == inCopy.sourcePort) {
                    srcStillFansOut = true;
                    break;
                }
            }

            for (const auto& oe : outCopies) {
                if (inCopy.sourceNodeId == oe.destNodeId) continue; // Avoid self-loop
                const auto* dstNode = g.findNode(oe.destNodeId);
                if (!dstNode || oe.destPort >= dstNode->inputPorts.size()) continue;
                if (srcLayout && !areLayoutsCompatible(*srcLayout, dstNode->inputPorts[oe.destPort].layout)) {
                    continue;
                }
                bool duplicateExists = false;
                bool destHasOtherInput = false;
                for (const auto* existing : g.edgesTo(oe.destNodeId)) {
                    if (existing->destPort == oe.destPort) {
                        destHasOtherInput = true;
                        if (existing->sourceNodeId == inCopy.sourceNodeId &&
                            existing->sourcePort == inCopy.sourcePort) {
                            duplicateExists = true;
                            break;
                        }
                    }
                }
                // Avoid duplicate edges and avoid creating a raw dry parallel wire when
                // deleting a single-node parallel branch between a fan-out split and fan-in merge.
                if (duplicateExists || (srcStillFansOut && destHasOtherInput)) {
                    continue;
                }
                g.addEdge(inCopy.sourceNodeId, inCopy.sourcePort, oe.destNodeId, oe.destPort);
            }
            return;
        }
    }

    g.removeNode(nodeId);
}

std::string applyConnectNodes(Graph& g,
                              const std::string& sourceNodeId, uint32_t sourcePort,
                              const std::string& destNodeId, uint32_t destPort,
                              bool replaceExisting) {
    const auto* src = g.findNode(sourceNodeId);
    if (!src) {
        throw std::invalid_argument(std::format("Source node '{}' not found", sourceNodeId));
    }
    const auto* dst = g.findNode(destNodeId);
    if (!dst) {
        throw std::invalid_argument(std::format("Destination node '{}' not found", destNodeId));
    }
    if (sourcePort >= src->outputPorts.size()) {
        throw std::invalid_argument(
            std::format("Source node '{}' has no output port {}", sourceNodeId, sourcePort));
    }
    if (destPort >= dst->inputPorts.size()) {
        throw std::invalid_argument(
            std::format("Destination node '{}' has no input port {}", destNodeId, destPort));
    }

    if (replaceExisting) {
        const auto& srcLayout = src->outputPorts[sourcePort].layout;
        const auto& dstLayout = dst->inputPorts[destPort].layout;
        if (!areLayoutsCompatible(srcLayout, dstLayout)) {
            throw std::invalid_argument(std::format(
                "Channel mismatch: {}→{} ({}ch → {}ch)",
                sourceNodeId, destNodeId,
                srcLayout.effectiveChannelCount(), dstLayout.effectiveChannelCount()));
        }
        std::vector<std::string> toRemove;
        for (const auto* e : g.edgesTo(destNodeId)) {
            if (e->destPort == destPort) {
                toRemove.push_back(e->id);
            }
        }
        for (const auto& eid : toRemove) {
            g.removeEdge(eid);
        }
    } else {
        for (const auto* e : g.edgesTo(destNodeId)) {
            if (e->sourceNodeId == sourceNodeId &&
                e->sourcePort == sourcePort &&
                e->destPort == destPort) {
                throw std::invalid_argument(std::format(
                    "Connection '{}:{}' → '{}:{}' already exists",
                    sourceNodeId, sourcePort, destNodeId, destPort));
            }
        }
    }

    return g.addEdge(sourceNodeId, sourcePort, destNodeId, destPort);
}

Coordinator::InsertOnEdgeResult applyInsertNodeOnEdge(
    Graph& g,
    GraphNode node,
    const std::string& edgeId,
    uint32_t nodeInputPort,
    uint32_t nodeOutputPort) {

    auto edgeIt = std::ranges::find_if(g.edges(), [&](const Edge& e) { return e.id == edgeId; });
    if (edgeIt == g.edges().end()) {
        throw std::invalid_argument(std::format("Edge '{}' not found in graph", edgeId));
    }
    Edge targetEdge = *edgeIt; // Copy before mutating g.edges()

    if (nodeInputPort >= node.inputPorts.size()) {
        throw std::invalid_argument(
            std::format("Inserted node '{}' has no input port {}", node.id, nodeInputPort));
    }
    if (nodeOutputPort >= node.outputPorts.size()) {
        throw std::invalid_argument(
            std::format("Inserted node '{}' has no output port {}", node.id, nodeOutputPort));
    }

    const auto* src = g.findNode(targetEdge.sourceNodeId);
    const auto* dst = g.findNode(targetEdge.destNodeId);
    if (!src || !dst) {
        throw std::invalid_argument(std::format("Endpoints of edge '{}' not found", edgeId));
    }

    const auto& srcLayout = src->outputPorts[targetEdge.sourcePort].layout;
    const auto& nodeInLayout = node.inputPorts[nodeInputPort].layout;
    if (!areLayoutsCompatible(srcLayout, nodeInLayout)) {
        throw std::invalid_argument(std::format(
            "Channel mismatch into '{}': {}ch → {}ch",
            node.id, srcLayout.effectiveChannelCount(), nodeInLayout.effectiveChannelCount()));
    }
    const auto& nodeOutLayout = node.outputPorts[nodeOutputPort].layout;
    const auto& dstLayout = dst->inputPorts[targetEdge.destPort].layout;
    if (!areLayoutsCompatible(nodeOutLayout, dstLayout)) {
        throw std::invalid_argument(std::format(
            "Channel mismatch out of '{}': {}ch → {}ch",
            node.id, nodeOutLayout.effectiveChannelCount(), dstLayout.effectiveChannelCount()));
    }

    std::string nodeId = node.id;
    g.addNode(std::move(node));
    g.removeEdge(targetEdge.id);
    std::string inEdgeId = g.addEdge(targetEdge.sourceNodeId, targetEdge.sourcePort, nodeId, nodeInputPort);
    std::string outEdgeId = g.addEdge(nodeId, nodeOutputPort, targetEdge.destNodeId, targetEdge.destPort);
    return {std::move(nodeId), std::move(inEdgeId), std::move(outEdgeId)};
}

} // namespace

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

std::shared_ptr<std::mutex> Coordinator::getMutationMutex(const std::string& graphId) const {
    std::lock_guard lock(m_mutex);
    const auto& mg = findGraph(graphId);
    return mg.mutationMutex;
}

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
    ++mg.activationEpoch;
    mg.executor.reset();
    mg.pluginCallback = nullptr;
    for (auto& slice : mg.slices) {
        if (slice) slice->terminate();
    }
    mg.slices.clear();
    mg.slicesByKey.clear();
    mg.sliceJsonByKey.clear();
    mg.sliceHealthByKey.clear();
    mg.nodeToSlice.clear();

    mg.audioRing.reset();
    if (!mg.audioShmName.empty()) {
        rps::audio::SharedAudioRing::remove(mg.audioShmName);
        mg.audioShmName.clear();
    }

    std::unordered_set<std::string> bridgeNames;
    for (const auto& [name, _] : mg.bridgeRingsByName) {
        if (!name.empty()) bridgeNames.insert(name);
    }
    for (const auto& bridge : mg.sliceResult.bridges) {
        if (!bridge.shmName.empty()) bridgeNames.insert(bridge.shmName);
    }
    mg.bridgeRingsByName.clear();
    for (const auto& shmName : bridgeNames) {
        rps::audio::SharedAudioRing::remove(shmName);
    }

    mg.sliceResult = {};
    mg.shmPrefix.clear();
    mg.nextBridgeIndex = 0;
    mg.nextSliceSeq = 0;
    mg.state = GraphState::Inactive;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

Coordinator::~Coordinator() {
    // Stop and join watchdog BEFORE tearing down graphs so it never accesses torn-down state
    {
        std::lock_guard lk(m_watchdogMutex);
        m_watchdogStop = true;
        ++m_watchdogWakeEpoch;
    }
    m_watchdogCv.notify_all();
    if (m_watchdogThread.joinable()) {
        m_watchdogThread.join();
    }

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
    mg.mutationMutex = std::make_shared<std::mutex>();
    m_graphs.emplace(id, std::move(mg));

    spdlog::info("Coordinator: created graph '{}'", id);
    return id;
}

void Coordinator::destroyGraph(const std::string& graphId) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);
    bool wasActive = false;
    {
        std::lock_guard lock(m_mutex);
        auto it = m_graphs.find(graphId);
        if (it == m_graphs.end()) {
            throw std::runtime_error(std::format("Graph '{}' not found", graphId));
        }

        // Deactivate first if active
        if (it->second.state == GraphState::Active) {
            wasActive = true;
            teardownManagedGraph(it->second);
        }

        m_graphs.erase(it);
    }
    if (wasActive) {
        notifyWatchdogWake();
        GraphHealthEvent ev;
        ev.type = GraphHealthEventType::GraphDeactivated;
        ev.graphId = graphId;
        ev.timestampMs = nowEpochMs();
        emitGraphEvent(ev);
    }
    {
        std::lock_guard evLock(m_eventMutex);
        m_eventSubscribers.erase(graphId);
    }
    spdlog::info("Coordinator: destroyed graph '{}'", graphId);
}

void Coordinator::setGraphName(const std::string& graphId, const std::string& name) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);
    mg.name = name;
}

// ---------------------------------------------------------------------------
// Node management (inactive or live active)
// ---------------------------------------------------------------------------

std::string Coordinator::addNode(const std::string& graphId, GraphNode node) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    Graph candidate;
    bool isActive = false;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        if (mg.state == GraphState::Inactive) {
            std::string nodeId = node.id;
            mg.graph.addNode(std::move(node));
            return nodeId;
        }
        isActive = true;
        candidate = mg.graph;
    }

    (void)isActive;
    std::string nodeId = node.id;
    candidate.addNode(std::move(node));
    swapActiveGraphWithMutationLock(graphId, std::move(candidate));
    return nodeId;
}

void Coordinator::removeNode(const std::string& graphId, const std::string& nodeId, bool healBypass) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    Graph candidate;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        if (mg.state == GraphState::Inactive) {
            Graph copy = mg.graph;
            applyRemoveNode(copy, nodeId, healBypass);
            mg.graph = std::move(copy);
            return;
        }
        candidate = mg.graph;
    }

    applyRemoveNode(candidate, nodeId, healBypass);
    swapActiveGraphWithMutationLock(graphId, std::move(candidate));
}

// ---------------------------------------------------------------------------
// Edge management (inactive or live active)
// ---------------------------------------------------------------------------

std::string Coordinator::connectNodes(const std::string& graphId,
                                       const std::string& sourceNodeId, uint32_t sourcePort,
                                       const std::string& destNodeId, uint32_t destPort,
                                       bool replaceExisting) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    Graph candidate;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        if (mg.state == GraphState::Inactive) {
            Graph copy = mg.graph;
            auto edgeId = applyConnectNodes(copy, sourceNodeId, sourcePort, destNodeId, destPort, replaceExisting);
            mg.graph = std::move(copy);
            return edgeId;
        }
        candidate = mg.graph;
    }

    auto edgeId = applyConnectNodes(candidate, sourceNodeId, sourcePort, destNodeId, destPort, replaceExisting);
    swapActiveGraphWithMutationLock(graphId, std::move(candidate));
    return edgeId;
}

void Coordinator::disconnectNodes(const std::string& graphId, const std::string& edgeId) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    Graph candidate;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        if (mg.state == GraphState::Inactive) {
            mg.graph.removeEdge(edgeId);
            return;
        }
        candidate = mg.graph;
    }

    candidate.removeEdge(edgeId);
    swapActiveGraphWithMutationLock(graphId, std::move(candidate));
}

Coordinator::InsertOnEdgeResult Coordinator::insertNodeOnEdge(
    const std::string& graphId,
    GraphNode node,
    const std::string& edgeId,
    uint32_t nodeInputPort,
    uint32_t nodeOutputPort) {

    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    Graph candidate;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        if (mg.state == GraphState::Inactive) {
            Graph copy = mg.graph;
            auto res = applyInsertNodeOnEdge(copy, std::move(node), edgeId, nodeInputPort, nodeOutputPort);
            mg.graph = std::move(copy);
            return res;
        }
        candidate = mg.graph;
    }

    auto res = applyInsertNodeOnEdge(candidate, std::move(node), edgeId, nodeInputPort, nodeOutputPort);
    swapActiveGraphWithMutationLock(graphId, std::move(candidate));
    return res;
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
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);

    if (mg.state == GraphState::Active) {
        throw std::runtime_error("Graph is already active");
    }

    // Validate with Live mode (permits dormant/unwired nodes ready for live patching)
    auto validation = mg.graph.validate(ValidationMode::Live);
    if (!validation.valid) {
        std::string errors;
        for (const auto& e : validation.errors) {
            errors += e.message + "; ";
        }
        throw std::runtime_error(std::format("Graph validation failed: {}", errors));
    }

    mg.strategy = strategy;
    ++mg.activationEpoch;
    const uint64_t currentEpoch = mg.activationEpoch;
    mg.shmPrefix = makeCompactShmPrefix(graphId);
    mg.nextBridgeIndex = 0;
    mg.nextSliceSeq = 0;

    // Slice the graph with prefix-scoped bridge names and monotonic bridge indices
    mg.sliceResult = sliceGraph(mg.graph, strategy, mg.shmPrefix, {}, &mg.nextBridgeIndex);
    if (mg.sliceResult.hasSliceCycle()) {
        mg.sliceResult = {};
        mg.shmPrefix.clear();
        mg.nextBridgeIndex = 0;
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

    if (mg.sliceResult.isSingleSlice() && (m_hostBinaryPath.empty() || pluginCallback)) {
        if (hasPlugins && !pluginCallback) {
            mg.sliceResult = {};
            mg.shmPrefix.clear();
            mg.nextBridgeIndex = 0;
            throw std::runtime_error(
                "Cannot activate graph containing plugins: host binary path not set. "
                "Call setHostBinaryPath() first.");
        }
        // In-process mode (pure-DSP graphs or explicit plugin callback in tests)
        spdlog::info("Coordinator: activating graph '{}' in single-slice in-process mode", graphId);
        mg.pluginCallback = std::move(pluginCallback);
        mg.executor = std::make_unique<GraphExecutor>();
        mg.executor->prepare(mg.graph, mg.pluginCallback);
    } else {
        // Out-of-process mode (unified path for single-slice and multi-slice)
        if (m_hostBinaryPath.empty()) {
            mg.sliceResult = {};
            mg.shmPrefix.clear();
            mg.nextBridgeIndex = 0;
            throw std::runtime_error(
                "Cannot activate multi-slice graph: host binary path not set. "
                "Call setHostBinaryPath() first.");
        }

        const auto ioShmName = std::format("{}_io", mg.shmPrefix);
        spdlog::info("Coordinator: activating graph '{}' out-of-process ({} slice(s), {} bridge(s), io='{}', {}ch)",
                     graphId, mg.sliceResult.slices.size(), mg.sliceResult.bridges.size(), ioShmName, ringChannels);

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
            uint32_t channelCount = bridge.channelCount > 0 ? bridge.channelCount : 2;
            try {
                auto ring = rps::audio::SharedAudioRing::create(
                    bridge.shmName, config.sampleRate, config.blockSize, channelCount);
                mg.bridgeRingsByName.emplace(bridge.shmName, std::move(ring));
                spdlog::info("  Bridge: slice {} -> slice {} via '{}' ({}ch)",
                             bridge.sourceSlice, bridge.destSlice,
                             bridge.shmName, channelCount);
            } catch (const std::exception& e) {
                spdlog::error("  Failed to create bridge '{}': {}", bridge.shmName, e.what());
                teardownManagedGraph(mg);
                throw std::runtime_error(std::format(
                    "Failed to create shared memory bridge '{}': {}",
                    bridge.shmName, e.what()));
            }
        }

        // Ensure background watchdog is running for out-of-process crash monitoring
        ensureWatchdogStarted();

        // Spawn a ProcessSlice for each subgraph
        const auto launchTime = std::chrono::steady_clock::now();
        for (size_t i = 0; i < mg.sliceResult.slices.size(); ++i) {
            const auto& slice = mg.sliceResult.slices[i];
            const std::string sliceKey = (i < mg.sliceResult.sliceKeys.size())
                ? mg.sliceResult.sliceKeys[i]
                : std::format("slice:{}", i);
            auto sliceJson = GraphSerializer::toJson(slice);

            auto ps = std::make_shared<ProcessSlice>();
            ps->setSliceId(std::format("{}_{}", graphId, mg.nextSliceSeq++));
            attachCrashWatcher(ps, graphId, currentEpoch, sliceKey);
            if (!ps->launch(m_hostBinaryPath, sliceJson, {}, /*enableControlPlane=*/true)) {
                auto diag = ps->recentStderrSummary();
                spdlog::error("  Failed to launch slice {} ('{}'): {}", i, sliceKey, diag);
                teardownManagedGraph(mg);
                if (!diag.empty()) {
                    throw std::runtime_error(std::format(
                        "Failed to launch process for slice {}: {}", i, diag));
                }
                throw std::runtime_error(std::format(
                    "Failed to launch process for slice {}", i));
            }

            // Re-apply session-only delta flags if configured while inactive
            for (const auto& [nid, snode] : slice.nodes()) {
                mg.nodeToSlice[nid] = i;
                if (const auto* orig = mg.graph.findNode(nid); orig && orig->delta && nodeSupportsDelta(*orig)) {
                    rps::host::HostCommand dcmd;
                    dcmd.set_node_id(nid);
                    dcmd.mutable_set_node_delta()->set_delta(true);
                    (void)ps->sendRequest(std::move(dcmd), 3000);
                }
            }
            mg.slicesByKey[sliceKey] = ps;
            mg.sliceJsonByKey[sliceKey] = std::move(sliceJson);
            mg.sliceHealthByKey[sliceKey] = SliceHealthTracker{0, 0, launchTime};
            mg.slices.push_back(std::move(ps));
        }

        spdlog::info("Coordinator: {} slice(s) spawned for graph '{}' (io='{}')",
                     mg.slices.size(), graphId, ioShmName);
    }

    mg.state = GraphState::Active;
    spdlog::info("Coordinator: graph '{}' activated", graphId);
}

void Coordinator::deactivateGraph(const std::string& graphId) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);

        if (mg.state != GraphState::Active) {
            throw std::runtime_error("Graph is not active");
        }

        // Tear down executor, slices, and shared memory rings
        teardownManagedGraph(mg);
    }
    notifyWatchdogWake();
    GraphHealthEvent ev;
    ev.type = GraphHealthEventType::GraphDeactivated;
    ev.graphId = graphId;
    ev.timestampMs = nowEpochMs();
    emitGraphEvent(ev);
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

std::vector<GraphInfo> Coordinator::listGraphs() const {
    std::lock_guard lock(m_mutex);
    std::vector<GraphInfo> result;
    result.reserve(m_graphs.size());
    for (const auto& [graphId, mg] : m_graphs) {
        GraphInfo info;
        info.graphId = graphId;
        info.name = mg.name;
        info.state = mg.state;
        info.nodeCount = static_cast<uint32_t>(mg.graph.nodeCount());
        info.edgeCount = static_cast<uint32_t>(mg.graph.edges().size());
        info.sliceCount = static_cast<uint32_t>(mg.sliceResult.slices.size());
        info.strategy = mg.strategy;
        result.push_back(std::move(info));
    }
    std::sort(result.begin(), result.end(),
              [](const GraphInfo& a, const GraphInfo& b) { return a.graphId < b.graphId; });
    return result;
}

GraphTelemetry Coordinator::getGraphTelemetry(
    const std::string& graphId,
    std::optional<SlicingStrategy> previewStrategy) const {

    // Snapshot coordinator state under lock so we never hold m_mutex across IPC calls.
    Graph graphCopy;
    GraphState state = GraphState::Inactive;
    SlicingStrategy strategy = SlicingStrategy::Performance;
    SliceResult sliceResultCopy;
    std::vector<std::shared_ptr<ProcessSlice>> slicesCopy;
    std::unordered_map<std::string, size_t> nodeToSliceCopy;
    std::string audioShmName;
    bool hasPublishedOutputLat = false;
    uint32_t publishedOutputLat = 0;
    std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> bridgeRingInfo; // shm -> {lat, ch}
    std::unordered_map<std::string, uint32_t> sliceRestartCounts;

    {
        std::lock_guard lock(m_mutex);
        const auto& mg = findGraph(graphId);
        graphCopy = mg.graph;
        state = mg.state;
        strategy = mg.strategy;
        sliceResultCopy = mg.sliceResult;
        slicesCopy = mg.slices;
        nodeToSliceCopy = mg.nodeToSlice;
        audioShmName = mg.audioShmName;
        for (const auto& [sKey, tr] : mg.sliceHealthByKey) {
            sliceRestartCounts[sKey] = tr.totalRestarts;
        }

        if (mg.state == GraphState::Active && mg.audioRing) {
            uint32_t lat = 0;
            uint32_t gen = 0;
            if (mg.audioRing->readPublishedLatency(lat, gen)) {
                hasPublishedOutputLat = true;
                publishedOutputLat = lat;
            }
        }
        for (const auto& [name, ring] : mg.bridgeRingsByName) {
            if (!ring) continue;
            uint32_t lat = 0;
            uint32_t gen = 0;
            (void)ring->readPublishedLatency(lat, gen);
            bridgeRingInfo[name] = {lat, ring->header().numChannels};
        }
    }

    GraphTelemetry telemetry;
    telemetry.sampleRate = graphCopy.config().sampleRate;
    telemetry.blockSize = graphCopy.config().blockSize;
    telemetry.audioShmName = audioShmName;

    auto findLogicalEdgeId = [&](const std::string& srcNode, uint32_t srcPort,
                                 const std::string& dstNode, uint32_t dstPort) -> std::string {
        for (const auto& e : graphCopy.edges()) {
            if (e.sourceNodeId == srcNode && e.sourcePort == srcPort &&
                e.destNodeId == dstNode && e.destPort == dstPort) {
                return e.id;
            }
        }
        return {};
    };

    // Seed baseline own latencies, bypass, and session-only delta states from graph definitions
    for (const auto& [nid, node] : graphCopy.nodes()) {
        uint32_t own = node.latencySamples;
        if (node.type == NodeType::Delay && node.delayConfig) {
            own = node.delayConfig->delaySamples;
        }
        telemetry.nodeOwnLatency[nid] = own;
        telemetry.nodeSliceIndex[nid] = -1;
        telemetry.nodeBypassed[nid] = node.bypassed ||
            (node.type == NodeType::Gain && node.gainConfig && node.gainConfig->bypass);
        telemetry.nodeDelta[nid] = node.delta && !telemetry.nodeBypassed[nid];
    }

    // Helper: inspect SliceResult bridges to build BridgeTelemetry & logical-endpoint maps
    struct EndpointRef {
        std::string nodeId;
        uint32_t port = 0;
    };
    std::unordered_map<std::string, EndpointRef> receiveToOrigSrc;
    std::unordered_map<std::string, EndpointRef> sendToOrigDst;

    auto populateBridgesFromSliceResult = [&](const SliceResult& sr) {
        for (const auto& br : sr.bridges) {
            BridgeTelemetry bt;
            bt.shmName = br.shmName;
            bt.sourceSliceIndex = br.sourceSlice;
            bt.destSliceIndex = br.destSlice;

            if (br.sourceSlice < sr.slices.size()) {
                const auto& srcSlice = sr.slices[br.sourceSlice];
                auto inEdges = srcSlice.edgesTo(br.sendNodeId);
                if (!inEdges.empty()) {
                    bt.sourceNodeId = inEdges[0]->sourceNodeId;
                    bt.sourcePort = inEdges[0]->sourcePort;
                }
                if (const auto* sendNode = srcSlice.findNode(br.sendNodeId);
                    sendNode && sendNode->sendConfig) {
                    bt.channelCount = sendNode->sendConfig->layout.effectiveChannelCount();
                }
            }
            if (br.destSlice < sr.slices.size()) {
                const auto& dstSlice = sr.slices[br.destSlice];
                auto outEdges = dstSlice.edgesFrom(br.receiveNodeId);
                if (!outEdges.empty()) {
                    bt.destNodeId = outEdges[0]->destNodeId;
                    bt.destPort = outEdges[0]->destPort;
                }
            }

            if (auto it = bridgeRingInfo.find(br.shmName); it != bridgeRingInfo.end()) {
                bt.latencySamples = it->second.first;
                if (it->second.second > 0) bt.channelCount = it->second.second;
            }

            if (!bt.sourceNodeId.empty()) {
                receiveToOrigSrc[br.receiveNodeId] = {bt.sourceNodeId, bt.sourcePort};
            }
            if (!bt.destNodeId.empty()) {
                sendToOrigDst[br.sendNodeId] = {bt.destNodeId, bt.destPort};
            }

            if (const auto edgeId = findLogicalEdgeId(
                    bt.sourceNodeId, bt.sourcePort, bt.destNodeId, bt.destPort);
                !edgeId.empty()) {
                auto& et = telemetry.edgeTelemetry[edgeId];
                et.isCrossSlice = true;
                et.bridgeShmName = bt.shmName;
                et.bridgeLatencySamples = bt.latencySamples;
            }

            telemetry.bridges.push_back(std::move(bt));
        }
    };

    if (state == GraphState::Active && !slicesCopy.empty()) {
        // Active out-of-process graph: query live metrics from every running worker slice
        populateBridgesFromSliceResult(sliceResultCopy);

        // Build slice records + logical node ownership
        telemetry.slices.resize(slicesCopy.size());
        for (size_t i = 0; i < slicesCopy.size(); ++i) {
            auto& st = telemetry.slices[i];
            st.sliceIndex = static_cast<uint32_t>(i);
            if (i < sliceResultCopy.sliceKeys.size()) {
                if (auto rit = sliceRestartCounts.find(sliceResultCopy.sliceKeys[i]);
                    rit != sliceRestartCounts.end()) {
                    st.restartCount = rit->second;
                }
            }
            const auto& ps = slicesCopy[i];
            if (ps) {
                st.sliceId = ps->sliceId();
                st.pid = ps->pid();
                st.recentStderr = ps->recentStderrSummary();
                if (ps->isRunning()) {
                    st.state = "running";
                } else if (ps->state() == ProcessSlice::State::Crashed) {
                    st.state = "crashed";
                } else {
                    st.state = "stopped";
                }
            }
        }

        for (const auto& [nid, sliceIdx] : nodeToSliceCopy) {
            if (!graphCopy.findNode(nid)) continue; // Skip synthetic Send/Receive nodes
            telemetry.nodeSliceIndex[nid] = static_cast<int32_t>(sliceIdx);
            if (sliceIdx < telemetry.slices.size()) {
                telemetry.slices[sliceIdx].nodeIds.push_back(nid);
            }
        }
        for (auto& st : telemetry.slices) {
            std::sort(st.nodeIds.begin(), st.nodeIds.end());
        }

        uint32_t maxOutputCum = 0;
        for (size_t i = 0; i < slicesCopy.size(); ++i) {
            const auto& ps = slicesCopy[i];
            if (!ps || !ps->isRunning()) continue;

            rps::host::HostCommand cmd;
            cmd.mutable_get_slice_metrics();
            auto resp = ps->sendRequest(std::move(cmd), 1500);
            if (!resp || !resp->has_slice_metrics()) continue;

            const auto& sm = resp->slice_metrics();
            telemetry.telemetryGeneration += sm.plan_generation();

            for (const auto& nm : sm.nodes()) {
                if (nm.is_pdc_node()) continue;
                if (!graphCopy.findNode(nm.node_id())) continue;
                telemetry.nodeOwnLatency[nm.node_id()] = nm.own_latency_samples();
                telemetry.nodeCumulativeLatency[nm.node_id()] = nm.cumulative_latency_samples();
                telemetry.nodeBypassed[nm.node_id()] = nm.bypassed();
                telemetry.nodeDelta[nm.node_id()] = nm.delta();
                if (const auto* gNode = graphCopy.findNode(nm.node_id());
                    gNode && gNode->type == NodeType::Output) {
                    maxOutputCum = std::max(maxOutputCum, nm.cumulative_latency_samples());
                }
            }

            for (const auto& pdc : sm.pdc_insertions()) {
                std::string logicalSrc = pdc.source_node_id();
                uint32_t logicalSrcPort = pdc.source_port();
                std::string logicalDst = pdc.dest_node_id();
                uint32_t logicalDstPort = pdc.dest_port();

                if (auto it = receiveToOrigSrc.find(logicalSrc); it != receiveToOrigSrc.end()) {
                    logicalSrc = it->second.nodeId;
                    logicalSrcPort = it->second.port;
                }
                if (auto it = sendToOrigDst.find(logicalDst); it != sendToOrigDst.end()) {
                    logicalDst = it->second.nodeId;
                    logicalDstPort = it->second.port;
                }

                PdcNodeTelemetry pt;
                pt.pdcNodeId = pdc.pdc_node_id();
                pt.delaySamples = pdc.delay_samples();
                pt.sourceNodeId = logicalSrc;
                pt.sourcePort = logicalSrcPort;
                pt.destNodeId = logicalDst;
                pt.destPort = logicalDstPort;
                pt.sliceIndex = static_cast<int32_t>(i);
                telemetry.pdcNodes.push_back(std::move(pt));

                if (const auto edgeId = findLogicalEdgeId(
                        logicalSrc, logicalSrcPort, logicalDst, logicalDstPort);
                    !edgeId.empty()) {
                    auto& et = telemetry.edgeTelemetry[edgeId];
                    et.pdcDelaySamples = pdc.delay_samples();
                    et.pdcNodeId = pdc.pdc_node_id();
                }
            }
        }

        telemetry.totalOutputLatencySamples = hasPublishedOutputLat ? publishedOutputLat : maxOutputCum;
        return telemetry;
    }

    // Inactive or in-process graph: compute non-mutating preview of slicing + PDC
    const SlicingStrategy effStrategy =
        (state == GraphState::Inactive && previewStrategy.has_value())
            ? *previewStrategy
            : strategy;
    const std::string sliceStateLabel = (state == GraphState::Active) ? "in_process" : "preview";

    const auto val = graphCopy.validate(ValidationMode::Live);
    if (val.valid) {
        // Preview slicing
        SliceResult previewSr = sliceGraph(graphCopy, effStrategy, graphId + "_preview");
        if (previewSr.hasSliceCycle()) {
            previewSr = sliceGraph(graphCopy, SlicingStrategy::Performance, graphId + "_preview");
        }
        populateBridgesFromSliceResult(previewSr);

        telemetry.slices.resize(previewSr.slices.size());
        for (size_t i = 0; i < previewSr.slices.size(); ++i) {
            auto& st = telemetry.slices[i];
            st.sliceIndex = static_cast<uint32_t>(i);
            st.sliceId = std::format("{}_{}", graphId, i);
            st.state = sliceStateLabel;
            for (const auto& [nid, _] : previewSr.slices[i].nodes()) {
                if (!graphCopy.findNode(nid)) continue;
                telemetry.nodeSliceIndex[nid] = static_cast<int32_t>(i);
                st.nodeIds.push_back(nid);
            }
            std::sort(st.nodeIds.begin(), st.nodeIds.end());
        }

        // Preview PDC + cumulative latencies on a copy of the full graph
        Graph pdcCopy = graphCopy;
        auto pdcRes = PdcInserter::insert(pdcCopy, /*alignOutputs=*/true);
        telemetry.totalOutputLatencySamples = pdcRes.maxOutputLatency;

        std::unordered_map<std::string, uint32_t> cumLat;
        for (const auto& nid : pdcCopy.topologicalSort()) {
            const auto* node = pdcCopy.findNode(nid);
            if (!node) continue;

            uint32_t maxIn = 0;
            for (const auto* edge : pdcCopy.edgesTo(nid)) {
                if (auto it = cumLat.find(edge->sourceNodeId); it != cumLat.end()) {
                    maxIn = std::max(maxIn, it->second);
                }
            }
            uint32_t own = 0;
            if (node->type == NodeType::Plugin) {
                own = node->latencySamples;
            } else if (node->type == NodeType::Delay) {
                own = node->delayConfig ? node->delayConfig->delaySamples : node->latencySamples;
            }
            cumLat[nid] = maxIn + own;

            if (nid.starts_with("__pdc_") && node->delayConfig) {
                const auto inEdges = pdcCopy.edgesTo(nid);
                const auto outEdges = pdcCopy.edgesFrom(nid);
                if (!inEdges.empty() && !outEdges.empty()) {
                    const auto& srcN = inEdges[0]->sourceNodeId;
                    const auto srcP = inEdges[0]->sourcePort;
                    const auto& dstN = outEdges[0]->destNodeId;
                    const auto dstP = outEdges[0]->destPort;
                    int32_t sIdx = -1;
                    if (auto sit = telemetry.nodeSliceIndex.find(dstN);
                        sit != telemetry.nodeSliceIndex.end()) {
                        sIdx = sit->second;
                    }
                    telemetry.pdcNodes.push_back({
                        nid, node->delayConfig->delaySamples, srcN, srcP, dstN, dstP, sIdx
                    });
                    if (const auto edgeId = findLogicalEdgeId(srcN, srcP, dstN, dstP);
                        !edgeId.empty()) {
                        auto& et = telemetry.edgeTelemetry[edgeId];
                        et.pdcDelaySamples = node->delayConfig->delaySamples;
                        et.pdcNodeId = nid;
                    }
                }
            } else if (graphCopy.findNode(nid)) {
                telemetry.nodeOwnLatency[nid] = own;
                telemetry.nodeCumulativeLatency[nid] = cumLat[nid];
            }
        }

        // Fill preview bridge latencies from source node cumulative latency
        for (auto& br : telemetry.bridges) {
            if (auto it = telemetry.nodeCumulativeLatency.find(br.sourceNodeId);
                it != telemetry.nodeCumulativeLatency.end()) {
                br.latencySamples = it->second;
                if (const auto edgeId = findLogicalEdgeId(
                        br.sourceNodeId, br.sourcePort, br.destNodeId, br.destPort);
                    !edgeId.empty()) {
                    telemetry.edgeTelemetry[edgeId].bridgeLatencySamples = it->second;
                }
            }
        }
    }

    return telemetry;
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
    mg.mutationMutex = std::make_shared<std::mutex>();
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
// Live dynamic mutation (single-slice & multi-slice)
// ---------------------------------------------------------------------------

void Coordinator::swapActiveGraph(const std::string& graphId, Graph updatedGraph) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);
    swapActiveGraphWithMutationLock(graphId, std::move(updatedGraph));
}

void Coordinator::swapActiveGraphWithMutationLock(const std::string& graphId, Graph updatedGraph) {
    auto val = updatedGraph.validate(ValidationMode::Live);
    if (!val.valid) {
        std::string errors;
        for (const auto& e : val.errors) errors += e.message + "; ";
        throw std::runtime_error(std::format("Live graph swap validation failed: {}", errors));
    }

    SlicingStrategy strategy = SlicingStrategy::Performance;
    uint64_t currentEpoch = 0;
    std::string shmPrefix;
    std::string ioShmName;
    std::string hostBin;
    uint32_t nextBridgeIndex = 0;
    uint32_t nextSliceSeq = 0;
    SliceResult oldSliceResult;
    std::unordered_map<std::string, std::shared_ptr<ProcessSlice>> oldSlicesByKey;
    std::unordered_map<std::string, std::string> oldSliceJsonByKey;
    std::unordered_map<std::string, std::string> existingBridgesByLogicalKey;
    std::unordered_set<std::string> oldBridgeShms;

    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        if (mg.state != GraphState::Active) {
            throw std::runtime_error("Cannot live-swap an inactive graph");
        }
        if (mg.executor) {
            // In-process mode (pure-DSP / callback tests): prepare new executor before committing
            SliceResult newSr = sliceGraph(updatedGraph, mg.strategy, mg.shmPrefix);
            if (newSr.hasSliceCycle()) {
                throw std::runtime_error(
                    "Live graph swap produced a cycle between slices; check sliceHint assignments");
            }
            if (!newSr.isSingleSlice()) {
                throw std::runtime_error(
                    "Cannot split an in-process graph into multiple slices without a host binary path");
            }
            Graph prevGraph = std::move(mg.graph);
            mg.graph = std::move(updatedGraph);
            try {
                auto newExec = std::make_unique<GraphExecutor>();
                newExec->prepare(mg.graph, mg.pluginCallback);
                mg.sliceResult = std::move(newSr);
                mg.executor = std::move(newExec);
            } catch (...) {
                mg.graph = std::move(prevGraph);
                throw;
            }
            return;
        }

        strategy = mg.strategy;
        currentEpoch = mg.activationEpoch;
        shmPrefix = mg.shmPrefix;
        ioShmName = mg.audioShmName;
        hostBin = m_hostBinaryPath;
        nextBridgeIndex = mg.nextBridgeIndex;
        nextSliceSeq = mg.nextSliceSeq;
        oldSliceResult = mg.sliceResult;
        oldSlicesByKey = mg.slicesByKey;
        oldSliceJsonByKey = mg.sliceJsonByKey;
        for (const auto& br : mg.sliceResult.bridges) {
            if (!br.shmName.empty()) {
                existingBridgesByLogicalKey[br.logicalKey()] = br.shmName;
                oldBridgeShms.insert(br.shmName);
            }
        }
    }

    // Slice updated graph while reusing unchanged logical bridge SHMs and allocating
    // monotonic names for any newly created bridges.
    uint32_t allocatedBridgeIndex = nextBridgeIndex;
    SliceResult newSr = sliceGraph(
        updatedGraph, strategy, shmPrefix, existingBridgesByLogicalKey, &allocatedBridgeIndex);
    if (newSr.hasSliceCycle()) {
        throw std::runtime_error(
            "Live graph swap produced a cycle between slices; check sliceHint assignments");
    }

    // Stamp external I/O SHM onto all new slices and serialize each slice deterministically
    std::unordered_map<std::string, std::string> newSliceJsonByKey;
    std::unordered_map<std::string, size_t> newKeyToIndex;
    newSliceJsonByKey.reserve(newSr.slices.size());
    newKeyToIndex.reserve(newSr.slices.size());
    for (size_t i = 0; i < newSr.slices.size(); ++i) {
        stampExternalIoShm(newSr.slices[i], ioShmName);
        const std::string key = (i < newSr.sliceKeys.size())
            ? newSr.sliceKeys[i]
            : std::format("slice:{}", i);
        if (i >= newSr.sliceKeys.size()) {
            newSr.sliceKeys.push_back(key);
        }
        newSliceJsonByKey[key] = GraphSerializer::toJson(newSr.slices[i]);
        newKeyToIndex[key] = i;
    }

    const auto [oldInputOwnerKey, oldOutputOwnerKey] = findExternalIoOwners(oldSliceResult, ioShmName);
    const auto [newInputOwnerKey, newOutputOwnerKey] = findExternalIoOwners(newSr, ioShmName);
    const bool inputMoved = !oldInputOwnerKey.empty() && !newInputOwnerKey.empty() &&
                            oldInputOwnerKey != newInputOwnerKey;
    const bool outputMoved = !oldOutputOwnerKey.empty() && !newOutputOwnerKey.empty() &&
                             oldOutputOwnerKey != newOutputOwnerKey;

    std::unordered_set<std::string> newBridgeShms;
    std::vector<const ShmBridge*> addedBridges;
    for (const auto& br : newSr.bridges) {
        newBridgeShms.insert(br.shmName);
        if (!oldBridgeShms.contains(br.shmName)) {
            addedBridges.push_back(&br);
        }
    }

    std::vector<std::string> removedSliceKeys;
    for (const auto& [oldKey, _] : oldSlicesByKey) {
        if (!newKeyToIndex.contains(oldKey)) {
            removedSliceKeys.push_back(oldKey);
        }
    }
    std::unordered_set<std::string> removedSliceKeySet(removedSliceKeys.begin(), removedSliceKeys.end());

    // Step 1: Pre-allocate newly added bridge SharedAudioRings & launch newly added slices off-RT.
    // Rollback helper cleans up ONLY newly allocated resources on any failure before commit.
    std::unordered_map<std::string, std::unique_ptr<rps::audio::SharedAudioRing>> createdBridgeRings;
    std::unordered_map<std::string, std::shared_ptr<ProcessSlice>> launchedSlices;
    std::unordered_set<std::string> dormantLaunchedKeys;
    std::vector<size_t> deferredIoOnlyAddedIndices;

    auto rollbackNewResources = [&]() {
        for (auto& [_, ps] : launchedSlices) {
            if (ps) ps->terminate();
        }
        launchedSlices.clear();
        std::vector<std::string> namesToRemove;
        namesToRemove.reserve(createdBridgeRings.size());
        for (const auto& [name, _] : createdBridgeRings) {
            namesToRemove.push_back(name);
        }
        createdBridgeRings.clear();
        for (const auto& name : namesToRemove) {
            rps::audio::SharedAudioRing::remove(name);
        }
    };

    const auto& config = updatedGraph.config();
    try {
        for (const ShmBridge* br : addedBridges) {
            const uint32_t ch = br->channelCount > 0 ? br->channelCount : 2;
            auto ring = rps::audio::SharedAudioRing::create(
                br->shmName, config.sampleRate, config.blockSize, ch);
            createdBridgeRings.emplace(br->shmName, std::move(ring));
            spdlog::info("Coordinator: created live bridge '{}' ({}ch)", br->shmName, ch);
        }

        for (size_t i = 0; i < newSr.slices.size(); ++i) {
            const auto& key = newSr.sliceKeys[i];
            if (oldSlicesByKey.contains(key)) {
                continue; // Existing process preserved!
            }

            // If this new slice takes over external inputRing or outputRing from a still-running
            // old owner slice, launch it dormant first (pre-loading its plugins off-RT!) so SPSC
            // is never violated before the old owner detaches in Step 2.
            const bool takesOverIo = (inputMoved && key == newInputOwnerKey) ||
                                     (outputMoved && key == newOutputOwnerKey);
            std::string launchJson;
            bool isDormantLaunch = false;
            if (takesOverIo) {
                auto seedOpt = makeDormantSeedGraph(newSr.slices[i]);
                if (seedOpt.has_value()) {
                    launchJson = GraphSerializer::toJson(*seedOpt);
                    isDormantLaunch = true;
                } else {
                    // Pure I/O-only slice (e.g. 0-plugin "io" slice after removing last plugin):
                    // launch right after Step 2 detaches/terminates the old I/O owner.
                    deferredIoOnlyAddedIndices.push_back(i);
                    continue;
                }
            } else {
                launchJson = newSliceJsonByKey.at(key);
            }

            auto ps = std::make_shared<ProcessSlice>();
            ps->setSliceId(std::format("{}_{}", graphId, nextSliceSeq++));
            attachCrashWatcher(ps, graphId, currentEpoch, key);
            if (!ps->launch(hostBin, launchJson, {}, /*enableControlPlane=*/true)) {
                auto diag = ps->recentStderrSummary();
                throw std::runtime_error(std::format(
                    "Failed to launch live slice '{}'{}{}",
                    key, diag.empty() ? "" : ": ", diag));
            }
            launchedSlices.emplace(key, std::move(ps));
            if (isDormantLaunch) {
                dormantLaunchedKeys.insert(key);
            }
            spdlog::info("Coordinator: launched new live slice '{}' (dormant={})", key, isDormantLaunch);
        }
    } catch (...) {
        rollbackNewResources();
        throw;
    }

    // Build combined lookup map of all target slices that are currently launched
    auto findTargetSlice = [&](const std::string& key) -> std::shared_ptr<ProcessSlice> {
        if (auto it = oldSlicesByKey.find(key); it != oldSlicesByKey.end()) return it->second;
        if (auto it = launchedSlices.find(key); it != launchedSlices.end()) return it->second;
        return nullptr;
    };

    // Determine which slices require a SwapGraphCommand
    std::unordered_set<std::string> slicesNeedingSwap;
    for (const auto& key : newSr.sliceKeys) {
        if (dormantLaunchedKeys.contains(key)) {
            slicesNeedingSwap.insert(key);
        } else if (oldSlicesByKey.contains(key)) {
            auto oit = oldSliceJsonByKey.find(key);
            if (oit == oldSliceJsonByKey.end() || oit->second != newSliceJsonByKey.at(key)) {
                slicesNeedingSwap.insert(key);
            }
        }
    }

    std::unordered_set<std::string> alreadySwappedKeys;
    std::unordered_set<std::string> alreadyTerminatedKeys;

    // Step 2: SPSC-safe external I/O handoff ordering.
    // Whenever InputNode or OutputNode ownership moves to a different slice, detach or terminate
    // the old owner BEFORE attaching the new owner to ioShmName.
    try {
        const bool mutualIoSwap = inputMoved && outputMoved &&
                                  oldInputOwnerKey == newOutputOwnerKey &&
                                  oldOutputOwnerKey == newInputOwnerKey &&
                                  !removedSliceKeySet.contains(oldInputOwnerKey) &&
                                  !removedSliceKeySet.contains(oldOutputOwnerKey);

        if (mutualIoSwap) {
            // Two surviving slices are trading Input and Output roles:
            // 1. Detach oldInputOwner from inputRing without attaching outputRing yet
            const size_t idxA = newKeyToIndex.at(oldInputOwnerKey);
            if (auto stripped = makeOutputStrippedGraph(newSr.slices[idxA], ioShmName); stripped.has_value()) {
                auto err = sendSwapToSlice(oldSlicesByKey.at(oldInputOwnerKey), GraphSerializer::toJson(*stripped));
                if (!err.empty()) {
                    throw std::runtime_error(std::format("Slice '{}' I/O detach failed: {}", oldInputOwnerKey, err));
                }
            }
            // 2. Swap oldOutputOwner to its final graph (detaches outputRing, attaches inputRing)
            {
                auto err = sendSwapToSlice(oldSlicesByKey.at(oldOutputOwnerKey), newSliceJsonByKey.at(oldOutputOwnerKey));
                if (!err.empty()) {
                    throw std::runtime_error(std::format("Slice '{}' live swap failed: {}", oldOutputOwnerKey, err));
                }
                alreadySwappedKeys.insert(oldOutputOwnerKey);
            }
            // 3. Swap oldInputOwner to its final graph (attaches outputRing)
            {
                auto err = sendSwapToSlice(oldSlicesByKey.at(oldInputOwnerKey), newSliceJsonByKey.at(oldInputOwnerKey));
                if (!err.empty()) {
                    throw std::runtime_error(std::format("Slice '{}' live swap failed: {}", oldInputOwnerKey, err));
                }
                alreadySwappedKeys.insert(oldInputOwnerKey);
            }
        } else {
            auto releaseOldIoOwner = [&](const std::string& oldOwnerKey) {
                if (oldOwnerKey.empty()) return;
                if (alreadyTerminatedKeys.contains(oldOwnerKey) || alreadySwappedKeys.contains(oldOwnerKey)) {
                    return;
                }
                if (removedSliceKeySet.contains(oldOwnerKey)) {
                    if (auto it = oldSlicesByKey.find(oldOwnerKey); it != oldSlicesByKey.end() && it->second) {
                        spdlog::info("Coordinator: terminating departing I/O owner slice '{}' before handoff",
                                     oldOwnerKey);
                        it->second->terminate();
                    }
                    alreadyTerminatedKeys.insert(oldOwnerKey);
                } else if (slicesNeedingSwap.contains(oldOwnerKey)) {
                    auto err = sendSwapToSlice(oldSlicesByKey.at(oldOwnerKey), newSliceJsonByKey.at(oldOwnerKey));
                    if (!err.empty()) {
                        throw std::runtime_error(std::format(
                            "Slice '{}' I/O handoff swap failed: {}", oldOwnerKey, err));
                    }
                    alreadySwappedKeys.insert(oldOwnerKey);
                }
            };

            if (inputMoved) releaseOldIoOwner(oldInputOwnerKey);
            if (outputMoved) releaseOldIoOwner(oldOutputOwnerKey);
        }

        // Launch any deferred pure-I/O added slices now that old I/O owners have detached/terminated
        for (size_t i : deferredIoOnlyAddedIndices) {
            const auto& key = newSr.sliceKeys[i];
            auto ps = std::make_shared<ProcessSlice>();
            ps->setSliceId(std::format("{}_{}", graphId, nextSliceSeq++));
            attachCrashWatcher(ps, graphId, currentEpoch, key);
            if (!ps->launch(hostBin, newSliceJsonByKey.at(key), {}, /*enableControlPlane=*/true)) {
                auto diag = ps->recentStderrSummary();
                throw std::runtime_error(std::format(
                    "Failed to launch live I/O slice '{}'{}{}",
                    key, diag.empty() ? "" : ": ", diag));
            }
            launchedSlices.emplace(key, std::move(ps));
            spdlog::info("Coordinator: launched deferred I/O slice '{}'", key);
        }

        // Step 3: Dispatch SwapGraphCommand concurrently to all remaining modified slices
        // so upstream and downstream workers switch off retired bridges together without waiting.
        std::vector<std::pair<std::string, std::future<std::string>>> swapFutures;
        for (const auto& key : newSr.sliceKeys) {
            if (!slicesNeedingSwap.contains(key) || alreadySwappedKeys.contains(key)) {
                continue;
            }
            auto slicePtr = findTargetSlice(key);
            const std::string& sliceJson = newSliceJsonByKey.at(key);
            swapFutures.emplace_back(
                key,
                std::async(std::launch::async, [slicePtr, sliceJson]() {
                    return sendSwapToSlice(slicePtr, sliceJson);
                }));
        }

        std::string firstSwapError;
        for (auto& [key, fut] : swapFutures) {
            auto err = fut.get();
            if (!err.empty() && firstSwapError.empty()) {
                firstSwapError = std::format("Slice '{}' live swap failed: {}", key, err);
            }
        }
        if (!firstSwapError.empty()) {
            throw std::runtime_error(firstSwapError);
        }
    } catch (...) {
        // Only roll back newly added slices & bridges if no surviving/removed slices were committed;
        // if an early swap already happened on an I/O owner, still clean up unattached new resources.
        rollbackNewResources();
        throw;
    }

    // Step 4: Commit updated Coordinator state atomically under m_mutex
    std::vector<std::shared_ptr<ProcessSlice>> slicesToTerminate;
    std::vector<std::unique_ptr<rps::audio::SharedAudioRing>> ringsToDrop;
    std::vector<std::string> bridgeNamesToUnlink;

    {
        std::lock_guard lock(m_mutex);
        auto it = m_graphs.find(graphId);
        if (it == m_graphs.end() || it->second.state != GraphState::Active) {
            rollbackNewResources();
            return;
        }
        auto& mg = it->second;

        // Collect retired ProcessSlices
        for (const auto& oldKey : removedSliceKeys) {
            if (!alreadyTerminatedKeys.contains(oldKey)) {
                if (auto sit = mg.slicesByKey.find(oldKey); sit != mg.slicesByKey.end() && sit->second) {
                    slicesToTerminate.push_back(sit->second);
                }
            }
        }

        // Rebuild ordered slices, slicesByKey, sliceJsonByKey, nodeToSlice
        std::vector<std::shared_ptr<ProcessSlice>> nextSlices;
        std::unordered_map<std::string, std::shared_ptr<ProcessSlice>> nextSlicesByKey;
        std::unordered_map<std::string, size_t> nextNodeToSlice;
        nextSlices.reserve(newSr.slices.size());
        nextSlicesByKey.reserve(newSr.slices.size());

        for (size_t i = 0; i < newSr.slices.size(); ++i) {
            const auto& key = newSr.sliceKeys[i];
            auto ps = findTargetSlice(key);
            nextSlices.push_back(ps);
            nextSlicesByKey.emplace(key, ps);
            for (const auto& [nid, _] : newSr.slices[i].nodes()) {
                nextNodeToSlice[nid] = i;
            }
        }

        // Move newly created bridge rings into mg.bridgeRingsByName and extract retired ones
        for (auto& [name, ring] : createdBridgeRings) {
            mg.bridgeRingsByName.emplace(name, std::move(ring));
        }
        for (auto bit = mg.bridgeRingsByName.begin(); bit != mg.bridgeRingsByName.end(); ) {
            if (!newBridgeShms.contains(bit->first)) {
                bridgeNamesToUnlink.push_back(bit->first);
                ringsToDrop.push_back(std::move(bit->second));
                bit = mg.bridgeRingsByName.erase(bit);
            } else {
                ++bit;
            }
        }

        mg.graph = std::move(updatedGraph);
        mg.sliceResult = std::move(newSr);
        mg.nextBridgeIndex = allocatedBridgeIndex;
        mg.nextSliceSeq = nextSliceSeq;
        mg.slices = std::move(nextSlices);
        mg.slicesByKey = std::move(nextSlicesByKey);
        mg.sliceJsonByKey = std::move(newSliceJsonByKey);
        mg.nodeToSlice = std::move(nextNodeToSlice);

        const auto swapNow = std::chrono::steady_clock::now();
        for (const auto& [k, _] : launchedSlices) {
            mg.sliceHealthByKey[k] = SliceHealthTracker{0, 0, swapNow};
        }
        for (const auto& oldKey : removedSliceKeys) {
            mg.sliceHealthByKey.erase(oldKey);
        }
    }

    // Step 5: Gracefully terminate retired workers & unlink retired bridge SHMs off-lock
    for (auto& ps : slicesToTerminate) {
        if (ps) ps->terminate();
    }
    ringsToDrop.clear();
    for (const auto& shmName : bridgeNamesToUnlink) {
        rps::audio::SharedAudioRing::remove(shmName);
    }

    spdlog::info("Coordinator: live-swapped active graph '{}' ({} slice(s), {} swapped, {} added, {} retired)",
                 graphId, newKeyToIndex.size(), slicesNeedingSwap.size(),
                 launchedSlices.size(), removedSliceKeys.size());
}

void Coordinator::setNodeBypass(const std::string& graphId,
                                 const std::string& nodeId,
                                 bool bypassed) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    std::shared_ptr<ProcessSlice> targetSlice;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        auto* node = mg.graph.findNodeMut(nodeId);
        if (!node) {
            throw std::invalid_argument(std::format("Node '{}' not found in graph '{}'", nodeId, graphId));
        }
        if (!nodeSupportsBypass(*node)) {
            throw std::invalid_argument(std::format(
                "Node '{}' ({}) does not support bypass", nodeId, nodeTypeToString(node->type)));
        }

        if (mg.state == GraphState::Inactive) {
            node->bypassed = bypassed;
            if (bypassed) node->delta = false;
            if (node->type == NodeType::Gain && node->gainConfig) {
                node->gainConfig->bypass = bypassed;
            }
            return;
        }

        if (mg.executor) {
            node->bypassed = bypassed;
            if (bypassed) node->delta = false;
            if (node->type == NodeType::Gain && node->gainConfig) {
                node->gainConfig->bypass = bypassed;
            }
            mg.executor->setNodeBypass(nodeId, bypassed);
            return;
        }

        auto mapIt = mg.nodeToSlice.find(nodeId);
        if (mapIt == mg.nodeToSlice.end() || mapIt->second >= mg.slices.size() || !mg.slices[mapIt->second]) {
            throw std::runtime_error(std::format("Owning slice for node '{}' not found", nodeId));
        }
        targetSlice = mg.slices[mapIt->second];
    }

    // Out-of-process fast-path: lock-free RT atomic toggle on the owning worker slice
    rps::host::HostCommand cmd;
    cmd.set_node_id(nodeId);
    cmd.mutable_set_node_bypass()->set_bypassed(bypassed);
    auto reply = targetSlice->sendRequest(std::move(cmd), 5000);
    if (!reply || !reply->has_set_node_bypass_result() || !reply->set_node_bypass_result().success()) {
        std::string err = (reply && reply->has_set_node_bypass_result())
            ? reply->set_node_bypass_result().error()
            : "worker did not respond to bypass request";
        throw std::runtime_error(std::format("SetNodeBypass failed: {}", err));
    }

    // Commit updated bypass state into mg.graph and cached slice snapshot under m_mutex
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it != m_graphs.end()) {
        auto& mg = it->second;
        if (auto* node = mg.graph.findNodeMut(nodeId)) {
            node->bypassed = bypassed;
            if (bypassed) node->delta = false;
            if (node->type == NodeType::Gain && node->gainConfig) {
                node->gainConfig->bypass = bypassed;
            }
        }
        if (auto sit = mg.nodeToSlice.find(nodeId);
            sit != mg.nodeToSlice.end() && sit->second < mg.sliceResult.slices.size()) {
            const size_t idx = sit->second;
            if (auto* snode = mg.sliceResult.slices[idx].findNodeMut(nodeId)) {
                snode->bypassed = bypassed;
                if (bypassed) snode->delta = false;
                if (snode->type == NodeType::Gain && snode->gainConfig) {
                    snode->gainConfig->bypass = bypassed;
                }
            }
            if (idx < mg.sliceResult.sliceKeys.size()) {
                mg.sliceJsonByKey[mg.sliceResult.sliceKeys[idx]] =
                    GraphSerializer::toJson(mg.sliceResult.slices[idx]);
            }
        }
    }
    spdlog::info("Coordinator: set node '{}' bypass={} in graph '{}'", nodeId, bypassed, graphId);
}

void Coordinator::setNodeDelta(const std::string& graphId,
                                const std::string& nodeId,
                                bool delta) {
    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    std::shared_ptr<ProcessSlice> targetSlice;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        auto* node = mg.graph.findNodeMut(nodeId);
        if (!node) {
            throw std::invalid_argument(std::format("Node '{}' not found in graph '{}'", nodeId, graphId));
        }
        if (!nodeSupportsDelta(*node)) {
            throw std::invalid_argument(std::format(
                "Node '{}' ({}) does not support delta monitoring",
                nodeId, nodeTypeToString(node->type)));
        }

        if (mg.state == GraphState::Inactive) {
            node->delta = delta;
            if (delta) node->bypassed = false;
            return;
        }

        if (mg.executor) {
            node->delta = delta;
            if (delta) node->bypassed = false;
            mg.executor->setNodeDelta(nodeId, delta);
            return;
        }

        auto mapIt = mg.nodeToSlice.find(nodeId);
        if (mapIt == mg.nodeToSlice.end() || mapIt->second >= mg.slices.size() || !mg.slices[mapIt->second]) {
            throw std::runtime_error(std::format("Owning slice for node '{}' not found", nodeId));
        }
        targetSlice = mg.slices[mapIt->second];
    }

    // Out-of-process fast-path: lock-free RT atomic toggle on the owning worker slice
    rps::host::HostCommand cmd;
    cmd.set_node_id(nodeId);
    cmd.mutable_set_node_delta()->set_delta(delta);
    auto reply = targetSlice->sendRequest(std::move(cmd), 5000);
    if (!reply || !reply->has_set_node_delta_result() || !reply->set_node_delta_result().success()) {
        std::string err = (reply && reply->has_set_node_delta_result())
            ? reply->set_node_delta_result().error()
            : "worker did not respond to delta request";
        throw std::runtime_error(std::format("SetNodeDelta failed: {}", err));
    }

    // Commit session-only delta state (and clear bypass if mutually excluded)
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it != m_graphs.end()) {
        auto& mg = it->second;
        bool clearedBypass = false;
        if (auto* node = mg.graph.findNodeMut(nodeId)) {
            node->delta = delta;
            if (delta && node->bypassed) {
                node->bypassed = false;
                clearedBypass = true;
            }
        }
        if (auto sit = mg.nodeToSlice.find(nodeId);
            sit != mg.nodeToSlice.end() && sit->second < mg.sliceResult.slices.size()) {
            const size_t idx = sit->second;
            if (auto* snode = mg.sliceResult.slices[idx].findNodeMut(nodeId)) {
                snode->delta = delta;
                if (delta) snode->bypassed = false;
            }
            if (clearedBypass && idx < mg.sliceResult.sliceKeys.size()) {
                mg.sliceJsonByKey[mg.sliceResult.sliceKeys[idx]] =
                    GraphSerializer::toJson(mg.sliceResult.slices[idx]);
            }
        }
    }
    spdlog::info("Coordinator: set node '{}' delta={} in graph '{}'", nodeId, delta, graphId);
}

void Coordinator::setNodeDelay(const std::string& graphId,
                                const std::string& nodeId,
                                uint32_t delaySamples) {
    if (delaySamples > kMaxDelaySamples) {
        throw std::invalid_argument(std::format(
            "Delay {} samples exceeds maximum allowed ({} samples)", delaySamples, kMaxDelaySamples));
    }

    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    Graph candidate;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        auto* node = mg.graph.findNodeMut(nodeId);
        if (!node) {
            throw std::invalid_argument(std::format("Node '{}' not found in graph '{}'", nodeId, graphId));
        }
        if (node->type != NodeType::Delay || !node->delayConfig || nodeId.starts_with("__pdc_")) {
            throw std::invalid_argument(std::format(
                "Node '{}' is not an editable user DelayNode", nodeId));
        }

        if (mg.state == GraphState::Inactive) {
            node->delayConfig->delaySamples = delaySamples;
            node->latencySamples = delaySamples;
            spdlog::info("Coordinator: set DelayNode '{}' delay={} in inactive graph '{}'",
                         nodeId, delaySamples, graphId);
            return;
        }
        candidate = mg.graph;
    }

    auto* cNode = candidate.findNodeMut(nodeId);
    if (!cNode || !cNode->delayConfig) {
        throw std::invalid_argument(std::format(
            "Node '{}' is not an editable user DelayNode", nodeId));
    }
    cNode->delayConfig->delaySamples = delaySamples;
    cNode->latencySamples = delaySamples;
    swapActiveGraphWithMutationLock(graphId, std::move(candidate));
    spdlog::info("Coordinator: live-updated DelayNode '{}' delay={} in active graph '{}'",
                 nodeId, delaySamples, graphId);
}

void Coordinator::setNodeMixerGains(const std::string& graphId,
                                     const std::string& nodeId,
                                     const std::vector<float>& inputGains) {
    if (inputGains.empty()) {
        throw std::invalid_argument("Mixer inputGains cannot be empty");
    }
    for (float g : inputGains) {
        if (!std::isfinite(g)) {
            throw std::invalid_argument("Mixer inputGains must contain only finite values");
        }
    }

    auto mutMtx = getMutationMutex(graphId);
    std::lock_guard mutLock(*mutMtx);

    Graph candidate;
    {
        std::lock_guard lock(m_mutex);
        auto& mg = findGraph(graphId);
        auto* node = mg.graph.findNodeMut(nodeId);
        if (!node) {
            throw std::invalid_argument(std::format("Node '{}' not found in graph '{}'", nodeId, graphId));
        }
        if (node->type != NodeType::Mixer || !node->mixerConfig) {
            throw std::invalid_argument(std::format("Node '{}' is not a MixerNode", nodeId));
        }
        if (inputGains.size() != node->mixerConfig->numInputs) {
            throw std::invalid_argument(std::format(
                "MixerNode '{}' expects {} input gains, got {}",
                nodeId, node->mixerConfig->numInputs, inputGains.size()));
        }

        if (mg.state == GraphState::Inactive) {
            node->mixerConfig->inputGains = inputGains;
            spdlog::info("Coordinator: set MixerNode '{}' gains ({} inputs) in inactive graph '{}'",
                         nodeId, inputGains.size(), graphId);
            return;
        }
        candidate = mg.graph;
    }

    auto* cNode = candidate.findNodeMut(nodeId);
    if (!cNode || !cNode->mixerConfig) {
        throw std::invalid_argument(std::format("Node '{}' is not a MixerNode", nodeId));
    }
    cNode->mixerConfig->inputGains = inputGains;
    swapActiveGraphWithMutationLock(graphId, std::move(candidate));
    spdlog::info("Coordinator: live-updated MixerNode '{}' gains ({} inputs) in active graph '{}'",
                 nodeId, inputGains.size(), graphId);
}

// ---------------------------------------------------------------------------
// Slice health monitoring, event subscription, and crash recovery
// ---------------------------------------------------------------------------

void Coordinator::setSliceRecoveryPolicy(const std::string& graphId,
                                         const SliceRecoveryPolicy& policy) {
    std::lock_guard lock(m_mutex);
    auto& mg = findGraph(graphId);
    mg.recoveryPolicy = policy;
    if (mg.recoveryPolicy.maxRestarts == 0) {
        mg.recoveryPolicy.maxRestarts = 3;
    }
    if (mg.recoveryPolicy.initialBackoffMs == 0) {
        mg.recoveryPolicy.initialBackoffMs = 250;
    }
    if (mg.recoveryPolicy.maxBackoffMs < mg.recoveryPolicy.initialBackoffMs) {
        mg.recoveryPolicy.maxBackoffMs = mg.recoveryPolicy.initialBackoffMs;
    }
}

SliceRecoveryPolicy Coordinator::getSliceRecoveryPolicy(const std::string& graphId) const {
    std::lock_guard lock(m_mutex);
    return findGraph(graphId).recoveryPolicy;
}

uint64_t Coordinator::subscribeGraphEvents(const std::string& graphId, GraphEventCallback cb) {
    {
        std::lock_guard lock(m_mutex);
        (void)findGraph(graphId); // Throws if graphId does not exist
    }
    std::lock_guard evLock(m_eventMutex);
    const uint64_t id = m_nextEventSubId++;
    m_eventSubscribers[graphId].emplace(id, std::move(cb));
    return id;
}

void Coordinator::unsubscribeGraphEvents(const std::string& graphId, uint64_t subscriptionId) {
    std::lock_guard evLock(m_eventMutex);
    auto it = m_eventSubscribers.find(graphId);
    if (it != m_eventSubscribers.end()) {
        it->second.erase(subscriptionId);
        if (it->second.empty()) {
            m_eventSubscribers.erase(it);
        }
    }
}

void Coordinator::cacheNodePluginState(const std::string& graphId,
                                       const std::string& nodeId,
                                       std::string stateData) {
    std::lock_guard lock(m_mutex);
    auto it = m_graphs.find(graphId);
    if (it == m_graphs.end()) return;
    if (stateData.empty()) {
        it->second.cachedPluginStates.erase(nodeId);
    } else {
        it->second.cachedPluginStates[nodeId] = std::move(stateData);
    }
}

void Coordinator::emitGraphEvent(const GraphHealthEvent& event) {
    std::vector<GraphEventCallback> callbacks;
    {
        std::lock_guard evLock(m_eventMutex);
        auto it = m_eventSubscribers.find(event.graphId);
        if (it == m_eventSubscribers.end()) return;
        callbacks.reserve(it->second.size());
        for (const auto& [_, cb] : it->second) {
            if (cb) callbacks.push_back(cb);
        }
    }
    for (const auto& cb : callbacks) {
        try {
            cb(event);
        } catch (const std::exception& e) {
            spdlog::warn("Coordinator: graph event subscriber threw: {}", e.what());
        }
    }
}

void Coordinator::notifyWatchdogWake() {
    {
        std::lock_guard lk(m_watchdogMutex);
        ++m_watchdogWakeEpoch;
    }
    m_watchdogCv.notify_all();
}

void Coordinator::ensureWatchdogStarted() {
    std::lock_guard lk(m_watchdogMutex);
    if (!m_watchdogStarted && !m_watchdogStop) {
        m_watchdogStarted = true;
        m_watchdogThread = std::thread([this]() { watchdogLoop(); });
    }
}

void Coordinator::attachCrashWatcher(const std::shared_ptr<ProcessSlice>& ps,
                                     const std::string& graphId,
                                     uint64_t activationEpoch,
                                     const std::string& sliceKey) {
    if (!ps) return;
    std::weak_ptr<ProcessSlice> weakPs = ps;
    ps->setUnexpectedExitCallback(
        [this, graphId, activationEpoch, sliceKey, weakPs](
            const std::string& sliceId, int exitCode, const std::string& stderrSummary) {
            PendingCrash crash;
            crash.graphId = graphId;
            crash.activationEpoch = activationEpoch;
            crash.sliceKey = sliceKey;
            crash.sliceId = sliceId;
            crash.crashedSlice = weakPs;
            crash.exitCode = exitCode;
            crash.stderrSummary = stderrSummary;
            enqueueSliceCrash(std::move(crash));
        });
}

void Coordinator::enqueueSliceCrash(PendingCrash crash) {
    {
        std::lock_guard lk(m_watchdogMutex);
        if (m_watchdogStop) return;
        m_pendingCrashes.push_back(std::move(crash));
    }
    m_watchdogCv.notify_all();
}

bool Coordinator::tryRelaunchSlice(const std::string& graphId,
                                   uint64_t expectedEpoch,
                                   const std::string& sliceKey,
                                   const std::shared_ptr<ProcessSlice>& expectedOldSlice,
                                   bool isAutoRestart,
                                   RestartSliceResult& outResult,
                                   std::string& outError) {
    std::shared_ptr<std::mutex> mutMtx;
    try {
        mutMtx = getMutationMutex(graphId);
    } catch (const std::exception& e) {
        outError = e.what();
        return false;
    }

    std::lock_guard mutLock(*mutMtx);

    std::string sliceJson;
    std::string sliceId;
    std::string hostBin;
    uint32_t sliceIndex = 0;
    uint64_t actualEpoch = 0;
    std::shared_ptr<ProcessSlice> oldSlice;
    std::vector<std::pair<std::string, std::string>> statesToRestore;
    std::vector<std::string> deltaNodesToRestore;

    {
        std::lock_guard lock(m_mutex);
        auto git = m_graphs.find(graphId);
        if (git == m_graphs.end() || git->second.state != GraphState::Active) {
            outError = "Graph is no longer active";
            return false;
        }
        auto& mg = git->second;
        if (expectedEpoch != 0 && mg.activationEpoch != expectedEpoch) {
            outError = "Graph activation epoch changed";
            return false;
        }
        auto sit = mg.slicesByKey.find(sliceKey);
        if (sit == mg.slicesByKey.end() || !sit->second) {
            outError = std::format("Slice '{}' no longer exists in graph", sliceKey);
            return false;
        }
        if (expectedOldSlice && sit->second != expectedOldSlice) {
            outError = "Slice was already replaced";
            return false;
        }
        auto jit = mg.sliceJsonByKey.find(sliceKey);
        if (jit == mg.sliceJsonByKey.end()) {
            outError = std::format("Serialized snapshot missing for slice '{}'", sliceKey);
            return false;
        }

        oldSlice = sit->second;
        sliceId = oldSlice->sliceId();
        sliceJson = jit->second;
        hostBin = m_hostBinaryPath;
        actualEpoch = mg.activationEpoch;

        bool foundIdx = false;
        for (size_t i = 0; i < mg.sliceResult.sliceKeys.size(); ++i) {
            if (mg.sliceResult.sliceKeys[i] == sliceKey) {
                sliceIndex = static_cast<uint32_t>(i);
                foundIdx = true;
                break;
            }
        }
        if (!foundIdx || sliceIndex >= mg.slices.size()) {
            outError = std::format("Slice index missing for key '{}'", sliceKey);
            return false;
        }

        for (const auto& [nid, _] : mg.sliceResult.slices[sliceIndex].nodes()) {
            const auto* gNode = mg.graph.findNode(nid);
            if (!gNode) continue;
            if (gNode->type == NodeType::Plugin) {
                if (auto cit = mg.cachedPluginStates.find(nid);
                    cit != mg.cachedPluginStates.end() && !cit->second.empty()) {
                    statesToRestore.emplace_back(nid, cit->second);
                }
                if (gNode->delta && !gNode->bypassed && nodeSupportsDelta(*gNode)) {
                    deltaNodesToRestore.push_back(nid);
                }
            }
        }
    }

    // Terminate old slice BEFORE launching replacement so SPSC shared memory ring
    // endpoints are never concurrently held by two processes.
    if (oldSlice) {
        oldSlice->terminate();
    }

    auto newSlice = std::make_shared<ProcessSlice>();
    newSlice->setSliceId(sliceId);
    attachCrashWatcher(newSlice, graphId, actualEpoch, sliceKey);
    if (!newSlice->launch(hostBin, sliceJson, {}, /*enableControlPlane=*/true)) {
        auto diag = newSlice->recentStderrSummary();
        outError = diag.empty()
            ? std::format("Failed to relaunch slice '{}'", sliceId)
            : std::format("Failed to relaunch slice '{}': {}", sliceId, diag);
        return false;
    }

    // Restore cached plugin state blobs
    uint32_t restoredStates = 0;
    for (const auto& [nid, blob] : statesToRestore) {
        rps::host::HostCommand scmd;
        scmd.set_node_id(nid);
        scmd.mutable_set_state()->set_state_data(blob);
        auto reply = newSlice->sendRequest(std::move(scmd), 5000);
        if (reply && reply->has_set_state_result() && reply->set_state_result().success()) {
            ++restoredStates;
        } else {
            spdlog::warn("Coordinator: failed to restore cached state for node '{}' on restarted slice '{}'",
                         nid, sliceId);
        }
    }

    // Re-apply session-only delta toggles (not persisted in sliceJson)
    for (const auto& nid : deltaNodesToRestore) {
        rps::host::HostCommand dcmd;
        dcmd.set_node_id(nid);
        dcmd.mutable_set_node_delta()->set_delta(true);
        (void)newSlice->sendRequest(std::move(dcmd), 3000);
    }

    const int64_t newPid = newSlice->pid();
    {
        std::lock_guard lock(m_mutex);
        auto git = m_graphs.find(graphId);
        if (git == m_graphs.end() ||
            git->second.state != GraphState::Active ||
            git->second.activationEpoch != actualEpoch ||
            sliceIndex >= git->second.slices.size()) {
            newSlice->terminate();
            outError = "Graph deactivated during slice restart";
            return false;
        }
        auto& mg = git->second;
        mg.slices[sliceIndex] = newSlice;
        mg.slicesByKey[sliceKey] = newSlice;
        auto& tracker = mg.sliceHealthByKey[sliceKey];
        ++tracker.totalRestarts;
        if (isAutoRestart) {
            ++tracker.consecutiveRestarts;
        } else {
            tracker.consecutiveRestarts = 0;
        }
        tracker.lastLaunchTime = std::chrono::steady_clock::now();
    }

    outResult.newPid = newPid;
    outResult.restoredPluginStates = restoredStates;

    GraphHealthEvent ev;
    ev.type = GraphHealthEventType::SliceRestarted;
    ev.graphId = graphId;
    ev.timestampMs = nowEpochMs();
    ev.sliceId = sliceId;
    ev.sliceIndex = sliceIndex;
    ev.newPid = newPid;
    ev.restoredPluginStates = restoredStates;
    emitGraphEvent(ev);

    spdlog::info("Coordinator: restarted slice '{}' (idx={}, new_pid={}, restored_states={}, auto={})",
                 sliceId, sliceIndex, newPid, restoredStates, isAutoRestart);
    return true;
}

RestartSliceResult Coordinator::restartSlice(const std::string& graphId,
                                             const std::string& sliceId) {
    std::string matchedKey;
    uint64_t epoch = 0;
    {
        std::lock_guard lock(m_mutex);
        const auto& mg = findGraph(graphId);
        if (mg.state != GraphState::Active) {
            throw std::runtime_error("Cannot restart slice on an inactive graph");
        }
        if (mg.slices.empty()) {
            throw std::runtime_error("Graph is running in-process without worker slices");
        }
        epoch = mg.activationEpoch;
        for (size_t i = 0; i < mg.slices.size() && i < mg.sliceResult.sliceKeys.size(); ++i) {
            const auto& ps = mg.slices[i];
            const auto& key = mg.sliceResult.sliceKeys[i];
            if ((ps && ps->sliceId() == sliceId) || key == sliceId) {
                matchedKey = key;
                break;
            }
        }
    }

    if (matchedKey.empty()) {
        throw std::invalid_argument(std::format(
            "Slice '{}' not found in graph '{}'", sliceId, graphId));
    }

    RestartSliceResult res;
    std::string err;
    if (!tryRelaunchSlice(graphId, epoch, matchedKey, nullptr, /*isAutoRestart=*/false, res, err)) {
        throw std::runtime_error(err.empty() ? "Slice restart failed" : err);
    }
    return res;
}

void Coordinator::watchdogLoop() {
    while (true) {
        PendingCrash crash;
        {
            std::unique_lock lk(m_watchdogMutex);
            m_watchdogCv.wait(lk, [this]() {
                return m_watchdogStop || !m_pendingCrashes.empty();
            });
            if (m_watchdogStop) return;
            crash = std::move(m_pendingCrashes.front());
            m_pendingCrashes.pop_front();
        }

        auto crashedPtr = crash.crashedSlice.lock();
        if (!crashedPtr) continue;

        SliceRecoveryPolicy policy;
        uint32_t sliceIndex = 0;
        uint32_t consecutiveRestarts = 0;
        std::vector<std::string> affectedNodes;
        bool stillMatches = false;

        {
            std::lock_guard lock(m_mutex);
            auto git = m_graphs.find(crash.graphId);
            if (git != m_graphs.end() &&
                git->second.state == GraphState::Active &&
                git->second.activationEpoch == crash.activationEpoch) {
                auto& mg = git->second;
                auto sit = mg.slicesByKey.find(crash.sliceKey);
                if (sit != mg.slicesByKey.end() && sit->second == crashedPtr) {
                    stillMatches = true;
                    policy = mg.recoveryPolicy;
                    for (size_t i = 0; i < mg.sliceResult.sliceKeys.size(); ++i) {
                        if (mg.sliceResult.sliceKeys[i] == crash.sliceKey) {
                            sliceIndex = static_cast<uint32_t>(i);
                            for (const auto& [nid, _] : mg.sliceResult.slices[i].nodes()) {
                                if (mg.graph.findNode(nid)) {
                                    affectedNodes.push_back(nid);
                                }
                            }
                            break;
                        }
                    }
                    std::sort(affectedNodes.begin(), affectedNodes.end());

                    auto& tracker = mg.sliceHealthByKey[crash.sliceKey];
                    const auto now = std::chrono::steady_clock::now();
                    if (tracker.lastLaunchTime.time_since_epoch().count() > 0) {
                        const auto uptimeSec = std::chrono::duration_cast<std::chrono::seconds>(
                            now - tracker.lastLaunchTime).count();
                        if (uptimeSec >= static_cast<int64_t>(policy.healthyResetSeconds)) {
                            tracker.consecutiveRestarts = 0;
                        }
                    }
                    consecutiveRestarts = tracker.consecutiveRestarts;
                }
            }
        }

        if (!stillMatches) continue;

        // 1. Always emit SliceCrashed event
        {
            GraphHealthEvent ev;
            ev.type = GraphHealthEventType::SliceCrashed;
            ev.graphId = crash.graphId;
            ev.timestampMs = nowEpochMs();
            ev.sliceId = crash.sliceId;
            ev.sliceIndex = sliceIndex;
            ev.exitCode = crash.exitCode;
            ev.stderrSummary = crash.stderrSummary;
            ev.affectedNodeIds = affectedNodes;
            emitGraphEvent(ev);
        }

        // 2. If auto-restart is not enabled, stop here (manual RestartGraphSlice remains available)
        if (!policy.autoRestartOnCrash) {
            continue;
        }

        // 3. Auto-restart loop with exponential backoff up to policy.maxRestarts
        while (true) {
            if (consecutiveRestarts >= policy.maxRestarts) {
                GraphHealthEvent ev;
                ev.type = GraphHealthEventType::SliceFailedPermanently;
                ev.graphId = crash.graphId;
                ev.timestampMs = nowEpochMs();
                ev.sliceId = crash.sliceId;
                ev.sliceIndex = sliceIndex;
                ev.reason = std::format(
                    "Exceeded maximum consecutive restart attempts ({}/{})",
                    consecutiveRestarts, policy.maxRestarts);
                emitGraphEvent(ev);
                spdlog::error("Coordinator: slice '{}' in graph '{}' failed permanently ({})",
                              crash.sliceId, crash.graphId, ev.reason);
                break;
            }

            const uint32_t attempt = consecutiveRestarts + 1;
            const uint32_t shift = std::min(consecutiveRestarts, 10u);
            const uint32_t backoffMs = std::min(
                policy.maxBackoffMs,
                static_cast<uint32_t>(std::min<uint64_t>(
                    static_cast<uint64_t>(policy.initialBackoffMs) << shift,
                    policy.maxBackoffMs)));

            {
                GraphHealthEvent ev;
                ev.type = GraphHealthEventType::SliceRestarting;
                ev.graphId = crash.graphId;
                ev.timestampMs = nowEpochMs();
                ev.sliceId = crash.sliceId;
                ev.sliceIndex = sliceIndex;
                ev.attempt = attempt;
                ev.maxAttempts = policy.maxRestarts;
                ev.backoffMs = backoffMs;
                emitGraphEvent(ev);
            }

            // Interruptible backoff wait
            {
                std::unique_lock lk(m_watchdogMutex);
                const uint64_t wakeEpoch = m_watchdogWakeEpoch;
                m_watchdogCv.wait_for(lk, std::chrono::milliseconds(backoffMs), [this, wakeEpoch]() {
                    return m_watchdogStop || m_watchdogWakeEpoch != wakeEpoch;
                });
                if (m_watchdogStop) return;
            }

            RestartSliceResult res;
            std::string err;
            if (tryRelaunchSlice(crash.graphId, crash.activationEpoch, crash.sliceKey,
                                 crashedPtr, /*isAutoRestart=*/true, res, err)) {
                break; // Successfully restarted!
            }

            // Verify whether graph was deactivated or slice was already replaced
            bool graphStillMatches = false;
            {
                std::lock_guard lock(m_mutex);
                auto git = m_graphs.find(crash.graphId);
                if (git != m_graphs.end() &&
                    git->second.state == GraphState::Active &&
                    git->second.activationEpoch == crash.activationEpoch) {
                    auto sit = git->second.slicesByKey.find(crash.sliceKey);
                    if (sit != git->second.slicesByKey.end() && sit->second == crashedPtr) {
                        graphStillMatches = true;
                        auto& tracker = git->second.sliceHealthByKey[crash.sliceKey];
                        ++tracker.consecutiveRestarts;
                        consecutiveRestarts = tracker.consecutiveRestarts;
                    }
                }
            }
            if (!graphStillMatches) {
                break; // Deactivated or superseded by live swap / manual restart
            }
            spdlog::warn("Coordinator: auto-restart attempt {}/{} failed for slice '{}': {}",
                         attempt, policy.maxRestarts, crash.sliceId, err);
        }
    }
}

} // namespace rps::coordinator
