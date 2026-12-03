#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <rps/scanner/ClapScanner.hpp>
#include <iostream>
#include <fstream>
#include <stdexcept>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <vector>
#include <rps/core/clap/include/clap/clap.h>
#include <rps/core/clap/include/clap/ext/params.h>
#include <rps/core/clap/include/clap/ext/audio-ports.h>
#include <rps/core/clap/include/clap/ext/latency.h>

extern bool g_verbose;

namespace rps::scanner {

// ---------------------------------------------------------------------------
// PE / ELF architecture check — detect arch mismatch before LoadLibrary/dlopen
// ---------------------------------------------------------------------------
namespace {
#ifdef _WIN32
void checkBinaryArchitecture(const boost::filesystem::path& binaryPath) {
    std::ifstream f(binaryPath.string(), std::ios::binary);
    if (!f) return;

    char dosHeader[64];
    f.read(dosHeader, sizeof(dosHeader));
    if (!f || dosHeader[0] != 'M' || dosHeader[1] != 'Z') return;

    uint32_t peOffset = *reinterpret_cast<uint32_t*>(&dosHeader[0x3C]);
    f.seekg(peOffset);

    char peSig[4];
    f.read(peSig, 4);
    if (!f || peSig[0] != 'P' || peSig[1] != 'E' || peSig[2] != 0 || peSig[3] != 0) return;

    uint16_t machine = 0;
    f.read(reinterpret_cast<char*>(&machine), 2);
    if (!f) return;

#if defined(_M_ARM64) || defined(__aarch64__)
    constexpr uint16_t expectedMachine = 0xAA64;
    constexpr const char* expectedArch = "ARM64";
#elif defined(_M_X64) || defined(__x86_64__)
    constexpr uint16_t expectedMachine = 0x8664;
    constexpr const char* expectedArch = "x86_64";
#elif defined(_M_IX86) || defined(__i386__)
    constexpr uint16_t expectedMachine = 0x014C;
    constexpr const char* expectedArch = "x86";
#else
    return;
#endif

    if (machine != expectedMachine) {
        std::string binaryArch = "unknown";
        if (machine == 0x014C) binaryArch = "x86";
        else if (machine == 0x8664) binaryArch = "x86_64";
        else if (machine == 0xAA64) binaryArch = "ARM64";
        throw std::runtime_error(
            "Architecture mismatch: binary is " + binaryArch
            + " but scanner is " + expectedArch
            + ": " + binaryPath.string());
    }
}
#else
void checkBinaryArchitecture(const boost::filesystem::path& binaryPath) {
    std::ifstream f(binaryPath.string(), std::ios::binary);
    if (!f) return;

    char elfHeader[20];
    f.read(elfHeader, sizeof(elfHeader));
    if (!f || elfHeader[0] != 0x7F || elfHeader[1] != 'E' || elfHeader[2] != 'L' || elfHeader[3] != 'F')
        return;

    uint16_t eMachine = *reinterpret_cast<uint16_t*>(&elfHeader[18]);
    std::string binaryArch;
    if (eMachine == 0x3E)       binaryArch = "x86_64";
    else if (eMachine == 0xB7)  binaryArch = "aarch64";
    else if (eMachine == 0x03)  binaryArch = "x86";
    else return;

#if defined(__x86_64__)
    const char* hostArch = "x86_64";
#elif defined(__aarch64__)
    const char* hostArch = "aarch64";
#elif defined(__i386__)
    const char* hostArch = "x86";
#else
    return;
#endif

    if (binaryArch != hostArch) {
        throw std::runtime_error(
            "Architecture mismatch: binary is " + binaryArch
            + " but scanner is " + hostArch
            + ": " + binaryPath.string());
    }
}
#endif

// Resolves a .clap path to the actual loadable binary.
// If given a bundle directory (.clap/), navigates into Contents/{arch}/ to find the binary.
// If given a plain file, returns it unchanged.
boost::filesystem::path resolveBinaryPath(const boost::filesystem::path& clapPath) {
    namespace fs = boost::filesystem;

    if (fs::is_regular_file(clapPath)) {
        return clapPath; // Already a loadable file
    }

    if (!fs::is_directory(clapPath)) {
        throw std::runtime_error("CLAP path is neither a file nor a directory: " + clapPath.string());
    }

    fs::path contentsPath = clapPath / "Contents";
    if (!fs::exists(contentsPath) || !fs::is_directory(contentsPath)) {
        throw std::runtime_error("CLAP bundle missing 'Contents' directory: " + clapPath.string());
    }

    // Architecture subdirectory candidates in priority order
#if defined(_WIN32)
    const std::vector<std::string> archDirs = {"x86_64-win", "x86-win"};
#elif defined(__APPLE__)
    const std::vector<std::string> archDirs = {"MacOS"};
#else
    const std::vector<std::string> archDirs = {"x86_64-linux", "aarch64-linux", "i686-linux"};
#endif

    for (const auto& arch : archDirs) {
        fs::path archPath = contentsPath / arch;
        if (!fs::exists(archPath) || !fs::is_directory(archPath)) continue;

        // Look for the actual CLAP binary
#if defined(_WIN32)
        const std::vector<std::string> validExts = {".clap", ".dll"};
#elif defined(__APPLE__)
        const std::vector<std::string> validExts = {""};  // macOS Mach-O has no extension
#else
        const std::vector<std::string> validExts = {".clap", ".so"};
#endif
        for (const auto& entry : fs::directory_iterator(archPath)) {
            if (!fs::is_regular_file(entry.path())) continue;
            auto ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            for (const auto& valid : validExts) {
                if (ext == valid) return entry.path();
            }
        }
    }

    throw std::runtime_error("SKIP: CLAP bundle contains no loadable binary for this platform: " + clapPath.string());
}

// ---------------------------------------------------------------------------
// Minimal CLAP host — just enough to instantiate plugins for metadata extraction
// ---------------------------------------------------------------------------
const void* hostGetExtension(const clap_host*, const char*) { return nullptr; }
void hostRequestRestart(const clap_host*) {}
void hostRequestProcess(const clap_host*) {}
void hostRequestCallback(const clap_host*) {}

clap_host_t makeScannerHost() {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION;
    host.name = "rps-pluginscanner";
    host.vendor = "rps";
    host.url = "";
    host.version = "1.0.0";
    host.get_extension = hostGetExtension;
    host.request_restart = hostRequestRestart;
    host.request_process = hostRequestProcess;
    host.request_callback = hostRequestCallback;
    host.host_data = nullptr;
    return host;
}

// RAII wrapper for library handle cleanup
struct LibHandle {
#ifdef _WIN32
    HMODULE h = nullptr;
    void unload() { if (h) { FreeLibrary(h); h = nullptr; } }
#else
    void* h = nullptr;
    void unload() { if (h) { dlclose(h); h = nullptr; } }
#endif
    void release() { h = nullptr; } // Prevent cleanup on destruction
    ~LibHandle() { unload(); }
};

} // anonymous namespace

bool ClapScanner::canHandle(const boost::filesystem::path& pluginPath) const {
    auto ext = pluginPath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".clap";
}

rps::ipc::ScanResult ClapScanner::scan(const boost::filesystem::path& pluginPath, ProgressCallback progressCb) {
    return scanInternal(pluginPath, progressCb, false, 48000, "");
}

int32_t ClapScanner::probeLatency(const boost::filesystem::path& pluginPath,
                                  uint32_t sampleRate,
                                  const ProgressCallback& progressCb,
                                  const std::string& pluginUid,
                                  std::string* outPluginName) {
    auto res = scanInternal(pluginPath, progressCb, true, sampleRate > 0 ? sampleRate : 48000, pluginUid);
    if (outPluginName && !res.name.empty()) {
        *outPluginName = res.name;
    }
    return res.latencySamples;
}

rps::ipc::ScanResult ClapScanner::scanInternal(const boost::filesystem::path& pluginPath,
                                               const ProgressCallback& progressCb,
                                               bool probeLatencyOnly,
                                               uint32_t sampleRate,
                                               const std::string& targetUid) {
    auto logStage = [&](const std::string& stage) {
        if (g_verbose) {
            std::cerr << "[clap] " << pluginPath.filename().string() << ": " << stage << '\n';
        }
    };

    // Architecture check — detect x86/x64/ARM64 mismatch before loading
    progressCb(5, "Resolving CLAP binary...");
    logStage("Resolving binary path...");
    boost::filesystem::path binaryPath = resolveBinaryPath(pluginPath);
    logStage("Resolved to: " + binaryPath.string());

    progressCb(8, "Checking binary architecture...");
    logStage("Checking binary architecture...");
    checkBinaryArchitecture(binaryPath);
    logStage("Architecture OK.");

    progressCb(10, "Loading CLAP binary...");
    logStage("Calling LoadLibrary/dlopen...");

    LibHandle lib;
#ifdef _WIN32
    lib.h = LoadLibraryW(binaryPath.c_str());
    if (!lib.h) {
        DWORD err = GetLastError();
        throw std::runtime_error("Failed to load CLAP DLL: " + binaryPath.string()
                                 + " (Win32 error: " + std::to_string(err) + ")");
    }
    logStage("LoadLibrary succeeded.");

    void* procAddress = reinterpret_cast<void*>(GetProcAddress(lib.h, "clap_entry"));
    if (!procAddress) {
        throw std::runtime_error("Library does not export 'clap_entry'. Not a valid CLAP plugin.");
    }
    const clap_plugin_entry* entry = reinterpret_cast<const clap_plugin_entry*>(procAddress);
#else
    lib.h = dlopen(binaryPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib.h) {
        const char* errPtr = dlerror();
        std::string errStr = errPtr ? errPtr : "Unknown error";
        if (errStr.find("missing compatible architecture") != std::string::npos ||
            errStr.find("wrong architecture") != std::string::npos) {
            throw std::runtime_error("SKIP: Architecture mismatch: " + errStr);
        }
        throw std::runtime_error("Failed to load CLAP library: " + errStr);
    }
    logStage("dlopen succeeded.");

    void* symAddress = dlsym(lib.h, "clap_entry");
    if (!symAddress) {
        throw std::runtime_error("Library does not export 'clap_entry'. Not a valid CLAP plugin.");
    }
    const clap_plugin_entry* entry = reinterpret_cast<const clap_plugin_entry*>(symAddress);
#endif

    if (!entry) {
        throw std::runtime_error("clap_entry returned null.");
    }

    // Verify CLAP version compatibility
    if (!clap_version_is_compatible(entry->clap_version)) {
        throw std::runtime_error("Incompatible CLAP version: "
            + std::to_string(entry->clap_version.major) + "."
            + std::to_string(entry->clap_version.minor) + "."
            + std::to_string(entry->clap_version.revision));
    }
    logStage("CLAP version " + std::to_string(entry->clap_version.major) + "."
             + std::to_string(entry->clap_version.minor) + "."
             + std::to_string(entry->clap_version.revision) + " — compatible.");

    progressCb(20, "Initializing CLAP entry point...");
    logStage("Calling entry->init()...");
    if (!entry->init(pluginPath.string().c_str())) {
        throw std::runtime_error("Failed to initialize CLAP plugin entry.");
    }
    logStage("entry->init() succeeded.");

    progressCb(30, "Querying plugin factory...");
    logStage("Querying plugin factory...");
    const void* factoryPtr = entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    if (!factoryPtr) {
        throw std::runtime_error("CLAP library does not provide a plugin factory.");
    }

    const clap_plugin_factory* factory = static_cast<const clap_plugin_factory*>(factoryPtr);
    uint32_t numPlugins = factory->get_plugin_count(factory);
    logStage("Factory reports " + std::to_string(numPlugins) + " plugin(s).");

    if (numPlugins == 0) {
        throw std::runtime_error("SKIP: CLAP factory contains no plugins.");
    }

    auto joinFeatures = [](const char* const* features) -> std::string {
        if (!features) return "";
        std::string categories;
        for (int f = 0; features[f] != nullptr; ++f) {
            if (f > 0) categories += ", ";
            categories += features[f];
        }
        return categories;
    };

    // Select target plugin descriptor (matching targetUid when probing, else index 0)
    const clap_plugin_descriptor* desc = nullptr;
    if (!targetUid.empty()) {
        for (uint32_t idx = 0; idx < numPlugins; ++idx) {
            const clap_plugin_descriptor* candidate = factory->get_plugin_descriptor(factory, idx);
            if (candidate && candidate->id && targetUid == candidate->id) {
                desc = candidate;
                break;
            }
        }
        if (!desc) {
            lib.release();
            throw std::runtime_error("SKIP: CLAP factory does not contain plugin UID: " + targetUid);
        }
    } else {
        desc = factory->get_plugin_descriptor(factory, 0);
        if (!desc) {
            throw std::runtime_error("CLAP factory returned null descriptor for index 0.");
        }
    }

    progressCb(40, "Extracting descriptor metadata...");
    logStage("Descriptor: name=\"" + std::string(desc->name ? desc->name : "") + "\""
             + " vendor=\"" + std::string(desc->vendor ? desc->vendor : "") + "\""
             + " id=\"" + std::string(desc->id ? desc->id : "") + "\"");

    rps::ipc::ScanResult result;
    result.name = desc->name ? desc->name : "Unknown CLAP";
    result.vendor = desc->vendor ? desc->vendor : "Unknown Vendor";
    result.version = desc->version ? desc->version : "1.0.0";
    result.uid = desc->id ? desc->id : "";
    result.description = desc->description ? desc->description : "";
    result.url = desc->url ? desc->url : "";
    result.format = "clap";
    result.scanMethod = "clap-factory";
    result.category = joinFeatures(desc->features);
    if (!result.category.empty()) {
        logStage("Features: " + result.category);
    }

    // For normal scans, capture ALL descriptors in multi-plugin CLAP bundles into extraData -> clap_plugins
    if (!probeLatencyOnly) {
        uint32_t captured = 0;
        for (uint32_t idx = 0; idx < numPlugins; ++idx) {
            const clap_plugin_descriptor* d = factory->get_plugin_descriptor(factory, idx);
            if (!d) continue;
            const std::string prefix = "clap_p" + std::to_string(captured) + "_";
            result.extraData[prefix + "name"] = d->name ? d->name : "Unknown CLAP";
            result.extraData[prefix + "uid"] = d->id ? d->id : "";
            result.extraData[prefix + "vendor"] = d->vendor ? d->vendor : "Unknown Vendor";
            result.extraData[prefix + "version"] = d->version ? d->version : "1.0.0";
            result.extraData[prefix + "description"] = d->description ? d->description : "";
            result.extraData[prefix + "url"] = d->url ? d->url : "";
            result.extraData[prefix + "category"] = joinFeatures(d->features);
            ++captured;
        }
        result.extraData["clap_plugin_count"] = std::to_string(captured);
    }

    // Instantiate plugin with minimal host to extract params and audio ports
    progressCb(50, "Instantiating plugin for metadata...");
    logStage("Creating plugin instance...");

    auto host = makeScannerHost();
    const clap_plugin* plugin = factory->create_plugin(factory, &host, desc->id);

    if (plugin) {
        logStage("Plugin instance created. Calling plugin->init()...");
        if (plugin->init(plugin)) {
            logStage("plugin->init() succeeded.");

            // --- Extract audio ports ---
            progressCb(60, "Querying audio ports...");
            auto* audioPorts = static_cast<const clap_plugin_audio_ports_t*>(
                plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS));

            if (audioPorts) {
                uint32_t numInputPorts = audioPorts->count(plugin, true);
                uint32_t numOutputPorts = audioPorts->count(plugin, false);
                uint32_t totalInputChannels = 0;
                uint32_t totalOutputChannels = 0;

                for (uint32_t i = 0; i < numInputPorts; ++i) {
                    clap_audio_port_info_t info{};
                    if (audioPorts->get(plugin, i, true, &info)) {
                        totalInputChannels += info.channel_count;
                        logStage("  Input port " + std::to_string(i) + ": \""
                                 + info.name + "\" (" + std::to_string(info.channel_count) + " ch)");
                    }
                }
                for (uint32_t i = 0; i < numOutputPorts; ++i) {
                    clap_audio_port_info_t info{};
                    if (audioPorts->get(plugin, i, false, &info)) {
                        totalOutputChannels += info.channel_count;
                        logStage("  Output port " + std::to_string(i) + ": \""
                                 + info.name + "\" (" + std::to_string(info.channel_count) + " ch)");
                    }
                }
                result.numInputs = totalInputChannels;
                result.numOutputs = totalOutputChannels;
                if (!probeLatencyOnly) {
                    result.extraData["clap_p0_num_inputs"] = std::to_string(totalInputChannels);
                    result.extraData["clap_p0_num_outputs"] = std::to_string(totalOutputChannels);
                }
                logStage("Audio I/O: " + std::to_string(totalInputChannels) + " in, "
                         + std::to_string(totalOutputChannels) + " out.");
            } else {
                logStage("Plugin does not implement clap.audio-ports extension.");
            }

            if (probeLatencyOnly) {
                progressCb(75, "Activating CLAP plugin for latency probe...");
                constexpr uint32_t kProbeBlockSize = 512;
                if (!plugin->activate(plugin, static_cast<double>(sampleRate), 32, kProbeBlockSize)) {
                    lib.release();
                    throw std::runtime_error("SKIP: CLAP plugin->activate() failed during latency probe");
                }

                // Run one silent process block if start_processing succeeds so lazy latency plugins update
                if (plugin->start_processing(plugin)) {
                    uint32_t numInPorts = audioPorts ? audioPorts->count(plugin, true) : 0;
                    uint32_t numOutPorts = audioPorts ? audioPorts->count(plugin, false) : 0;

                    std::vector<std::vector<std::vector<float>>> inBufs(numInPorts);
                    std::vector<std::vector<float*>> inPtrs(numInPorts);
                    std::vector<clap_audio_buffer_t> clapIn(numInPorts);
                    for (uint32_t p = 0; p < numInPorts; ++p) {
                        clap_audio_port_info_t pi{};
                        uint32_t ch = (audioPorts && audioPorts->get(plugin, p, true, &pi) && pi.channel_count > 0)
                            ? pi.channel_count : 2;
                        inBufs[p].assign(ch, std::vector<float>(kProbeBlockSize, 0.0f));
                        inPtrs[p].resize(ch);
                        for (uint32_t c = 0; c < ch; ++c) inPtrs[p][c] = inBufs[p][c].data();
                        clapIn[p] = {};
                        clapIn[p].data32 = inPtrs[p].data();
                        clapIn[p].channel_count = ch;
                    }

                    std::vector<std::vector<std::vector<float>>> outBufs(numOutPorts);
                    std::vector<std::vector<float*>> outPtrs(numOutPorts);
                    std::vector<clap_audio_buffer_t> clapOut(numOutPorts);
                    for (uint32_t p = 0; p < numOutPorts; ++p) {
                        clap_audio_port_info_t pi{};
                        uint32_t ch = (audioPorts && audioPorts->get(plugin, p, false, &pi) && pi.channel_count > 0)
                            ? pi.channel_count : 2;
                        outBufs[p].assign(ch, std::vector<float>(kProbeBlockSize, 0.0f));
                        outPtrs[p].resize(ch);
                        for (uint32_t c = 0; c < ch; ++c) outPtrs[p][c] = outBufs[p][c].data();
                        clapOut[p] = {};
                        clapOut[p].data32 = outPtrs[p].data();
                        clapOut[p].channel_count = ch;
                    }

                    clap_input_events_t inEvents{};
                    inEvents.size = [](const clap_input_events_t*) -> uint32_t { return 0; };
                    inEvents.get = [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; };
                    clap_output_events_t outEvents{};
                    outEvents.try_push = [](const clap_output_events_t*, const clap_event_header_t*) -> bool { return true; };

                    clap_process_t proc{};
                    proc.steady_time = -1;
                    proc.frames_count = kProbeBlockSize;
                    proc.audio_inputs = numInPorts > 0 ? clapIn.data() : nullptr;
                    proc.audio_outputs = numOutPorts > 0 ? clapOut.data() : nullptr;
                    proc.audio_inputs_count = numInPorts;
                    proc.audio_outputs_count = numOutPorts;
                    proc.in_events = &inEvents;
                    proc.out_events = &outEvents;

                    plugin->process(plugin, &proc);
                }

                auto* latencyExt = static_cast<const clap_plugin_latency_t*>(
                    plugin->get_extension(plugin, CLAP_EXT_LATENCY));
                const uint32_t lat = latencyExt ? latencyExt->get(plugin) : 0;
                result.latencySamples = static_cast<int32_t>(lat);
                result.latencySampleRate = sampleRate;
                logStage("Probed CLAP latency: " + std::to_string(lat) + " samples @ " + std::to_string(sampleRate) + "Hz");
                lib.release();
                progressCb(100, "Done.");
                return result;
            }

            // --- Extract parameters ---
            progressCb(70, "Querying parameters...");
            auto* params = static_cast<const clap_plugin_params_t*>(
                plugin->get_extension(plugin, CLAP_EXT_PARAMS));

            if (params) {
                uint32_t numParams = params->count(plugin);
                logStage("Plugin reports " + std::to_string(numParams) + " parameter(s).");

                for (uint32_t i = 0; i < numParams; ++i) {
                    clap_param_info_t pinfo{};
                    if (params->get_info(plugin, i, &pinfo)) {
                        // Sanitize non-finite values (NaN, Inf) — boost::json rejects them
                        double defVal = pinfo.default_value;
                        if (!std::isfinite(defVal)) defVal = 0.0;
                        result.parameters.push_back({
                            static_cast<uint32_t>(pinfo.id),
                            pinfo.name,
                            defVal
                        });
                    }
                }
                logStage("Extracted " + std::to_string(result.parameters.size()) + " parameter(s).");
            } else {
                logStage("Plugin does not implement clap.params extension.");
            }

        } else {
            logStage("plugin->init() returned false — skipping param/port extraction.");
        }
    } else {
        logStage("create_plugin returned null — skipping param/port extraction.");
    }

    progressCb(90, "Metadata extraction complete.");
    logStage("Metadata extraction complete — returning result before cleanup.");

    // IMPORTANT: Skip plugin->destroy(), entry->deinit(), and FreeLibrary.
    // Some CLAP plugins (e.g. The Usual Suspects synths) hang for minutes
    // during cleanup due to internal thread joins or resource teardown.
    // Since the scanner process exits immediately after returning, the OS
    // reclaims all resources. Skipping cleanup prevents hanging.
    lib.release(); // Prevent RAII FreeLibrary

    progressCb(100, "Done.");
    logStage("Scan complete.");
    return result;
}

} // namespace rps::scanner
