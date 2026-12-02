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

    // Pass 3: any disconnected/orphan nodes default to slice 0
    for (const auto& nodeId : topoOrder) {
        if (!assignment.contains(nodeId)) {
            assignment[nodeId] = 0;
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

// Assign a unique slice index to each node based on the strategy.
// Returns: nodeId → sliceIndex
std::unordered_map<std::string, uint32_t> assignSlices(
    const Graph& graph, SlicingStrategy strategy) {

    std::unordered_map<std::string, uint32_t> assignment;
    const auto topoOrder = deterministicTopoOrder(graph);

    if (strategy == SlicingStrategy::Performance) {
        for (const auto& id : topoOrder) {
            assignment[id] = 0;
        }
        return assignment;
    }

    if (strategy == SlicingStrategy::CrashIsolation) {
        // Each PluginNode gets its own slice, assigned deterministically in
        // topological order so upstream plugins get lower slice indices.
        uint32_t nextSlice = 0;
        for (const auto& id : topoOrder) {
            const auto* node = graph.findNode(id);
            if (node && node->type == NodeType::Plugin) {
                assignment[id] = nextSlice++;
            }
        }

        if (nextSlice == 0) {
            // No plugins — everything in one slice
            for (const auto& id : topoOrder) {
                assignment[id] = 0;
            }
            return assignment;
        }

        propagateNonPluginNodes(graph, topoOrder, assignment);
        return assignment;
    }

    // Default strategy: group PluginNodes by sliceHint in deterministic topo order
    {
        std::unordered_map<std::string, uint32_t> hintToSlice;
        uint32_t nextSlice = 0;
        hintToSlice[""] = nextSlice++; // Empty hint = "main" slice (0)

        for (const auto& id : topoOrder) {
            const auto* node = graph.findNode(id);
            if (node && node->type == NodeType::Plugin) {
                const std::string& hint = node->sliceHint;
                if (!hintToSlice.contains(hint)) {
                    hintToSlice[hint] = nextSlice++;
                }
                assignment[id] = hintToSlice[hint];
            }
        }

        propagateNonPluginNodes(graph, topoOrder, assignment);
        return assignment;
    }
}

// Compact slice indices so they're contiguous starting from 0.
// Returns the number of distinct slices.
uint32_t compactSliceIndices(std::unordered_map<std::string, uint32_t>& assignment) {
    std::set<uint32_t> usedIndices;
    for (const auto& [_, idx] : assignment) {
        usedIndices.insert(idx);
    }

    std::unordered_map<uint32_t, uint32_t> remap;
    uint32_t next = 0;
    for (uint32_t idx : usedIndices) {
        remap[idx] = next++;
    }

    for (auto& [_, idx] : assignment) {
        idx = remap[idx];
    }

    return next;
}

} // anonymous namespace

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
                       const std::string& bridgePrefix) {
    SliceResult result;

    // Performance strategy: return the original graph as-is
    if (strategy == SlicingStrategy::Performance) {
        result.slices.push_back(graph); // copy
        return result;
    }

    // Assign each node to a slice
    auto assignment = assignSlices(graph, strategy);
    uint32_t sliceCount = compactSliceIndices(assignment);

    // If everything ended up in one slice, return original
    if (sliceCount <= 1) {
        result.slices.push_back(graph);
        return result;
    }

    spdlog::debug("GraphSlicer: partitioning into {} slices", sliceCount);

    // Create empty subgraphs with the same config
    result.slices.resize(sliceCount);
    for (auto& slice : result.slices) {
        slice.setConfig(graph.config());
    }

    // Add nodes to their respective slices in deterministic order
    const auto topoOrder = deterministicTopoOrder(graph);
    for (const auto& id : topoOrder) {
        const auto* node = graph.findNode(id);
        if (!node) continue;
        uint32_t sliceIdx = assignment.at(id);
        result.slices[sliceIdx].addNode(*node);
    }

    const std::string prefix = bridgePrefix.empty() ? "rps_bridge" : bridgePrefix;

    // Process edges: internal edges stay, cross-slice edges get Send/Receive bridges
    uint32_t bridgeCounter = 0;
    for (const auto& edge : graph.edges()) {
        uint32_t srcSlice = assignment.at(edge.sourceNodeId);
        uint32_t dstSlice = assignment.at(edge.destNodeId);

        if (srcSlice == dstSlice) {
            // Internal edge — add directly to the slice
            result.slices[srcSlice].addEdge(
                edge.sourceNodeId, edge.sourcePort,
                edge.destNodeId, edge.destPort);
        } else {
            // Cross-slice edge — insert Send/Receive bridge
            const uint32_t idx = bridgeCounter++;
            std::string shmName = bridgePrefix.empty()
                ? std::format("{}_{}", prefix, idx)
                : std::format("{}_b{}", prefix, idx);
            std::string sendId = std::format("__send_{}_{}", edge.sourceNodeId, idx + 1);
            std::string recvId = std::format("__recv_{}_{}", edge.destNodeId, idx + 1);

            // Determine channel layout from the source node's output port
            ChannelLayout bridgeLayout = {ChannelFormat::Stereo, 2}; // default
            const auto* srcNode = graph.findNode(edge.sourceNodeId);
            if (srcNode && edge.sourcePort < srcNode->outputPorts.size()) {
                bridgeLayout = srcNode->outputPorts[edge.sourcePort].layout;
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

            // Record the bridge
            ShmBridge bridge;
            bridge.sendNodeId = sendId;
            bridge.receiveNodeId = recvId;
            bridge.shmName = shmName;
            bridge.sourceSlice = srcSlice;
            bridge.destSlice = dstSlice;
            result.bridges.push_back(std::move(bridge));
        }
    }

    spdlog::debug("GraphSlicer: {} bridges inserted (cycle={})",
                  result.bridges.size(), result.hasSliceCycle());

    return result;
}

} // namespace rps::coordinator
