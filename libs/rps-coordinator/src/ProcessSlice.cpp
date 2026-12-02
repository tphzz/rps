#include <rps/coordinator/ProcessSlice.hpp>
#include <rps/ipc/StdioPipeConnection.hpp>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100)
#pragma warning(disable: 4244)
#pragma warning(disable: 4245)
#endif
#include <boost/process/v1/child.hpp>
#include <boost/process/v1/args.hpp>
#include <boost/process/v1/io.hpp>
#include <boost/process/v1/pipe.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/filesystem.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifndef _WIN32
#include <csignal>
#endif

namespace bp = boost::process::v1;
namespace bfs = boost::filesystem;

namespace rps::coordinator {

namespace {
constexpr size_t kMaxStderrLines = 30;
} // namespace

// ---------------------------------------------------------------------------
// PIMPL
// ---------------------------------------------------------------------------

struct ProcessSlice::Impl {
    std::unique_ptr<bp::child> child;

    // Stderr drainer
    std::unique_ptr<bp::ipstream> errPipe;
    std::thread errThread;
    mutable std::mutex errMutex;
    std::deque<std::string> recentStderr;

    // Bidirectional protobuf control plane (stdin -> child, stdout -> parent)
    std::unique_ptr<bp::opstream> cmdPipe;
    std::unique_ptr<bp::ipstream> evtPipe;
    std::unique_ptr<rps::ipc::StdioPipeConnection> controlConn;
    std::mutex cmdMutex;
    std::atomic<bool> stopEvents{false};
    std::atomic<bool> childExited{false};
    std::thread evtThread;

