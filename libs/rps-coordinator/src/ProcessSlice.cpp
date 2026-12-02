#include <rps/coordinator/ProcessSlice.hpp>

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

#include <chrono>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>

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
    std::unique_ptr<bp::ipstream> errPipe;
    std::thread errThread;
    mutable std::mutex errMutex;
    std::deque<std::string> recentStderr;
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
    stopStderrDrainer();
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
        stopStderrDrainer();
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
// Stderr drainer & cleanup helpers
// ---------------------------------------------------------------------------

void ProcessSlice::stopStderrDrainer() {
    if (!m_impl) return;
    if (m_impl->errThread.joinable()) {
        m_impl->errThread.join();
    }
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
                          const std::vector<std::string>& shmNames) {
    if (m_state == State::Running) {
        spdlog::warn("ProcessSlice '{}': already running", m_sliceId);
        return false;
    }
    if (!m_impl) {
        m_impl = std::make_unique<Impl>();
    }
    stopStderrDrainer();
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
    // Pass first shm name as the main audio I/O ring (if any)
    if (!shmNames.empty()) {
        spawnArgs.push_back("--audio-shm");
        spawnArgs.push_back(shmNames[0]);
    }

    spdlog::info("ProcessSlice '{}': launching {} with graph file {} ({} shm bridges)",
                 m_sliceId, hostBinaryPath, m_graphFilePath, shmNames.size());

    // Spawn the child process with stderr pipe for diagnostics
    m_impl->errPipe = std::make_unique<bp::ipstream>();
    try {
        m_impl->child = std::make_unique<bp::child>(
            hostBinaryPath,
            bp::args(spawnArgs),
            bp::std_in.close(),
            bp::std_out > bp::null,
            bp::std_err > *m_impl->errPipe
        );
    } catch (const std::exception& e) {
        spdlog::error("ProcessSlice '{}': failed to spawn: {}", m_sliceId, e.what());
        m_impl->errPipe.reset();
        cleanup();
        m_state = State::Stopped;
        return false;
    }

    // Start background drainer thread so the child never blocks on a full stderr pipe.
    // Captures raw Impl* (stable across ProcessSlice moves) and sliceId by value.
    Impl* implPtr = m_impl.get();
    std::string sliceIdCopy = m_sliceId;
    m_impl->errThread = std::thread([implPtr, sliceIdCopy = std::move(sliceIdCopy)]() {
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
    });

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
    stopStderrDrainer();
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
// Is running
// ---------------------------------------------------------------------------

bool ProcessSlice::isRunning() const {
    if (m_state != State::Running || !m_impl || !m_impl->child) return false;
    return m_impl->child->running();
}

// ---------------------------------------------------------------------------
// Terminate
// ---------------------------------------------------------------------------

void ProcessSlice::terminate() {
    if (m_state != State::Running || !m_impl || !m_impl->child) {
        stopStderrDrainer();
        return;
    }

    spdlog::info("ProcessSlice '{}': terminating (pid={})",
                 m_sliceId, m_impl->child->id());

    // Request graceful shutdown on POSIX before falling back to hard kill
#ifndef _WIN32
    ::kill(m_impl->child->id(), SIGTERM);
#else
    try {
        m_impl->child->terminate();
    } catch (const std::exception& e) {
        spdlog::warn("ProcessSlice '{}': terminate() failed: {}", m_sliceId, e.what());
    }
#endif

    // Wait up to 2 seconds for exit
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
    stopStderrDrainer();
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
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    return false;  // Timed out
}

} // namespace rps::coordinator
