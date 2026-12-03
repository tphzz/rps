#pragma once

#include <rps/coordinator/AudioBuffer.hpp>
#include <rps/coordinator/Graph.hpp>
#include <rps/core/CpuTopology.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace rps::coordinator {

// ---------------------------------------------------------------------------
// INodeProcessor — interface for nodes that process audio
// ---------------------------------------------------------------------------

/// External processing callback for PluginNodes.
/// graphExecutor provides this to let the caller inject real plugin processing.
/// THREAD SAFETY: This callback may be invoked from multiple threads simultaneously
/// with different nodeIds and different buffers. Implementations must ensure no
/// shared mutable state between invocations for different nodes.
using PluginProcessCallback = std::function<bool(
    const std::string& nodeId,         // Node id for routing
    const AudioBuffer& input,          // Deinterleaved input
    AudioBuffer& output                // Deinterleaved output (same dimensions)
)>;

// ---------------------------------------------------------------------------
// GraphExecutor — processes audio through the graph engine
// ---------------------------------------------------------------------------

/// Executes a validated graph one block at a time.
/// After prepare(), call processBlock() for each audio block.
///
/// Supports two execution modes:
/// - **Serial** (default for simple graphs): Processes nodes in topological order
///   on the calling thread. Zero overhead.
/// - **Parallel** (automatic for graphs with independent branches): Processes
///   wavefronts in parallel using a thread pool with generation-counter sync.
///   Nodes in the same wavefront have no data dependencies.
class GraphExecutor {
public:
    GraphExecutor() = default;
    ~GraphExecutor();

    // Non-copyable, non-movable (owns threads)
    GraphExecutor(const GraphExecutor&) = delete;
    GraphExecutor& operator=(const GraphExecutor&) = delete;

    /// Prepare the executor for the given graph.
    /// Allocates all internal buffers, computes wavefronts, and optionally
    /// creates a thread pool for parallel execution.
    /// The graph must be valid (pass Graph::validate() first).
    /// @param pluginCallback  Called for each PluginNode during processing.
    void prepare(const Graph& graph, PluginProcessCallback pluginCallback = nullptr);

    /// Process one block of audio through the graph.
    /// @param inputBuffers   Map of InputNode id → AudioBuffer with incoming audio.
    /// @param outputBuffers  Map of OutputNode id → AudioBuffer (must be pre-allocated
    ///                       for all OutputNode ids). Throws if a required output is missing.
    void processBlock(
        const std::unordered_map<std::string, AudioBuffer>& inputBuffers,
        std::unordered_map<std::string, AudioBuffer>& outputBuffers);

    /// Check if the executor is prepared.
    bool isPrepared() const { return m_prepared; }

    /// Get the processing order (topological sort result).
    const std::vector<std::string>& processingOrder() const { return m_order; }

    /// Get wavefronts (nodes grouped by depth for parallel execution).
    const std::vector<std::vector<std::string>>& wavefronts() const { return m_wavefronts; }

    /// Enable or disable parallel execution (for testing/benchmarking).
    /// Must be called before prepare(). If called after, takes effect on next prepare().
    void setParallelEnabled(bool enabled) { m_parallelEnabled = enabled; }

    /// Returns true if parallel execution is active.
    bool isParallel() const { return m_useParallel; }

    /// Set the number of worker threads. 0 = auto-detect.
    /// Must be called before prepare().
    void setThreadCount(uint32_t count) { m_requestedThreadCount = count; }

    /// Toggle live bypass for @p nodeId lock-free (safe to call from control thread
    /// while processBlock() runs on the RT thread). Applies a smooth 64-sample linear
    /// wet↔dry crossfade, with latency-aligned dry delay for PluginNodes.
    /// Returns false if @p nodeId is not prepared or does not support bypass.
    bool setNodeBypass(const std::string& nodeId, bool bypassed);

    /// Query the current target bypass state of @p nodeId (lock-free).
    bool isNodeBypassed(const std::string& nodeId) const;

    /// Toggle live Delta (wet - dry_delayed) monitoring for a PluginNode lock-free
    /// (safe to call from control thread while processBlock() runs on the RT thread).
    /// Applies a smooth 64-sample linear crossfade and mutually clears bypass when enabled.
    /// Returns false if @p nodeId is not prepared or does not support Delta monitoring.
    bool setNodeDelta(const std::string& nodeId, bool delta);

    /// Query the current target Delta monitoring state of @p nodeId (lock-free).
    bool isNodeDelta(const std::string& nodeId) const;

private:
    bool m_prepared = false;
    const Graph* m_graph = nullptr;
    PluginProcessCallback m_pluginCallback;

