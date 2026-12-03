#include <rps/coordinator/PdcInserter.hpp>
#include <rps/coordinator/LatencyCalculator.hpp>

#include <algorithm>
#include <format>
#include <unordered_map>

namespace rps::coordinator {

namespace {

/// Splice a DelayNode of @p delaySamples onto edge @p e in @p graph.
std::string spliceDelayOnEdge(Graph& graph,
                              const Edge& e,
                              uint32_t delaySamples,
                              const std::string& idBase) {
    ChannelLayout layout{ChannelFormat::Stereo, 2};
    if (const auto* dstNode = graph.findNode(e.destNodeId);
        dstNode && e.destPort < dstNode->inputPorts.size()) {
        layout = dstNode->inputPorts[e.destPort].layout;
    } else if (const auto* srcNode = graph.findNode(e.sourceNodeId);
               srcNode && e.sourcePort < srcNode->outputPorts.size()) {
        layout = srcNode->outputPorts[e.sourcePort].layout;
    }

    std::string delayId = idBase;
    uint32_t suffix = 1;
    while (graph.findNode(delayId) != nullptr) {
        delayId = std::format("{}_{}", idBase, suffix++);
    }

    DelayNodeConfig cfg;
    cfg.layout = layout;
    cfg.delaySamples = delaySamples;
    auto delayNode = createDelayNode(delayId, cfg);
    if (const auto* dstNode = graph.findNode(e.destNodeId)) {
        delayNode.sliceHint = dstNode->sliceHint;
    }

    graph.removeEdge(e.id);
    graph.addNode(std::move(delayNode));
    graph.addEdge(e.sourceNodeId, e.sourcePort, delayId, 0);
    graph.addEdge(delayId, 0, e.destNodeId, e.destPort);
    return delayId;
}

} // namespace

uint32_t PdcInserter::stripPdcNodes(Graph& graph) {
    std::vector<std::string> pdcIds;
    for (const auto& [id, node] : graph.nodes()) {
        if (node.type == NodeType::Delay && id.starts_with("__pdc_")) {
            pdcIds.push_back(id);
        }
    }
    std::sort(pdcIds.begin(), pdcIds.end());

    uint32_t removed = 0;
    for (const auto& id : pdcIds) {
        auto inEdges = graph.edgesTo(id);
        auto outEdges = graph.edgesFrom(id);
        if (inEdges.size() == 1 && !outEdges.empty()) {
            Edge inCopy = *inEdges[0];
            std::vector<Edge> outCopies;
            outCopies.reserve(outEdges.size());
            for (const auto* oe : outEdges) outCopies.push_back(*oe);

            graph.removeNode(id);
            for (const auto& oe : outCopies) {
                graph.addEdge(inCopy.sourceNodeId, inCopy.sourcePort,
                              oe.destNodeId, oe.destPort);
            }
            ++removed;
        }
    }
    return removed;
}

PdcResult PdcInserter::insert(Graph& graph, bool alignOutputs) {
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

        // 1. Align converging branches at multi-input nodes (e.g. MixerNode)
        if (incoming.size() > 1 && maxInLatency > 0) {
            for (const auto& e : incoming) {
                uint32_t srcLat = 0;
                if (auto it = outLatency.find(e.sourceNodeId); it != outLatency.end()) {
                    srcLat = it->second;
                }
                if (srcLat >= maxInLatency) continue;

                const uint32_t delta = maxInLatency - srcLat;
                auto delayId = spliceDelayOnEdge(
                    graph, e, delta, std::format("__pdc_{}_p{}", nodeId, e.destPort));

                outLatency[delayId] = srcLat + delta;
                result.insertedNodeIds.push_back(std::move(delayId));
                ++result.insertedCount;
            }
        }

        // Re-fetch node pointer (safe after graph.addNode() may have rehashed m_nodes)
        const auto* refreshedNode = graph.findNode(nodeId);
        uint32_t selfLat = refreshedNode ? refreshedNode->latencySamples : 0;
        outLatency[nodeId] = maxInLatency + selfLat;
    }

    // 2. Align multiple independent OutputNodes so all top-level outputs stay phase-coherent
    //    (Never cross-align SendNodes, whose downstream paths may converge independently.)
    if (alignOutputs) {
        std::vector<std::string> outputIds;
        for (const auto& id : order) {
            const auto* n = graph.findNode(id);
            if (n && n->type == NodeType::Output) {
                outputIds.push_back(id);
            }
        }

        if (outputIds.size() > 1) {
            uint32_t maxOutLat = 0;
            for (const auto& id : outputIds) {
                maxOutLat = std::max(maxOutLat, outLatency[id]);
            }

            if (maxOutLat > 0) {
                for (const auto& outId : outputIds) {
                    const uint32_t curLat = outLatency[outId];
                    if (curLat >= maxOutLat) continue;

                    auto inEdgesRaw = graph.edgesTo(outId);
                    if (inEdgesRaw.empty()) continue;

                    std::vector<Edge> inCopies;
                    inCopies.reserve(inEdgesRaw.size());
                    for (const auto* ie : inEdgesRaw) {
                        inCopies.push_back(*ie);
                    }
                    std::sort(inCopies.begin(), inCopies.end(), [](const Edge& a, const Edge& b) {
                        if (a.destPort != b.destPort) return a.destPort < b.destPort;
                        return a.id < b.id;
                    });

                    const uint32_t delta = maxOutLat - curLat;
                    for (const auto& inCopy : inCopies) {
                        // If this branch already arrives from an exclusive synthetic __pdc_* node,
                        // extend its delay in place instead of chaining two __pdc_* nodes.
                        if (inCopy.sourceNodeId.starts_with("__pdc_") &&
                            graph.edgesFrom(inCopy.sourceNodeId).size() == 1) {
                            if (auto* existingPdc = graph.findNodeMut(inCopy.sourceNodeId);
                                existingPdc && existingPdc->type == NodeType::Delay && existingPdc->delayConfig) {
                                existingPdc->delayConfig->delaySamples += delta;
                                existingPdc->latencySamples = existingPdc->delayConfig->delaySamples;
                                outLatency[existingPdc->id] = curLat + delta;
                                continue;
                            }
                        }
                        auto delayId = spliceDelayOnEdge(
                            graph, inCopy, delta, std::format("__pdc_out_{}", outId));
                        outLatency[delayId] = curLat + delta;
                        result.insertedNodeIds.push_back(std::move(delayId));
                        ++result.insertedCount;
                    }
                    outLatency[outId] = maxOutLat;
                }
            }
        }
    }

    auto latencies = LatencyCalculator::compute(graph);
    for (const auto& [_, lat] : latencies) {
        result.maxOutputLatency = std::max(result.maxOutputLatency, lat);
    }
    return result;
}

} // namespace rps::coordinator
