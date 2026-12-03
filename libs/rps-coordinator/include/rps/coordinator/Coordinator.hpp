#pragma once

#include <rps/coordinator/Graph.hpp>
#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/coordinator/GraphSlicer.hpp>
#include <rps/coordinator/ProcessSlice.hpp>
#include <rps/audio/SharedAudioRing.hpp>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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

struct SliceTelemetry {
    uint32_t                 sliceIndex = 0;
    std::string              sliceId;
    std::string              state;       ///< "preview", "running", "stopped", "crashed", "in_process"
    int64_t                  pid = 0;
    std::vector<std::string> nodeIds;     ///< Logical nodes owned by this slice
    std::string              recentStderr;
    uint32_t                 restartCount = 0;
};

struct BridgeTelemetry {
    std::string shmName;
    uint32_t    sourceSliceIndex = 0;
    uint32_t    destSliceIndex = 0;
    std::string sourceNodeId;
    uint32_t    sourcePort = 0;
    std::string destNodeId;
    uint32_t    destPort = 0;
    uint32_t    channelCount = 2;
    uint32_t    latencySamples = 0;
};

struct PdcNodeTelemetry {
    std::string pdcNodeId;
    uint32_t    delaySamples = 0;
    std::string sourceNodeId;
    uint32_t    sourcePort = 0;
    std::string destNodeId;
    uint32_t    destPort = 0;
    int32_t     sliceIndex = -1;
};

struct EdgeTelemetry {
    uint32_t    pdcDelaySamples = 0;
    std::string pdcNodeId;
    bool        isCrossSlice = false;
    std::string bridgeShmName;
    uint32_t    bridgeLatencySamples = 0;
};

struct GraphTelemetry {
    uint32_t    sampleRate = 48000;
    uint32_t    blockSize = 128;
    uint32_t    totalOutputLatencySamples = 0;
    std::string audioShmName;
    uint64_t    telemetryGeneration = 0;

    std::unordered_map<std::string, uint32_t> nodeOwnLatency;
    std::unordered_map<std::string, uint32_t> nodeCumulativeLatency;
    std::unordered_map<std::string, int32_t>  nodeSliceIndex;
    std::unordered_map<std::string, bool>     nodeBypassed;
    std::unordered_map<std::string, bool>     nodeDelta;
    std::unordered_map<std::string, EdgeTelemetry> edgeTelemetry;

    std::vector<SliceTelemetry>   slices;
    std::vector<BridgeTelemetry>  bridges;
    std::vector<PdcNodeTelemetry> pdcNodes;
};

// ---------------------------------------------------------------------------
// Slice health monitoring & crash recovery policy
// ---------------------------------------------------------------------------

struct SliceRecoveryPolicy {
    bool     autoRestartOnCrash = false;  ///< Opt-in auto-restart (default false)
    uint32_t maxRestarts = 3;             ///< Max consecutive crash restarts before failing permanently
    uint32_t initialBackoffMs = 250;      ///< Initial exponential backoff delay in ms
    uint32_t maxBackoffMs = 5000;         ///< Maximum exponential backoff delay in ms
    uint32_t healthyResetSeconds = 30;    ///< Healthy uptime after which consecutive restart count resets
};

enum class GraphHealthEventType : uint8_t {
    SliceCrashed,
    SliceRestarting,
    SliceRestarted,
    SliceFailedPermanently,
    GraphDeactivated,
};

struct GraphHealthEvent {
    GraphHealthEventType     type = GraphHealthEventType::SliceCrashed;
    std::string              graphId;
    int64_t                  timestampMs = 0;
    std::string              sliceId;
    uint32_t                 sliceIndex = 0;
    int32_t                  exitCode = 0;
    std::string              stderrSummary;
    std::vector<std::string> affectedNodeIds;
    uint32_t                 attempt = 0;
    uint32_t                 maxAttempts = 0;
    uint32_t                 backoffMs = 0;
    int64_t                  newPid = 0;
    uint32_t                 restoredPluginStates = 0;
    std::string              reason;
};

using GraphEventCallback = std::function<void(const GraphHealthEvent&)>;

struct RestartSliceResult {
    int64_t  newPid = 0;
    uint32_t restoredPluginStates = 0;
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

    /// Add a node to a graph (inactive or live active). Returns the node ID.
    std::string addNode(const std::string& graphId, GraphNode node);

    /// Remove a node and its connected edges (inactive or live active).
    /// @param healBypass If true and the node has 1 incoming edge and >=1 compatible outgoing
    ///                   edges, atomically bridges incoming → outgoing as the node is removed.
    void removeNode(const std::string& graphId, const std::string& nodeId, bool healBypass = false);

