#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "ClapGuiHost.hpp"

#include <clap/clap.h>
#include <clap/ext/gui.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/ext/preset-load.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/latency.h>
#include <clap/factory/preset-discovery.h>

#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <cstring>
#include <thread>
#include <chrono>
#include <filesystem>
#include <atomic>
#include <mutex>

#ifdef __linux__
#include <poll.h>        // poll() for POSIX fd support
#endif

#include <clap/ext/timer-support.h>
#include <clap/ext/posix-fd-support.h>

namespace rps::scanner {

// ---------------------------------------------------------------------------
// Per-instance CLAP host state and stateless extension callbacks
// ---------------------------------------------------------------------------

struct ClapGuiHost::HostState {
    struct RegisteredTimer {
        clap_id id;
        uint32_t periodMs;
        std::chrono::steady_clock::time_point nextFire;
    };
#ifdef __linux__
    struct RegisteredFd {
        int fd;
        clap_posix_fd_flags_t flags;
    };
#endif

    clap_host_t host{};
    std::atomic<std::thread::id> mainThreadId{};
    std::atomic<std::thread::id> audioThreadId{};

    std::mutex timerMutex;
    std::vector<RegisteredTimer> timers;
    clap_id nextTimerId = 1;

#ifdef __linux__
    std::mutex fdMutex;
    std::vector<RegisteredFd> fds;
#endif

    std::atomic<bool> scheduleMainThreadCallback{false};
    std::atomic<bool> latencyChanged{false};
    bool firstProcessCall = true;

    // Pre-allocated per-port CLAP audio buffer descriptors (avoid RT allocations)
    std::vector<clap_audio_buffer_t> clapInputs;
    std::vector<clap_audio_buffer_t> clapOutputs;
};

struct ClapGuiHost::HostCallbacks {
    static ClapGuiHost* getHost(const clap_host* host) {
        return host ? static_cast<ClapGuiHost*>(host->host_data) : nullptr;
    }

    // Host gui extension callbacks
    static void guiResizeHintsChanged(const clap_host*) {
        spdlog::debug("hostGuiResizeHintsChanged called");
    }

    static bool guiRequestResize(const clap_host* host, uint32_t width, uint32_t height) {
        spdlog::info("hostGuiRequestResize: {}x{}", width, height);
        if (auto* self = getHost(host)) {
            self->onPluginRequestResize(width, height);
        }
        return true;
    }

    static bool guiRequestShow(const clap_host*) {
        spdlog::debug("hostGuiRequestShow called");
        return true;
    }

    static bool guiRequestHide(const clap_host*) {
        spdlog::debug("hostGuiRequestHide called");
        return true;
    }

    static void guiClosed(const clap_host*, bool was_destroyed) {
        spdlog::info("hostGuiClosed called (was_destroyed={})", was_destroyed);
    }

    // Thread-check extension
    static bool isMainThread(const clap_host* host) {
        auto* self = getHost(host);
        if (!self) return false;
        return std::this_thread::get_id() ==
               self->m_hostState->mainThreadId.load(std::memory_order_relaxed);
    }

    static bool isAudioThread(const clap_host* host) {
        auto* self = getHost(host);
        if (!self) return false;
        auto audioId = self->m_hostState->audioThreadId.load(std::memory_order_relaxed);
        if (audioId == std::thread::id{}) {
            // Audio thread not yet identified — accept any non-main thread.
            // Handles start_processing() called before the first process() call.
            return !isMainThread(host);
        }
        return std::this_thread::get_id() == audioId;
    }

    // Timer support extension — Linux plugins use this for GUI repainting
    static bool registerTimer(const clap_host_t* host, uint32_t period_ms, clap_id* timer_id) {
        auto* self = getHost(host);
        if (!self || !timer_id) return false;
        std::lock_guard lock(self->m_hostState->timerMutex);
        *timer_id = self->m_hostState->nextTimerId++;
        self->m_hostState->timers.push_back({
            *timer_id,
            period_ms,
            std::chrono::steady_clock::now() + std::chrono::milliseconds(period_ms)
        });
        spdlog::info("Timer registered: id={}, period={}ms", *timer_id, period_ms);
        return true;
    }

    static bool unregisterTimer(const clap_host_t* host, clap_id timer_id) {
        auto* self = getHost(host);
        if (!self) return false;
        std::lock_guard lock(self->m_hostState->timerMutex);
        auto& timers = self->m_hostState->timers;
        auto it = std::remove_if(timers.begin(), timers.end(),
            [timer_id](const HostState::RegisteredTimer& t) { return t.id == timer_id; });
        if (it != timers.end()) {
            timers.erase(it, timers.end());
            spdlog::info("Timer unregistered: id={}", timer_id);
            return true;
        }
        return false;
    }

#ifdef __linux__
    // POSIX fd support extension — Linux plugins use this for X11 event delivery
    static bool registerFd(const clap_host_t* host, int fd, clap_posix_fd_flags_t flags) {
        auto* self = getHost(host);
        if (!self) return false;
        std::lock_guard lock(self->m_hostState->fdMutex);
        self->m_hostState->fds.push_back({fd, flags});
        spdlog::info("POSIX fd registered: fd={}, flags=0x{:x}", fd, flags);
        return true;
    }

    static bool modifyFd(const clap_host_t* host, int fd, clap_posix_fd_flags_t flags) {
        auto* self = getHost(host);
        if (!self) return false;
        std::lock_guard lock(self->m_hostState->fdMutex);
        for (auto& entry : self->m_hostState->fds) {
            if (entry.fd == fd) {
                entry.flags = flags;
                return true;
            }
        }
        return false;
    }

    static bool unregisterFd(const clap_host_t* host, int fd) {
        auto* self = getHost(host);
        if (!self) return false;
        std::lock_guard lock(self->m_hostState->fdMutex);
        auto& fds = self->m_hostState->fds;
        auto it = std::remove_if(fds.begin(), fds.end(),
            [fd](const HostState::RegisteredFd& e) { return e.fd == fd; });
        if (it != fds.end()) {
            fds.erase(it, fds.end());
            spdlog::info("POSIX fd unregistered: fd={}", fd);
            return true;
        }
        return false;
    }
#endif // __linux__

    // Immutable stateless extension vtables — all state is retrieved via host->host_data
    static constexpr clap_host_gui_t kHostGui = {
        .resize_hints_changed = guiResizeHintsChanged,
        .request_resize = guiRequestResize,
        .request_show = guiRequestShow,
        .request_hide = guiRequestHide,
        .closed = guiClosed,
    };

    static constexpr clap_host_thread_check_t kHostThreadCheck = {
        .is_main_thread = isMainThread,
        .is_audio_thread = isAudioThread,
    };

    // Host extension stubs — plugins cache pointers returned by get_extension()
    // during init() and may dereference them unconditionally in process().
    // Returning nullptr for these causes ACCESS_VIOLATION in FabFilter plugins.
    static constexpr clap_host_params_t kHostParams = {
        .rescan = [](const clap_host_t*, clap_param_rescan_flags) {},
        .clear = [](const clap_host_t*, clap_id, clap_param_clear_flags) {},
        .request_flush = [](const clap_host_t*) {},
    };

    static constexpr clap_host_latency_t kHostLatency = {
        .changed = [](const clap_host_t* host) {
            if (auto* self = getHost(host)) {
                self->onLatencyChanged();
            }
        },
    };

    static constexpr clap_host_state_t kHostState = {
        .mark_dirty = [](const clap_host_t*) {},
    };

    static constexpr clap_host_timer_support_t kHostTimerSupport = {
        .register_timer = registerTimer,
        .unregister_timer = unregisterTimer,
    };

#ifdef __linux__
    static constexpr clap_host_posix_fd_support_t kHostPosixFdSupport = {
        .register_fd = registerFd,
        .modify_fd = modifyFd,
        .unregister_fd = unregisterFd,
    };
#endif // __linux__

