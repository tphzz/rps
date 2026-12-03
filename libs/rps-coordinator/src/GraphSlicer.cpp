#include <rps/coordinator/GraphSlicer.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <limits>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace rps::coordinator {

namespace {

/// Propagate slice assignments to non-plugin nodes while keeping the slice graph
/// acyclic:
/// 1. Forward pass (topological order): nodes with already-assigned upstream
///    producers take max(srcSlice), so fan-in nodes (e.g., Mixer + Output) land
///    at or after all their upstream slices.
/// 2. Reverse pass (reverse topological order): still-unassigned upstream nodes
///    (e.g., Input + pre-plugin Gain) take min(destSlice), so fan-out sources
///    land at or before all their downstream slices.
/// 3. Remaining unassigned nodes default to slice 0.
void propagateNonPluginNodes(const Graph& graph,
                             const std::vector<std::string>& topoOrder,
                             std::unordered_map<std::string, uint32_t>& assignment) {
    // Pass 1: downstream propagation from upstream producers (max slice index)
    for (const auto& nodeId : topoOrder) {
        if (assignment.contains(nodeId)) continue;
        bool found = false;
        uint32_t maxSrc = 0;
        for (const auto* e : graph.edgesTo(nodeId)) {
            auto it = assignment.find(e->sourceNodeId);
            if (it != assignment.end()) {
                maxSrc = found ? std::max(maxSrc, it->second) : it->second;
                found = true;
            }
        }
        if (found) {
            assignment[nodeId] = maxSrc;
        }
    }

    // Pass 2: upstream propagation from downstream consumers (min slice index)
    for (auto it = topoOrder.rbegin(); it != topoOrder.rend(); ++it) {
        const auto& nodeId = *it;
        if (assignment.contains(nodeId)) continue;
        bool found = false;
        uint32_t minDst = std::numeric_limits<uint32_t>::max();
        for (const auto* e : graph.edgesFrom(nodeId)) {
            auto dstIt = assignment.find(e->destNodeId);
            if (dstIt != assignment.end()) {
                minDst = std::min(minDst, dstIt->second);
                found = true;
            }
        }
        if (found) {
            assignment[nodeId] = minDst;
        }
    }

    // Pass 3: any disconnected/orphan nodes (including a disconnected OutputNode)
    // co-locate with the first assigned InputNode so external I/O always clocks silence cleanly.
    uint32_t fallbackSlice = 0;
    for (const auto& nodeId : topoOrder) {
        const auto* node = graph.findNode(nodeId);
        if (node && (node->type == NodeType::Input || node->type == NodeType::SidechainInput)) {
            if (auto it = assignment.find(nodeId); it != assignment.end()) {
                fallbackSlice = it->second;
                break;
            }
        }
    }
    for (const auto& nodeId : topoOrder) {
        if (!assignment.contains(nodeId)) {
            assignment[nodeId] = fallbackSlice;
        }
    }
}

/// Deterministic topological order (with alphabetical tie-breaking on node IDs)
/// so slice numbering never depends on std::unordered_map bucket iteration order.
std::vector<std::string> deterministicTopoOrder(const Graph& graph) {
    auto waves = graph.computeWavefronts();
    std::vector<std::string> order;
    order.reserve(graph.nodeCount());
    for (const auto& wave : waves) {
        for (const auto& id : wave) {
            order.push_back(id);
        }
    }
    if (order.size() != graph.nodeCount()) {
        // Fallback if graph had a cycle
        auto ids = graph.nodeIds();
        std::sort(ids.begin(), ids.end());
        return ids;
    }
    return order;
}

struct SliceAssignment {
    std::unordered_map<std::string, uint32_t> nodeToSlice;
    std::unordered_map<uint32_t, std::string> rawSliceKeys;
};

// Assign a unique slice index and stable ownership key to each node based on the strategy.
SliceAssignment assignSlices(const Graph& graph, SlicingStrategy strategy) {
    SliceAssignment out;
    const auto topoOrder = deterministicTopoOrder(graph);

    if (strategy == SlicingStrategy::Performance) {
        out.rawSliceKeys[0] = "main";
        for (const auto& id : topoOrder) {
            out.nodeToSlice[id] = 0;
        }
        return out;
    }

    if (strategy == SlicingStrategy::CrashIsolation) {
        // Each PluginNode gets its own slice, assigned deterministically in
        // topological order so upstream plugins get lower slice indices.
        uint32_t nextSlice = 0;
        for (const auto& id : topoOrder) {
            const auto* node = graph.findNode(id);
            if (node && node->type == NodeType::Plugin) {
                out.rawSliceKeys[nextSlice] = "plugin:" + id;
                out.nodeToSlice[id] = nextSlice++;
            }
        }

        if (nextSlice == 0) {
            // No plugins — everything in one I/O slice
            out.rawSliceKeys[0] = "io";
            for (const auto& id : topoOrder) {
                out.nodeToSlice[id] = 0;
            }
            return out;
        }

        propagateNonPluginNodes(graph, topoOrder, out.nodeToSlice);
        return out;
    }

    // Default strategy: group PluginNodes by sliceHint in deterministic topo order
    {
        std::unordered_map<std::string, uint32_t> hintToSlice;
        uint32_t nextSlice = 0;
        hintToSlice[""] = nextSlice;
        out.rawSliceKeys[nextSlice] = "hint:";
        ++nextSlice;

        for (const auto& id : topoOrder) {
            const auto* node = graph.findNode(id);
            if (node && (node->type == NodeType::Plugin || !node->sliceHint.empty())) {
                const std::string& hint = node->sliceHint;
                if (!hintToSlice.contains(hint)) {
                    hintToSlice[hint] = nextSlice;
                    out.rawSliceKeys[nextSlice] = "hint:" + hint;
                    ++nextSlice;
                }
                out.nodeToSlice[id] = hintToSlice[hint];
            }
        }

        propagateNonPluginNodes(graph, topoOrder, out.nodeToSlice);
        return out;
    }
}

// Compact slice indices so they're contiguous starting from 0.
// Returns the ordered stable slice keys for compacted indices [0..sliceCount-1].
std::vector<std::string> compactSliceIndices(SliceAssignment& sa) {
    std::set<uint32_t> usedIndices;
    for (const auto& [_, idx] : sa.nodeToSlice) {
        usedIndices.insert(idx);
    }

    std::unordered_map<uint32_t, uint32_t> remap;
    std::vector<std::string> compactedKeys;
    compactedKeys.reserve(usedIndices.size());
    uint32_t next = 0;
    for (uint32_t idx : usedIndices) {
        remap[idx] = next++;
        auto kit = sa.rawSliceKeys.find(idx);
        compactedKeys.push_back(kit != sa.rawSliceKeys.end() ? kit->second : std::format("slice:{}", idx));
    }

    for (auto& [_, idx] : sa.nodeToSlice) {
        idx = remap[idx];
    }

    return compactedKeys;
}

} // anonymous namespace

