#pragma once

#include <rps/coordinator/Graph.hpp>
#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/coordinator/GraphSlicer.hpp>
#include <rps/coordinator/ProcessSlice.hpp>
#include <rps/audio/SharedAudioRing.hpp>

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace rps::coordinator {

// ---------------------------------------------------------------------------
// Graph lifecycle state
// ---------------------------------------------------------------------------

enum class GraphState : uint8_t {
    Inactive,    ///< Graph exists but is not processing audio
    Active,      ///< Graph is processing audio (slices are running)
};

// ---------------------------------------------------------------------------
// Graph info (queryable summary)
// ---------------------------------------------------------------------------

struct GraphInfo {
    std::string       graphId;
    std::string       name;                           ///< User-assigned name
    GraphState        state = GraphState::Inactive;
    uint32_t          nodeCount = 0;
    uint32_t          edgeCount = 0;
    uint32_t          sliceCount = 0;
    SlicingStrategy   strategy = SlicingStrategy::Performance;
};

// ---------------------------------------------------------------------------
// Coordinator — top-level graph orchestrator
// ---------------------------------------------------------------------------

/// Manages one or more audio processing graphs. Each graph can be partitioned
/// into slices (subgraphs) running in separate rps-pluginhost processes.
///
/// Thread safety: all public methods are mutex-protected. The audio processing
/// path (processBlock) is NOT mutex-protected — it is called from the audio
/// thread and operates on pre-prepared immutable state.
class Coordinator {
public:
    Coordinator() = default;
    ~Coordinator();

    // Non-copyable
    Coordinator(const Coordinator&) = delete;
    Coordinator& operator=(const Coordinator&) = delete;

    /// Set the path to the rps-pluginhost binary (required for multi-slice mode).
    void setHostBinaryPath(const std::string& path) { m_hostBinaryPath = path; }

    // -- Graph construction --

    /// Create a new graph and return its unique ID.
    std::string createGraph(const Graph::Config& config);

    /// Destroy a graph and all its resources. Deactivates first if active.
    void destroyGraph(const std::string& graphId);

    /// Set a user-friendly name for a graph.
    void setGraphName(const std::string& graphId, const std::string& name);

    // -- Node management --

    /// Add a node to a graph. Returns the node ID.
    std::string addNode(const std::string& graphId, GraphNode node);

    /// Remove a node and its connected edges.
    void removeNode(const std::string& graphId, const std::string& nodeId);

    // -- Edge management --

    /// Connect two nodes. Returns the edge ID.
    std::string connectNodes(const std::string& graphId,
                             const std::string& sourceNodeId, uint32_t sourcePort,
                             const std::string& destNodeId, uint32_t destPort);

    /// Remove an edge.
    void disconnectNodes(const std::string& graphId, const std::string& edgeId);

    // -- Lifecycle --

    /// Validate the graph. Returns validation result.
    ValidationResult validateGraph(const std::string& graphId);

    /// Activate the graph: slice it, spawn processes, start audio.
    /// @param strategy  How to partition the graph into slices.
    /// @param pluginCallback  Callback for processing PluginNodes (in-process mode).
    void activateGraph(const std::string& graphId,
                       SlicingStrategy strategy = SlicingStrategy::Performance,
                       PluginProcessCallback pluginCallback = nullptr);

    /// Deactivate the graph: stop audio, terminate processes.
    void deactivateGraph(const std::string& graphId);

    // -- Queries --

    /// Get summary info about a graph.
    GraphInfo getGraphInfo(const std::string& graphId);

    /// Get the latency in samples for a specific output node.
    uint32_t getOutputLatency(const std::string& graphId,
                              const std::string& outputNodeId);

    // -- State persistence --

    /// Serialize graph to JSON string.
    std::string serializeGraph(const std::string& graphId);

    /// Deserialize graph from JSON. Returns new graph ID.
    std::string deserializeGraph(const std::string& jsonData);

    // -- Direct access (for in-process use) --

    /// Get the graph for direct manipulation (not thread-safe with activate).
    Graph* getGraph(const std::string& graphId);
    const Graph* getGraph(const std::string& graphId) const;

    /// Get the executor for a graph (valid only when active in in-process mode).
    GraphExecutor* getExecutor(const std::string& graphId);

    /// Get the main external shared memory audio ring for an active out-of-process graph.
    /// Returns nullptr if the graph is not found, inactive, or running in-process.
    rps::audio::SharedAudioRing* getAudioRing(const std::string& graphId);

    /// Get the shared memory segment name for an active out-of-process graph (empty if none).
    std::string getAudioShmName(const std::string& graphId) const;

    /// Check whether a graph is active and all of its worker slices (if any) are still running.
    bool isGraphRunning(const std::string& graphId) const;

    /// Return diagnostic summary (slice IDs and recent stderr) for any non-running slices.
    std::string getSliceDiagnostics(const std::string& graphId) const;

    // -- Per-node control plane (Phases 10 & 11D) --

    /// Look up the ProcessSlice owning @p nodeId in an active out-of-process graph.
    std::shared_ptr<ProcessSlice> getSliceForNode(const std::string& graphId,
                                                  const std::string& nodeId) const;

    /// Send a fire-and-forget HostCommand to the slice owning @p nodeId.
    bool sendNodeCommand(const std::string& graphId,
                         const std::string& nodeId,
                         rps::host::HostCommand cmd);

    /// Send a request HostCommand to the slice owning @p nodeId and await its reply.
    std::optional<rps::host::HostEvent> sendNodeRequest(const std::string& graphId,
                                                        const std::string& nodeId,
                                                        rps::host::HostCommand cmd,
                                                        uint32_t timeoutMs = 10000);

    /// Subscribe to streaming HostEvents for @p nodeId on its owning slice.
    bool subscribeNodeEvents(const std::string& graphId,
                             const std::string& nodeId,
                             ProcessSlice::EventCallback cb);

    /// Unsubscribe from streaming HostEvents for @p nodeId.
    void unsubscribeNodeEvents(const std::string& graphId, const std::string& nodeId);

    // -- Live dynamic mutation (Slice 5) --

    /// Replace an active single-slice graph's topology atomically off the audio thread.
    /// Validates @p updatedGraph, prepares the new execution plan in the worker process
    /// (with linear crossfade at the next block boundary), and commits it if successful.
    /// Throws std::runtime_error on validation failure or worker rejection (leaving the
    /// currently running graph intact).
    void swapActiveGraph(const std::string& graphId, Graph updatedGraph);

private:
    struct ManagedGraph {
        Graph                       graph;
        std::string                 name;              ///< User-assigned name
        GraphState                  state = GraphState::Inactive;
        SlicingStrategy             strategy = SlicingStrategy::Performance;
        std::unique_ptr<GraphExecutor> executor;  // In-process executor (pure-DSP / callback tests)
        SliceResult                 sliceResult;
        std::string                 audioShmName; // External SHM audio ring name (out-of-process)
        std::unique_ptr<rps::audio::SharedAudioRing> audioRing;  // External I/O ring
        std::vector<std::shared_ptr<ProcessSlice>> slices;       // Child rps-pluginhost processes
        std::unordered_map<std::string, size_t> nodeToSlice;     // nodeId -> index into slices
        std::vector<std::unique_ptr<rps::audio::SharedAudioRing>> bridges;  // Inter-slice bridges
    };

    void teardownManagedGraph(ManagedGraph& mg);
    ManagedGraph& findGraph(const std::string& graphId);
    const ManagedGraph& findGraph(const std::string& graphId) const;

    mutable std::mutex m_mutex;
    std::unordered_map<std::string, ManagedGraph> m_graphs;
    uint32_t m_nextGraphId = 0;
    std::string m_hostBinaryPath;
};

} // namespace rps::coordinator