    static const void* getExtension(const clap_host* /*host*/, const char* extensionId) {
        spdlog::debug("hostGetExtension: {}", extensionId);
        if (strcmp(extensionId, CLAP_EXT_GUI) == 0) {
            return &kHostGui;
        }
        if (strcmp(extensionId, CLAP_EXT_THREAD_CHECK) == 0) {
            return &kHostThreadCheck;
        }
        if (strcmp(extensionId, CLAP_EXT_PARAMS) == 0) {
            return &kHostParams;
        }
        if (strcmp(extensionId, CLAP_EXT_LATENCY) == 0) {
            return &kHostLatency;
        }
        if (strcmp(extensionId, CLAP_EXT_STATE) == 0) {
            return &kHostState;
        }
        if (strcmp(extensionId, CLAP_EXT_TIMER_SUPPORT) == 0) {
            return &kHostTimerSupport;
        }
#ifdef __linux__
        if (strcmp(extensionId, CLAP_EXT_POSIX_FD_SUPPORT) == 0) {
            return &kHostPosixFdSupport;
        }
#endif // __linux__
        return nullptr;
    }

    static void requestRestart(const clap_host*) {
        spdlog::debug("hostRequestRestart called");
    }

    static void requestProcess(const clap_host*) {
        spdlog::debug("hostRequestProcess called");
    }