    std::atomic<uint64_t> nextRequestId{1};
    std::mutex dispatchMutex;
    std::unordered_map<uint64_t, std::promise<std::optional<rps::host::HostEvent>>> pendingRequests;
    std::unordered_map<std::string, EventCallback> nodeSubscribers;
};

// ---------------------------------------------------------------------------
// Constructors / Destructor
// ---------------------------------------------------------------------------

ProcessSlice::ProcessSlice()
    : m_impl(std::make_unique<Impl>()) {}

ProcessSlice::~ProcessSlice() {
    if (m_state == State::Running) {
        terminate();
    }
    stopControlAndStderr();
    cleanup();
}

// ---------------------------------------------------------------------------
// Move operations
// ---------------------------------------------------------------------------

ProcessSlice::ProcessSlice(ProcessSlice&& other) noexcept
    : m_impl(std::move(other.m_impl))
    , m_sliceId(std::move(other.m_sliceId))
    , m_state(other.m_state)
    , m_exitCode(other.m_exitCode)
    , m_graphFilePath(std::move(other.m_graphFilePath))
    , m_shmNames(std::move(other.m_shmNames)) {
    other.m_state = State::NotStarted;
}

ProcessSlice& ProcessSlice::operator=(ProcessSlice&& other) noexcept {
    if (this != &other) {
        if (m_state == State::Running) {
            terminate();
        }
        stopControlAndStderr();
        cleanup();
        m_impl = std::move(other.m_impl);
        m_sliceId = std::move(other.m_sliceId);
        m_state = other.m_state;
        m_exitCode = other.m_exitCode;
        m_graphFilePath = std::move(other.m_graphFilePath);
        m_shmNames = std::move(other.m_shmNames);
        other.m_state = State::NotStarted;
    }
    return *this;
}

// ---------------------------------------------------------------------------
// Background thread teardown & diagnostics helpers
// ---------------------------------------------------------------------------

void ProcessSlice::stopControlAndStderr() {
    if (!m_impl) return;
    m_impl->stopEvents.store(true, std::memory_order_release);

    if (m_impl->evtThread.joinable()) {
        m_impl->evtThread.join();
    }
    if (m_impl->errThread.joinable()) {
        m_impl->errThread.join();
    }

    // Fail any pending promises and clear subscribers cleanly
    {
        std::lock_guard<std::mutex> lock(m_impl->dispatchMutex);
        for (auto& [_, prom] : m_impl->pendingRequests) {
            try { prom.set_value(std::nullopt); } catch (...) {}
        }
        m_impl->pendingRequests.clear();
        m_impl->nodeSubscribers.clear();
    }

    {
        std::lock_guard<std::mutex> lock(m_impl->cmdMutex);
        m_impl->controlConn.reset();
    }
    m_impl->cmdPipe.reset();
    m_impl->evtPipe.reset();
    m_impl->errPipe.reset();
}

std::string ProcessSlice::recentStderrSummary() const {
    if (!m_impl) return {};
    std::lock_guard<std::mutex> lock(m_impl->errMutex);
    std::string out;
    for (size_t i = 0; i < m_impl->recentStderr.size(); ++i) {
        if (i > 0) out += " | ";
        out += m_impl->recentStderr[i];
    }
    return out;
}

void ProcessSlice::cleanup() {
    if (!m_graphFilePath.empty()) {
        boost::system::error_code ec;
        bfs::remove(m_graphFilePath, ec);
        if (!ec) {
            spdlog::debug("ProcessSlice '{}': removed temp file {}", m_sliceId, m_graphFilePath);
        }
        m_graphFilePath.clear();
    }
}

// ---------------------------------------------------------------------------
// Launch
// ---------------------------------------------------------------------------

bool ProcessSlice::launch(const std::string& hostBinaryPath,
                          const std::string& subgraphJson,
                          const std::vector<std::string>& shmNames,
                          bool enableControlPlane) {
    if (m_state == State::Running) {
        spdlog::warn("ProcessSlice '{}': already running", m_sliceId);
        return false;
    }
    if (!m_impl) {
        m_impl = std::make_unique<Impl>();
    }
    stopControlAndStderr();
    m_impl->stopEvents.store(false, std::memory_order_relaxed);
    m_impl->childExited.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_impl->errMutex);
        m_impl->recentStderr.clear();
    }

    // Verify host binary exists
    if (!bfs::exists(hostBinaryPath)) {
        spdlog::error("ProcessSlice '{}': host binary not found: {}", m_sliceId, hostBinaryPath);
        m_state = State::Stopped;
        return false;
    }

    // Write subgraph JSON to a temp file
    auto tempDir = bfs::temp_directory_path();
    auto uuid = boost::uuids::to_string(boost::uuids::random_generator()());
    m_graphFilePath = (tempDir / ("rps_slice_" + uuid + ".json")).string();

    {
        std::ofstream f(m_graphFilePath);
        if (!f) {
            spdlog::error("ProcessSlice '{}': failed to write temp file: {}",
                          m_sliceId, m_graphFilePath);
            m_state = State::Stopped;
            return false;
        }
        f << subgraphJson;
    }

    m_shmNames = shmNames;

    // Build spawn args
    std::vector<std::string> spawnArgs = {
        "--graph-file", m_graphFilePath
    };
    if (!m_sliceId.empty()) {
        spawnArgs.push_back("--slice-id");
        spawnArgs.push_back(m_sliceId);
    }
    if (enableControlPlane) {
        spawnArgs.push_back("--control-pipe");
    }
    // Pass first shm name as the main audio I/O ring fallback (if any)
    if (!shmNames.empty()) {
        spawnArgs.push_back("--audio-shm");
        spawnArgs.push_back(shmNames[0]);
    }

    spdlog::info("ProcessSlice '{}': launching {} with graph file {} (control_pipe={}, {} shm fallback)",
                 m_sliceId, hostBinaryPath, m_graphFilePath, enableControlPlane, shmNames.size());

    // Spawn the child process with stderr pipe (and optional stdin/stdout control pipes)
    m_impl->errPipe = std::make_unique<bp::ipstream>();
    try {
        if (enableControlPlane) {
            m_impl->cmdPipe = std::make_unique<bp::opstream>();
            m_impl->evtPipe = std::make_unique<bp::ipstream>();
            m_impl->child = std::make_unique<bp::child>(
                hostBinaryPath,
                bp::args(spawnArgs),
                bp::std_in < *m_impl->cmdPipe,
                bp::std_out > *m_impl->evtPipe,
                bp::std_err > *m_impl->errPipe
            );
            auto writeHandle = m_impl->cmdPipe->pipe().native_sink();
            auto readHandle = m_impl->evtPipe->pipe().native_source();
            m_impl->controlConn = std::make_unique<rps::ipc::StdioPipeConnection>(
                writeHandle, readHandle);
        } else {
            m_impl->child = std::make_unique<bp::child>(
                hostBinaryPath,
                bp::args(spawnArgs),
                bp::std_in.close(),
                bp::std_out > bp::null,
                bp::std_err > *m_impl->errPipe
            );
        }
    } catch (const std::exception& e) {
        spdlog::error("ProcessSlice '{}': failed to spawn: {}", m_sliceId, e.what());
        m_impl->controlConn.reset();
        m_impl->cmdPipe.reset();
        m_impl->evtPipe.reset();
        m_impl->errPipe.reset();
        cleanup();
        m_state = State::Stopped;
        return false;
    }

    // Start background stderr drainer thread
    Impl* implPtr = m_impl.get();
    std::string sliceIdCopy = m_sliceId;
    m_impl->errThread = std::thread([implPtr, sliceIdCopy]() {
        std::string line;
        while (implPtr->errPipe && std::getline(*implPtr->errPipe, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
                line.pop_back();
            }
            if (line.empty()) continue;
            spdlog::debug("ProcessSlice '{}' stderr: {}", sliceIdCopy, line);
            std::lock_guard<std::mutex> lock(implPtr->errMutex);
            if (implPtr->recentStderr.size() >= kMaxStderrLines) {
                implPtr->recentStderr.pop_front();
            }
            implPtr->recentStderr.push_back(std::move(line));
        }
        implPtr->childExited.store(true, std::memory_order_release);
    });

    // Start background control-plane event reader thread
    if (enableControlPlane && m_impl->controlConn) {
        m_impl->evtThread = std::thread([implPtr, sliceIdCopy]() {
            while (!implPtr->stopEvents.load(std::memory_order_acquire)) {
                rps::host::HostEvent evt;
                if (!implPtr->controlConn->receiveProto(evt, 100)) {
                    if (implPtr->childExited.load(std::memory_order_acquire)) {
                        break;
                    }
                    continue;
                }

                // 1. Match request/response correlation ID if present
                const uint64_t reqId = evt.request_id();
                if (reqId != 0) {
                    std::lock_guard<std::mutex> lock(implPtr->dispatchMutex);
                    auto it = implPtr->pendingRequests.find(reqId);
                    if (it != implPtr->pendingRequests.end()) {
                        auto prom = std::move(it->second);
                        implPtr->pendingRequests.erase(it);
                        prom.set_value(evt);
                        continue;
                    }
                }

                // 2. Dispatch streaming events to node subscriber (if any)
                EventCallback cb;
                {
                    std::lock_guard<std::mutex> lock(implPtr->dispatchMutex);
                    auto it = implPtr->nodeSubscribers.find(evt.node_id());
                    if (it != implPtr->nodeSubscribers.end()) {
                        cb = it->second;
                    }
                }
                if (cb) {
                    cb(evt);
                }
            }

            // Notify all waiting callers and GUI subscribers on EOF/crash
            std::vector<EventCallback> activeSubs;
            {
                std::lock_guard<std::mutex> lock(implPtr->dispatchMutex);
                for (auto& [_, prom] : implPtr->pendingRequests) {
                    try { prom.set_value(std::nullopt); } catch (...) {}
                }
                implPtr->pendingRequests.clear();
                for (const auto& [_, sub] : implPtr->nodeSubscribers) {
                    if (sub) activeSubs.push_back(sub);
                }
            }
            if (!implPtr->stopEvents.load(std::memory_order_acquire)) {
                rps::host::HostEvent closedEvt;
                closedEvt.mutable_gui_closed()->set_reason("crash");
                for (const auto& cb : activeSubs) {
                    cb(closedEvt);
                }
            }
        });
    }

    if (m_impl->child && m_impl->child->running()) {
        m_state = State::Running;
        spdlog::info("ProcessSlice '{}': process started (pid={})",
                     m_sliceId, m_impl->child->id());
        return true;
    }

    if (m_impl->child) {
        std::error_code ec;
        m_impl->child->wait(ec);
        m_exitCode = ec ? -1 : m_impl->child->exit_code();
    } else {
        m_exitCode = -1;
    }
    stopControlAndStderr();
    auto errSummary = recentStderrSummary();
    if (!errSummary.empty()) {
        spdlog::error("ProcessSlice '{}': process exited immediately (exit={}): {}",
                      m_sliceId, m_exitCode, errSummary);
    } else {
        spdlog::error("ProcessSlice '{}': process exited immediately (exit={})",
                      m_sliceId, m_exitCode);
    }
    m_state = State::Crashed;
    cleanup();
    return false;
}