    // -- Edge management --

    /// Connect two nodes (inactive or live active). Returns the edge ID.
    /// @param replaceExisting If true, atomically removes any existing edge feeding
    ///                        (destNodeId, destPort) before adding the new connection.
    std::string connectNodes(const std::string& graphId,
                             const std::string& sourceNodeId, uint32_t sourcePort,
                             const std::string& destNodeId, uint32_t destPort,
                             bool replaceExisting = false);

    /// Remove an edge (inactive or live active).
    void disconnectNodes(const std::string& graphId, const std::string& edgeId);

    /// Result of atomically splicing a node onto an existing edge (A → B becomes A → node → B).
    struct InsertOnEdgeResult {
        std::string nodeId;
        std::string inEdgeId;
        std::string outEdgeId;
    };

    /// Atomically insert @p node inline onto @p edgeId (splitting A → B into A → node → B).
    /// Works on both inactive graphs and active graphs (single atomic live crossfade swap).
    InsertOnEdgeResult insertNodeOnEdge(const std::string& graphId,
                                        GraphNode node,
                                        const std::string& edgeId,
                                        uint32_t nodeInputPort = 0,
                                        uint32_t nodeOutputPort = 0);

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

    /// List summary info for all graphs currently managed by the coordinator.
    std::vector<GraphInfo> listGraphs() const;

    /// Collect live (when active) or preview (when inactive) developer telemetry:
    /// per-node latencies, cumulative latencies, per-edge PDC compensation delays,
    /// cross-slice SHM bridges, and slice PIDs/states.
    GraphTelemetry getGraphTelemetry(
        const std::string& graphId,
        std::optional<SlicingStrategy> previewStrategy = std::nullopt) const;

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

    // -- Live dynamic mutation (Slice 5 & Live Editing) --

    /// Replace an active graph's topology atomically off the audio thread across ALL slicing
    /// strategies (Performance, Default, and CrashIsolation).
    /// Preserves untouched worker processes and untouched SHM bridges, spawns newly added slices
    /// off-RT, enforces SPSC-safe external I/O handoff ordering, dispatches concurrent swaps to
    /// modified slices (with linear crossfade), and retires removed slices/bridges afterward.
    /// Throws std::runtime_error on validation, slicing, or worker failure (leaving the currently
    /// running graph intact).
    void swapActiveGraph(const std::string& graphId, Graph updatedGraph);

    /// Toggle live bypass for a single bypassable node (Plugin, Gain, user Delay, same-channel
    /// ChannelRouter) on an inactive or active graph across all slicing strategies.
    /// On active graphs, routes a lock-free SetNodeBypassCommand directly to the owning slice
    /// without rebuilding or swapping the graph.
    void setNodeBypass(const std::string& graphId, const std::string& nodeId, bool bypassed);

    /// Toggle session-only Delta (wet minus latency-compensated dry) monitoring for a PluginNode.
    /// Mutually exclusive with bypass. On active graphs, routes a lock-free SetNodeDeltaCommand
    /// directly to the owning slice without rebuilding or swapping the graph.
    void setNodeDelta(const std::string& graphId, const std::string& nodeId, bool delta);

    /// Update a user DelayNode's delay in samples (inactive or live active with automatic PDC
    /// recomputation across the active graph). Rejects synthetic __pdc_* nodes.
    void setNodeDelay(const std::string& graphId, const std::string& nodeId, uint32_t delaySamples);

    /// Update a MixerNode's per-input linear gain weights (inactive or live active).
    void setNodeMixerGains(const std::string& graphId,
                           const std::string& nodeId,
                           const std::vector<float>& inputGains);

    // -- Slice health monitoring & crash recovery --

    /// Configure crash recovery policy for a graph (effective before or during active state).
    void setSliceRecoveryPolicy(const std::string& graphId, const SliceRecoveryPolicy& policy);

    /// Query the current slice recovery policy for a graph.
    SliceRecoveryPolicy getSliceRecoveryPolicy(const std::string& graphId) const;

    /// Subscribe to graph health / slice lifecycle events. Returns a subscription ID.
    uint64_t subscribeGraphEvents(const std::string& graphId, GraphEventCallback cb);

    /// Unsubscribe from graph health events.
    void unsubscribeGraphEvents(const std::string& graphId, uint64_t subscriptionId);

    /// Cache a plugin node's raw state blob in memory so slice restarts can automatically restore it.
    void cacheNodePluginState(const std::string& graphId,
                              const std::string& nodeId,
                              std::string stateData);