    static void requestCallback(const clap_host* host) {
        spdlog::debug("hostRequestCallback called — scheduling on_main_thread");
        if (auto* self = getHost(host)) {
            self->m_hostState->scheduleMainThreadCallback.store(true, std::memory_order_release);
        }
    }
};

// ---------------------------------------------------------------------------
// ClapGuiHost implementation
// ---------------------------------------------------------------------------

ClapGuiHost::ClapGuiHost()
    : m_hostState(std::make_unique<HostState>()) {
    // Register this thread as the "main thread" for CLAP thread-check
    m_hostState->mainThreadId.store(std::this_thread::get_id(), std::memory_order_relaxed);

    auto& h = m_hostState->host;
    h.clap_version = CLAP_VERSION;
    h.name = "rps-pluginhost-clap";
    h.vendor = "rps";
    h.url = "";
    h.version = "1.0.0";
    h.get_extension = HostCallbacks::getExtension;
    h.request_restart = HostCallbacks::requestRestart;
    h.request_process = HostCallbacks::requestProcess;
    h.request_callback = HostCallbacks::requestCallback;
    h.host_data = this;
}

ClapGuiHost::~ClapGuiHost() {
    cleanup();
}

// ---------------------------------------------------------------------------
// Audio processing
// ---------------------------------------------------------------------------

std::optional<rps::gui::AudioBusLayout> ClapGuiHost::setupAudioProcessing(
    uint32_t sampleRate, uint32_t blockSize, uint32_t numChannels)
{
    spdlog::info("ClapGuiHost::setupAudioProcessing(sr={}, bs={}, ch={})",
                 sampleRate, blockSize, numChannels);

    if (!m_plugin) {
        spdlog::error("  Plugin not loaded");
        return std::nullopt;
    }

    // 1. Query audio ports extension
    m_audioPorts = reinterpret_cast<const clap_plugin_audio_ports*>(
        m_plugin->get_extension(m_plugin, CLAP_EXT_AUDIO_PORTS));
    m_latencyExt = reinterpret_cast<const clap_plugin_latency*>(
        m_plugin->get_extension(m_plugin, CLAP_EXT_LATENCY));

    // 2. Enumerate ALL audio ports (main + sidechain etc.)
    uint32_t inCh = numChannels;   // Default to requested
    uint32_t outCh = numChannels;
    m_numInputPorts = 1;
    m_numOutputPorts = 1;

    if (m_audioPorts) {
        uint32_t numIn = m_audioPorts->count(m_plugin, true);
        uint32_t numOut = m_audioPorts->count(m_plugin, false);
        spdlog::info("  Audio ports: {} input port(s), {} output port(s)", numIn, numOut);
        m_numInputPorts = std::max(numIn, 1u);
        m_numOutputPorts = std::max(numOut, 1u);

        // Log all ports
        for (uint32_t i = 0; i < numIn; ++i) {
            clap_audio_port_info_t pi{};
            if (m_audioPorts->get(m_plugin, i, true, &pi)) {
                spdlog::info("  Input port [{}] '{}': {} ch, type={}",
                             i, pi.name, pi.channel_count,
                             pi.port_type ? pi.port_type : "<null>");
                if (i == 0) inCh = pi.channel_count;
            }
        }
        for (uint32_t i = 0; i < numOut; ++i) {
            clap_audio_port_info_t pi{};
            if (m_audioPorts->get(m_plugin, i, false, &pi)) {
                spdlog::info("  Output port [{}] '{}': {} ch, type={}",
                             i, pi.name, pi.channel_count,
                             pi.port_type ? pi.port_type : "<null>");
                if (i == 0) outCh = pi.channel_count;
            }
        }
    } else {
        spdlog::info("  No audio_ports extension, assuming {} channels", numChannels);
    }

    // 3. Activate the plugin (moved to activatePlugin() for proper lifecycle management)
    m_activateSampleRate = sampleRate;
    m_activateBlockSize = blockSize;
    if (!activatePlugin()) {
        return std::nullopt;
    }

    // 4. Allocate de-interleaved channel buffers for the main port
    m_audioInputChannels = inCh;
    m_audioOutputChannels = outCh;
    m_audioBlockSize = blockSize;

    m_inputChannelBuffers.resize(inCh);
    m_inputPtrs.resize(inCh);
    for (uint32_t c = 0; c < inCh; ++c) {
        m_inputChannelBuffers[c].resize(blockSize, 0.0f);
        m_inputPtrs[c] = m_inputChannelBuffers[c].data();
    }

    m_outputChannelBuffers.resize(outCh);
    m_outputPtrs.resize(outCh);
    for (uint32_t c = 0; c < outCh; ++c) {
        m_outputChannelBuffers[c].resize(blockSize, 0.0f);
        m_outputPtrs[c] = m_outputChannelBuffers[c].data();
    }

    // 5. Allocate silent buffers for extra ports (e.g., sidechain)
    // Plugins like FabFilter Pro-C access audio_inputs[1] for sidechain;
    // if we don't provide it, they crash.
    m_extraInputBuses.clear();
    m_extraInputBusPtrs.clear();
    if (m_numInputPorts > 1) {
        for (uint32_t p = 1; p < m_numInputPorts; ++p) {
            clap_audio_port_info_t pi{};
            uint32_t ch = 2; // default stereo sidechain
            if (m_audioPorts && m_audioPorts->get(m_plugin, p, true, &pi)) {
                ch = pi.channel_count;
            }
            // Allocate silent channel buffers
            std::vector<std::vector<float>> bufs(ch, std::vector<float>(blockSize, 0.0f));
            std::vector<float*> ptrs(ch);
            for (uint32_t c = 0; c < ch; ++c)
                ptrs[c] = bufs[c].data();
            m_extraInputBuses.push_back(std::move(bufs));
            m_extraInputBusPtrs.push_back(std::move(ptrs));
        }
    }
    m_extraOutputBuses.clear();
    m_extraOutputBusPtrs.clear();
    if (m_numOutputPorts > 1) {
        for (uint32_t p = 1; p < m_numOutputPorts; ++p) {
            clap_audio_port_info_t pi{};
            uint32_t ch = 2;
            if (m_audioPorts && m_audioPorts->get(m_plugin, p, false, &pi)) {
                ch = pi.channel_count;
            }
            std::vector<std::vector<float>> bufs(ch, std::vector<float>(blockSize, 0.0f));
            std::vector<float*> ptrs(ch);
            for (uint32_t c = 0; c < ch; ++c)
                ptrs[c] = bufs[c].data();
            m_extraOutputBuses.push_back(std::move(bufs));
            m_extraOutputBusPtrs.push_back(std::move(ptrs));
        }
    }

    m_hostState->clapInputs.resize(m_numInputPorts);
    m_hostState->clapOutputs.resize(m_numOutputPorts);
    m_hostState->firstProcessCall = true;
    m_hostState->audioThreadId.store(std::thread::id{}, std::memory_order_relaxed);
    m_audioActive = true;

    spdlog::info("  Audio processing active: {} in → {} out, bs={}, sr={}, inPorts={}, outPorts={}",
                 inCh, outCh, blockSize, sampleRate, m_numInputPorts, m_numOutputPorts);

    return rps::gui::AudioBusLayout{inCh, outCh};
}

bool ClapGuiHost::processAudioBlock(
    const float* input, float* output,
    uint32_t numInputChannels, uint32_t numOutputChannels, uint32_t numSamples,
    const std::vector<rps::gui::AutomationEvent>& /*automation*/)
{
    if (!m_audioActive || !m_plugin) return false;
    if (m_audioBlockSize == 0 || m_audioInputChannels == 0 || m_audioOutputChannels == 0) return false;

    const uint32_t samples = std::min(numSamples, m_audioBlockSize);
    const uint32_t copyInCh = std::min(numInputChannels, m_audioInputChannels);
    const uint32_t copyOutCh = std::min(numOutputChannels, m_audioOutputChannels);

    // Register the audio thread on first call (for clap.thread-check)
    auto expected = std::thread::id{};
    m_hostState->audioThreadId.compare_exchange_strong(expected, std::this_thread::get_id(),
                                                       std::memory_order_relaxed);

    // Lazy start_processing() — MUST be called from the audio thread per CLAP spec.
    if (!m_processingStarted.load(std::memory_order_acquire)) {
        spdlog::info("start_processing() from audio thread");
        if (!m_plugin->start_processing(m_plugin)) {
            spdlog::error("start_processing() failed");
            return false;
        }
        m_processingStarted.store(true, std::memory_order_release);
    }

    if (m_hostState->firstProcessCall) {
        spdlog::info("processAudioBlock: first call in={} out={} (plugin {}/{}) bs={} ports={}/{}",
                     numInputChannels, numOutputChannels,
                     m_audioInputChannels, m_audioOutputChannels,
                     samples, m_numInputPorts, m_numOutputPorts);
    }

    // 1. De-interleave input
    for (uint32_t s = 0; s < samples; ++s) {
        for (uint32_t c = 0; c < copyInCh; ++c) {
            m_inputChannelBuffers[c][s] = input[s * numInputChannels + c];
        }
    }
    for (uint32_t c = copyInCh; c < m_audioInputChannels; ++c) {
        std::fill(m_inputChannelBuffers[c].begin(),
                  m_inputChannelBuffers[c].begin() + samples, 0.0f);
    }

    // Clear all negotiated output buffers
    for (uint32_t c = 0; c < m_audioOutputChannels; ++c) {
        std::fill(m_outputChannelBuffers[c].begin(),
                  m_outputChannelBuffers[c].begin() + samples, 0.0f);
    }

    // 2. Set up CLAP audio buffers for ALL ports (main + sidechain etc.)
    auto& clapInputs = m_hostState->clapInputs;
    // Port 0 = main input (from the interleaved input data)
    clapInputs[0] = {};
    clapInputs[0].data32 = m_inputPtrs.data();
    clapInputs[0].data64 = nullptr;
    clapInputs[0].channel_count = m_audioInputChannels;
    clapInputs[0].latency = 0;
    clapInputs[0].constant_mask = 0;
    // Extra input ports (sidechain etc.) — silence buffers
    for (uint32_t p = 1; p < m_numInputPorts; ++p) {
        clapInputs[p] = {};
        clapInputs[p].data32 = m_extraInputBusPtrs[p - 1].data();
        clapInputs[p].data64 = nullptr;
        clapInputs[p].channel_count = static_cast<uint32_t>(m_extraInputBusPtrs[p - 1].size());
        clapInputs[p].latency = 0;
        clapInputs[p].constant_mask = 0;
    }

    auto& clapOutputs = m_hostState->clapOutputs;
    clapOutputs[0] = {};
    clapOutputs[0].data32 = m_outputPtrs.data();
    clapOutputs[0].data64 = nullptr;
    clapOutputs[0].channel_count = m_audioOutputChannels;
    clapOutputs[0].latency = 0;
    clapOutputs[0].constant_mask = 0;
    for (uint32_t p = 1; p < m_numOutputPorts; ++p) {
        clapOutputs[p] = {};
        clapOutputs[p].data32 = m_extraOutputBusPtrs[p - 1].data();
        clapOutputs[p].data64 = nullptr;
        clapOutputs[p].channel_count = static_cast<uint32_t>(m_extraOutputBusPtrs[p - 1].size());
        clapOutputs[p].latency = 0;
        clapOutputs[p].constant_mask = 0;
    }

    // 3. Set up empty event lists (Phase 1: no automation events)
    clap_input_events_t inEvents{};
    inEvents.ctx = nullptr;
    inEvents.size = [](const clap_input_events*) -> uint32_t { return 0; };
    inEvents.get = [](const clap_input_events*, uint32_t) -> const clap_event_header_t* { return nullptr; };

    clap_output_events_t outEvents{};
    outEvents.ctx = nullptr;
    outEvents.try_push = [](const clap_output_events*, const clap_event_header_t*) -> bool { return true; };

    // 4. Set up process struct
    // Per CLAP spec: transport=nullptr means "free running host, no transport events"
    clap_process_t process{};
    process.steady_time = -1;
    process.frames_count = samples;
    process.transport = nullptr;
    process.audio_inputs = clapInputs.data();
    process.audio_outputs = clapOutputs.data();
    process.audio_inputs_count = m_numInputPorts;
    process.audio_outputs_count = m_numOutputPorts;
    process.in_events = &inEvents;
    process.out_events = &outEvents;

    // 5. Call plugin's process
    auto status = m_plugin->process(m_plugin, &process);

    if (m_hostState->firstProcessCall) {
        spdlog::info("  process() returned status={}", status);
        m_hostState->firstProcessCall = false;
    }

    if (status == CLAP_PROCESS_ERROR) {
        return false;
    }

    // 6. Re-interleave output (zero any unmatched caller channels/frames)
    for (uint32_t s = 0; s < samples; ++s) {
        for (uint32_t c = 0; c < copyOutCh; ++c) {
            output[s * numOutputChannels + c] = m_outputChannelBuffers[c][s];
        }
        for (uint32_t c = copyOutCh; c < numOutputChannels; ++c) {
            output[s * numOutputChannels + c] = 0.0f;
        }
    }
    if (samples < numSamples) {
        std::fill(output + static_cast<size_t>(samples) * numOutputChannels,
                  output + static_cast<size_t>(numSamples) * numOutputChannels, 0.0f);
    }

    return true;
}

uint32_t ClapGuiHost::getLatencySamples() const {
    if (m_latencyExt && m_plugin) {
        return m_latencyExt->get(m_plugin);
    }
    return 0;
}

void ClapGuiHost::onLatencyChanged() {
    spdlog::info("CLAP plugin signaled latency.changed()");
    if (m_hostState) {
        m_hostState->latencyChanged.store(true, std::memory_order_release);
    }
}

bool ClapGuiHost::consumeLatencyChanged() {
    return m_hostState && m_hostState->latencyChanged.exchange(false, std::memory_order_acq_rel);
}

bool ClapGuiHost::activatePlugin() {
    if (m_audioActive) {
        spdlog::info("activatePlugin: already active, skipping");
        return true;
    }
    if (!m_plugin) {
        spdlog::error("activatePlugin: no plugin loaded");
        return false;
    }
    if (!m_plugin->activate(m_plugin, static_cast<double>(m_activateSampleRate),
                            m_activateBlockSize, m_activateBlockSize)) {
        spdlog::error("activatePlugin: activate() failed");
        return false;
    }
    m_audioActive = true;
    spdlog::info("activatePlugin: activated (sr={}, bs={})", m_activateSampleRate, m_activateBlockSize);
    return true;
}

void ClapGuiHost::deactivatePlugin() {
    if (!m_audioActive || !m_plugin) return;
    m_plugin->deactivate(m_plugin);
    m_audioActive = false;
    spdlog::info("deactivatePlugin: deactivated");
}
void ClapGuiHost::teardownAudioProcessing() {
    if (!m_audioActive) return;

    spdlog::info("ClapGuiHost::teardownAudioProcessing()");

    if (m_plugin && m_processingStarted.load(std::memory_order_acquire)) {
        m_plugin->stop_processing(m_plugin);
        m_processingStarted.store(false, std::memory_order_release);
    }
    if (m_plugin) {
        m_plugin->deactivate(m_plugin);
    }

    m_audioActive = false;
    m_inputChannelBuffers.clear();
    m_outputChannelBuffers.clear();
    m_inputPtrs.clear();
    m_outputPtrs.clear();
    m_hostState->clapInputs.clear();
    m_hostState->clapOutputs.clear();
    m_hostState->audioThreadId.store(std::thread::id{}, std::memory_order_relaxed);
}

void ClapGuiHost::destroyGui() {
    spdlog::info("ClapGuiHost::destroyGui()");
    if (m_gui && m_plugin && m_guiCreated) {
        m_gui->destroy(m_plugin);
        m_guiCreated = false;
        m_guiWasDestroyed = true;
    }
    m_window.destroy();
    m_gui = nullptr;
}

void ClapGuiHost::cleanup() {
    spdlog::debug("ClapGuiHost::cleanup()");
    if (m_gui && m_plugin && m_guiCreated) {
        spdlog::debug("  destroying GUI");
        m_gui->destroy(m_plugin);
        m_guiCreated = false;
    }

    if (m_plugin) {
        spdlog::debug("  deactivating and destroying plugin");
        if (m_processingStarted) {
            m_plugin->stop_processing(m_plugin);
            m_processingStarted = false;
        }
        if (m_audioActive) {
            m_plugin->deactivate(m_plugin);
            m_audioActive = false;
        }
        m_plugin->destroy(m_plugin);
        m_plugin = nullptr;
    }

    if (m_entry) {
        spdlog::debug("  deinit entry");
        m_entry->deinit();
        m_entry = nullptr;
    }

    if (m_libHandle) {
        spdlog::debug("  unloading library");
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(m_libHandle));
#else
        dlclose(m_libHandle);
#endif
        m_libHandle = nullptr;
    }