std::string ShmBridge::logicalKey() const {
    return std::format("{}|{}|{}|{}|{}|{}|{}",
                       sourceSliceKey, sourceNodeId, sourcePort,
                       destSliceKey, destNodeId, destPort,
                       channelCount);
}

// ---------------------------------------------------------------------------
// SliceResult::hasSliceCycle
// ---------------------------------------------------------------------------

bool SliceResult::hasSliceCycle() const {
    const size_t n = slices.size();
    if (n <= 1 || bridges.empty()) return false;

    std::vector<std::vector<uint32_t>> adj(n);
    std::vector<uint32_t> inDegree(n, 0);
    std::set<std::pair<uint32_t, uint32_t>> seen;

    for (const auto& b : bridges) {
        if (b.sourceSlice >= n || b.destSlice >= n) continue;
        if (b.sourceSlice == b.destSlice) return true;
        if (seen.insert({b.sourceSlice, b.destSlice}).second) {
            adj[b.sourceSlice].push_back(b.destSlice);
            ++inDegree[b.destSlice];
        }
    }

    std::queue<uint32_t> q;
    for (uint32_t i = 0; i < n; ++i) {
        if (inDegree[i] == 0) q.push(i);
    }

    size_t visited = 0;
    while (!q.empty()) {
        uint32_t u = q.front();
        q.pop();
        ++visited;
        for (uint32_t v : adj[u]) {
            if (--inDegree[v] == 0) {
                q.push(v);
            }
        }
    }
    return visited != n;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

SliceResult sliceGraph(const Graph& graph,
                       SlicingStrategy strategy,
                       const std::string& bridgePrefix,
                       const std::unordered_map<std::string, std::string>& reusableBridges,
                       uint32_t* nextBridgeIndex) {
    SliceResult result;

    // Performance strategy: return the original graph as-is
    if (strategy == SlicingStrategy::Performance) {
        result.slices.push_back(graph); // copy
        result.sliceKeys.push_back("main");
        return result;
    }

    // Assign each node to a slice
    auto sa = assignSlices(graph, strategy);
    auto sliceKeys = compactSliceIndices(sa);
    const uint32_t sliceCount = static_cast<uint32_t>(sliceKeys.size());

    // If everything ended up in one slice, return original with its stable key
    if (sliceCount <= 1) {
        result.slices.push_back(graph);
        result.sliceKeys.push_back(sliceKeys.empty() ? "main" : sliceKeys[0]);
        return result;
    }

    spdlog::debug("GraphSlicer: partitioning into {} slices", sliceCount);

    // Create empty subgraphs with the same config
    result.slices.resize(sliceCount);
    result.sliceKeys = std::move(sliceKeys);
    for (auto& slice : result.slices) {
        slice.setConfig(graph.config());
    }

    // Add nodes to their respective slices in deterministic order
    const auto topoOrder = deterministicTopoOrder(graph);
    for (const auto& id : topoOrder) {
        const auto* node = graph.findNode(id);
        if (!node) continue;
        uint32_t sliceIdx = sa.nodeToSlice.at(id);
        result.slices[sliceIdx].addNode(*node);
    }

    const std::string prefix = bridgePrefix.empty() ? "rps_bridge" : bridgePrefix;

    // Process edges: internal edges stay, cross-slice edges get Send/Receive bridges
    uint32_t localBridgeCounter = 0;
    for (const auto& edge : graph.edges()) {
        uint32_t srcSlice = sa.nodeToSlice.at(edge.sourceNodeId);
        uint32_t dstSlice = sa.nodeToSlice.at(edge.destNodeId);

        if (srcSlice == dstSlice) {
            // Internal edge — add directly to the slice
            result.slices[srcSlice].addEdge(
                edge.sourceNodeId, edge.sourcePort,
                edge.destNodeId, edge.destPort);
        } else {
            // Determine channel layout from the source node's output port
            ChannelLayout bridgeLayout = {ChannelFormat::Stereo, 2}; // default
            const auto* srcNode = graph.findNode(edge.sourceNodeId);
            if (srcNode && edge.sourcePort < srcNode->outputPorts.size()) {
                bridgeLayout = srcNode->outputPorts[edge.sourcePort].layout;
            }
            uint32_t channelCount = bridgeLayout.effectiveChannelCount();
            if (channelCount == 0) channelCount = 2;

            ShmBridge bridge;
            bridge.sourceSlice = srcSlice;
            bridge.destSlice = dstSlice;
            bridge.sourceSliceKey = result.sliceKeys[srcSlice];
            bridge.destSliceKey = result.sliceKeys[dstSlice];
            bridge.sourceNodeId = edge.sourceNodeId;
            bridge.sourcePort = edge.sourcePort;
            bridge.destNodeId = edge.destNodeId;
            bridge.destPort = edge.destPort;
            bridge.channelCount = channelCount;

            // Reuse existing SHM segment if an identical logical bridge already exists
            std::string shmName;
            const auto lkey = bridge.logicalKey();
            if (auto rit = reusableBridges.find(lkey);
                rit != reusableBridges.end() && !rit->second.empty()) {
                shmName = rit->second;
            } else {
                const uint32_t idx = nextBridgeIndex ? (*nextBridgeIndex)++ : localBridgeCounter++;
                shmName = bridgePrefix.empty()
                    ? std::format("{}_{}", prefix, idx)
                    : std::format("{}_b{}", prefix, idx);
            }

            // Endpoint-deterministic Send/Receive IDs so untouched slices keep identical JSON
            std::string sendBase = std::format("__send_{}_{}_to_{}_{}",
                                               edge.sourceNodeId, edge.sourcePort,
                                               edge.destNodeId, edge.destPort);
            std::string sendId = sendBase;
            uint32_t sendSuffix = 2;
            while (result.slices[srcSlice].findNode(sendId) != nullptr) {
                sendId = std::format("{}_{}", sendBase, sendSuffix++);
            }

            std::string recvBase = std::format("__recv_{}_{}_to_{}_{}",
                                               edge.sourceNodeId, edge.sourcePort,
                                               edge.destNodeId, edge.destPort);
            std::string recvId = recvBase;
            uint32_t recvSuffix = 2;
            while (result.slices[dstSlice].findNode(recvId) != nullptr) {
                recvId = std::format("{}_{}", recvBase, recvSuffix++);
            }

            // Create SendNode in source slice
            auto sendNode = createSendNode(sendId, {bridgeLayout, shmName});
            result.slices[srcSlice].addNode(std::move(sendNode));
            result.slices[srcSlice].addEdge(
                edge.sourceNodeId, edge.sourcePort,
                sendId, 0);

            // Create ReceiveNode in destination slice
            auto recvNode = createReceiveNode(recvId, {bridgeLayout, shmName});
            result.slices[dstSlice].addNode(std::move(recvNode));
            result.slices[dstSlice].addEdge(
                recvId, 0,
                edge.destNodeId, edge.destPort);

            bridge.sendNodeId = std::move(sendId);
            bridge.receiveNodeId = std::move(recvId);
            bridge.shmName = std::move(shmName);
            result.bridges.push_back(std::move(bridge));
        }
    }

    spdlog::debug("GraphSlicer: {} bridges inserted (cycle={})",
                  result.bridges.size(), result.hasSliceCycle());

    return result;
}

} // namespace rps::coordinator
