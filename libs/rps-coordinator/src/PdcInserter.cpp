#include <rps/coordinator/PdcInserter.hpp>
#include <rps/coordinator/LatencyCalculator.hpp>

#include <algorithm>
#include <format>
#include <unordered_map>

namespace rps::coordinator {

PdcResult PdcInserter::insert(Graph& graph) {
    PdcResult result;

    // Deterministic topological order via wavefronts (sorted within each depth)
    auto wavefronts = graph.computeWavefronts();
    if (wavefronts.empty() && graph.nodeCount() > 0) {
        return result; // Cycle detected
    }

    std::vector<std::string> order;
    order.reserve(graph.nodeCount());
    for (const auto& wave : wavefronts) {
        for (const auto& id : wave) {
            order.push_back(id);
        }
    }

    // Track cumulative output latency leaving every node
    std::unordered_map<std::string, uint32_t> outLatency;
    outLatency.reserve(order.size());

    for (const auto& nodeId : order) {
        const auto* node = graph.findNode(nodeId);
        if (!node) continue;

        // Snapshot incoming edges (copy values since we may mutate graph.edges())
        std::vector<Edge> incoming;
        for (const auto* e : graph.edgesTo(nodeId)) {
            incoming.push_back(*e);
        }
        std::sort(incoming.begin(), incoming.end(), [](const Edge& a, const Edge& b) {
            if (a.destPort != b.destPort) return a.destPort < b.destPort;
            return a.id < b.id;
        });

        uint32_t maxInLatency = 0;
        for (const auto& e : incoming) {
            auto it = outLatency.find(e.sourceNodeId);
            if (it != outLatency.end()) {
                maxInLatency = std::max(maxInLatency, it->second);
            }
        }

        // If multiple branches converge here with unequal latency, splice DelayNodes
        // onto the shorter branches so all inputs arrive sample-aligned.
        if (incoming.size() > 1 && maxInLatency > 0) {
            for (const auto& e : incoming) {
                uint32_t srcLat = 0;
                if (auto it = outLatency.find(e.sourceNodeId); it != outLatency.end()) {
                    srcLat = it->second;
                }
                if (srcLat >= maxInLatency) continue;

                const uint32_t delta = maxInLatency - srcLat;

                // Determine channel layout from destination port (or source port)
                ChannelLayout layout{ChannelFormat::Stereo, 2};
                if (const auto* dstNode = graph.findNode(nodeId);
                    dstNode && e.destPort < dstNode->inputPorts.size()) {
                    layout = dstNode->inputPorts[e.destPort].layout;
                } else if (const auto* srcNode = graph.findNode(e.sourceNodeId);
                           srcNode && e.sourcePort < srcNode->outputPorts.size()) {
                    layout = srcNode->outputPorts[e.sourcePort].layout;
                }

                // Generate a unique, collision-free DelayNode ID
                std::string delayId = std::format("__pdc_{}_p{}", nodeId, e.destPort);
                uint32_t suffix = 1;
                while (graph.findNode(delayId) != nullptr) {
                    delayId = std::format("__pdc_{}_p{}_{}", nodeId, e.destPort, suffix++);
                }

                DelayNodeConfig cfg;
                cfg.layout = layout;
                cfg.delaySamples = delta;
                auto delayNode = createDelayNode(delayId, cfg);
                // Keep compensating delay in the same slice hint as the destination node
                if (const auto* dstNode = graph.findNode(nodeId)) {
                    delayNode.sliceHint = dstNode->sliceHint;
                }

                graph.removeEdge(e.id);
                graph.addNode(std::move(delayNode));
                graph.addEdge(e.sourceNodeId, e.sourcePort, delayId, 0);
                graph.addEdge(delayId, 0, nodeId, e.destPort);

                outLatency[delayId] = srcLat + delta;
                result.insertedNodeIds.push_back(delayId);
                ++result.insertedCount;
            }
        }

        // Re-fetch node pointer (safe after graph.addNode() may have rehashed m_nodes)
        const auto* refreshedNode = graph.findNode(nodeId);
        uint32_t selfLat = refreshedNode ? refreshedNode->latencySamples : 0;
        outLatency[nodeId] = maxInLatency + selfLat;
    }

    auto latencies = LatencyCalculator::compute(graph);
    for (const auto& [_, lat] : latencies) {
        result.maxOutputLatency = std::max(result.maxOutputLatency, lat);
    }
    return result;
}

} // namespace rps::coordinator