    // Clean up registered timers and fds — only on full plugin destruction.
    // Plugins register these during init/gui->create() and expect them to
    // persist across gui->destroy()/gui->create() cycles (GUI reopen).
    if (m_hostState) {
        {
            std::lock_guard lock(m_hostState->timerMutex);
            m_hostState->timers.clear();
        }
#ifdef __linux__
        {
            std::lock_guard lock(m_hostState->fdMutex);
            m_hostState->fds.clear();
        }
#endif
        m_hostState->scheduleMainThreadCallback.store(false, std::memory_order_relaxed);
        m_hostState->audioThreadId.store(std::thread::id{}, std::memory_order_relaxed);
        m_hostState->firstProcessCall = true;
    }
}

void ClapGuiHost::onPluginRequestResize(uint32_t width, uint32_t height) {
    spdlog::info("onPluginRequestResize: resizing SDL window to {}x{}", width, height);
    // Update min constraint so SDL allows the plugin to shrink below the previous minimum.
    // The plugin knows its own valid sizes, so this is always safe.
    m_window.setMinimumSize(width, height);
    m_window.resize(width, height);

    // Re-discover the actual minimum for future user-drag resizing
    if (m_canResize && m_gui && m_gui->adjust_size) {
        uint32_t minW = 1, minH = 1;
        if (m_gui->adjust_size(m_plugin, &minW, &minH)) {
            m_window.setMinimumSize(minW, minH);
        }
    }
}

// ---------------------------------------------------------------------------
// loadPlugin — headless plugin loading (no GUI)
// ---------------------------------------------------------------------------
void ClapGuiHost::loadPlugin(const boost::filesystem::path& pluginPath,
                             const std::string& pluginUid) {
    spdlog::info("ClapGuiHost::loadPlugin({}, uid='{}')", pluginPath.string(), pluginUid);

    // 1. Load the CLAP DLL
    spdlog::info("  Step 1: Loading CLAP DLL...");
#ifdef _WIN32
    HMODULE hLib = LoadLibraryW(pluginPath.c_str());
    if (!hLib) {
        DWORD err = GetLastError();
        throw std::runtime_error("Failed to load CLAP DLL: " + pluginPath.string()
                                 + " (Win32 error: " + std::to_string(err) + ")");
    }
    m_libHandle = static_cast<void*>(hLib);
    spdlog::info("  DLL loaded at {:p}", m_libHandle);

    auto* procAddr = reinterpret_cast<void*>(GetProcAddress(hLib, "clap_entry"));
    if (!procAddr) {
        throw std::runtime_error("Library does not export 'clap_entry'. Not a valid CLAP plugin.");
    }
    m_entry = reinterpret_cast<const clap_plugin_entry*>(procAddr);
    spdlog::info("  clap_entry found at {:p}", static_cast<const void*>(m_entry));
#else
    void* handle = dlopen(pluginPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        throw std::runtime_error(std::string("Failed to load CLAP library: ") + dlerror());
    }
    m_libHandle = handle;
    spdlog::info("  DLL loaded at {:p}", m_libHandle);

    void* symAddr = dlsym(handle, "clap_entry");
    if (!symAddr) {
        throw std::runtime_error("Library does not export 'clap_entry'. Not a valid CLAP plugin.");
    }
    m_entry = reinterpret_cast<const clap_plugin_entry*>(symAddr);
    spdlog::info("  clap_entry found at {:p}", static_cast<const void*>(m_entry));
#endif

    // 2. Init entry and get factory
    spdlog::info("  Step 2: Checking CLAP version and initializing entry...");
    spdlog::info("  Plugin CLAP version: {}.{}.{}", m_entry->clap_version.major,
                 m_entry->clap_version.minor, m_entry->clap_version.revision);

    if (!clap_version_is_compatible(m_entry->clap_version)) {
        throw std::runtime_error("Incompatible CLAP version.");
    }

    spdlog::info("  Calling entry->init()...");
    if (!m_entry->init(pluginPath.string().c_str())) {
        throw std::runtime_error("Failed to initialize CLAP plugin entry.");
    }
    spdlog::info("  entry->init() succeeded");

    spdlog::info("  Step 3: Getting plugin factory...");
    const auto* factoryPtr = m_entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    if (!factoryPtr) {
        throw std::runtime_error("CLAP library does not provide a plugin factory.");
    }

    auto* factory = static_cast<const clap_plugin_factory*>(factoryPtr);
    uint32_t numPlugins = factory->get_plugin_count(factory);
    spdlog::info("  Factory has {} plugin(s)", numPlugins);
    if (numPlugins == 0) {
        throw std::runtime_error("CLAP library contains no plugins.");
    }

    // 3. Get the requested plugin descriptor by ID (or index 0 if empty)
    const clap_plugin_descriptor* desc = nullptr;
    if (!pluginUid.empty()) {
        for (uint32_t i = 0; i < numPlugins; ++i) {
            const auto* candidate = factory->get_plugin_descriptor(factory, i);
            if (candidate && candidate->id && pluginUid == candidate->id) {
                desc = candidate;
                break;
            }
        }
        if (!desc) {
            throw std::runtime_error("CLAP plugin ID '" + pluginUid + "' not found in " + pluginPath.string());
        }
    } else {
        desc = factory->get_plugin_descriptor(factory, 0);
        if (!desc) {
            throw std::runtime_error("Failed to get CLAP plugin descriptor.");
        }
    }

    m_pluginName = desc->name ? desc->name : "Unknown Plugin";
    spdlog::info("  Plugin: '{}' (id: {}, vendor: {})", m_pluginName,
                 desc->id ? desc->id : "?", desc->vendor ? desc->vendor : "?");

    // 4. Create and init the plugin using this instance's clap_host_t
    spdlog::info("  Step 4: Creating plugin instance...");
    m_plugin = factory->create_plugin(factory, &m_hostState->host, desc->id);
    if (!m_plugin) {
        throw std::runtime_error("Failed to create CLAP plugin instance.");
    }
    spdlog::info("  Plugin instance created at {:p}", static_cast<const void*>(m_plugin));

    spdlog::info("  Calling plugin->init()...");
    if (!m_plugin->init(m_plugin)) {
        throw std::runtime_error("CLAP plugin init() failed.");
    }
    spdlog::info("  plugin->init() succeeded");

    // 5b. Query params extension (optional — used for parameter streaming)
    m_params = static_cast<const clap_plugin_params*>(
        m_plugin->get_extension(m_plugin, CLAP_EXT_PARAMS));
    if (m_params) {
        spdlog::info("  Params extension found (count={} get_info={} get_value={} value_to_text={})",
                     m_params->count != nullptr, m_params->get_info != nullptr,
                     m_params->get_value != nullptr, m_params->value_to_text != nullptr);
    } else {
        spdlog::info("  No params extension — parameter streaming disabled");
    }

    // 5c. Query state extension (optional — used for state save/restore)
    m_state = static_cast<const clap_plugin_state*>(
        m_plugin->get_extension(m_plugin, CLAP_EXT_STATE));
    if (m_state) {
        spdlog::info("  State extension found (save={} load={})",
                     m_state->save != nullptr, m_state->load != nullptr);
    } else {
        spdlog::info("  No state extension — state save/restore disabled");
    }

    // 5d. Query preset-load extension (optional)
    m_presetLoad = static_cast<const clap_plugin_preset_load*>(
        m_plugin->get_extension(m_plugin, CLAP_EXT_PRESET_LOAD));
    if (m_presetLoad) {
        spdlog::info("  Preset-load extension found (from_location={})",
                     m_presetLoad->from_location != nullptr);
    } else {
        spdlog::info("  No preset-load extension");
    }

    // 5e. Discover presets via preset_discovery_factory
    discoverPresets();

    spdlog::info("  Plugin loaded successfully: '{}'", m_pluginName);
}

