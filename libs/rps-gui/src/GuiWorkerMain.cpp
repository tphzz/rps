#include <rps/gui/GuiWorkerMain.hpp>
#include <rps/gui/SdlWindow.hpp>
#include <rps/ipc/StdioPipeConnection.hpp>
#include <host.pb.h>
#include <rps.pb.h>
#include <rps/audio/SharedAudioRing.hpp>
#include <rps/audio/IAudioDevice.hpp>
#include <SDL3/SDL.h>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100)
#pragma warning(disable: 4244)
#endif
#include <boost/program_options.hpp>
#include <boost/filesystem.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <rps/core/LoggingInit.hpp>
#include <rps/core/CpuTopology.hpp>
#include <spdlog/spdlog.h>

#include <iostream>
#include <mutex>
#include <thread>
#include <chrono>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <avrt.h>
#include <io.h>       // _dup, _dup2
#include <fcntl.h>
#pragma comment(lib, "Avrt.lib")
#else
#include <unistd.h>   // dup, dup2, STDOUT_FILENO, STDERR_FILENO
#include <pthread.h>  // pthread_create, pthread_join, pthread_attr_*
#endif

namespace po = boost::program_options;

namespace rps::gui {

#ifdef _WIN32
/// Thread-local storage for exception info copied during SEH filter phase.
struct CapturedExceptionInfo {
    DWORD code = 0;
    ULONG_PTR instruction = 0;
    ULONG_PTR accessType = 0; // 0=read, 1=write (for ACCESS_VIOLATION)
    ULONG_PTR faultAddress = 0;
    DWORD numParams = 0;
};
static thread_local CapturedExceptionInfo s_capturedEx;

/// SEH filter that copies exception data during filter phase (before unwinding).
static LONG captureExceptionFilter(EXCEPTION_POINTERS* ep) {
    auto* rec = ep->ExceptionRecord;
    s_capturedEx.code = rec->ExceptionCode;
    s_capturedEx.instruction = reinterpret_cast<ULONG_PTR>(rec->ExceptionAddress);
    s_capturedEx.numParams = rec->NumberParameters;
    if (rec->NumberParameters >= 1) s_capturedEx.accessType = rec->ExceptionInformation[0];
    if (rec->NumberParameters >= 2) s_capturedEx.faultAddress = rec->ExceptionInformation[1];
    return EXCEPTION_EXECUTE_HANDLER;
}

/// Generic SEH-protected call. The callback + context pattern ensures this
/// function body has ZERO C++ objects (MSVC C2712 forbids __try in functions
/// that contain any object requiring C++ unwinding — even temporaries).
typedef void (*SehCallback)(void*);
static bool sehProtectedCall(SehCallback fn, void* ctx) {
    __try {
        fn(ctx);
        return true;
    } __except(captureExceptionFilter(GetExceptionInformation())) {
        return false;
    }
}
#endif

/// Context passed to the IAudioDevice callback (real-time path).
/// The SDL callback reads from playbackRing (pre-processed audio).
/// A separate worker thread does: readInputBlock → processAudioBlock → write playbackRing.
struct AudioDeviceContext {
    uint32_t blockSize = 0;
    uint32_t outChannels = 0;

    // Lock-free SPSC playback ring (written by worker, read by SDL callback).
    // Fixed-size circular buffer of interleaved float blocks.
    static constexpr uint32_t kPlaybackRingBlocks = 16;
    std::vector<float> playbackRing;       // kPlaybackRingBlocks * blockSize * outChannels
    std::atomic<uint32_t> playbackWrite{0};
    std::atomic<uint32_t> playbackRead{0};

    // Debug counters
    std::atomic<uint64_t> callbackCount{0};
    std::atomic<uint64_t> blocksConsumed{0};
    std::atomic<uint64_t> underruns{0};
};

/// SEH-protected plugin audio block call on Windows; direct call on POSIX.
/// On Windows, logs structured exception details and terminates the worker immediately
/// rather than continuing with potentially corrupted process memory.
static bool processAudioBlockSafe(IPluginGuiHost* host,
                                  const float* input, float* output,
                                  uint32_t inCh, uint32_t outCh, uint32_t bs,
                                  const char* stageLabel) {
#ifdef _WIN32
    struct ProcessCtx {
        IPluginGuiHost* h;
        const float* in;
        float* out;
        uint32_t ic;
        uint32_t oc;
        uint32_t samples;
    };
    ProcessCtx ctx{host, input, output, inCh, outCh, bs};
    if (!sehProtectedCall([](void* p) {
        auto* c = static_cast<ProcessCtx*>(p);
        c->h->processAudioBlock(c->in, c->out, c->ic, c->oc, c->samples);
    }, &ctx)) {
        if (s_capturedEx.code == 0xC0000005 && s_capturedEx.numParams >= 2) {
            auto msg = fmt::format(
                "ACCESS_VIOLATION during {}: {} at address 0x{:016X}, instruction at 0x{:016X}",
                stageLabel,
                s_capturedEx.accessType == 0 ? "READ" : "WRITE",
                s_capturedEx.faultAddress,
                s_capturedEx.instruction);
            spdlog::error("{}", msg);
            std::cerr << "[ERROR] " << msg << "\n";
        } else {
            auto msg = fmt::format(
                "SEH exception 0x{:08X} during {} at instruction 0x{:016X}",
                s_capturedEx.code,
                stageLabel,
                s_capturedEx.instruction);
            spdlog::error("{}", msg);
            std::cerr << "[ERROR] " << msg << "\n";
        }
        if (auto logger = spdlog::default_logger()) {
            logger->flush();
        }
        std::cerr.flush();
        const UINT exitCode = (s_capturedEx.code != 0) ? static_cast<UINT>(s_capturedEx.code) : 1u;
        TerminateProcess(GetCurrentProcess(), exitCode);
        return false;
    }
    return true;
#else
    (void)stageLabel;
    host->processAudioBlock(input, output, inCh, outCh, bs);
    return true;
#endif
}

/// Simple circular delay buffer for latency compensation in delta mode.
/// Delays an interleaved float buffer by a fixed number of samples.
class DelaySamples {
public:
    void resize(uint32_t delaySamples, uint32_t numChannels) {
        m_numChannels = numChannels;
        m_delaySamples = delaySamples;
        m_totalFloats = delaySamples * numChannels;
        if (m_totalFloats > 0) {
            m_buffer.resize(m_totalFloats, 0.0f);
        } else {
            m_buffer.clear();
        }
        m_writePos = 0;
    }