    /// Manually restart a specific worker slice (crashed or running), restoring cached plugin states
    /// and live bypass/delta toggles.
    RestartSliceResult restartSlice(const std::string& graphId, const std::string& sliceId);

private:
    struct SliceHealthTracker {
        uint32_t totalRestarts = 0;
        uint32_t consecutiveRestarts = 0;
        std::chrono::steady_clock::time_point lastLaunchTime{};
    };

    struct PendingCrash {
        std::string graphId;
        uint64_t activationEpoch = 0;
        std::string sliceKey;
        std::string sliceId;
        std::weak_ptr<ProcessSlice> crashedSlice;
        int exitCode = 0;
        std::string stderrSummary;
    };

    struct ManagedGraph {
        Graph                       graph;
        std::string                 name;              ///< User-assigned name
        GraphState                  state = GraphState::Inactive;
        SlicingStrategy             strategy = SlicingStrategy::Performance;
        SliceRecoveryPolicy         recoveryPolicy;    ///< Crash recovery policy
        uint64_t                    activationEpoch = 0; ///< Monotonic epoch incremented on activate/teardown
        PluginProcessCallback       pluginCallback;    ///< Retained for live in-process swaps
        std::shared_ptr<std::mutex> mutationMutex;     ///< Serializes live topology mutations per graph
        std::unique_ptr<GraphExecutor> executor;       // In-process executor (pure-DSP / callback tests)
        SliceResult                 sliceResult;
        std::string                 shmPrefix;         // Compact SHM prefix for this activation
        uint32_t                    nextBridgeIndex = 0; // Monotonic bridge index across live swaps
        uint32_t                    nextSliceSeq = 0;  // Monotonic slice label suffix
        std::string                 audioShmName;      // External SHM audio ring name (out-of-process)
        std::unique_ptr<rps::audio::SharedAudioRing> audioRing;  // External I/O ring
        std::vector<std::shared_ptr<ProcessSlice>> slices;       // Child rps-pluginhost processes
        std::unordered_map<std::string, std::shared_ptr<ProcessSlice>> slicesByKey;
        std::unordered_map<std::string, std::string> sliceJsonByKey;
        std::unordered_map<std::string, SliceHealthTracker> sliceHealthByKey;
        std::unordered_map<std::string, std::string> cachedPluginStates; // nodeId -> raw state bytes
        std::unordered_map<std::string, size_t> nodeToSlice;     // nodeId -> index into slices
        std::unordered_map<std::string, std::unique_ptr<rps::audio::SharedAudioRing>> bridgeRingsByName;
    };

    std::shared_ptr<std::mutex> getMutationMutex(const std::string& graphId) const;
    void swapActiveGraphWithMutationLock(const std::string& graphId, Graph updatedGraph);
    void teardownManagedGraph(ManagedGraph& mg);
    ManagedGraph& findGraph(const std::string& graphId);
    const ManagedGraph& findGraph(const std::string& graphId) const;

    void ensureWatchdogStarted();
    void attachCrashWatcher(const std::shared_ptr<ProcessSlice>& ps,
                            const std::string& graphId,
                            uint64_t activationEpoch,
                            const std::string& sliceKey);
    void enqueueSliceCrash(PendingCrash crash);
    void watchdogLoop();
    void emitGraphEvent(const GraphHealthEvent& event);
    void notifyWatchdogWake();
    bool tryRelaunchSlice(const std::string& graphId,
                          uint64_t expectedEpoch,
                          const std::string& sliceKey,
                          const std::shared_ptr<ProcessSlice>& expectedOldSlice,
                          bool isAutoRestart,
                          RestartSliceResult& outResult,
                          std::string& outError);

    mutable std::mutex m_mutex;
    std::unordered_map<std::string, ManagedGraph> m_graphs;
    uint32_t m_nextGraphId = 0;
    std::string m_hostBinaryPath;

    // Event subscribers (separate lock to avoid deadlocks if callbacks inspect Coordinator)
    mutable std::mutex m_eventMutex;
    std::unordered_map<std::string, std::unordered_map<uint64_t, GraphEventCallback>> m_eventSubscribers;
    uint64_t m_nextEventSubId = 1;

    // Background slice health watchdog
    std::mutex m_watchdogMutex;
    std::condition_variable m_watchdogCv;
    std::deque<PendingCrash> m_pendingCrashes;
    uint64_t m_watchdogWakeEpoch = 0;
    bool m_watchdogStop = false;
    bool m_watchdogStarted = false;
    std::thread m_watchdogThread;
};

} // namespace rps::coordinator