// ---------------------------------------------------------------------------
// open — load plugin + create GUI (calls loadPlugin internally)
// ---------------------------------------------------------------------------
rps::gui::IPluginGuiHost::OpenResult ClapGuiHost::open(const boost::filesystem::path& pluginPath,
                                                        const std::string& pluginUid) {
    spdlog::info("ClapGuiHost::open({}, uid='{}')", pluginPath.string(), pluginUid);

    // Load the plugin if not already loaded (headless-first flow calls loadPlugin first)
    if (!m_plugin) {
        loadPlugin(pluginPath, pluginUid);
    }

    // 6. Query GUI extension
    spdlog::info("  Step 6: Querying CLAP_EXT_GUI...");
    m_gui = static_cast<const clap_plugin_gui*>(
        m_plugin->get_extension(m_plugin, CLAP_EXT_GUI));
    if (!m_gui) {
        throw std::runtime_error("Plugin does not support CLAP GUI extension.");
    }
    spdlog::info("  GUI extension found at {:p}", static_cast<const void*>(m_gui));

    // Log which function pointers are available
    spdlog::info("  GUI ext: is_api_supported={}, create={}, destroy={}, set_scale={}, "
                 "get_size={}, can_resize={}, get_resize_hints={}, adjust_size={}, "
                 "set_size={}, set_parent={}, show={}, hide={}",
                 m_gui->is_api_supported != nullptr, m_gui->create != nullptr,
                 m_gui->destroy != nullptr, m_gui->set_scale != nullptr,
                 m_gui->get_size != nullptr, m_gui->can_resize != nullptr,
                 m_gui->get_resize_hints != nullptr, m_gui->adjust_size != nullptr,
                 m_gui->set_size != nullptr, m_gui->set_parent != nullptr,
                 m_gui->show != nullptr, m_gui->hide != nullptr);

    // 7. Check API support and create GUI
#ifdef _WIN32
    const char* windowApi = CLAP_WINDOW_API_WIN32;
#elif defined(__APPLE__)
    const char* windowApi = CLAP_WINDOW_API_COCOA;
#else
    const char* windowApi = CLAP_WINDOW_API_X11;
#endif

    spdlog::info("  Step 7: Checking API support for '{}'...", windowApi);
    if (!m_gui->is_api_supported(m_plugin, windowApi, false)) {
        throw std::runtime_error(std::string("Plugin does not support embedded ") + windowApi + " GUI.");
    }
    spdlog::info("  API '{}' is supported", windowApi);

    // On GUI-only reopen (when no real-time audio thread is actively processing):
    // cycle deactivate→activate before gui->create() so plugins like u-he Diva
    // reconnect internal GUI bindings. NEVER call deactivate() while live audio
    // processing is running on the RT thread (violates CLAP spec & corrupts audio).
    if (m_guiWasDestroyed && m_audioActive && !m_processingStarted.load(std::memory_order_acquire)) {
        spdlog::info("  Reactivating plugin before gui->create() (GUI-only reopen)");
        deactivatePlugin();
        activatePlugin();
    }

    spdlog::info("  Calling gui->create()...");
    if (!m_gui->create(m_plugin, windowApi, false)) {
        throw std::runtime_error("clap_plugin_gui->create() failed.");
    }
    m_guiCreated = true;
    spdlog::info("  GUI created successfully");

    // NOTE: We intentionally do NOT call set_scale().
    // The reference clap-host doesn't call it either. Plugins like u-he manage
    // their own internal GUI scaling. Calling set_scale(1.0) can prevent the
    // plugin from honoring its user-configured GUI scale and from properly
    // requesting resizes when the scale changes.

    // 8. Query whether the plugin supports resizing
    spdlog::info("  Step 8: Querying can_resize...");
    m_canResize = m_gui->can_resize && m_gui->can_resize(m_plugin);
    spdlog::info("  can_resize = {}", m_canResize);

    // 9. Get initial size
    spdlog::info("  Step 9: Getting initial size...");
    uint32_t w = 800, h = 600;
    if (!m_gui->get_size(m_plugin, &w, &h)) {
        spdlog::warn("  get_size failed, using defaults 800x600");
        w = 800;
        h = 600;
    }
    spdlog::info("  Initial size: {}x{}", w, h);

    // 10. Create SDL3 window
    spdlog::info("  Step 10: Creating SDL3 window (resizable={})...", m_canResize);
    // Always enable sidebar/toolbar — toolbar (bypass, delta) should always be visible.
    // The sidebar starts collapsed anyway; preset content only shows when presets exist.
    // Always create the window as resizable: can_resize=false means the HOST shouldn't
    // allow user drag-resize, but the PLUGIN can still call request_resize() (e.g., when
    // changing GUI scale). Without SDL_WINDOW_RESIZABLE, programmatic resizes are ignored.
    m_window.create(m_pluginName, w, h, /*resizable=*/true, true);
    spdlog::info("  SDL3 window created");

    // NOTE: Don't lock size constraints yet — the plugin's actual child window
    // may be larger than get_size() reported (e.g. on Linux with DPI scaling).
    // We set constraints AFTER discovering the actual child size.

    // 11. Set parent (embed plugin GUI into SDL window)
    spdlog::info("  Step 11: Setting parent window...");
    void* nativeHandle = m_window.getNativeHandle();
    spdlog::info("  Native handle: {:p}", nativeHandle);

    clap_window_t clapWindow{};
    clapWindow.api = windowApi;
#ifdef _WIN32
    clapWindow.win32 = nativeHandle;
#elif defined(__APPLE__)
    clapWindow.cocoa = nativeHandle;
#else
    clapWindow.x11 = reinterpret_cast<unsigned long>(nativeHandle);
#endif

    if (!m_gui->set_parent(m_plugin, &clapWindow)) {
        throw std::runtime_error("clap_plugin_gui->set_parent() failed.");
    }
    spdlog::info("  set_parent() succeeded");

    // Flush X11 display after set_parent to ensure the plugin's reparent/child


    // 11b. Explicitly set size — only for resizable plugins.
    // For non-resizable plugins, the size is already correct from get_size(),
    // and calling set_size with can_resize=false can crash some plugins.
    if (m_canResize && m_gui->set_size) {
        spdlog::info("  Step 11b: Calling set_size({}x{})...", w, h);
        if (!m_gui->set_size(m_plugin, w, h)) {
            spdlog::warn("  set_size() returned false (non-fatal)");
        } else {
            spdlog::info("  set_size() succeeded");
        }
    }

    // 12. Show
    spdlog::info("  Step 12: Showing GUI...");
    if (!m_gui->show(m_plugin)) {
        // Some plugins return false from show() but still render correctly.
        // Log a warning but don't treat as fatal.
        spdlog::warn("  show() returned false — plugin may still render (continuing)");
    } else {
        spdlog::info("  show() succeeded — plugin GUI is now visible");
    }


    // 12b. Reposition child and detect actual size (may differ from get_size on Linux)
    auto [actualW, actualH] = m_window.repositionChildHwnd(w, h);
    spdlog::info("  Actual plugin size: {}x{} (reported: {}x{})", actualW, actualH, w, h);

    // 12c. NOW set size constraints based on actual child size
    if (m_canResize && m_gui->adjust_size) {
        // Discover the plugin's minimum size by requesting a very small size.
        uint32_t minW = 1, minH = 1;
        if (m_gui->adjust_size(m_plugin, &minW, &minH)) {
            spdlog::info("  Plugin minimum size: {}x{}", minW, minH);
            m_window.setMinimumSize(minW, minH);
        } else {
            m_window.setMinimumSize(actualW, actualH);
        }
    } else if (!m_canResize) {
        // Non-resizable by the user, but the plugin can still call request_resize()
        // (e.g., when changing GUI scale). Set minimum to actual child size to prevent
        // user drag-shrinking, but do NOT lock maximum — that would block request_resize.
        m_window.setMinimumSize(actualW, actualH);
    }

    // 12d. Populate sidebar presets
    if (m_presets.presets_size() > 0) {
        m_window.setPresets(m_presets);
        m_window.setPresetSelectedCallback([this](const std::string& presetId) {
            spdlog::info("Sidebar preset selected: {}", presetId);
            loadPreset(presetId);
        });
    }

    m_window.raise();
    return OpenResult{m_pluginName, actualW, actualH};
}

