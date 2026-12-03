#pragma once

#include <rps/gui/IPluginGuiHost.hpp>
#include <rps/gui/SdlWindow.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

// Forward declarations
struct clap_plugin;
struct clap_plugin_entry;
struct clap_plugin_gui;
struct clap_plugin_params;
struct clap_plugin_state;
struct clap_plugin_preset_load;
struct clap_plugin_audio_ports;
struct clap_plugin_latency;
struct clap_host;

namespace rps::scanner {

/// CLAP-specific implementation of IPluginGuiHost.
/// Loads a CLAP plugin, creates an SDL3 window, and embeds the plugin's native GUI.
class ClapGuiHost : public rps::gui::IPluginGuiHost {
public:
    ClapGuiHost();
    ~ClapGuiHost() override;

    ClapGuiHost(const ClapGuiHost&) = delete;
    ClapGuiHost& operator=(const ClapGuiHost&) = delete;
    ClapGuiHost(ClapGuiHost&&) = delete;
    ClapGuiHost& operator=(ClapGuiHost&&) = delete;

    OpenResult open(const boost::filesystem::path& pluginPath,
                    const std::string& pluginUid = "") override;
    void loadPlugin(const boost::filesystem::path& pluginPath,
                    const std::string& pluginUid = "") override;
    void runEventLoop(
        std::function<void(const std::string& reason)> closedCb,
        std::function<void(std::vector<rps::gui::ParameterValueUpdate>)> paramChangeCb = nullptr) override;
    void requestClose() override;
    void setAlwaysOnTop(bool onTop) override { m_window.setAlwaysOnTop(onTop); }
    bool postMainThreadTask(std::function<void()> task) override {
        return m_window.postMainThreadTask(std::move(task));
    }
    void destroyGui() override;
    std::string getPluginName() const override { return m_pluginName; }
    rps::v1::ParameterList getParameters() override;
    std::vector<rps::gui::ParameterValueUpdate> pollParameterChanges() override;
    rps::host::GetStateResult saveState() override;
    rps::host::SetStateResult loadState(const std::string& stateData) override;
    rps::v1::PresetList getPresets() override;
    rps::host::LoadPresetResult loadPreset(const std::string& presetId) override;

    // Audio processing overrides
    bool supportsAudioProcessing() const override { return true; }
    std::optional<rps::gui::AudioBusLayout> setupAudioProcessing(
        uint32_t sampleRate, uint32_t blockSize, uint32_t numChannels) override;
    bool processAudioBlock(
        const float* input, float* output,
        uint32_t numInputChannels, uint32_t numOutputChannels, uint32_t numSamples,
        const std::vector<rps::gui::AutomationEvent>& automation = {}) override;
    uint32_t getLatencySamples() const override;
    bool consumeLatencyChanged() override;
    void teardownAudioProcessing() override;
    void setToolbarCallbacks(const rps::gui::ToolbarCallbacks& cb) override {
        m_window.setToolbarCallbacks(cb);
    }
    void setBypassState(bool bypassed) override {
        m_window.setBypassState(bypassed);
    }
    void setDeltaState(bool delta) override {
        m_window.setDeltaState(delta);
    }

    /// Called by the hostGuiRequestResize callback when the plugin requests a resize.
    void onPluginRequestResize(uint32_t width, uint32_t height);

    /// Called by clap_host_latency.changed() when the plugin changes latency at runtime.
    void onLatencyChanged();

private:
    struct HostState;
    struct HostCallbacks;

    // Per-instance CLAP host state (declared first so it outlives m_plugin)
    std::unique_ptr<HostState> m_hostState;

    // CLAP plugin state
    void* m_libHandle = nullptr;
    const clap_plugin_entry* m_entry = nullptr;
    const clap_plugin* m_plugin = nullptr;
    const clap_plugin_gui* m_gui = nullptr;
    const clap_plugin_params* m_params = nullptr;
    const clap_plugin_state* m_state = nullptr;

    // SDL Window
    rps::gui::SdlWindow m_window;

    // Host callbacks storage
    std::string m_pluginName;
    bool m_guiCreated = false;
    bool m_guiWasDestroyed = false;
    bool m_canResize = false;

    // Parameter polling state — cached values for change detection
    struct CachedParam {
        std::string id;
        double lastValue = 0.0;
    };
    std::vector<CachedParam> m_cachedParams;
    std::mutex m_paramMutex;

    // Preset discovery
    const clap_plugin_preset_load* m_presetLoad = nullptr;
    rps::v1::PresetList m_presets;

    // CLAP-specific data for preset loading (location + locationKind not in proto)
    struct ClapPresetLoadData {
        std::string location;
        uint32_t locationKind = 0;
    };
    std::vector<ClapPresetLoadData> m_presetLoadData;  // parallel to m_presets.presets()

    void cleanup();
    void discoverPresets();  // Crawl CLAP preset discovery factory
    bool activatePlugin();   // Activate plugin (idempotent, no-op if already active)
    void deactivatePlugin(); // Deactivate plugin (safe if not active)

    // Audio processing state
    const clap_plugin_audio_ports* m_audioPorts = nullptr;
    const clap_plugin_latency* m_latencyExt = nullptr;
    bool m_audioActive = false;
    std::atomic<bool> m_processingStarted{false};  // start_processing() must be called from audio thread
    uint32_t m_activateSampleRate = 48000;  // Stored for re-activation after deactivate
    uint32_t m_activateBlockSize = 256;
    uint32_t m_audioInputChannels = 0;
    uint32_t m_audioOutputChannels = 0;
    uint32_t m_audioBlockSize = 0;
    std::vector<std::vector<float>> m_inputChannelBuffers;
    std::vector<std::vector<float>> m_outputChannelBuffers;
    std::vector<float*> m_inputPtrs;
    std::vector<float*> m_outputPtrs;

    // Multi-port support (e.g., sidechain)
    uint32_t m_numInputPorts = 1;
    uint32_t m_numOutputPorts = 1;
    std::vector<std::vector<std::vector<float>>> m_extraInputBuses;   // [port][channel][sample]
    std::vector<std::vector<float*>> m_extraInputBusPtrs;              // [port][channel]
    std::vector<std::vector<std::vector<float>>> m_extraOutputBuses;
    std::vector<std::vector<float*>> m_extraOutputBusPtrs;
};

} // namespace rps::scanner