    /// Topological processing order (flat)
    std::vector<std::string> m_order;

    /// Wavefronts: nodes grouped by topological depth
    std::vector<std::vector<std::string>> m_wavefronts;

    /// Internal buffers: one per output port, keyed by pre-computed "nodeId:portIndex"
    std::unordered_map<std::string, AudioBuffer> m_portBuffers;

    /// Pre-built per-(nodeId, portIndex) input binding.
    /// Single-wire fast path (sources.size() == 1): sumBuffer == nullptr, returns sources[0] directly.
    /// Multi-wire fan-in path (sources.size() >= 2): pre-allocated sumBuffer accumulates all sources
    /// in 64-bit double precision with zero heap allocations on the audio thread.
    struct PortInputBinding {
        std::vector<AudioBuffer*> sources;
        std::unique_ptr<AudioBuffer> sumBuffer;
    };
    std::unordered_map<std::string, std::unordered_map<uint32_t, PortInputBinding>> m_inputBindings;

    /// Per-node pre-computed output buffer pointer (nodeId → AudioBuffer* for port 0).
    /// Points into m_portBuffers. Eliminates all string formatting from the hot path.
    std::unordered_map<std::string, AudioBuffer*> m_nodeOutputBuffer;

    /// Pre-allocated circular delay buffers for DelayNodes (zero allocations in processBlock).
    struct DelayState {
        std::vector<std::vector<float>> channelRings;
        uint32_t delaySamples = 0;
        uint32_t writePos = 0;
    };
    std::unordered_map<std::string, DelayState> m_delayStates;

    /// Pre-allocated per-node click-free bypass state (zero allocations in processBlock).
    /// Stored via unique_ptr so per-node atomic flags keep stable addresses across preparation.
    struct BypassState {
        static constexpr uint32_t kFadeSamples = 64;
        std::atomic<bool> targetBypassed{false};
        std::atomic<bool> targetDelta{false};
        bool supportsDelta = false;
        float wetMix = 1.0f;   ///< 1.0 = wet active, 0.0 = dry bypassed
        float deltaMix = 0.0f; ///< 0.0 = normal wet, 1.0 = wet - dry_delayed
        uint32_t delaySamples = 0; ///< Plugin latency compensation delay (0 for non-plugins)
        uint32_t writePos = 0;
        std::vector<std::vector<float>> dryDelayRings; ///< [ch][delaySamples]
        AudioBuffer dryScratch;
        AudioBuffer silenceBuf;
    };
    std::unordered_map<std::string, std::unique_ptr<BypassState>> m_bypassStates;

    /// Parallel execution configuration
    bool m_parallelEnabled = true;     // User setting
    bool m_useParallel = false;        // Actual mode (auto-detected)
    uint32_t m_requestedThreadCount = 0; // 0 = auto

    // CPU topology (discovered once when parallel mode starts)
    rps::core::CpuTopologyInfo m_topology;

    // -- Thread pool --
    std::vector<std::thread> m_workers;
    std::mutex m_poolMutex;
    std::condition_variable m_startCV;   // workers wait on this
    std::condition_variable m_doneCV;    // main thread waits on this

    // Per-wavefront dispatch state
    const std::vector<std::string>* m_currentWavefront = nullptr;
    uint32_t m_currentWaveSize = 0;
    std::atomic<uint32_t> m_nextTask{0};
    uint32_t m_finishedWorkers = 0;     // protected by m_poolMutex
    uint64_t m_generation = 0;          // incremented each new wavefront
    bool m_stopWorkers = false;

    // Pointers to current I/O buffers (set per-processBlock call)
    const std::unordered_map<std::string, AudioBuffer>* m_currentInputs = nullptr;
    std::unordered_map<std::string, AudioBuffer>* m_currentOutputs = nullptr;

    void shutdownWorkers();
    void workerLoop();

    // Process a single node (called from any thread)
    void processNode(const std::string& nodeId);

    // Node processing dispatchers
    void processInputNode(const GraphNode& node,
                          const std::unordered_map<std::string, AudioBuffer>& inputBuffers);
    void processOutputNode(const GraphNode& node,
                           std::unordered_map<std::string, AudioBuffer>& outputBuffers);
    void processGainNode(const GraphNode& node);
    void processMixerNode(const GraphNode& node);
    void processPluginNode(const GraphNode& node);
    void processChannelRouterNode(const GraphNode& node);
    void processDownmixNode(const GraphNode& node);
    void processDelayNode(const GraphNode& node);

    /// O(1) lookup: get the upstream output buffer for a node's input port.
    AudioBuffer* getInputBuffer(const std::string& nodeId, uint32_t portIndex);
};

} // namespace rps::coordinator