void ClapGuiHost::runEventLoop(
    std::function<void(const std::string& reason)> closedCb,
    std::function<void(std::vector<rps::gui::ParameterValueUpdate>)> paramChangeCb) {
    spdlog::info("ClapGuiHost::runEventLoop() starting");

    auto resizeHandler = [this](uint32_t newWidth, uint32_t newHeight) {
        if (!m_canResize || !m_gui || !m_plugin) return;

        spdlog::debug("Window resized to {}x{}, syncing with plugin...", newWidth, newHeight);

        uint32_t adjustedW = newWidth;
        uint32_t adjustedH = newHeight;

        if (m_gui->adjust_size) {
            m_gui->adjust_size(m_plugin, &adjustedW, &adjustedH);
            spdlog::debug("  adjust_size: {}x{} -> {}x{}", newWidth, newHeight, adjustedW, adjustedH);
        }

        m_gui->set_size(m_plugin, adjustedW, adjustedH);

        if (adjustedW != newWidth || adjustedH != newHeight) {
            spdlog::debug("  SDL window resize correction to {}x{}", adjustedW, adjustedH);
            m_window.resize(adjustedW, adjustedH);
        }


        // Child HWND repositioning is handled automatically by SdlWindow::handleResize()
    };
    // Register resize handler via event watcher for live resize during drag
    m_window.setResizeCallback(resizeHandler);

    auto lastParamPoll = std::chrono::steady_clock::now();
    constexpr auto kParamPollInterval = std::chrono::milliseconds(50);

    // Query the plugin's timer extension for on_timer() callback
    const clap_plugin_timer_support_t* pluginTimerExt = nullptr;
    if (m_plugin) {
        pluginTimerExt = static_cast<const clap_plugin_timer_support_t*>(
            m_plugin->get_extension(m_plugin, CLAP_EXT_TIMER_SUPPORT));
    }

#ifdef __linux__
    // Query the plugin's posix-fd extension for on_fd() callback
    const clap_plugin_posix_fd_support_t* pluginFdExt = nullptr;
    if (m_plugin) {
        pluginFdExt = static_cast<const clap_plugin_posix_fd_support_t*>(
            m_plugin->get_extension(m_plugin, CLAP_EXT_POSIX_FD_SUPPORT));
    }
    spdlog::info("POSIX fd support: pluginFdExt={}, on_fd={}",
                 pluginFdExt != nullptr,
                 pluginFdExt ? (pluginFdExt->on_fd != nullptr) : false);
    {
        std::lock_guard lock(m_hostState->fdMutex);
        spdlog::info("Registered fds: {}", m_hostState->fds.size());
        for (const auto& fd : m_hostState->fds) {
            spdlog::info("  fd={}, flags=0x{:x}", fd.fd, fd.flags);
        }
    }
#endif // __linux__


    // Some plugins (e.g. TAL-Pha) create their X11 child window asynchronously
    // after show() returns. Retry repositionChildHwnd in the event loop until
    // the child is found and positioned correctly (~1 second timeout).
    int repositionRetries = 60;

    while (m_window.pollEvents()) {

        // Deferred child reposition — keep trying until child is found
        if (repositionRetries > 0) {
            uint32_t curW = 0, curH = 0;
            if (m_gui && m_gui->get_size && m_gui->get_size(m_plugin, &curW, &curH)) {
                m_window.repositionChildHwnd(curW, curH);
            }
            if (m_window.hasPluginChild()) {
                spdlog::info("Deferred reposition succeeded ({}x{})", curW, curH);
                repositionRetries = 0;  // Done
            } else {
                --repositionRetries;
            }
        }

        // --- Fire registered POSIX fd callbacks ---
#ifdef __linux__
        if (pluginFdExt && pluginFdExt->on_fd) {
            std::vector<HostState::RegisteredFd> fdsCopy;
            {
                std::lock_guard lock(m_hostState->fdMutex);
                fdsCopy = m_hostState->fds;
            }
            for (const auto& rfd : fdsCopy) {
                pluginFdExt->on_fd(m_plugin, rfd.fd, CLAP_POSIX_FD_READ);
            }
        }
#endif // __linux__

        // --- Fire registered timer callbacks ---
        if (pluginTimerExt && pluginTimerExt->on_timer) {
            auto now = std::chrono::steady_clock::now();
            std::vector<clap_id> dueTimers;
            {
                std::lock_guard lock(m_hostState->timerMutex);
                for (auto& timer : m_hostState->timers) {
                    if (now >= timer.nextFire) {
                        dueTimers.push_back(timer.id);
                        timer.nextFire = now + std::chrono::milliseconds(timer.periodMs);
                    }
                }
            }
            for (clap_id id : dueTimers) {
                pluginTimerExt->on_timer(m_plugin, id);
            }
        }

        // --- Honor plugin's request_callback → call on_main_thread ---
        if (m_hostState->scheduleMainThreadCallback.exchange(false, std::memory_order_acq_rel)) {
            if (m_plugin && m_plugin->on_main_thread) {
                m_plugin->on_main_thread(m_plugin);
            }
        }

        // Parameter polling at ~20Hz
        if (paramChangeCb) {
            auto now = std::chrono::steady_clock::now();
            if (now - lastParamPoll >= kParamPollInterval) {
                auto changes = pollParameterChanges();
                if (!changes.empty()) {
                    paramChangeCb(std::move(changes));
                }
                lastParamPoll = now;
            }
        }

        // No sleep needed — SDL_WaitEventTimeout blocks efficiently
    }


    spdlog::info("ClapGuiHost::runEventLoop() ended");

    if (closedCb) {
        closedCb("user");
    }
}

void ClapGuiHost::requestClose() {
    spdlog::info("ClapGuiHost::requestClose()");
    m_window.requestClose();
}

rps::v1::ParameterList ClapGuiHost::getParameters() {
    rps::v1::ParameterList result;
    if (!m_params || !m_params->count || !m_params->get_info) {
        spdlog::info("getParameters: params extension not available");
        return result;
    }

    uint32_t count = m_params->count(m_plugin);
    spdlog::info("getParameters: plugin has {} parameters", count);
    std::vector<CachedParam> nextCache;
    nextCache.reserve(count);

    for (uint32_t i = 0; i < count; ++i) {
        clap_param_info_t info{};
        if (!m_params->get_info(m_plugin, i, &info)) {
            spdlog::warn("  get_info({}) failed, skipping", i);
            continue;
        }

        auto* p = result.add_parameters();
        p->set_id(std::to_string(info.id));
        p->set_index(i);
        p->set_name(info.name);
        p->set_module(info.module);
        p->set_min_value(info.min_value);
        p->set_max_value(info.max_value);
        p->set_default_value(info.default_value);

        // Get current value
        double val = info.default_value;
        if (m_params->get_value) {
            m_params->get_value(m_plugin, info.id, &val);
        }
        p->set_current_value(val);

        // Get display text
        if (m_params->value_to_text) {
            char buf[256] = {};
            if (m_params->value_to_text(m_plugin, info.id, val, buf, sizeof(buf))) {
                p->set_display_text(buf);
            }
        }

        // Map CLAP flags to universal flags (same bitmask as proto: STEPPED=1, HIDDEN=2, READONLY=4, BYPASS=8, ENUM=16)
        uint32_t flags = 0;
        if (info.flags & CLAP_PARAM_IS_STEPPED)  flags |= 1;
        if (info.flags & CLAP_PARAM_IS_HIDDEN)   flags |= 2;
        if (info.flags & CLAP_PARAM_IS_READONLY) flags |= 4;
        if (info.flags & CLAP_PARAM_IS_BYPASS)   flags |= 8;
        if (info.flags & CLAP_PARAM_IS_ENUM)     flags |= 16;
        p->set_flags(flags);

        // Cache for polling
        nextCache.push_back({p->id(), val});
    }

    {
        std::lock_guard lock(m_paramMutex);
        m_cachedParams = std::move(nextCache);
    }

    return result;
}