// ---------------------------------------------------------------------------
// Control plane commands
// ---------------------------------------------------------------------------

bool ProcessSlice::sendCommand(const rps::host::HostCommand& cmd) {
    if (!m_impl || m_state != State::Running) return false;
    std::lock_guard<std::mutex> lock(m_impl->cmdMutex);
    if (!m_impl->controlConn) return false;
    return m_impl->controlConn->sendProto(cmd);
}

std::optional<rps::host::HostEvent> ProcessSlice::sendRequest(
    rps::host::HostCommand cmd, uint32_t timeoutMs) {
    if (!m_impl || m_state != State::Running) return std::nullopt;

    const uint64_t reqId = m_impl->nextRequestId.fetch_add(1, std::memory_order_relaxed);
    cmd.set_request_id(reqId);

    std::future<std::optional<rps::host::HostEvent>> fut;
    {
        std::lock_guard<std::mutex> lock(m_impl->dispatchMutex);
        std::promise<std::optional<rps::host::HostEvent>> prom;
        fut = prom.get_future();
        m_impl->pendingRequests.emplace(reqId, std::move(prom));
    }

    if (!sendCommand(cmd)) {
        std::lock_guard<std::mutex> lock(m_impl->dispatchMutex);
        m_impl->pendingRequests.erase(reqId);
        return std::nullopt;
    }

    if (fut.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready) {
        return fut.get();
    }

    // Timed out — erase pending promise
    {
        std::lock_guard<std::mutex> lock(m_impl->dispatchMutex);
        m_impl->pendingRequests.erase(reqId);
    }
    spdlog::warn("ProcessSlice '{}': control request {} timed out after {}ms",
                 m_sliceId, reqId, timeoutMs);
    return std::nullopt;
}

