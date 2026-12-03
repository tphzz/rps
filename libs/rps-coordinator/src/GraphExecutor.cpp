#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/core/CpuTopology.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <stdexcept>

namespace rps::coordinator {

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

GraphExecutor::~GraphExecutor() {
    shutdownWorkers();
}

void GraphExecutor::shutdownWorkers() {
    if (m_workers.empty()) return;

    {
        std::lock_guard lock(m_poolMutex);
        m_stopWorkers = true;
    }
    m_startCV.notify_all();

    for (auto& w : m_workers) {
        if (w.joinable()) w.join();
    }
    m_workers.clear();
}

// ---------------------------------------------------------------------------
// Worker thread — generation-counter pattern
// ---------------------------------------------------------------------------

void GraphExecutor::workerLoop() {
    // Pin this worker thread to P-cores (best-effort)
    if (m_topology.isHybrid) {
        rps::core::pinThreadToPerformanceCores(m_topology);
    }
    rps::core::setRealtimeThreadPriority();

    uint64_t localGen = 0;

    while (true) {
        {
            std::unique_lock lock(m_poolMutex);
            m_startCV.wait(lock, [&] {
                return m_stopWorkers || m_generation > localGen;
            });
            if (m_stopWorkers) return;
            localGen = m_generation;
        }

        while (true) {
            uint32_t idx = m_nextTask.fetch_add(1, std::memory_order_relaxed);
            if (idx >= m_currentWaveSize) break;

            processNode((*m_currentWavefront)[idx]);
        }

        {
            // Finish every access to this wave before acknowledging its generation.
            std::lock_guard lock(m_poolMutex);
            ++m_finishedWorkers;
            if (m_finishedWorkers == m_workers.size()) {
                m_doneCV.notify_one();
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Prepare — builds all lookup tables, zero allocations afterward
// ---------------------------------------------------------------------------

void GraphExecutor::prepare(const Graph& graph, PluginProcessCallback pluginCallback) {
    shutdownWorkers();

    m_graph = &graph;
    m_pluginCallback = std::move(pluginCallback);
    m_portBuffers.clear();
    m_inputBindings.clear();
    m_nodeOutputBuffer.clear();
    m_delayStates.clear();
    m_bypassStates.clear();

    m_order = graph.topologicalSort();
    if (m_order.empty() && graph.nodeCount() > 0) {
        throw std::runtime_error("Cannot prepare executor: graph has a cycle");
    }

    m_wavefronts = graph.computeWavefronts();

    uint32_t blockSize = graph.config().blockSize;

    // Allocate port buffers (all string formatting happens here, once)
    for (const auto& [id, node] : graph.nodes()) {
        for (const auto& port : node.outputPorts) {
            auto key = std::format("{}:{}", id, port.index);
            uint32_t channels = port.layout.effectiveChannelCount();
            if (channels == 0) channels = 2;
            m_portBuffers.emplace(key, AudioBuffer(channels, blockSize));
        }
    }

    // Build direct pointer lookups (resolves all keys to pointers once)

    // 1. Per-node output buffer pointer (port 0)
    for (const auto& [id, node] : graph.nodes()) {
        if (!node.outputPorts.empty()) {
            auto key = std::format("{}:{}", id, 0);
            auto it = m_portBuffers.find(key);
            if (it != m_portBuffers.end()) {
                m_nodeOutputBuffer[id] = &it->second;
            }
        }
    }

    // 2. Edge lookup: destNodeId → destPort → upstream AudioBuffer* list (+ pre-allocated sumBuffer for fan-in)
    for (const auto& edge : graph.edges()) {
        auto outputKey = std::format("{}:{}", edge.sourceNodeId, edge.sourcePort);
        auto bufIt = m_portBuffers.find(outputKey);
        if (bufIt != m_portBuffers.end()) {
            m_inputBindings[edge.destNodeId][edge.destPort].sources.push_back(&bufIt->second);
        }
    }
    for (auto& [destNodeId, portMap] : m_inputBindings) {
        const auto* destNode = graph.findNode(destNodeId);
        for (auto& [portIdx, binding] : portMap) {
            if (binding.sources.size() > 1) {
                uint32_t channels = 0;
                if (destNode && portIdx < destNode->inputPorts.size()) {
                    channels = destNode->inputPorts[portIdx].layout.effectiveChannelCount();
                }
                if (channels == 0) {
                    channels = binding.sources[0]->numChannels();
                }
                if (channels == 0) channels = 2;
                binding.sumBuffer = std::make_unique<AudioBuffer>(channels, blockSize);
            }
        }
    }

    // 3. Pre-allocate circular delay lines for DelayNodes (zero allocations on audio thread)
    for (const auto& [id, node] : graph.nodes()) {
        if (node.type != NodeType::Delay) continue;
        uint32_t delaySamples = node.delayConfig ? node.delayConfig->delaySamples : node.latencySamples;
        uint32_t channels = 2;
        if (!node.outputPorts.empty()) {
            uint32_t ec = node.outputPorts[0].layout.effectiveChannelCount();
            if (ec > 0) channels = ec;
        }
        DelayState state;
        state.delaySamples = delaySamples;
        state.writePos = 0;
        if (delaySamples > 0) {
            state.channelRings.resize(channels);
            for (auto& ring : state.channelRings) {
                ring.assign(delaySamples, 0.0f);
            }
        }
        m_delayStates.emplace(id, std::move(state));
    }

    // 4. Pre-allocate per-node bypass states (crossfade + latency-compensated dry delay for plugins)
    for (const auto& [id, node] : graph.nodes()) {
        if (!nodeSupportsBypass(node)) continue;

        auto st = std::make_unique<BypassState>();
        const bool initBypassed = node.bypassed ||
            (node.type == NodeType::Gain && node.gainConfig && node.gainConfig->bypass);
        st->supportsDelta = nodeSupportsDelta(node);
        const bool initDelta = st->supportsDelta && node.delta && !initBypassed;
        st->targetBypassed.store(initBypassed, std::memory_order_relaxed);
        st->targetDelta.store(initDelta, std::memory_order_relaxed);
        st->wetMix = initBypassed ? 0.0f : 1.0f;
        st->deltaMix = initDelta ? 1.0f : 0.0f;

        uint32_t channels = node.outputPorts[0].layout.effectiveChannelCount();
        if (channels == 0) channels = 2;

        if (node.type == NodeType::Plugin) {
            st->silenceBuf = AudioBuffer(channels, blockSize);
            if (node.latencySamples > 0) {
                st->delaySamples = node.latencySamples;
                st->dryDelayRings.resize(channels);
                for (auto& ring : st->dryDelayRings) {
                    ring.assign(node.latencySamples, 0.0f);
                }
                st->dryScratch = AudioBuffer(channels, blockSize);
            }
        }
        m_bypassStates.emplace(id, std::move(st));
    }

    // Decide: parallel or serial?
    bool hasParallelWork = false;
    for (const auto& wave : m_wavefronts) {
        if (wave.size() > 1) {
            hasParallelWork = true;
            break;
        }
    }
    m_useParallel = m_parallelEnabled && hasParallelWork;

    if (m_useParallel) {
        // Discover CPU topology for thread count and affinity
        m_topology = rps::core::discoverTopology();
        spdlog::info("GraphExecutor: CPU topology: {}", rps::core::topologySummary(m_topology));

        uint32_t threadCount = m_requestedThreadCount;
        if (threadCount == 0) {
            if (m_topology.isHybrid && m_topology.pCoreCount > 1) {
                // On hybrid CPUs, use P-core count (minus 1 for the main thread)
                threadCount = std::max(2u, m_topology.pCoreCount - 1);
            } else {
                uint32_t hw = std::thread::hardware_concurrency();
                threadCount = std::max(2u, std::min(hw / 2, 8u));
            }
        }

        spdlog::debug("GraphExecutor: parallel mode, {} worker threads", threadCount);
        m_stopWorkers = false;
        m_generation = 0;
        m_currentWavefront = nullptr;
        m_currentWaveSize = 0;
        m_workers.reserve(threadCount);
        for (uint32_t i = 0; i < threadCount; ++i) {
            m_workers.emplace_back(&GraphExecutor::workerLoop, this);
        }
    } else {
        spdlog::debug("GraphExecutor: serial mode ({} wavefronts, all single-node)",
                      m_wavefronts.size());
    }

    m_prepared = true;
}

// ---------------------------------------------------------------------------
// Process block
// ---------------------------------------------------------------------------

void GraphExecutor::processBlock(
    const std::unordered_map<std::string, AudioBuffer>& inputBuffers,
    std::unordered_map<std::string, AudioBuffer>& outputBuffers) {

    if (!m_prepared) {
        throw std::runtime_error("GraphExecutor::processBlock() called without prepare()");
    }

    for (auto& [_, buf] : m_portBuffers) {
        buf.clear();
    }

    m_currentInputs = &inputBuffers;
    m_currentOutputs = &outputBuffers;

    if (m_useParallel) {
        for (const auto& wave : m_wavefronts) {
            if (wave.size() == 1) {
                processNode(wave[0]);
            } else {
                uint32_t waveSize = static_cast<uint32_t>(wave.size());

                {
                    std::lock_guard lock(m_poolMutex);
                    m_nextTask.store(0, std::memory_order_relaxed);
                    m_finishedWorkers = 0;
                    m_currentWavefront = &wave;
                    m_currentWaveSize = waveSize;
                    ++m_generation;
                }
                m_startCV.notify_all();

                while (true) {
                    uint32_t idx = m_nextTask.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= waveSize) break;
                    processNode(wave[idx]);
                }

                {
                    std::unique_lock lock(m_poolMutex);
                    // Workers must leave the task loop before any wave state or I/O is reused.
                    m_doneCV.wait(lock, [&] {
                        return m_finishedWorkers == m_workers.size();
                    });
                }
            }
        }
    } else {
        for (const auto& nodeId : m_order) {
            processNode(nodeId);
        }
    }

    m_currentInputs = nullptr;
    m_currentOutputs = nullptr;
}

// ---------------------------------------------------------------------------
// Single-node dispatch (thread-safe per wavefront guarantee)
// ---------------------------------------------------------------------------

void GraphExecutor::processNode(const std::string& nodeId) {
    const auto* node = m_graph->findNode(nodeId);
    if (!node) return;

    switch (node->type) {
        case NodeType::Input:
        case NodeType::SidechainInput:
        case NodeType::Receive:
            processInputNode(*node, *m_currentInputs);
            break;

        case NodeType::Output:
        case NodeType::Send:
            processOutputNode(*node, *m_currentOutputs);
            break;

        case NodeType::Gain:
            processGainNode(*node);
            break;

        case NodeType::Mixer:
            processMixerNode(*node);
            break;

        case NodeType::Plugin:
            processPluginNode(*node);
            break;

        case NodeType::ChannelRouter:
            processChannelRouterNode(*node);
            break;

        case NodeType::Downmix:
            processDownmixNode(*node);
            break;

        case NodeType::Delay:
            processDelayNode(*node);
            break;
    }
}

// ---------------------------------------------------------------------------
// O(1) input buffer lookup (pre-built pointer table, zero allocations)
// ---------------------------------------------------------------------------

AudioBuffer* GraphExecutor::getInputBuffer(const std::string& nodeId, uint32_t portIndex) {
    // Hot path: two hash lookups, zero string allocations
    auto nodeIt = m_inputBindings.find(nodeId);
    if (nodeIt == m_inputBindings.end()) return nullptr;
    auto portIt = nodeIt->second.find(portIndex);
    if (portIt == nodeIt->second.end()) return nullptr;

    auto& binding = portIt->second;
    if (binding.sources.empty()) return nullptr;
    if (binding.sources.size() == 1) {
        return binding.sources[0];
    }

    auto* sum = binding.sumBuffer.get();
    if (!sum) return binding.sources[0];

    const uint32_t numCh = sum->numChannels();
    const uint32_t bs = sum->blockSize();
    for (uint32_t ch = 0; ch < numCh; ++ch) {
        float* dst = sum->channel(ch);
        for (uint32_t s = 0; s < bs; ++s) {
            double acc = 0.0;
            for (const AudioBuffer* src : binding.sources) {
                if (ch < src->numChannels()) {
                    acc += static_cast<double>(src->channel(ch)[s]);
                }
            }
            dst[s] = static_cast<float>(acc);
        }
    }
    return sum;
}

bool GraphExecutor::setNodeBypass(const std::string& nodeId, bool bypassed) {
    auto it = m_bypassStates.find(nodeId);
    if (it == m_bypassStates.end() || !it->second) {
        return false;
    }
    if (bypassed) {
        it->second->targetDelta.store(false, std::memory_order_release);
    }
    it->second->targetBypassed.store(bypassed, std::memory_order_release);
    return true;
}

bool GraphExecutor::isNodeBypassed(const std::string& nodeId) const {
    auto it = m_bypassStates.find(nodeId);
    if (it == m_bypassStates.end() || !it->second) {
        return false;
    }
    return it->second->targetBypassed.load(std::memory_order_acquire);
}

bool GraphExecutor::setNodeDelta(const std::string& nodeId, bool delta) {
    auto it = m_bypassStates.find(nodeId);
    if (it == m_bypassStates.end() || !it->second || !it->second->supportsDelta) {
        return false;
    }
    if (delta) {
        it->second->targetBypassed.store(false, std::memory_order_release);
    }
    it->second->targetDelta.store(delta, std::memory_order_release);
    return true;
}

bool GraphExecutor::isNodeDelta(const std::string& nodeId) const {
    auto it = m_bypassStates.find(nodeId);
    if (it == m_bypassStates.end() || !it->second || !it->second->supportsDelta) {
        return false;
    }
    return it->second->targetDelta.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Node implementations — zero allocations in hot path
// ---------------------------------------------------------------------------

namespace {

/// Push @p input through @p st's latency-compensating circular dry delay ring into @p st.dryScratch.
void advancePluginDryDelay(const AudioBuffer& input,
                           std::vector<std::vector<float>>& rings,
                           uint32_t delaySamples,
                           uint32_t& writePos,
                           AudioBuffer& dryOut) {
    const uint32_t bs = input.blockSize();
    const uint32_t chCount = std::min({
        input.numChannels(),
        dryOut.numChannels(),
        static_cast<uint32_t>(rings.size())
    });
    const uint32_t startPos = writePos;
    uint32_t endPos = startPos;
    for (uint32_t ch = 0; ch < chCount; ++ch) {
        const float* inCh = input.channel(ch);
        float* outCh = dryOut.channel(ch);
        float* ring = rings[ch].data();
        uint32_t pos = startPos;
        for (uint32_t s = 0; s < bs; ++s) {
            outCh[s] = ring[pos];
            ring[pos] = inCh[s];
            if (++pos == delaySamples) {
                pos = 0;
            }
        }
        endPos = pos;
    }
    writePos = endPos;
}

/// Apply click-free 64-sample linear Delta subtraction (out = wet - deltaMix * drySrc) in-place.
void applyDeltaCrossfade(float& deltaMix,
                         uint32_t fadeSamples,
                         AudioBuffer& wetOut,
                         const AudioBuffer& drySrc,
                         bool wantDelta) {
    const float targetDelta = wantDelta ? 1.0f : 0.0f;
    if (deltaMix == 0.0f && !wantDelta) {
        return;
    }

    const uint32_t bs = wetOut.blockSize();
    const uint32_t chCount = std::min(wetOut.numChannels(), drySrc.numChannels());

    if (deltaMix == 1.0f && wantDelta) {
        for (uint32_t ch = 0; ch < chCount; ++ch) {
            float* dst = wetOut.channel(ch);
            const float* dry = drySrc.channel(ch);
            for (uint32_t s = 0; s < bs; ++s) {
                dst[s] -= dry[s];
            }
        }
        return;
    }

    const float step = (targetDelta > deltaMix)
        ? (1.0f / static_cast<float>(fadeSamples))
        : (-1.0f / static_cast<float>(fadeSamples));

    float mix = deltaMix;
    for (uint32_t s = 0; s < bs; ++s) {
        mix += step;
        if ((step > 0.0f && mix >= 1.0f) || (step < 0.0f && mix <= 0.0f)) {
            mix = targetDelta;
        }
        for (uint32_t ch = 0; ch < chCount; ++ch) {
            wetOut.channel(ch)[s] -= drySrc.channel(ch)[s] * mix;
        }
    }
    deltaMix = mix;
}

/// Apply click-free 64-sample linear wet↔dry crossfade in-place on @p wetOut.
void applyBypassCrossfade(float& wetMix,
                          uint32_t fadeSamples,
                          AudioBuffer& wetOut,
                          const AudioBuffer& drySrc,
                          bool wantBypass) {
    const float targetWet = wantBypass ? 0.0f : 1.0f;
    if (wetMix == targetWet) {
        if (wantBypass) {
            wetOut.copyFrom(drySrc);
        }
        return;
    }

    const uint32_t bs = wetOut.blockSize();
    const uint32_t chCount = std::min(wetOut.numChannels(), drySrc.numChannels());
    const float step = (targetWet > wetMix)
        ? (1.0f / static_cast<float>(fadeSamples))
        : (-1.0f / static_cast<float>(fadeSamples));

    float mix = wetMix;
    for (uint32_t s = 0; s < bs; ++s) {
        mix += step;
        if ((step > 0.0f && mix >= 1.0f) || (step < 0.0f && mix <= 0.0f)) {
            mix = targetWet;
        }
        const float dryGain = 1.0f - mix;
        for (uint32_t ch = 0; ch < chCount; ++ch) {
            wetOut.channel(ch)[s] = wetOut.channel(ch)[s] * mix + drySrc.channel(ch)[s] * dryGain;
        }
    }
    wetMix = mix;
}

} // namespace

void GraphExecutor::processInputNode(
    const GraphNode& node,
    const std::unordered_map<std::string, AudioBuffer>& inputBuffers) {

    auto it = inputBuffers.find(node.id);
    if (it == inputBuffers.end()) return;

    auto outIt = m_nodeOutputBuffer.find(node.id);
    if (outIt == m_nodeOutputBuffer.end()) return;

    outIt->second->copyFrom(it->second);
}

void GraphExecutor::processOutputNode(
    const GraphNode& node,
    std::unordered_map<std::string, AudioBuffer>& outputBuffers) {

    auto* input = getInputBuffer(node.id, 0);
    if (!input) return;

    auto it = outputBuffers.find(node.id);
    if (it == outputBuffers.end()) {
        throw std::runtime_error(std::format(
            "processOutputNode: output buffer for '{}' was not pre-allocated. "
            "Callers must pre-allocate all output buffers before processBlock().",
            node.id));
    }
    it->second.copyFrom(*input);
}

void GraphExecutor::processGainNode(const GraphNode& node) {
    auto* input = getInputBuffer(node.id, 0);
    if (!input) return;

    auto outIt = m_nodeOutputBuffer.find(node.id);
    if (outIt == m_nodeOutputBuffer.end()) return;
    auto* outBuf = outIt->second;

    BypassState* bypassState = nullptr;
    if (auto bit = m_bypassStates.find(node.id); bit != m_bypassStates.end()) {
        bypassState = bit->second.get();
    }

    const bool wantBypass = bypassState
        ? bypassState->targetBypassed.load(std::memory_order_acquire)
        : (node.bypassed || (node.gainConfig && node.gainConfig->bypass));

    if (wantBypass && (!bypassState || bypassState->wetMix <= 0.0f)) {
        outBuf->copyFrom(*input);
        return;
    }

    if (node.gainConfig && node.gainConfig->mute) {
        outBuf->clear();
    } else {
        outBuf->copyFrom(*input);
        float gain = node.gainConfig ? node.gainConfig->gain : 1.0f;
        outBuf->applyGain(gain);
    }

    if (bypassState) {
        applyBypassCrossfade(bypassState->wetMix, BypassState::kFadeSamples, *outBuf, *input, wantBypass);
    }
}

void GraphExecutor::processMixerNode(const GraphNode& node) {
    auto outIt = m_nodeOutputBuffer.find(node.id);
    if (outIt == m_nodeOutputBuffer.end()) return;
    auto* outBuf = outIt->second;

    outBuf->clear();

    for (const auto& port : node.inputPorts) {
        auto* input = getInputBuffer(node.id, port.index);
        if (!input) continue;

        float gain = 1.0f;
        if (node.mixerConfig && port.index < node.mixerConfig->inputGains.size()) {
            gain = node.mixerConfig->inputGains[port.index];
        }
        outBuf->mixIn(*input, gain);
    }
}

void GraphExecutor::processPluginNode(const GraphNode& node) {
    auto* input = getInputBuffer(node.id, 0);
    if (!input) return;

    auto outIt = m_nodeOutputBuffer.find(node.id);
    if (outIt == m_nodeOutputBuffer.end()) return;
    auto* outBuf = outIt->second;

    BypassState* bypassState = nullptr;
    if (auto bit = m_bypassStates.find(node.id); bit != m_bypassStates.end()) {
        bypassState = bit->second.get();
    }

    // Keep latency-compensating dry delay ring warm every block so toggling bypass ON
    // at any sample produces immediately valid, phase-aligned dry audio with zero jump.
    const AudioBuffer* drySrc = input;
    if (bypassState && bypassState->delaySamples > 0) {
        advancePluginDryDelay(*input,
                              bypassState->dryDelayRings,
                              bypassState->delaySamples,
                              bypassState->writePos,
                              bypassState->dryScratch);
        drySrc = &bypassState->dryScratch;
    }

    const bool wantBypass = bypassState
        ? bypassState->targetBypassed.load(std::memory_order_acquire)
        : node.bypassed;
    const bool wantDelta = bypassState && !wantBypass
        && bypassState->targetDelta.load(std::memory_order_acquire);

    if (wantBypass && (!bypassState || bypassState->wetMix <= 0.0f)) {
        if (bypassState) {
            bypassState->deltaMix = 0.0f;
        }
        // Fully bypassed steady state: feed pre-allocated silence to keep plugin alive & flush tails
        if (m_pluginCallback && bypassState) {
            (void)m_pluginCallback(node.id, bypassState->silenceBuf, *outBuf);
        }
        outBuf->copyFrom(*drySrc);
        return;
    }

    if (m_pluginCallback) {
        bool ok = m_pluginCallback(node.id, *input, *outBuf);
        if (!ok) {
            outBuf->copyFrom(*drySrc);
        }
    } else {
        outBuf->copyFrom(*drySrc);
    }

    if (bypassState) {
        applyDeltaCrossfade(bypassState->deltaMix, BypassState::kFadeSamples, *outBuf, *drySrc, wantDelta);
        applyBypassCrossfade(bypassState->wetMix, BypassState::kFadeSamples, *outBuf, *drySrc, wantBypass);
    }
}

void GraphExecutor::processChannelRouterNode(const GraphNode& node) {
    auto* input = getInputBuffer(node.id, 0);
    if (!input) return;

    auto outIt = m_nodeOutputBuffer.find(node.id);
    if (outIt == m_nodeOutputBuffer.end()) return;
    auto* outBuf = outIt->second;

    BypassState* bypassState = nullptr;
    if (auto bit = m_bypassStates.find(node.id); bit != m_bypassStates.end()) {
        bypassState = bit->second.get();
    }
    const bool wantBypass = bypassState
        ? bypassState->targetBypassed.load(std::memory_order_acquire)
        : node.bypassed;

    if (wantBypass && (!bypassState || bypassState->wetMix <= 0.0f)) {
        outBuf->copyFrom(*input);
        return;
    }

    outBuf->clear();

    if (!node.channelRouterConfig) {
        outBuf->copyFrom(*input);
        return;
    }

    const auto& routing = node.channelRouterConfig->routing;
    uint32_t outChannels = outBuf->numChannels();
    uint32_t blockSize = outBuf->blockSize();

    for (uint32_t outCh = 0; outCh < outChannels && outCh < routing.size(); ++outCh) {
        uint32_t srcCh = routing[outCh];
        if (srcCh < input->numChannels()) {
            const float* src = input->channel(srcCh);
            float* dst = outBuf->channel(outCh);
            std::copy(src, src + blockSize, dst);
        }
    }

    if (bypassState) {
        applyBypassCrossfade(bypassState->wetMix, BypassState::kFadeSamples, *outBuf, *input, wantBypass);
    }
}

void GraphExecutor::processDownmixNode(const GraphNode& node) {
    auto* input = getInputBuffer(node.id, 0);
    if (!input) return;

    auto outIt = m_nodeOutputBuffer.find(node.id);
    if (outIt == m_nodeOutputBuffer.end()) return;
    auto* outBuf = outIt->second;

    outBuf->clear();

    const uint32_t inCh = input->numChannels();
    const uint32_t outCh = outBuf->numChannels();
    const uint32_t blockSize = input->blockSize();
    const ChannelFormat inFmt = node.downmixConfig
        ? node.downmixConfig->inputLayout.format
        : ChannelFormat::Custom;

    // ITU-R BS.775-3 coefficients (-3.01 dB center/surround, -6.02 dB height; LFE omitted)
    constexpr double kInvSqrt2 = 0.70710678118654752440;
    constexpr double kHalf     = 0.5;

    // Helper: accumulate stereo fold-down for a single sample using ITU-R BS.775-3 layout maps
    auto foldSampleToStereo = [&](uint32_t s, double& lOut, double& rOut) -> bool {
        lOut = 0.0;
        rOut = 0.0;
        switch (inFmt) {
            case ChannelFormat::Stereo:
                if (inCh < 2) return false;
                lOut = input->channel(0)[s];
                rOut = input->channel(1)[s];
                return true;
            case ChannelFormat::Stereo_2_1: // L, R, LFE
                if (inCh < 3) return false;
                lOut = input->channel(0)[s];
                rOut = input->channel(1)[s];
                return true;
            case ChannelFormat::LCR: // L, C, R
                if (inCh < 3) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s];
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s];
                return true;
            case ChannelFormat::LCRS: // L, C, R, Cs
                if (inCh < 4) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s] + kHalf * input->channel(3)[s];
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s] + kHalf * input->channel(3)[s];
                return true;
            case ChannelFormat::Quad: // L, R, Ls, Rs
                if (inCh < 4) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(2)[s];
                rOut = input->channel(1)[s] + kInvSqrt2 * input->channel(3)[s];
                return true;
            case ChannelFormat::Surround_5_0: // L, C, R, Ls, Rs
                if (inCh < 5) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s] + kInvSqrt2 * input->channel(3)[s];
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s] + kInvSqrt2 * input->channel(4)[s];
                return true;
            case ChannelFormat::Surround_5_1: // L, C, R, LFE, Ls, Rs
                if (inCh < 6) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s] + kInvSqrt2 * input->channel(4)[s];
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s] + kInvSqrt2 * input->channel(5)[s];
                return true;
            case ChannelFormat::Surround_6_1: // L, C, R, LFE, Ls, Rs, Cs
                if (inCh < 7) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * input->channel(4)[s] + kHalf * input->channel(6)[s];
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * input->channel(5)[s] + kHalf * input->channel(6)[s];
                return true;
            case ChannelFormat::Surround_7_1: // L, C, R, LFE, Ls, Rs, Lss, Rss
                if (inCh < 8) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * (static_cast<double>(input->channel(4)[s]) + input->channel(6)[s]);
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * (static_cast<double>(input->channel(5)[s]) + input->channel(7)[s]);
                return true;
            case ChannelFormat::Atmos_5_1_2: // 5.1 + Ltf, Rtf
            case ChannelFormat::Atmos_5_1_4: // 5.1 + Ltf, Rtf, Ltr, Rtr
                if (inCh < 8) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s] + kInvSqrt2 * input->channel(4)[s];
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s] + kInvSqrt2 * input->channel(5)[s];
                for (uint32_t h = 6; h + 1 < inCh; h += 2) {
                    lOut += kHalf * input->channel(h)[s];
                    rOut += kHalf * input->channel(h + 1)[s];
                }
                return true;
            case ChannelFormat::Atmos_7_1_2: // 7.1 + 2 height
            case ChannelFormat::Atmos_7_1_4: // 7.1 + 4 height
            case ChannelFormat::Atmos_7_1_6: // 7.1 + 6 height
                if (inCh < 10) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * (static_cast<double>(input->channel(4)[s]) + input->channel(6)[s]);
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * (static_cast<double>(input->channel(5)[s]) + input->channel(7)[s]);
                for (uint32_t h = 8; h + 1 < inCh; h += 2) {
                    lOut += kHalf * input->channel(h)[s];
                    rOut += kHalf * input->channel(h + 1)[s];
                }
                return true;
            case ChannelFormat::Atmos_9_1_4: // 7.1 + Lw, Rw + 4 height
            case ChannelFormat::Atmos_9_1_6: // 7.1 + Lw, Rw + 6 height
                if (inCh < 14) return false;
                lOut = input->channel(0)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * (static_cast<double>(input->channel(4)[s]) + input->channel(6)[s] + input->channel(8)[s]);
                rOut = input->channel(2)[s] + kInvSqrt2 * input->channel(1)[s]
                     + kInvSqrt2 * (static_cast<double>(input->channel(5)[s]) + input->channel(7)[s] + input->channel(9)[s]);
                for (uint32_t h = 10; h + 1 < inCh; h += 2) {
                    lOut += kHalf * input->channel(h)[s];
                    rOut += kHalf * input->channel(h + 1)[s];
                }
                return true;
            default:
                return false;
        }
    };

    if (outCh == 2 && inCh > 2) {
        float* outL = outBuf->channel(0);
        float* outR = outBuf->channel(1);
        double probeL = 0.0, probeR = 0.0;
        if (blockSize > 0 && foldSampleToStereo(0, probeL, probeR)) {
            outL[0] = static_cast<float>(probeL);
            outR[0] = static_cast<float>(probeR);
            for (uint32_t s = 1; s < blockSize; ++s) {
                double lVal = 0.0, rVal = 0.0;
                foldSampleToStereo(s, lVal, rVal);
                outL[s] = static_cast<float>(lVal);
                outR[s] = static_cast<float>(rVal);
            }
            return;
        }
        // Fallback for Custom / Ambisonics: energy-normalized even/odd stereo fold
        const double scale = 1.0 / std::sqrt(static_cast<double>(std::max(1u, (inCh + 1) / 2)));
        for (uint32_t ch = 0; ch < inCh; ++ch) {
            const float* src = input->channel(ch);
            float* dst = (ch % 2 == 0) ? outL : outR;
            for (uint32_t s = 0; s < blockSize; ++s) {
                dst[s] = static_cast<float>(static_cast<double>(dst[s]) + static_cast<double>(src[s]) * scale);
            }
        }
    } else if (outCh == 1 && inCh > 1) {
        float* outM = outBuf->channel(0);
        double probeL = 0.0, probeR = 0.0;
        if (blockSize > 0 && foldSampleToStereo(0, probeL, probeR)) {
            outM[0] = static_cast<float>(kInvSqrt2 * (probeL + probeR));
            for (uint32_t s = 1; s < blockSize; ++s) {
                double lVal = 0.0, rVal = 0.0;
                foldSampleToStereo(s, lVal, rVal);
                outM[s] = static_cast<float>(kInvSqrt2 * (lVal + rVal));
            }
            return;
        }
        const double scale = 1.0 / std::sqrt(static_cast<double>(inCh));
        for (uint32_t s = 0; s < blockSize; ++s) {
            double acc = 0.0;
            for (uint32_t ch = 0; ch < inCh; ++ch) {
                acc += static_cast<double>(input->channel(ch)[s]) * scale;
            }
            outM[s] = static_cast<float>(acc);
        }
    } else {
        uint32_t copy = std::min(inCh, outCh);
        for (uint32_t ch = 0; ch < copy; ++ch) {
            std::copy(input->channel(ch), input->channel(ch) + blockSize,
                      outBuf->channel(ch));
        }
    }
}