std::vector<rps::gui::ParameterValueUpdate> ClapGuiHost::pollParameterChanges() {
    std::vector<rps::gui::ParameterValueUpdate> updates;
    if (!m_params || !m_params->count || !m_params->get_info || !m_params->get_value) {
        return updates;
    }

    std::lock_guard lock(m_paramMutex);
    uint32_t count = m_params->count(m_plugin);

    // If the parameter count changed (e.g. preset load), reinitialize
    if (count != static_cast<uint32_t>(m_cachedParams.size())) {
        spdlog::info("pollParameterChanges: param count changed ({} -> {}), full rescan needed",
                     m_cachedParams.size(), count);
        m_cachedParams.clear();
        return updates; // The caller should call getParameters() again
    }

    for (uint32_t i = 0; i < count; ++i) {
        clap_param_info_t info{};
        if (!m_params->get_info(m_plugin, i, &info)) {
            continue;
        }

        double val = 0.0;
        if (!m_params->get_value(m_plugin, info.id, &val)) {
            continue;
        }

        // Compare with cached value (epsilon for floating-point noise)
        if (i < m_cachedParams.size() && std::abs(val - m_cachedParams[i].lastValue) > 1e-9) {
            rps::gui::ParameterValueUpdate u;
            u.paramId = m_cachedParams[i].id;
            u.value = val;

            // Get updated display text
            if (m_params->value_to_text) {
                char buf[256] = {};
                if (m_params->value_to_text(m_plugin, info.id, val, buf, sizeof(buf))) {
                    u.displayText = buf;
                }
            }

            m_cachedParams[i].lastValue = val;
            updates.push_back(std::move(u));
        }
    }

    return updates;
}

rps::host::GetStateResult ClapGuiHost::saveState() {
    rps::host::GetStateResult resp;

    if (!m_state || !m_state->save) {
        resp.set_success(false);
        resp.set_error("Plugin does not support state extension");
        spdlog::warn("saveState: state extension not available");
        return resp;
    }

    // Memory-backed output stream
    std::string buffer;  // protobuf bytes field is std::string
    clap_ostream_t ostream{};
    ostream.ctx = &buffer;
    ostream.write = [](const clap_ostream_t* stream, const void* data, uint64_t size) -> int64_t {
        auto* buf = static_cast<std::string*>(stream->ctx);
        buf->append(static_cast<const char*>(data), static_cast<size_t>(size));
        return static_cast<int64_t>(size);
    };

    spdlog::info("saveState: saving plugin state...");
    if (!m_state->save(m_plugin, &ostream)) {
        resp.set_success(false);
        resp.set_error("Plugin save() returned false");
        spdlog::error("saveState: plugin save() failed");
        return resp;
    }

    resp.set_state_data(std::move(buffer));
    resp.set_success(true);
    spdlog::info("saveState: saved {} bytes", resp.state_data().size());
    return resp;
}

rps::host::SetStateResult ClapGuiHost::loadState(const std::string& stateData) {
    rps::host::SetStateResult resp;

    if (!m_state || !m_state->load) {
        resp.set_success(false);
        resp.set_error("Plugin does not support state extension");
        spdlog::warn("loadState: state extension not available");
        return resp;
    }

    // Memory-backed input stream
    struct ReadCtx {
        const std::string* data;
        size_t pos = 0;
    };
    ReadCtx readCtx{&stateData, 0};

    clap_istream_t istream{};
    istream.ctx = &readCtx;
    istream.read = [](const clap_istream_t* stream, void* buffer, uint64_t size) -> int64_t {
        auto* ctx = static_cast<ReadCtx*>(stream->ctx);
        size_t remaining = ctx->data->size() - ctx->pos;
        size_t toRead = std::min(static_cast<size_t>(size), remaining);
        if (toRead == 0) return 0; // EOF
        std::memcpy(buffer, ctx->data->data() + ctx->pos, toRead);
        ctx->pos += toRead;
        return static_cast<int64_t>(toRead);
    };

    spdlog::info("loadState: loading {} bytes...", stateData.size());
    if (!m_state->load(m_plugin, &istream)) {
        resp.set_success(false);
        resp.set_error("Plugin load() returned false");
        spdlog::error("loadState: plugin load() failed");
        return resp;
    }

    // Clear cached params so next poll re-queries everything
    {
        std::lock_guard lock(m_paramMutex);
        m_cachedParams.clear();
    }

    resp.set_success(true);
    spdlog::info("loadState: state restored successfully");
    return resp;
}

rps::v1::PresetList ClapGuiHost::getPresets() {
    return m_presets;
}

rps::host::LoadPresetResult ClapGuiHost::loadPreset(const std::string& presetId) {
    rps::host::LoadPresetResult resp;

    if (!m_presetLoad || !m_presetLoad->from_location) {
        resp.set_success(false);
        resp.set_error("Plugin does not support preset-load extension");
        return resp;
    }

    // Find the preset by id in the proto list
    int presetIdx = -1;
    for (int i = 0; i < m_presets.presets_size(); ++i) {
        if (m_presets.presets(i).id() == presetId) {
            presetIdx = i;
            break;
        }
    }
    if (presetIdx < 0) {
        resp.set_success(false);
        resp.set_error("Preset not found: " + presetId);
        return resp;
    }

    const auto& preset = m_presets.presets(presetIdx);
    const auto& loadData = m_presetLoadData[static_cast<size_t>(presetIdx)];

    spdlog::info("loadPreset: loading '{}' from '{}' (key='{}')",
                 preset.name(), loadData.location, preset.id());

    bool ok = m_presetLoad->from_location(
        m_plugin, loadData.locationKind, loadData.location.c_str(),
        preset.id().empty() ? nullptr : preset.id().c_str());

    if (!ok) {
        resp.set_success(false);
        resp.set_error("Plugin from_location() returned false");
        spdlog::error("loadPreset: from_location() failed");
        return resp;
    }

    // Clear param cache so we re-read everything
    {
        std::lock_guard lock(m_paramMutex);
        m_cachedParams.clear();
    }

    resp.set_success(true);
    spdlog::info("loadPreset: '{}' loaded successfully", preset.name());
    return resp;
}

