#include <rps/coordinator/Graph.hpp>
#include <rps/coordinator/ChannelFormat.hpp>

#include <algorithm>
#include <format>
#include <queue>
#include <stdexcept>
#include <unordered_set>

namespace rps::coordinator {

Graph::Graph(const Config& config) : m_config(config) {}

// ---------------------------------------------------------------------------
// Node management
// ---------------------------------------------------------------------------

void Graph::addNode(GraphNode node) {
    if (m_nodes.contains(node.id)) {
        throw std::invalid_argument(
            std::format("Node '{}' already exists in graph", node.id));
    }
    auto id = node.id;
    m_nodes.emplace(std::move(id), std::move(node));
}

void Graph::removeNode(const std::string& id) {
    if (!m_nodes.contains(id)) {
        throw std::invalid_argument(
            std::format("Node '{}' not found in graph", id));
    }
    // Remove all edges connected to this node
    std::erase_if(m_edges, [&](const Edge& e) {
        return e.sourceNodeId == id || e.destNodeId == id;
    });
    m_nodes.erase(id);
}

const GraphNode* Graph::findNode(const std::string& id) const {
    auto it = m_nodes.find(id);
    return it != m_nodes.end() ? &it->second : nullptr;
}

GraphNode* Graph::findNodeMut(const std::string& id) {
    auto it = m_nodes.find(id);
    return it != m_nodes.end() ? &it->second : nullptr;
}

std::vector<std::string> Graph::nodeIds() const {
    std::vector<std::string> ids;
    ids.reserve(m_nodes.size());
    for (const auto& [id, _] : m_nodes) {
        ids.push_back(id);
    }
    return ids;
}

// ---------------------------------------------------------------------------
// Edge management
// ---------------------------------------------------------------------------

std::string Graph::addEdge(const std::string& sourceNodeId, uint32_t sourcePort,
                            const std::string& destNodeId, uint32_t destPort) {
    auto edgeId = std::format("e{}", m_nextEdgeId++);
    return addEdgeWithId(edgeId, sourceNodeId, sourcePort, destNodeId, destPort);
}

std::string Graph::addEdgeWithId(const std::string& edgeId,
                                  const std::string& sourceNodeId, uint32_t sourcePort,
                                  const std::string& destNodeId, uint32_t destPort) {
    if (edgeId.empty()) {
        throw std::invalid_argument("Edge id must not be empty");
    }
    if (std::ranges::any_of(m_edges, [&](const Edge& e) { return e.id == edgeId; })) {
        throw std::invalid_argument(std::format("Edge '{}' already exists in graph", edgeId));
    }

    auto* src = findNode(sourceNodeId);
    if (!src) {
        throw std::invalid_argument(
            std::format("Source node '{}' not found", sourceNodeId));
    }
    auto* dst = findNode(destNodeId);
    if (!dst) {
        throw std::invalid_argument(
            std::format("Destination node '{}' not found", destNodeId));
    }

    // Validate port indices
    if (sourcePort >= src->outputPorts.size()) {
        throw std::invalid_argument(
            std::format("Source node '{}' has no output port {}", sourceNodeId, sourcePort));
    }
    if (destPort >= dst->inputPorts.size()) {
        throw std::invalid_argument(
            std::format("Destination node '{}' has no input port {}", destNodeId, destPort));
    }

    // Keep auto-generated "e<N>" counter strictly ahead of any restored numeric edge IDs
    if (edgeId.size() > 1 && edgeId[0] == 'e') {
        uint32_t parsed = 0;
        bool allDigits = true;
        for (size_t i = 1; i < edgeId.size(); ++i) {
            if (edgeId[i] < '0' || edgeId[i] > '9') {
                allDigits = false;
                break;
            }
            parsed = parsed * 10u + static_cast<uint32_t>(edgeId[i] - '0');
        }
        if (allDigits && parsed >= m_nextEdgeId) {
            m_nextEdgeId = parsed + 1;
        }
    }

    m_edges.push_back(Edge{edgeId, sourceNodeId, sourcePort, destNodeId, destPort});
    return edgeId;
}

void Graph::removeEdge(const std::string& id) {
    auto it = std::ranges::find_if(m_edges, [&](const Edge& e) {
        return e.id == id;
    });
    if (it == m_edges.end()) {
        throw std::invalid_argument(
            std::format("Edge '{}' not found", id));
    }
    m_edges.erase(it);
}

std::vector<const Edge*> Graph::edgesFrom(const std::string& nodeId) const {
    std::vector<const Edge*> result;
    for (const auto& e : m_edges) {
        if (e.sourceNodeId == nodeId) result.push_back(&e);
    }
    return result;
}

std::vector<const Edge*> Graph::edgesTo(const std::string& nodeId) const {
    std::vector<const Edge*> result;
    for (const auto& e : m_edges) {
        if (e.destNodeId == nodeId) result.push_back(&e);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Graph algorithms
// ---------------------------------------------------------------------------

std::unordered_map<std::string, std::vector<std::string>> Graph::adjacencyList() const {
    std::unordered_map<std::string, std::vector<std::string>> adj;
    // Initialize all nodes (even those with no edges)
    for (const auto& [id, _] : m_nodes) {
        adj[id]; // ensure entry exists
    }
    for (const auto& e : m_edges) {
        adj[e.sourceNodeId].push_back(e.destNodeId);
    }
    return adj;
}

std::vector<std::string> Graph::topologicalSort() const {
    auto adj = adjacencyList();

    // Compute in-degrees
    std::unordered_map<std::string, int> inDegree;
    for (const auto& [id, _] : m_nodes) {
        inDegree[id] = 0;
    }
    for (const auto& e : m_edges) {
        inDegree[e.destNodeId]++;
    }

    // Kahn's algorithm
    std::queue<std::string> queue;
    for (const auto& [id, deg] : inDegree) {
        if (deg == 0) queue.push(id);
    }

    std::vector<std::string> result;
    result.reserve(m_nodes.size());

    while (!queue.empty()) {
        auto current = queue.front();
        queue.pop();
        result.push_back(current);

        for (const auto& neighbor : adj[current]) {
            if (--inDegree[neighbor] == 0) {
                queue.push(neighbor);
            }
        }
    }

    // If we didn't visit all nodes, there's a cycle
    if (result.size() != m_nodes.size()) {
        return {}; // Cycle detected
    }
    return result;
}

bool Graph::hasCycle() const {
    return topologicalSort().empty() && !m_nodes.empty();
}

ValidationResult Graph::validate(ValidationMode mode) const {
    ValidationResult result;

    // 1. Check for empty graph
    if (m_nodes.empty()) {
        result.valid = false;
        result.errors.push_back({"", "", "Graph is empty"});
        return result;
    }

    // 2. Acyclic check
    auto topoOrder = topologicalSort();
    if (topoOrder.empty()) {
        result.valid = false;
        result.errors.push_back({"", "", "Graph contains a cycle"});
        return result; // Can't do further analysis with cycles
    }

    // 3. Check that at least one InputNode and one OutputNode exist (Strict & Live)
    if (mode != ValidationMode::LiveSlice) {
        bool hasInput = false;
        bool hasOutput = false;
        for (const auto& [_, node] : m_nodes) {
            if (node.type == NodeType::Input || node.type == NodeType::SidechainInput ||
                node.type == NodeType::Receive) {
                hasInput = true;
            }
            if (node.type == NodeType::Output || node.type == NodeType::Send) {
                hasOutput = true;
            }
        }
        if (!hasInput) {
            result.valid = false;
            result.errors.push_back({"", "", "Graph has no input nodes"});
        }
        if (!hasOutput) {
            result.valid = false;
            result.errors.push_back({"", "", "Graph has no output nodes"});
        }
    }

    // 4. In Strict mode, verify that all non-source input ports are connected
    if (mode == ValidationMode::Strict) {
        for (const auto& [id, node] : m_nodes) {
            // Source nodes don't need input connections
            if (node.type == NodeType::Input || node.type == NodeType::SidechainInput ||
                node.type == NodeType::Receive) {
                continue;
            }

            for (const auto& port : node.inputPorts) {
                bool connected = false;
                for (const auto& e : m_edges) {
                    if (e.destNodeId == id && e.destPort == port.index) {
                        connected = true;
                        break;
                    }
                }
                if (!connected) {
                    result.valid = false;
                    result.errors.push_back(
                        {id, "", std::format("Input port {} is not connected", port.index)});
                }
            }
        }
    }

    // 5. Edge port bounds, duplicate exact edge, and channel compatibility checks
    //    (Multiple distinct sources may fan in to the same input port for 64-bit summing.)
    std::unordered_set<std::string> seenExactEdges;
    seenExactEdges.reserve(m_edges.size());
    for (const auto& e : m_edges) {
        auto* src = findNode(e.sourceNodeId);
        auto* dst = findNode(e.destNodeId);
        if (!src) {
            result.valid = false;
            result.errors.push_back(
                {"", e.id, std::format("Source node '{}' not found", e.sourceNodeId)});
            continue;
        }
        if (!dst) {
            result.valid = false;
            result.errors.push_back(
                {"", e.id, std::format("Destination node '{}' not found", e.destNodeId)});
            continue;
        }

        if (e.sourcePort >= src->outputPorts.size()) {
            result.valid = false;
            result.errors.push_back(
                {e.sourceNodeId, e.id,
                 std::format("Source port {} out of range", e.sourcePort)});
            continue;
        }
        if (e.destPort >= dst->inputPorts.size()) {
            result.valid = false;
            result.errors.push_back(
                {e.destNodeId, e.id,
                 std::format("Destination port {} out of range", e.destPort)});
            continue;
        }

        const auto exactEdgeKey = std::format("{}:{}->{}:{}",
                                              e.sourceNodeId, e.sourcePort,
                                              e.destNodeId, e.destPort);
        if (!seenExactEdges.insert(exactEdgeKey).second) {
            result.valid = false;
            result.errors.push_back(
                {e.destNodeId, e.id,
                 std::format("Duplicate connection from '{}:{}' to '{}:{}'",
                             e.sourceNodeId, e.sourcePort,
                             e.destNodeId, e.destPort)});
        }

        const auto& srcLayout = src->outputPorts[e.sourcePort].layout;
        const auto& dstLayout = dst->inputPorts[e.destPort].layout;
        if (!areLayoutsCompatible(srcLayout, dstLayout)) {
            result.valid = false;
            result.errors.push_back(
                {"", e.id,
                 std::format("Channel mismatch: {}→{} ({}ch → {}ch)",
                             e.sourceNodeId, e.destNodeId,
                             srcLayout.effectiveChannelCount(),
                             dstLayout.effectiveChannelCount())});
        }
    }

    return result;
}

std::vector<std::vector<std::string>> Graph::computeWavefronts() const {
    auto adj = adjacencyList();

    // Compute in-degrees
    std::unordered_map<std::string, int> inDegree;
    for (const auto& [id, _] : m_nodes) {
        inDegree[id] = 0;
    }
    for (const auto& e : m_edges) {
        inDegree[e.destNodeId]++;
    }

    // Seed: all nodes with in-degree 0 form wavefront 0
    std::vector<std::string> currentWave;
    for (const auto& [id, deg] : inDegree) {
        if (deg == 0) currentWave.push_back(id);
    }

    std::vector<std::vector<std::string>> wavefronts;
    size_t visited = 0;

    while (!currentWave.empty()) {
        // Sort for deterministic ordering within a wavefront
        std::sort(currentWave.begin(), currentWave.end());
        wavefronts.push_back(currentWave);
        visited += currentWave.size();

        std::vector<std::string> nextWave;
        for (const auto& nodeId : currentWave) {
            for (const auto& neighbor : adj[nodeId]) {
                if (--inDegree[neighbor] == 0) {
                    nextWave.push_back(neighbor);
                }
            }
        }
        currentWave = std::move(nextWave);
    }

    // Cycle detection: if we didn't visit all nodes, there's a cycle
    if (visited != m_nodes.size()) {
        return {};
    }
    return wavefronts;
}

void Graph::clear() {
    m_nodes.clear();
    m_edges.clear();
    m_nextEdgeId = 1;
}

} // namespace rps::coordinator