void ProcessSlice::subscribeNodeEvents(const std::string& nodeId, EventCallback cb) {
    if (!m_impl) return;
    std::lock_guard<std::mutex> lock(m_impl->dispatchMutex);
    m_impl->nodeSubscribers[nodeId] = std::move(cb);
}

void ProcessSlice::unsubscribeNodeEvents(const std::string& nodeId) {
    if (!m_impl) return;
    std::lock_guard<std::mutex> lock(m_impl->dispatchMutex);
    m_impl->nodeSubscribers.erase(nodeId);
}

// ---------------------------------------------------------------------------
// Is running
// ---------------------------------------------------------------------------

bool ProcessSlice::isRunning() const {
    if (m_state != State::Running || !m_impl || !m_impl->child) return false;
    return m_impl->child->running();
}

int64_t ProcessSlice::pid() const {
    if (m_state != State::Running || !m_impl || !m_impl->child) return 0;
    return static_cast<int64_t>(m_impl->child->id());
}

// ---------------------------------------------------------------------------
// Terminate
// ---------------------------------------------------------------------------

void ProcessSlice::terminate() {
    if (m_state != State::Running || !m_impl || !m_impl->child) {
        stopControlAndStderr();
        return;
    }

    spdlog::info("ProcessSlice '{}': terminating (pid={})",
                 m_sliceId, m_impl->child->id());

    // 1. Try graceful shutdown via control pipe (works cleanly on Windows, macOS, and Linux)
    bool sentGraceful = false;
    {
        std::lock_guard<std::mutex> lock(m_impl->cmdMutex);
        if (m_impl->controlConn) {
            rps::host::HostCommand closeCmd;
            closeCmd.mutable_close_session();
            sentGraceful = m_impl->controlConn->sendProto(closeCmd);
        }
    }

    // 2. If no control pipe, send SIGTERM on POSIX or terminate() on Windows
    if (!sentGraceful) {
#ifndef _WIN32
        ::kill(m_impl->child->id(), SIGTERM);
#else
        try {
            m_impl->child->terminate();
        } catch (const std::exception& e) {
            spdlog::warn("ProcessSlice '{}': terminate() failed: {}", m_sliceId, e.what());
        }
#endif
    }

    // Wait up to 2 seconds for graceful exit
    if (!waitForExit(2000)) {
        spdlog::warn("ProcessSlice '{}': force-killing after timeout", m_sliceId);
        try {
            m_impl->child->terminate();
        } catch (...) {}
    }

    // Capture final state
    if (m_impl->child) {
        std::error_code ec;
        m_impl->child->wait(ec);
        if (!ec) {
            m_exitCode = m_impl->child->exit_code();
        }
    }

    m_state = State::Stopped;
    m_impl->child.reset();
    stopControlAndStderr();
    cleanup();

    spdlog::info("ProcessSlice '{}': terminated (exit={})", m_sliceId, m_exitCode);
}

// ---------------------------------------------------------------------------
// Wait for exit
// ---------------------------------------------------------------------------

bool ProcessSlice::waitForExit(uint32_t timeoutMs) {
    if (!m_impl || !m_impl->child || m_state != State::Running) {
        return true;
    }

    auto deadline = std::chrono::steady_clock::now()
                  + std::chrono::milliseconds(timeoutMs);

    while (std::chrono::steady_clock::now() < deadline) {
        if (!m_impl->child->running()) {
            m_exitCode = m_impl->child->exit_code();
            m_state = (m_exitCode == 0) ? State::Stopped : State::Crashed;
            if (m_state == State::Crashed) {
                spdlog::warn("ProcessSlice '{}': process crashed (exit={})",
                             m_sliceId, m_exitCode);
            }
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    return false;  // Timed out
}

} // namespace rps::coordinator
