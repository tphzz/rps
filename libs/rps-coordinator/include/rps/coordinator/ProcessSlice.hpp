#pragma once

#include <host.pb.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rps::coordinator {

// ---------------------------------------------------------------------------
// ProcessSlice — manages one rps-pluginhost child process
// ---------------------------------------------------------------------------

/// Represents a child process hosting a subgraph slice.
/// Manages process lifecycle, stderr diagnostics, and an optional bidirectional
/// protobuf control plane over stdin/stdout pipes (for per-node GUI, state,
/// preset, parameter, and live graph-swap commands).
class ProcessSlice {
public:
    /// Slice state
    enum class State : uint8_t {
        NotStarted,  ///< Not yet launched
        Running,     ///< Process is alive and processing audio
        Stopped,     ///< Gracefully stopped
        Crashed,     ///< Process exited unexpectedly
    };

    using EventCallback = std::function<void(const rps::host::HostEvent&)>;
    using UnexpectedExitCallback = std::function<void(const std::string& sliceId,
                                                      int exitCode,
                                                      const std::string& stderrSummary)>;

    ProcessSlice();
    ~ProcessSlice();

    // Non-copyable, movable
    ProcessSlice(const ProcessSlice&) = delete;
    ProcessSlice& operator=(const ProcessSlice&) = delete;
    ProcessSlice(ProcessSlice&& other) noexcept;
    ProcessSlice& operator=(ProcessSlice&& other) noexcept;

    /// Launch the child process with the given subgraph JSON.
    /// @param hostBinaryPath       Path to rps-pluginhost binary.
    /// @param subgraphJson         Serialized Graph JSON to pass via --graph-file.
    /// @param shmNames             Shared memory segment names for audio I/O fallback.
    /// @param enableControlPlane   If true, attaches stdin/stdout protobuf control pipe.
    /// @return true on success.
    bool launch(const std::string& hostBinaryPath,
                const std::string& subgraphJson,
                const std::vector<std::string>& shmNames,
                bool enableControlPlane = true);

    /// Check if the child process is currently running.
    bool isRunning() const;

    /// Get the OS process ID of the child process (0 if not running).
    int64_t pid() const;

    /// Get the current state.
    State state() const;

    /// Get the exit code (valid only after process has stopped).
    int exitCode() const;

    /// Register a callback fired once on an unexpected child process exit (never on terminate()).
    void setUnexpectedExitCallback(UnexpectedExitCallback cb);

    /// Gracefully terminate the child process (sends CloseSessionCommand over the
    /// control pipe when available before falling back to OS termination).
    void terminate();

    /// Wait for the child process to exit (with timeout in ms).
    /// Returns true if the process exited within the timeout.
    bool waitForExit(uint32_t timeoutMs = 5000);

    /// Get the slice ID (assigned by coordinator).
    const std::string& sliceId() const { return m_sliceId; }
    void setSliceId(const std::string& id) { m_sliceId = id; }

    /// Return recent stderr lines captured from the child process (for crash diagnostics).
    std::string recentStderrSummary() const;

    // -- Control plane (active when launched with enableControlPlane = true) --

    /// Send a fire-and-forget HostCommand to this slice.
    bool sendCommand(const rps::host::HostCommand& cmd);

    /// Send a HostCommand with a generated request_id and wait for the matching HostEvent.
    std::optional<rps::host::HostEvent> sendRequest(rps::host::HostCommand cmd,
                                                    uint32_t timeoutMs = 10000);

    /// Subscribe to streaming events (GUI opened/closed, params, presets) for a node ID.
    void subscribeNodeEvents(const std::string& nodeId, EventCallback cb);

    /// Remove any event subscription for a node ID.
    void unsubscribeNodeEvents(const std::string& nodeId);

private:
    void stopControlAndStderr();
    void cleanup();

    struct Impl;  // PIMPL — hides boost::process::v1::child & pipes
    std::unique_ptr<Impl> m_impl;

    std::string m_sliceId;
    std::string m_graphFilePath;
    std::vector<std::string> m_shmNames;
};

} // namespace rps::coordinator