void GraphExecutor::processDelayNode(const GraphNode& node) {
    auto* input = getInputBuffer(node.id, 0);
    if (!input) return;

    auto outIt = m_nodeOutputBuffer.find(node.id);
    if (outIt == m_nodeOutputBuffer.end()) return;
    auto* outBuf = outIt->second;

    BypassState* bypassState = nullptr;
    if (auto bit = m_bypassStates.find(node.id); bit != m_bypassStates.end()) {
        bypassState = bit->second.get();
    }

    auto stateIt = m_delayStates.find(node.id);
    if (stateIt == m_delayStates.end() || stateIt->second.delaySamples == 0) {
        outBuf->copyFrom(*input);
        return;
    }

    auto& state = stateIt->second;
    const uint32_t delayLen = state.delaySamples;
    const uint32_t blockSize = input->blockSize();
    const uint32_t channels = std::min({
        input->numChannels(),
        outBuf->numChannels(),
        static_cast<uint32_t>(state.channelRings.size())
    });

    const uint32_t startPos = state.writePos;
    uint32_t endPos = startPos;
    for (uint32_t ch = 0; ch < channels; ++ch) {
        const float* inCh = input->channel(ch);
        float* outCh = outBuf->channel(ch);
        float* ring = state.channelRings[ch].data();
        uint32_t pos = startPos;
        for (uint32_t s = 0; s < blockSize; ++s) {
            outCh[s] = ring[pos];
            ring[pos] = inCh[s];
            if (++pos == delayLen) {
                pos = 0;
            }
        }
        endPos = pos;
    }
    state.writePos = endPos;

    if (bypassState) {
        const bool wantBypass = bypassState->targetBypassed.load(std::memory_order_acquire);
        applyBypassCrossfade(bypassState->wetMix, BypassState::kFadeSamples, *outBuf, *input, wantBypass);
    }
}

} // namespace rps::coordinator