void ClapGuiHost::discoverPresets() {
    if (!m_entry) return;

    // Get the preset discovery factory from clap_entry
    auto* discoveryFactory = static_cast<const clap_preset_discovery_factory_t*>(
        m_entry->get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID));
    if (!discoveryFactory) {
        spdlog::info("  No preset discovery factory — no presets available");
        return;
    }

    uint32_t providerCount = discoveryFactory->count(discoveryFactory);
    spdlog::info("  Preset discovery: {} provider(s)", providerCount);
    if (providerCount == 0) return;

    // Storage for declared locations and file types
    struct DiscoveryContext {
        std::vector<clap_preset_discovery_location_t> locations;
        std::vector<clap_preset_discovery_filetype_t> filetypes;
    };
    DiscoveryContext ctx;

    // Create an indexer that receives declarations
    clap_preset_discovery_indexer_t indexer{};
    indexer.clap_version = CLAP_VERSION;
    indexer.name = "RPS";
    indexer.vendor = "RPS";
    indexer.url = nullptr;
    indexer.version = "1.0";
    indexer.indexer_data = &ctx;

    indexer.declare_filetype = [](const clap_preset_discovery_indexer_t* idx,
                                  const clap_preset_discovery_filetype_t* ft) -> bool {
        auto* c = static_cast<DiscoveryContext*>(idx->indexer_data);
        c->filetypes.push_back(*ft);
        spdlog::debug("  Declared filetype: '{}' ext='{}'",
                      ft->name ? ft->name : "?", ft->file_extension ? ft->file_extension : "*");
        return true;
    };

    indexer.declare_location = [](const clap_preset_discovery_indexer_t* idx,
                                  const clap_preset_discovery_location_t* loc) -> bool {
        auto* c = static_cast<DiscoveryContext*>(idx->indexer_data);
        c->locations.push_back(*loc);
        spdlog::info("  Declared location: '{}' kind={} path='{}'",
                     loc->name ? loc->name : "?", loc->kind,
                     loc->location ? loc->location : "(plugin-internal)");
        return true;
    };

    indexer.declare_soundpack = [](const clap_preset_discovery_indexer_t*,
                                   const clap_preset_discovery_soundpack_t*) -> bool {
        return true; // Acknowledge but skip soundpack metadata for now
    };

    indexer.get_extension = [](const clap_preset_discovery_indexer_t*,
                               const char*) -> const void* {
        return nullptr;
    };

    // For each provider, init + crawl
    for (uint32_t i = 0; i < providerCount; ++i) {
        auto* desc = discoveryFactory->get_descriptor(discoveryFactory, i);
        if (!desc) continue;

        spdlog::info("  Provider: '{}' (id='{}')", desc->name, desc->id);

        auto* provider = discoveryFactory->create(discoveryFactory, &indexer, desc->id);
        if (!provider) {
            spdlog::warn("  Failed to create provider '{}'", desc->id);
            continue;
        }

        if (!provider->init(provider)) {
            spdlog::warn("  Provider init failed for '{}'", desc->id);
            provider->destroy(provider);
            continue;
        }

        // Crawl each declared location
        uint32_t presetIndex = 0;
        for (const auto& loc : ctx.locations) {
            if (loc.kind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN) {
                // Plugin-internal presets: location is null
                struct MetadataCtx {
                    rps::v1::PresetList* presets;
                    std::vector<ClapGuiHost::ClapPresetLoadData>* loadData;
                    uint32_t* index;
                    uint32_t locationKind;
                    std::string location;
                    uint32_t flags;
                };
                MetadataCtx mctx{&m_presets, &m_presetLoadData, &presetIndex,
                                 loc.kind, "", loc.flags};

                clap_preset_discovery_metadata_receiver_t receiver{};
                receiver.receiver_data = &mctx;
                receiver.on_error = [](const clap_preset_discovery_metadata_receiver_t*, int32_t, const char* msg) {
                    spdlog::warn("  Preset metadata error: {}", msg ? msg : "unknown");
                };
                receiver.begin_preset = [](const clap_preset_discovery_metadata_receiver_t* r,
                                           const char* name, const char* load_key) -> bool {
                    auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                    auto* info = mc->presets->add_presets();
                    info->set_id(load_key ? load_key : "");
                    info->set_name(name ? name : "Unnamed");
                    info->set_index((*mc->index)++);
                    info->set_flags(mc->flags);
                    mc->loadData->push_back({mc->location, mc->locationKind});
                    return true;
                };
                receiver.add_plugin_id = [](const clap_preset_discovery_metadata_receiver_t*, const clap_universal_plugin_id_t*) {};
                receiver.set_soundpack_id = [](const clap_preset_discovery_metadata_receiver_t*, const char*) {};
                receiver.set_flags = [](const clap_preset_discovery_metadata_receiver_t* r, uint32_t flags) {
                    auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                    if (mc->presets->presets_size() > 0)
                        mc->presets->mutable_presets(mc->presets->presets_size() - 1)->set_flags(flags);
                };
                receiver.add_creator = [](const clap_preset_discovery_metadata_receiver_t* r, const char* creator) {
                    auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                    if (mc->presets->presets_size() > 0 && creator)
                        mc->presets->mutable_presets(mc->presets->presets_size() - 1)->set_creator(creator);
                };
                receiver.set_description = [](const clap_preset_discovery_metadata_receiver_t*, const char*) {};
                receiver.set_timestamps = [](const clap_preset_discovery_metadata_receiver_t*, clap_timestamp, clap_timestamp) {};
                receiver.add_feature = [](const clap_preset_discovery_metadata_receiver_t* r, const char* feature) {
                    auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                    if (mc->presets->presets_size() > 0 && feature) {
                        auto* preset = mc->presets->mutable_presets(mc->presets->presets_size() - 1);
                        std::string cat = preset->category();
                        if (!cat.empty()) cat += "/";
                        cat += feature;
                        preset->set_category(cat);
                    }
                };
                receiver.add_extra_info = [](const clap_preset_discovery_metadata_receiver_t*, const char*, const char*) {};

                provider->get_metadata(provider, loc.kind, nullptr, &receiver);

            } else if (loc.kind == CLAP_PRESET_DISCOVERY_LOCATION_FILE && loc.location) {
                // File-based presets: crawl directory
                std::filesystem::path locPath(loc.location);
                if (!std::filesystem::exists(locPath)) {
                    spdlog::debug("  Location does not exist: {}", loc.location);
                    continue;
                }

                auto crawlFile = [&](const std::filesystem::path& filePath) {
                    // Check file extension against declared filetypes
                    bool extensionMatch = ctx.filetypes.empty(); // empty = match all
                    std::string ext = filePath.extension().string();
                    if (!ext.empty() && ext[0] == '.') ext = ext.substr(1);
                    for (const auto& ft : ctx.filetypes) {
                        if (!ft.file_extension || ft.file_extension[0] == '\0' || ext == ft.file_extension) {
                            extensionMatch = true;
                            break;
                        }
                    }
                    if (!extensionMatch) return;

                    struct MetadataCtx {
                        rps::v1::PresetList* presets;
                        std::vector<ClapGuiHost::ClapPresetLoadData>* loadData;
                        uint32_t* index;
                        uint32_t locationKind;
                        std::string location;
                        uint32_t flags;
                    };
                    MetadataCtx mctx{&m_presets, &m_presetLoadData, &presetIndex,
                                     loc.kind, filePath.string(), loc.flags};

                    clap_preset_discovery_metadata_receiver_t receiver{};
                    receiver.receiver_data = &mctx;
                    receiver.on_error = [](const clap_preset_discovery_metadata_receiver_t*, int32_t, const char* msg) {
                        spdlog::debug("  Preset file error: {}", msg ? msg : "unknown");
                    };
                    receiver.begin_preset = [](const clap_preset_discovery_metadata_receiver_t* r,
                                               const char* name, const char* load_key) -> bool {
                        auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                        auto* info = mc->presets->add_presets();
                        info->set_id(load_key ? load_key : mc->location);
                        info->set_name(name ? name : std::filesystem::path(mc->location).stem().string());
                        info->set_index((*mc->index)++);
                        info->set_flags(mc->flags);
                        mc->loadData->push_back({mc->location, mc->locationKind});
                        return true;
                    };
                    receiver.add_plugin_id = [](const clap_preset_discovery_metadata_receiver_t*, const clap_universal_plugin_id_t*) {};
                    receiver.set_soundpack_id = [](const clap_preset_discovery_metadata_receiver_t*, const char*) {};
                    receiver.set_flags = [](const clap_preset_discovery_metadata_receiver_t* r, uint32_t flags) {
                        auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                        if (mc->presets->presets_size() > 0)
                            mc->presets->mutable_presets(mc->presets->presets_size() - 1)->set_flags(flags);
                    };
                    receiver.add_creator = [](const clap_preset_discovery_metadata_receiver_t* r, const char* creator) {
                        auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                        if (mc->presets->presets_size() > 0 && creator)
                            mc->presets->mutable_presets(mc->presets->presets_size() - 1)->set_creator(creator);
                    };
                    receiver.set_description = [](const clap_preset_discovery_metadata_receiver_t*, const char*) {};
                    receiver.set_timestamps = [](const clap_preset_discovery_metadata_receiver_t*, clap_timestamp, clap_timestamp) {};
                    receiver.add_feature = [](const clap_preset_discovery_metadata_receiver_t* r, const char* feature) {
                        auto* mc = static_cast<MetadataCtx*>(r->receiver_data);
                        if (mc->presets->presets_size() > 0 && feature) {
                            auto* preset = mc->presets->mutable_presets(mc->presets->presets_size() - 1);
                            std::string cat = preset->category();
                            if (!cat.empty()) cat += "/";
                            cat += feature;
                            preset->set_category(cat);
                        }
                    };
                    receiver.add_extra_info = [](const clap_preset_discovery_metadata_receiver_t*, const char*, const char*) {};

                    provider->get_metadata(provider, loc.kind, filePath.string().c_str(), &receiver);
                };

                std::error_code ec;
                if (std::filesystem::is_directory(locPath, ec)) {
                    for (const auto& entry : std::filesystem::recursive_directory_iterator(locPath, ec)) {
                        if (entry.is_regular_file()) {
                            crawlFile(entry.path());
                        }
                    }
                } else if (std::filesystem::is_regular_file(locPath, ec)) {
                    crawlFile(locPath);
                }
            }
        }

        provider->destroy(provider);
        ctx.locations.clear();
        ctx.filetypes.clear();
    }

    spdlog::info("  Preset discovery complete: {} preset(s) found", m_presets.presets_size());
}

} // namespace rps::scanner