    /// Push one block of interleaved samples into the delay, returning the delayed output.
    /// @param input  Current block (numSamples * numChannels interleaved floats)
    /// @param output Delayed block (same size)
    /// @param numSamples Number of audio frames in this block
    void process(const float* input, float* output, uint32_t numSamples) {
        if (m_totalFloats == 0) {
            // Zero delay — just copy
            std::memcpy(output, input, numSamples * m_numChannels * sizeof(float));
            return;
        }
        for (uint32_t i = 0; i < numSamples * m_numChannels; ++i) {
            output[i] = m_buffer[m_writePos];
            m_buffer[m_writePos] = input[i];
            m_writePos = (m_writePos + 1) % m_totalFloats;
        }
    }

private:
    std::vector<float> m_buffer;
    uint32_t m_numChannels = 0;
    uint32_t m_delaySamples = 0;
    uint32_t m_totalFloats = 0;
    uint32_t m_writePos = 0;
};

/// Real-time audio device callback.
/// Only reads pre-processed audio from the playback ring — NO plugin processing here.
static void audioDeviceCallback(const float* /*input*/, float* output,
                                 uint32_t numFrames, void* userData) {
    auto* ctx = static_cast<AudioDeviceContext*>(userData);
    if (!ctx || !output) return;

    const uint32_t blockFloats = ctx->blockSize * ctx->outChannels;
    const uint32_t outFloats = numFrames * ctx->outChannels;
    ctx->callbackCount.fetch_add(1, std::memory_order_relaxed);

    // Try to read one block from the playback ring
    uint32_t rd = ctx->playbackRead.load(std::memory_order_acquire);
    uint32_t wr = ctx->playbackWrite.load(std::memory_order_acquire);

    if (rd != wr) {
        // Data available — copy to output
        uint32_t slot = rd % AudioDeviceContext::kPlaybackRingBlocks;
        const float* src = ctx->playbackRing.data() + slot * blockFloats;
        const uint32_t framesToCopy = std::min(numFrames, ctx->blockSize);
        std::memcpy(output, src, framesToCopy * ctx->outChannels * sizeof(float));
        // Zero any remaining frames if SDL requested more than blockSize
        if (framesToCopy < numFrames) {
            std::memset(output + framesToCopy * ctx->outChannels, 0,
                        (numFrames - framesToCopy) * ctx->outChannels * sizeof(float));
        }
        ctx->playbackRead.store(rd + 1, std::memory_order_release);
        ctx->blocksConsumed.fetch_add(1, std::memory_order_relaxed);
    } else {
        // Underrun — output silence
        std::memset(output, 0, outFloats * sizeof(float));
        ctx->underruns.fetch_add(1, std::memory_order_relaxed);
    }
}

struct DeviceAudioWorkerArgs {
    rps::audio::SharedAudioRing* audioRing = nullptr;
    IPluginGuiHost* host = nullptr;
    std::atomic<bool>* audioShutdown = nullptr;
    std::atomic<bool>* bypassActive = nullptr;
    std::atomic<bool>* deltaActive = nullptr;
    AudioDeviceContext* deviceCtx = nullptr;
    uint32_t inFloats = 0;
    uint32_t outFloats = 0;
    uint32_t bs = 0;
    uint32_t inCh = 0;
    uint32_t outCh = 0;
    uint32_t latencySamples = 0;
};

static void runDeviceAudioWorker(const DeviceAudioWorkerArgs& args) {
    auto* audioRing = args.audioRing;
    auto* host = args.host;
    auto& audioShutdown = *args.audioShutdown;
    auto& bypassActive = *args.bypassActive;
    auto& deltaActive = *args.deltaActive;
    auto& deviceCtx = *args.deviceCtx;
    const uint32_t inFloats = args.inFloats;
    const uint32_t outFloats = args.outFloats;
    const uint32_t bs = args.bs;
    const uint32_t inCh = args.inCh;
    const uint32_t outCh = args.outCh;
    const uint32_t latencySamples = args.latencySamples;

    spdlog::info("Audio worker thread started (device mode, 8MB stack)");

#ifdef _WIN32
    DWORD taskIndex = 0;
    HANDLE hTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (hTask) {
        spdlog::info("Audio worker thread elevated to Pro Audio priority");
    }
#endif

    // Delay buffer for delta mode latency compensation
    DelaySamples deltaDelay;
    deltaDelay.resize(latencySamples, inCh);
    spdlog::info("Delta delay buffer: {} samples", latencySamples);

    const uint32_t blockFloats = bs * outCh;
    std::vector<float> inputBuf(inFloats);
    std::vector<float> outputBuf(outFloats);
    std::vector<float> dryCopy(inFloats);      // for bypass/delta
    std::vector<float> dryDelayed(inFloats);   // delay-compensated dry
    std::vector<float> silenceBuf(inFloats, 0.0f); // pre-allocated silence for bypass
    bool processingOk = true;

    while (!audioShutdown.load(std::memory_order_relaxed)) {
        if (!processingOk) {
            // After a crash, just drain input and output silence
            if (audioRing->waitForInput(std::chrono::milliseconds(10))) {
                if (audioRing->readInputBlock(inputBuf.data())) {
                    std::fill(outputBuf.begin(), outputBuf.end(), 0.0f);
                    audioRing->writeOutputBlock(outputBuf.data());
                }
            }
            continue;
        }
        if (audioRing->waitForInput(std::chrono::milliseconds(10))) {
            if (audioRing->readInputBlock(inputBuf.data())) {
                bool bypass = bypassActive.load(std::memory_order_relaxed);
                bool delta = deltaActive.load(std::memory_order_relaxed);

                // Save dry copy for bypass/delta
                if (bypass || delta) {
                    std::memcpy(dryCopy.data(), inputBuf.data(), inFloats * sizeof(float));
                }

                if (bypass) {
                    // Send pre-allocated silence to plugin (keep it alive)
                    if (!processAudioBlockSafe(host, silenceBuf.data(), outputBuf.data(),
                                               inCh, outCh, bs, "bypass process")) {
                        processingOk = false;
                    }
                    // Output = dry input (bypass)
                    for (uint32_t s = 0; s < bs; ++s) {
                        for (uint32_t c = 0; c < outCh; ++c) {
                            outputBuf[s * outCh + c] = (c < inCh)
                                ? dryCopy[s * inCh + c] : 0.0f;
                        }
                    }
                } else {
                    // Normal processing
                    if (!processAudioBlockSafe(host, inputBuf.data(), outputBuf.data(),
                                               inCh, outCh, bs, "device process")) {
                        processingOk = false;
                        std::fill(outputBuf.begin(), outputBuf.end(), 0.0f);
                    }

                    // Delta: output = wet - dry_delayed
                    if (delta && processingOk) {
                        deltaDelay.process(dryCopy.data(), dryDelayed.data(), bs);
                        for (uint32_t s = 0; s < bs; ++s) {
                            for (uint32_t c = 0; c < outCh; ++c) {
                                float dry = (c < inCh)
                                    ? dryDelayed[s * inCh + c] : 0.0f;
                                outputBuf[s * outCh + c] -= dry;
                            }
                        }
                    }
                }

                // Write to output ring (for Python collection)
                audioRing->writeOutputBlock(outputBuf.data());

                // Write to playback ring (for SDL callback)
                uint32_t wr = deviceCtx.playbackWrite.load(std::memory_order_relaxed);
                uint32_t rd = deviceCtx.playbackRead.load(std::memory_order_acquire);
                if (wr - rd < AudioDeviceContext::kPlaybackRingBlocks) {
                    uint32_t slot = wr % AudioDeviceContext::kPlaybackRingBlocks;
                    std::memcpy(
                        deviceCtx.playbackRing.data() + slot * blockFloats,
                        outputBuf.data(),
                        blockFloats * sizeof(float));
                    deviceCtx.playbackWrite.store(wr + 1, std::memory_order_release);
                }
            }
        }
    }

#ifdef _WIN32
    if (hTask) {
        AvRevertMmThreadCharacteristics(hTask);
    }
#endif
    spdlog::info("Audio worker thread exiting");
}

int GuiWorkerMain::run(int argc, char* argv[], std::unique_ptr<IPluginGuiHost> host) {
    // Parse command-line arguments
    po::options_description desc("Plugin GUI Host Worker");
    desc.add_options()
        ("plugin-path", po::value<std::string>(), "Path to plugin binary")
        ("plugin-uid", po::value<std::string>()->default_value(""), "Optional sub-plugin UID for multi-plugin bundles")
        ("format", po::value<std::string>()->default_value("clap"), "Plugin format")
        ("audio-shm", po::value<std::string>(), "Shared memory segment name for audio processing")
        ("audio-device", po::value<std::string>(), "Audio device backend (e.g. sdl3)")
        ("help,h", "Show help");

    po::variables_map vm;
    try {
        po::store(po::parse_command_line(argc, argv, desc), vm);
        po::notify(vm);
    } catch (const std::exception& e) {
        std::cerr << "Error parsing arguments: " << e.what() << "\n";
        return 1;
    }

    if (vm.count("help")) {
        std::cout << desc << "\n";
        return 0;
    }

    if (!vm.count("plugin-path")) {
        std::cerr << "Error: --plugin-path is required.\n";
        return 1;
    }

    const auto pluginPath = vm["plugin-path"].as<std::string>();
    const auto pluginUid = vm["plugin-uid"].as<std::string>();
    const auto format = vm["format"].as<std::string>();

    // --- Redirect stdout to stderr BEFORE any plugin code runs ---
    // Some plugins write to stdout during initialization. Since we use stdout
    // for length-prefixed protobuf IPC, any stray output would corrupt the stream.
    // Save the original stdout fd, then redirect stdout -> stderr.
    int savedStdoutFd = -1;
#ifdef _WIN32
    savedStdoutFd = _dup(1);      // Save original stdout
    _dup2(2, 1);                  // Redirect stdout -> stderr
#else
    savedStdoutFd = dup(STDOUT_FILENO);
    dup2(STDERR_FILENO, STDOUT_FILENO);
#endif

    // Set up logging via environment variables
    // (Must happen AFTER stdout redirect so stderr sink goes to real stderr)
    {
        // Build log filename from format + plugin name
        auto pluginFilename = boost::filesystem::path(pluginPath).stem().string();
        // Sanitize: replace characters that are problematic in filenames
        for (auto& c : pluginFilename) {
            if (c == ' ' || c == '/' || c == '\\' || c == ':') c = '_';
        }
        std::string logFileName = "rps-pluginhost." + format + "." + pluginFilename + ".log";
        rps::core::initLogging("PLUGINHOST", logFileName);

        // For crash diagnostics: flush every message when logging is enabled
        if (spdlog::default_logger()->level() != spdlog::level::off) {
            spdlog::default_logger()->flush_on(spdlog::level::debug);
        }
    }

    spdlog::info("=== rps-pluginhost [{}] starting ===", format);
    spdlog::info("  plugin-path: {}", pluginPath);

    // Pin GUI thread to E-cores (if hybrid CPU) to keep P-cores free for DSP
    {
        auto topo = rps::core::discoverTopology();
        if (topo.isHybrid) {
            if (rps::core::pinThreadToEfficiencyCores(topo)) {
                spdlog::info("GUI thread pinned to {} E-cores", topo.eCoreCount);
            } else {
                spdlog::warn("Failed to pin GUI thread to E-cores");
            }
        }
    }

    // Set up pipe-based IPC using saved stdout fd
    spdlog::info("Setting up pipe IPC...");
    auto connection = rps::ipc::StdioPipeConnection::fromStdio(savedStdoutFd);
    if (!connection) {
        spdlog::error("Failed to create pipe IPC connection");
        return 1;
    }
    spdlog::info("Pipe IPC connected");

    // Serialize all outbound IPC writes across main thread and guiIpcThread
    std::mutex ipcSendMutex;
    auto sendEvent = [&](const rps::host::HostEvent& evt) {
        std::lock_guard<std::mutex> lock(ipcSendMutex);
        connection->sendProto(evt);
    };

    // Initialize SDL3 — only audio subsystem if needed; VIDEO deferred to ShowGui
    const std::string audioDeviceBackend = vm.count("audio-device")
        ? vm["audio-device"].as<std::string>() : "";

    if (audioDeviceBackend == "sdl3") {
        spdlog::info("Initializing SDL3 audio subsystem...");
#ifdef __linux__
        // Audio driver preference: check RPS_AUDIO_DRIVER env var first,
        // then SDL_AUDIO_DRIVER (SDL's native env var), then default list.
        // SDL3 loads backends via dlopen at runtime from system libraries.
        const char* rpsDriver = std::getenv("RPS_AUDIO_DRIVER");
        const char* sdlDriver = std::getenv("SDL_AUDIO_DRIVER");
        if (rpsDriver && *rpsDriver) {
            SDL_SetHint(SDL_HINT_AUDIO_DRIVER, rpsDriver);
            spdlog::info("Audio driver from RPS_AUDIO_DRIVER: {}", rpsDriver);
        } else if (!sdlDriver || !*sdlDriver) {
            // No env override — use sensible defaults (JACK last due to PipeWire wiring issues)
            SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "pipewire,pulseaudio,alsa,jack");
        }
#endif
        if (!SDL_Init(SDL_INIT_AUDIO)) {
            spdlog::error("SDL_Init(AUDIO) failed: {}", SDL_GetError());
        } else {
            spdlog::info("SDL3 audio initialized (driver: {})",
                         SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "unknown");
        }
    }

