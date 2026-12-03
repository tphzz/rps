#pragma once

#include <rps/ipc/Connection.hpp>
#include <host.pb.h>
#include <rps/audio/SharedAudioRing.hpp>
#include <string>
#include <map>
#include <memory>
#include <mutex>
#include <future>
#include <functional>
#include <optional>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100)
#pragma warning(disable: 4244)
#endif
#include <boost/process/v1/child.hpp>
#include <boost/process/v1/pipe.hpp>
#include <boost/process/v1/io.hpp>
#include <boost/filesystem.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Forward declare gRPC types
namespace rps::v1 {
    class PluginEvent;
}
namespace grpc {
    template <class W> class ServerWriter;
}

namespace rps::server {

/// Audio configuration for openGui (empty if audio not requested).
struct AudioConfig {
    bool enabled = false;
    uint32_t sampleRate = 48000;
    uint32_t blockSize = 128;
    uint32_t numChannels = 2;
    std::string audioDevice;       ///< Audio device backend (e.g. "sdl3"), empty = offline
};

/// Manages active plugin GUI sessions. Each session is a child process
/// running a format-specific rps-pluginhost-* binary.
class GuiSessionManager {
public:
    explicit GuiSessionManager(const std::string& hostBinDir);

    /// Open a plugin's GUI in an isolated process.
    /// Blocks until the GUI is closed, streaming events to the gRPC writer.
    void openGui(const std::string& pluginPath, const std::string& format,
                 grpc::ServerWriter<rps::v1::PluginEvent>* writer,
                 const AudioConfig& audioConfig = {},
                 const std::string& pluginUid = "");

    /// Close a specific GUI window by plugin path (process stays alive).
    bool closeGui(const std::string& pluginPath, const std::string& pluginUid = "");

    /// Show the GUI for an existing headless session.
    bool showGui(const std::string& pluginPath, const std::string& pluginUid = "");

    /// Toggle OS always-on-top floating state for an open GUI window.
    bool setGuiAlwaysOnTop(const std::string& pluginPath, bool alwaysOnTop,
                           const std::string& pluginUid = "");

    /// Close the entire session (terminates the host process).
    bool closeSession(const std::string& pluginPath, const std::string& pluginUid = "");

    /// Close all open GUI sessions (for server shutdown).
    void closeAll();

    /// Get the complete state of a running plugin as an opaque binary blob.
    /// If outFormat is non-null, writes the session's plugin format (e.g. "vst3", "clap").
    rps::host::GetStateResult getState(const std::string& pluginPath,
                                       std::string* outFormat = nullptr,
                                       const std::string& pluginUid = "");

    /// Set (restore) plugin state from a previously saved blob.
    rps::host::SetStateResult setState(const std::string& pluginPath,
                                       const std::string& stateData,
                                       const std::string& pluginUid = "");

    /// Load a preset on a running plugin by its preset id.
    rps::host::LoadPresetResult loadPreset(const std::string& pluginPath,
                                           const std::string& presetId,
                                           const std::string& pluginUid = "");

    /// Get the audio ring for a session (for gRPC streaming proxy).
    /// Returns nullptr if no audio ring exists for this session.
    rps::audio::SharedAudioRing* getAudioRing(const std::string& pluginPath,
                                              const std::string& pluginUid = "");

    /// Callback invoked when a hosted plugin reports its active audio latency.
    using LatencyLearnedCallback = std::function<void(const std::string& pluginPath,
                                                      const std::string& pluginUid,
                                                      uint32_t latencySamples,
                                                      uint32_t sampleRate)>;
    void setLatencyLearnedCallback(LatencyLearnedCallback cb) {
        m_latencyLearnedCb = std::move(cb);
    }

private:
    struct Session {
        std::string pluginPath;
        std::string pluginUid;
        std::string format;   // Plugin format ("vst3", "clap", etc.)
        std::string shmName;  // Audio shared memory name (empty if no audio)
        std::unique_ptr<rps::audio::SharedAudioRing> audioRing;
        std::unique_ptr<rps::ipc::Connection> connection;
        std::unique_ptr<boost::process::v1::child> process;
        // Pipe endpoints — owned by session, referenced by StdioPipeConnection
        std::unique_ptr<boost::process::v1::opstream> cmdPipe;  // server writes commands
        std::unique_ptr<boost::process::v1::ipstream> evtPipe;  // server reads events

        // Response channels — set by callers, fulfilled by openGui relay loop
        std::mutex stateMutex;
        std::optional<std::promise<rps::host::GetStateResult>> pendingGetState;
        std::optional<std::promise<rps::host::SetStateResult>> pendingSetState;
        std::optional<std::promise<rps::host::LoadPresetResult>> pendingLoadPreset;
    };

    std::string m_hostBinDir;
    std::mutex m_mutex;
    std::map<std::string, std::unique_ptr<Session>> m_sessions;
    LatencyLearnedCallback m_latencyLearnedCb;

    static std::string makeSessionKey(const std::string& pluginPath, const std::string& pluginUid);
    std::map<std::string, std::unique_ptr<Session>>::iterator findSessionLocked(
        const std::string& pluginPath, const std::string& pluginUid);
    boost::filesystem::path resolveHostBinary(const std::string& format) const;
};

} // namespace rps::server
