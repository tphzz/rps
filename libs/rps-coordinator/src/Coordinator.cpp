#include <rps/coordinator/Coordinator.hpp>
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

        if (mg.state == GraphState::Active && mg.audioRing) {
            uint32_t lat = 0;
            uint32_t gen = 0;
            if (mg.audioRing->readPublishedLatency(lat, gen)) {
                hasPublishedOutputLat = true;
                publishedOutputLat = lat;
            }
        }
        for (const auto& ring : mg.bridges) {
            if (!ring) continue;
            uint32_t lat = 0;
            uint32_t gen = 0;
            (void)ring->readPublishedLatency(lat, gen);
            bridgeRingInfo[ring->name()] = {lat, ring->header().numChannels};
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

    // Seed baseline own latencies from graph definitions (e.g. DelayNode::delaySamples)
    for (const auto& [nid, node] : graphCopy.nodes()) {
        uint32_t own = node.latencySamples;
        if (node.type == NodeType::Delay && node.delayConfig) {
            own = node.delayConfig->delaySamples;
        }
        telemetry.nodeOwnLatency[nid] = own;
        telemetry.nodeSliceIndex[nid] = -1;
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

    const auto val = graphCopy.validate();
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