    try {
        // Load the plugin headlessly (no GUI, no window)
        spdlog::info("Loading plugin (headless, uid='{}')...", pluginUid);
        host->loadPlugin(boost::filesystem::path(pluginPath), pluginUid);
        spdlog::info("Plugin loaded: '{}'", host->getPluginName());

        // === Audio processing setup (before PluginLoadedEvent so AudioReady reports live latency) ===
        std::unique_ptr<rps::audio::SharedAudioRing> audioRing;
        bool guiActivated = false;  // Track GUI-only activation to prevent double-activate
        std::atomic<bool> audioShutdown{false};
        std::atomic<bool> bypassActive{false};
        std::atomic<bool> deltaActive{false};
        std::thread audioThread;
        rps::gui::AudioBusLayout audioLayout{};
        std::unique_ptr<rps::audio::IAudioDevice> audioDevice;
        AudioDeviceContext deviceCtx;

        if (vm.count("audio-shm")) {
            const auto shmName = vm["audio-shm"].as<std::string>();
            spdlog::info("Opening audio shared memory: {}", shmName);

            try {
                audioRing = rps::audio::SharedAudioRing::open(shmName);
            } catch (const std::exception& e) {
                spdlog::error("Failed to open audio shared memory '{}': {}", shmName, e.what());
                audioRing.reset();
            }

            if (audioRing && host->supportsAudioProcessing()) {
                const auto& hdr = audioRing->header();
                auto layoutOpt = host->setupAudioProcessing(
                    hdr.sampleRate, hdr.blockSize, hdr.numChannels);

                if (layoutOpt) {
                    audioLayout = *layoutOpt;
                    const uint32_t initialLatency = host->getLatencySamples();
                    audioRing->publishLatency(initialLatency);
                    spdlog::info("Audio processing setup: {} in -> {} out (latency: {} samples)",
                                 audioLayout.numInputChannels, audioLayout.numOutputChannels,
                                 initialLatency);

                    const uint32_t inFloats = hdr.blockSize * audioLayout.numInputChannels;
                    const uint32_t outFloats = hdr.blockSize * audioLayout.numOutputChannels;

                    // ---- Real-time device mode ----
                    if (!audioDeviceBackend.empty()) {
                        audioDevice = rps::audio::createAudioDevice(audioDeviceBackend);
                        if (audioDevice) {
                            // Set up device context for the callback (playback ring only)
                            const uint32_t blockFloats = hdr.blockSize * audioLayout.numOutputChannels;
                            deviceCtx.blockSize = hdr.blockSize;
                            deviceCtx.outChannels = audioLayout.numOutputChannels;
                            deviceCtx.playbackRing.resize(
                                AudioDeviceContext::kPlaybackRingBlocks * blockFloats, 0.0f);

                            rps::audio::AudioDeviceConfig devConfig;
                            devConfig.sampleRate = hdr.sampleRate;
                            devConfig.blockSize = hdr.blockSize;
                            devConfig.numOutputChannels = audioLayout.numOutputChannels;

                            if (audioDevice->open(devConfig, audioDeviceCallback, &deviceCtx)) {
                                audioDevice->start();
                                spdlog::info("Audio device started: {} ({}Hz, bs={})",
                                             audioDevice->backendName(),
                                             audioDevice->actualSampleRate(),
                                             audioDevice->actualBlockSize());

                                // Start a worker thread with an 8MB stack — plugins like FabFilter
                                // need more than the default 1MB for heavy DSP (oversampling, lookahead).
                                auto workerArgs = std::make_unique<DeviceAudioWorkerArgs>(DeviceAudioWorkerArgs{
                                    audioRing.get(), host.get(), &audioShutdown,
                                    &bypassActive, &deltaActive, &deviceCtx,
                                    inFloats, outFloats, hdr.blockSize,
                                    audioLayout.numInputChannels, audioLayout.numOutputChannels,
                                    initialLatency
                                });

#ifdef _WIN32
                                auto winWorkerBody = [](LPVOID param) -> DWORD {
                                    std::unique_ptr<DeviceAudioWorkerArgs> ownedArgs(
                                        static_cast<DeviceAudioWorkerArgs*>(param));
                                    runDeviceAudioWorker(*ownedArgs);
                                    return 0;
                                };

                                constexpr SIZE_T kWorkerStackSize = 8 * 1024 * 1024; // 8MB
                                HANDLE hWorker = CreateThread(
                                    nullptr, kWorkerStackSize,
                                    static_cast<LPTHREAD_START_ROUTINE>(+winWorkerBody),
                                    workerArgs.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
                                if (hWorker) {
                                    workerArgs.release(); // Thread now owns workerArgs
                                    spdlog::info("Audio worker thread created with 8MB stack");
                                    audioThread = std::thread([hWorker]() {
                                        WaitForSingleObject(hWorker, INFINITE);
                                        CloseHandle(hWorker);
                                    });
                                } else {
                                    spdlog::error("Failed to create audio worker thread");
                                }
#else
                                pthread_attr_t attr;
                                pthread_attr_init(&attr);
                                constexpr size_t kWorkerStackSize = 8 * 1024 * 1024; // 8MB
                                pthread_attr_setstacksize(&attr, kWorkerStackSize);

                                pthread_t workerThread;
                                int pret = pthread_create(&workerThread, &attr,
                                    [](void* param) -> void* {
                                        std::unique_ptr<DeviceAudioWorkerArgs> ownedArgs(
                                            static_cast<DeviceAudioWorkerArgs*>(param));
                                        runDeviceAudioWorker(*ownedArgs);
                                        return nullptr;
                                    }, workerArgs.get());
                                pthread_attr_destroy(&attr);

                                if (pret == 0) {
                                    workerArgs.release(); // Thread now owns workerArgs
                                    spdlog::info("Audio worker thread created with 8MB stack");
                                    audioThread = std::thread([workerThread]() {
                                        pthread_join(workerThread, nullptr);
                                    });
                                } else {
                                    spdlog::error("Failed to create audio worker thread: {}", strerror(pret));
                                }
#endif
                            } else {
                                spdlog::error("Failed to open audio device: {}",
                                              audioDeviceBackend);
                                audioDevice.reset();
                            }
                        } else {
                            spdlog::error("Unknown audio device backend: {}",
                                          audioDeviceBackend);
                        }
                    }

                    // ---- Offline polling mode (no device, or device failed) ----
                    if (!audioDevice) {
                        // Capture latency before thread starts
                        uint32_t latSamples = initialLatency;
                        audioThread = std::thread([&audioRing, &host, &audioShutdown,
                                                   &bypassActive, &deltaActive,
                                                   inFloats, outFloats,
                                                   bs = hdr.blockSize,
                                                   inCh = audioLayout.numInputChannels,
                                                   outCh = audioLayout.numOutputChannels,
                                                   latSamples]() {
                            spdlog::info("Audio thread started (polling mode)");

#ifdef _WIN32
                            // AVRT for Pro Audio thread priority
                            DWORD taskIndex = 0;
                            HANDLE hTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
                            if (hTask) {
                                spdlog::info("Audio thread elevated to Pro Audio priority");
                            }
#endif

                            // Delay buffer for delta mode latency compensation
                            DelaySamples deltaDelay;
                            deltaDelay.resize(latSamples, inCh);

                            std::vector<float> inputBuf(inFloats);
                            std::vector<float> outputBuf(outFloats);
                            std::vector<float> dryCopy(inFloats);
                            std::vector<float> dryDelayed(inFloats);
                            std::vector<float> silenceBuf(inFloats, 0.0f);
                            bool processingOk = true;

                            while (!audioShutdown.load(std::memory_order_relaxed)) {
                                if (!processingOk) {
                                    // After a crash, drain input and output silence
                                    if (audioRing->waitForInput(std::chrono::milliseconds(10))) {
                                        if (audioRing->readInputBlock(inputBuf.data())) {
                                            std::fill(outputBuf.begin(), outputBuf.end(), 0.0f);
                                            while (!audioShutdown.load(std::memory_order_relaxed)) {
                                                if (audioRing->writeOutputBlock(outputBuf.data())) {
                                                    break;
                                                }
                                                std::this_thread::yield();
                                            }
                                        }
                                    }
                                    continue;
                                }
                                if (audioRing->waitForInput(std::chrono::milliseconds(10))) {
                                    if (audioRing->readInputBlock(inputBuf.data())) {
                                        bool bypass = bypassActive.load(std::memory_order_relaxed);
                                        bool delta = deltaActive.load(std::memory_order_relaxed);

                                        if (bypass || delta) {
                                            std::memcpy(dryCopy.data(), inputBuf.data(), inFloats * sizeof(float));
                                        }

                                        if (bypass) {
                                            // Send pre-allocated silence to plugin, output dry
                                            if (!processAudioBlockSafe(host.get(), silenceBuf.data(), outputBuf.data(),
                                                                       inCh, outCh, bs, "offline bypass process")) {
                                                processingOk = false;
                                            }
                                            for (uint32_t s = 0; s < bs; ++s) {
                                                for (uint32_t c = 0; c < outCh; ++c) {
                                                    outputBuf[s * outCh + c] = (c < inCh)
                                                        ? dryCopy[s * inCh + c] : 0.0f;
                                                }
                                            }
                                        } else {
                                            if (!processAudioBlockSafe(host.get(), inputBuf.data(), outputBuf.data(),
                                                                       inCh, outCh, bs, "offline process")) {
                                                processingOk = false;
                                                std::fill(outputBuf.begin(), outputBuf.end(), 0.0f);
                                            }

                                            if (delta && processingOk) {
                                                deltaDelay.process(dryCopy.data(), dryDelayed.data(), bs);
                                                for (uint32_t s = 0; s < bs; ++s) {
                                                    for (uint32_t c = 0; c < outCh; ++c) {
                                                        float dry = (c < inCh)
                                                            ? dryDelayed[s * inCh + c] : 0.0f;
                                                        outputBuf[s * outCh + c] -= dry;
                                                    }
                                                }
                                            }
                                        }

                                        // Spin-wait until output ring has space
                                        while (!audioShutdown.load(std::memory_order_relaxed)) {
                                            if (audioRing->writeOutputBlock(outputBuf.data())) {
                                                break;
                                            }
                                            std::this_thread::yield();
                                        }
                                    }
                                }
                            }

#ifdef _WIN32
                            if (hTask) {
                                AvRevertMmThreadCharacteristics(hTask);
                            }
#endif
                            spdlog::info("Audio thread exiting");
                        });
                    }
                } else {
                    spdlog::warn("Plugin does not support audio processing");
                }
            }
        }

        // Send PluginLoadedEvent (after audio setup so SHM latency is already published)
        rps::host::HostEvent loadedEvt;
        auto* loaded = loadedEvt.mutable_plugin_loaded();
        loaded->set_plugin_name(host->getPluginName());
        loaded->set_has_gui(true);
        sendEvent(loadedEvt);

        // Query and send full parameter list
        auto params = host->getParameters();
        if (params.parameters_size() > 0) {
            spdlog::info("Sending ParameterList ({} params)", params.parameters_size());
            rps::host::HostEvent paramEvt;
            *paramEvt.mutable_parameter_list() = std::move(params);
            sendEvent(paramEvt);
        }

        // Query and send preset list
        auto presets = host->getPresets();
        if (presets.presets_size() > 0) {
            spdlog::info("Sending PresetList ({} presets)", presets.presets_size());
            rps::host::HostEvent presetEvt;
            *presetEvt.mutable_preset_list() = std::move(presets);
            sendEvent(presetEvt);
        }

        // =================================================================
        // Headless IPC command loop — process stays alive here.
        // GUI is opened on demand via ShowGuiRequest.
        // =================================================================
        spdlog::info("Entering headless IPC command loop...");
        bool sessionRunning = true;

        while (sessionRunning) {
            rps::host::HostCommand cmd;
            bool gotCmd = connection->receiveProto(cmd, 200);

            // Check for async preset enrichment completion
            if (host->hasEnrichedPresets()) {
                auto enriched = host->getEnrichedPresets();
                spdlog::info("Sending enriched PresetList ({} presets)", enriched.presets_size());
                rps::host::HostEvent presetEvt;
                *presetEvt.mutable_preset_list() = std::move(enriched);
                connection->sendProto(presetEvt);
            }

            if (!gotCmd) continue;

            if (cmd.has_show_gui()) {
                spdlog::info("Received ShowGuiCommand — opening GUI window");

                // Initialize SDL VIDEO if not already done
                if (!SDL_WasInit(SDL_INIT_VIDEO)) {
#ifdef __linux__
                    // All audio plugin formats (CLAP, VST3) only support X11 window
                    // embedding on Linux — there is no Wayland GUI API in any standard.
                    // Force SDL to use the X11 video driver so we get a real X11 window
                    // that plugins can embed into. On Wayland, this uses XWayland.
                    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11");
                    spdlog::info("Forcing SDL video driver to X11 (plugin GUI requires X11)");
#endif
                    if (!SDL_Init(SDL_INIT_VIDEO)) {
                        spdlog::error("SDL_Init(VIDEO) failed: {}", SDL_GetError());
                        rps::host::HostEvent errEvt;
                        errEvt.mutable_gui_closed()->set_reason("sdl_init_failed");
                        connection->sendProto(errEvt);
                        continue;
                    }
                }

                try {
                    // Ensure the plugin is activated before opening the GUI.
                    // Some plugins (e.g., u-he Diva) require activate() before
                    // GUI controls respond to mouse interaction. If audio was already
                    // set up via --audio-shm, this is a no-op (already activated).
                    // Guard against double-activation on GUI reopen (CLAP requires
                    // deactivate() before re-activate(), violating this crashes plugins).
                    if (host->supportsAudioProcessing() && !audioRing && !guiActivated) {
                        spdlog::info("Activating plugin for GUI-only mode (no audio-shm)");
                        // Use sensible defaults — we won't actually process audio,
                        // but the plugin needs to be in an active state.
                        const uint32_t defaultSr = 48000;
                        const uint32_t defaultBs = 256;
                        const uint32_t defaultCh = 2;
                        auto layoutOpt = host->setupAudioProcessing(defaultSr, defaultBs, defaultCh);
                        if (layoutOpt) {
                            spdlog::info("Plugin activated for GUI (sr={}, bs={}, ch={})",
                                         defaultSr, defaultBs, defaultCh);
                            guiActivated = true;
                        } else {
                            spdlog::warn("Plugin activation for GUI failed — controls may be unresponsive");
                        }
                    }

                    auto result = host->open(boost::filesystem::path(pluginPath), pluginUid);
                    spdlog::info("GUI opened: '{}' ({}x{})", result.name, result.width, result.height);

                    // Send GuiOpenedEvent
                    rps::host::HostEvent openEvt;
                    auto* opened = openEvt.mutable_gui_opened();
                    opened->set_plugin_name(result.name);
                    opened->set_width(result.width);
                    opened->set_height(result.height);
                    connection->sendProto(openEvt);

                    // IPC listener thread for commands while GUI is open
                    std::atomic<bool> guiIpcDone{false};
                    std::thread guiIpcThread([&]() {
                        while (!guiIpcDone.load(std::memory_order_relaxed)) {
                            rps::host::HostCommand guiCmd;
                            if (!connection->receiveProto(guiCmd, 200)) continue;

                            if (guiCmd.has_close_gui()) {
                                spdlog::info("Received CloseGuiCommand via IPC");
                                host->requestClose();
                                break;
                            }
                            if (guiCmd.has_set_gui_always_on_top()) {
                                const bool onTop = guiCmd.set_gui_always_on_top().always_on_top();
                                spdlog::debug("Received SetGuiAlwaysOnTopCommand({}) via IPC", onTop);
                                host->setAlwaysOnTop(onTop);
                                continue;
                            }
                            if (guiCmd.has_close_session()) {
                                spdlog::info("Received CloseSessionCommand via IPC (during GUI)");
                                host->requestClose();
                                sessionRunning = false;
                                break;
                            }
                            if (guiCmd.has_get_state()) {
                                auto resp = host->saveState();
                                rps::host::HostEvent respEvt;
                                *respEvt.mutable_get_state_result() = std::move(resp);
                                sendEvent(respEvt);
                            }
                            if (guiCmd.has_set_state()) {
                                const auto& stateData = guiCmd.set_state().state_data();
                                auto resp = host->loadState(std::string(stateData));
                                const bool ok = resp.success();
                                rps::host::HostEvent respEvt;
                                *respEvt.mutable_set_state_result() = std::move(resp);
                                sendEvent(respEvt);
                                if (ok) {
                                    auto params = host->getParameters();
                                    rps::host::HostEvent paramEvt;
                                    *paramEvt.mutable_parameter_list() = std::move(params);
                                    sendEvent(paramEvt);
                                }
                            }
                            if (guiCmd.has_load_preset()) {
                                const auto& presetId = guiCmd.load_preset().preset_id();
                                auto resp = host->loadPreset(presetId);
                                const bool ok = resp.success();
                                rps::host::HostEvent respEvt;
                                *respEvt.mutable_load_preset_result() = std::move(resp);
                                sendEvent(respEvt);
                                if (ok) {
                                    auto params = host->getParameters();
                                    rps::host::HostEvent paramEvt;
                                    *paramEvt.mutable_parameter_list() = std::move(params);
                                    sendEvent(paramEvt);
                                }
                            }
                        }
                    });

                    // Wire toolbar callbacks
                    host->setToolbarCallbacks(rps::gui::ToolbarCallbacks{
                        .onBypassChanged = [&bypassActive](bool active) {
                            bypassActive.store(active, std::memory_order_relaxed);
                            spdlog::info("Toolbar: bypass {}", active ? "ON" : "OFF");
                        },
                        .onDeltaChanged = [&deltaActive](bool active) {
                            deltaActive.store(active, std::memory_order_relaxed);
                            spdlog::info("Toolbar: delta {}", active ? "ON" : "OFF");
                        }
                    });

                    // Parameter change callback
                    auto paramChangeCb = [&sendEvent](std::vector<rps::gui::ParameterValueUpdate> changes) {
                        rps::host::HostEvent paramEvt;
                        auto* updates = paramEvt.mutable_parameter_updates();
                        for (const auto& u : changes) {
                            auto* pu = updates->add_updates();
                            pu->set_param_id(u.paramId);
                            pu->set_value(u.value);
                            pu->set_display_text(u.displayText);
                        }
                        sendEvent(paramEvt);
                    };

                    std::string closeReason;
                    host->runEventLoop(
                        [&](const std::string& reason) { closeReason = reason; },
                        paramChangeCb
                    );

                    spdlog::info("GUI event loop exited (reason: {})", closeReason.empty() ? "user" : closeReason);

                    guiIpcDone.store(true, std::memory_order_relaxed);
                    if (guiIpcThread.joinable()) guiIpcThread.join();

                    // Tear down GUI resources (window + plugin GUI extension)
                    // but keep the plugin loaded for headless operation
                    host->destroyGui();

                    // Send GuiClosedEvent — but process stays alive
                    rps::host::HostEvent closedEvt;
                    closedEvt.mutable_gui_closed()->set_reason(
                        closeReason.empty() ? "user" : closeReason);
                    connection->sendProto(closedEvt);

                    spdlog::info("GUI closed, returning to headless command loop");

                } catch (const std::exception& e) {
                    spdlog::error("GUI open error: {}", e.what());
                    rps::host::HostEvent errEvt;
                    errEvt.mutable_gui_closed()->set_reason("crash");
                    connection->sendProto(errEvt);
                }
                continue;
            }

            // --- CloseSessionRequest: terminate the process ---
            if (cmd.has_close_session() || cmd.has_close_gui()) {
                spdlog::info("Received session close request via IPC");
                sessionRunning = false;
                break;
            }

            // --- State/preset commands (headless, no GUI needed) ---
            if (cmd.has_get_state()) {
                spdlog::info("Received GetStateCommand via IPC (headless)");
                auto resp = host->saveState();
                rps::host::HostEvent respEvt;
                *respEvt.mutable_get_state_result() = std::move(resp);
                connection->sendProto(respEvt);
                continue;
            }

            if (cmd.has_set_state()) {
                spdlog::info("Received SetStateCommand via IPC (headless)");
                const auto& stateData = cmd.set_state().state_data();
                auto resp = host->loadState(std::string(stateData));
                const bool ok = resp.success();
                rps::host::HostEvent respEvt;
                *respEvt.mutable_set_state_result() = std::move(resp);
                connection->sendProto(respEvt);
                if (ok) {
                    auto updatedParams = host->getParameters();
                    rps::host::HostEvent paramEvt;
                    *paramEvt.mutable_parameter_list() = std::move(updatedParams);
                    connection->sendProto(paramEvt);
                }
                continue;
            }

            if (cmd.has_load_preset()) {
                spdlog::info("Received LoadPresetCommand via IPC (headless)");
                const auto& presetId = cmd.load_preset().preset_id();
                auto resp = host->loadPreset(presetId);
                const bool ok = resp.success();
                rps::host::HostEvent respEvt;
                *respEvt.mutable_load_preset_result() = std::move(resp);
                connection->sendProto(respEvt);
                if (ok) {
                    auto updatedParams = host->getParameters();
                    rps::host::HostEvent paramEvt;
                    *paramEvt.mutable_parameter_list() = std::move(updatedParams);
                    connection->sendProto(paramEvt);
                }
                continue;
            }
        }

        // Shut down audio
        audioShutdown.store(true, std::memory_order_relaxed);
        if (audioDevice) {
            spdlog::info("Audio device stats: callbacks={}, consumed={}, underruns={}",
                         deviceCtx.callbackCount.load(std::memory_order_relaxed),
                         deviceCtx.blocksConsumed.load(std::memory_order_relaxed),
                         deviceCtx.underruns.load(std::memory_order_relaxed));
            audioDevice->stop();
            audioDevice->close();
            audioDevice.reset();
        }
        if (audioThread.joinable()) {
            audioThread.join();
        }
        if (host->supportsAudioProcessing()) {
            host->teardownAudioProcessing();
        }

        // Send final session closed event
        rps::host::HostEvent closedEvt;
        closedEvt.mutable_gui_closed()->set_reason("session_ended");
        connection->sendProto(closedEvt);

    } catch (const std::exception& e) {
        spdlog::error("Plugin GUI error: {}", e.what());

        // Send error event
        rps::host::HostEvent errEvt;
        errEvt.mutable_gui_closed()->set_reason("crash");
        connection->sendProto(errEvt);
    }

    spdlog::info("=== rps-pluginhost shutting down ===");
    SDL_Quit();
    return 0;
}

} // namespace rps::gui
