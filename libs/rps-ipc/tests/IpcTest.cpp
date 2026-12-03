#include <rps/ipc/Connection.hpp>
#include <rps/ipc/StdioPipeConnection.hpp>
#include <scanner.pb.h>
#include <host.pb.h>

#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        throw std::runtime_error(std::string("Assertion failed at line ") +
                                 std::to_string(line) + ": " + expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void runTest(const char* name, void (*fn)()) {
    std::printf("  [RUN] %s\n", name);
    std::fflush(stdout);
    try {
        fn();
        std::printf("  [PASS] %s\n", name);
        ++g_passed;
    } catch (const std::exception& e) {
        std::printf("  [FAIL] %s: %s\n", name, e.what());
        ++g_failed;
    }
}

void testMessageQueueRoundTrip() {
    const std::string mqName = "rps_ipc_test_mq_01";
    auto server = rps::ipc::MessageQueueConnection::createServer(mqName);
    auto client = rps::ipc::MessageQueueConnection::createClient(mqName);

    // Timeout on empty queue must return false cleanly
    rps::scanner::ScanCommand emptyCmd;
    CHECK(!client->receiveProto(emptyCmd, 20));

    // Server -> Client ScanCommand
    rps::scanner::ScanCommand cmd;
    cmd.set_plugin_path("/path/to/TestPlugin.vst3");
    cmd.set_format("vst3");
    CHECK(server->sendProto(cmd));

    rps::scanner::ScanCommand recvCmd;
    CHECK(client->receiveProto(recvCmd, 1000));
    CHECK(recvCmd.plugin_path() == "/path/to/TestPlugin.vst3");
    CHECK(recvCmd.format() == "vst3");

    // Client -> Server ScannerEvent
    rps::scanner::ScannerEvent evt;
    auto* prog = evt.mutable_progress();
    prog->set_progress_percentage(55);
    prog->set_status("Instantiating");
    CHECK(client->sendProto(evt));

    rps::scanner::ScannerEvent recvEvt;
    CHECK(server->receiveProto(recvEvt, 1000));
    CHECK(recvEvt.has_progress());
    CHECK(recvEvt.progress().progress_percentage() == 55);
    CHECK(recvEvt.progress().status() == "Instantiating");
}

void testStdioPipeRoundTrip() {
#ifdef _WIN32
    HANDLE p2cRead = INVALID_HANDLE_VALUE, p2cWrite = INVALID_HANDLE_VALUE;
    HANDLE c2pRead = INVALID_HANDLE_VALUE, c2pWrite = INVALID_HANDLE_VALUE;
    CHECK(CreatePipe(&p2cRead, &p2cWrite, nullptr, 0) != 0);
    CHECK(CreatePipe(&c2pRead, &c2pWrite, nullptr, 0) != 0);

    rps::ipc::StdioPipeConnection parentConn(p2cWrite, c2pRead);
    rps::ipc::StdioPipeConnection childConn(c2pWrite, p2cRead);
#else
    int p2c[2] = {-1, -1};
    int c2p[2] = {-1, -1};
    CHECK(::pipe(p2c) == 0);
    CHECK(::pipe(c2p) == 0);

    rps::ipc::StdioPipeConnection parentConn(p2c[1], c2p[0]);
    rps::ipc::StdioPipeConnection childConn(c2p[1], p2c[0]);
#endif

    // Timeout on empty pipe must return false
    rps::host::HostCommand emptyCmd;
    CHECK(!childConn.receiveProto(emptyCmd, 25));

    // Parent -> Child HostCommand with node_id & request_id
    rps::host::HostCommand cmd;
    cmd.set_node_id("plugin_0");
    cmd.set_request_id(42);
    cmd.mutable_set_state()->set_state_data(std::string("\x01\x02\x00\xFFhello", 9));
    CHECK(parentConn.sendProto(cmd));

    rps::host::HostCommand rxCmd;
    CHECK(childConn.receiveProto(rxCmd, 1000));
    CHECK(rxCmd.node_id() == "plugin_0");
    CHECK(rxCmd.request_id() == 42);
    CHECK(rxCmd.has_set_state());
    CHECK(rxCmd.set_state().state_data() == std::string("\x01\x02\x00\xFFhello", 9));

    // Child -> Parent HostEvent echoing node_id & request_id
    rps::host::HostEvent evt;
    evt.set_node_id("plugin_0");
    evt.set_request_id(42);
    evt.mutable_set_state_result()->set_success(true);
    CHECK(childConn.sendProto(evt));

    rps::host::HostEvent rxEvt;
    CHECK(parentConn.receiveProto(rxEvt, 1000));
    CHECK(rxEvt.node_id() == "plugin_0");
    CHECK(rxEvt.request_id() == 42);
    CHECK(rxEvt.has_set_state_result());
    CHECK(rxEvt.set_state_result().success());

#ifdef _WIN32
    CloseHandle(p2cRead);
    CloseHandle(p2cWrite);
    CloseHandle(c2pRead);
    CloseHandle(c2pWrite);
#else
    ::close(p2c[0]);
    ::close(p2c[1]);
    ::close(c2p[0]);
    ::close(c2p[1]);
#endif
}

} // namespace

int main() {
    std::printf("=== rps-ipc unit tests ===\n\n");
    runTest("MessageQueueConnection_BidirectionalProtobuf_RoundTrip", testMessageQueueRoundTrip);
    runTest("StdioPipeConnection_BidirectionalProtobuf_RoundTrip", testStdioPipeRoundTrip);
    std::printf("\n  Results: %d passed, %d failed, %d total\n",
                g_passed, g_failed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
