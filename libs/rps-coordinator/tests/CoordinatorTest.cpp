#include "TestFramework.hpp"
#include <rps/coordinator/Coordinator.hpp>
#include <rps/coordinator/GraphNode.hpp>
#include <rps/coordinator/GraphSerializer.hpp>
#include <rps/coordinator/ProcessSlice.hpp>
#include <rps/audio/SharedAudioRing.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#endif

using namespace rps::coordinator;

namespace {

void killProcessHard(int64_t pid) {
    if (pid <= 0) return;
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
    if (h) {
        TerminateProcess(h, 42);
        CloseHandle(h);
    }
#else
    ::kill(static_cast<pid_t>(pid), SIGKILL);
#endif
}

std::filesystem::path findHostBinary() {
    namespace fs = std::filesystem;
    const std::string hostName =
#ifdef _WIN32
        "rps-pluginhost.exe";
#else
        "rps-pluginhost";
#endif
    const std::vector<fs::path> candidates = {
        fs::current_path() / ".." / ".." / "apps" / "rps-pluginhost" / hostName,
        fs::current_path() / ".." / ".." / "apps" / "rps-pluginhost" / "Release" / hostName,
        fs::current_path() / ".." / ".." / "apps" / "rps-pluginhost" / "Debug" / hostName,
        fs::current_path() / "apps" / "rps-pluginhost" / hostName,
    };

    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) {
            return fs::canonical(c, ec);
        }
    }
    return {};
}

} // namespace

// ---------------------------------------------------------------------------
// Create / Destroy lifecycle
// ---------------------------------------------------------------------------

TEST(Coordinator_CreateAndDestroy) {
    Coordinator coord;
    auto id = coord.createGraph({48000, 128});
    ASSERT_TRUE(!id.empty());
    auto info = coord.getGraphInfo(id);
    ASSERT_EQ(info.nodeCount, static_cast<uint32_t>(0));
    ASSERT_EQ(info.state, GraphState::Inactive);
    coord.destroyGraph(id);
    ASSERT_THROWS(coord.getGraphInfo(id));
}

// ---------------------------------------------------------------------------
// Node and edge management
// ---------------------------------------------------------------------------

TEST(Coordinator_AddNodesAndEdges) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});

    coord.addNode(gId, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    coord.addNode(gId, createGainNode("gain", {{ChannelFormat::Stereo, 2}, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));

    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);

    auto info = coord.getGraphInfo(gId);
    ASSERT_EQ(info.nodeCount, static_cast<uint32_t>(3));
    ASSERT_EQ(info.edgeCount, static_cast<uint32_t>(2));
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

TEST(Coordinator_Validate_ValidGraph) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    coord.addNode(gId, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    coord.addNode(gId, createGainNode("gain", {{ChannelFormat::Stereo, 2}, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);

    auto result = coord.validateGraph(gId);
    ASSERT_TRUE(result.valid);
}

TEST(Coordinator_Validate_NoOutput) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    coord.addNode(gId, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));

    auto result = coord.validateGraph(gId);
    ASSERT_FALSE(result.valid);
}

// ---------------------------------------------------------------------------
// Activate / Deactivate (Performance = single slice, in-process)
// ---------------------------------------------------------------------------

TEST(Coordinator_ActivatePerformance) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    coord.addNode(gId, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    coord.addNode(gId, createGainNode("gain", {{ChannelFormat::Stereo, 2}, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);

    coord.activateGraph(gId, SlicingStrategy::Performance);
    auto info = coord.getGraphInfo(gId);
    ASSERT_EQ(info.state, GraphState::Active);
    ASSERT_EQ(info.sliceCount, static_cast<uint32_t>(1));

    // Should have an executor
    ASSERT_TRUE(coord.getExecutor(gId) != nullptr);

    coord.deactivateGraph(gId);
    info = coord.getGraphInfo(gId);
    ASSERT_EQ(info.state, GraphState::Inactive);
    ASSERT_TRUE(coord.getExecutor(gId) == nullptr);
}

// ---------------------------------------------------------------------------
// Live topology editing on active in-process graphs
// ---------------------------------------------------------------------------

TEST(Coordinator_LiveAddRemoveConnectDisconnect_InProcess) {
    Coordinator coord;
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    auto gId = coord.createGraph({48000, 64});
    coord.addNode(gId, createInputNode("in", {stereo, ""}));
    coord.addNode(gId, createGainNode("gain", {stereo, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);
    coord.activateGraph(gId);

    auto runOneBlock = [&](float inVal) -> float {
        std::unordered_map<std::string, AudioBuffer> ins;
        std::unordered_map<std::string, AudioBuffer> outs;
        ins.emplace("in", AudioBuffer(2, 64));
        outs.emplace("out", AudioBuffer(2, 64));
        for (uint32_t s = 0; s < 64; ++s) {
            ins.at("in").channel(0)[s] = inVal;
            ins.at("in").channel(1)[s] = inVal;
        }
        coord.getExecutor(gId)->processBlock(ins, outs);
        return outs.at("out").channel(0)[0];
    };

    ASSERT_NEAR(runOneBlock(1.0f), 0.5f, 1e-5f);

    // 1. Live-add a dormant node: audio stays 0.5
    coord.addNode(gId, createGainNode("gain2", {stereo, 0.25f, false, false}));
    ASSERT_NEAR(runOneBlock(1.0f), 0.5f, 1e-5f);

    // 2. Wire gain -> gain2 -> out using replaceExisting=true on out:0
    coord.connectNodes(gId, "gain", 0, "gain2", 0);
    auto outEdge = coord.connectNodes(gId, "gain2", 0, "out", 0, /*replaceExisting=*/true);
    ASSERT_NEAR(runOneBlock(1.0f), 0.125f, 1e-5f);

    // 3. Disconnect output wire live -> produces clean silence (0.0)
    coord.disconnectNodes(gId, outEdge);
    ASSERT_NEAR(runOneBlock(1.0f), 0.0f, 1e-5f);

    // 4. Reconnect gain -> out live and delete dormant gain2
    coord.connectNodes(gId, "gain", 0, "out", 0);
    coord.removeNode(gId, "gain2");
    ASSERT_NEAR(runOneBlock(1.0f), 0.5f, 1e-5f);

    // 5. Deleting the only InputNode or OutputNode while active MUST be rejected
    ASSERT_THROWS(coord.removeNode(gId, "in"));
    ASSERT_THROWS(coord.removeNode(gId, "out"));
    ASSERT_NEAR(runOneBlock(1.0f), 0.5f, 1e-5f);

    coord.deactivateGraph(gId);
}

TEST(Coordinator_LiveInsertOnEdgeAndHealRemove) {
    Coordinator coord;
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    auto gId = coord.createGraph({48000, 64});
    coord.addNode(gId, createInputNode("in", {stereo, ""}));
    coord.addNode(gId, createOutputNode("out", {stereo, ""}));
    auto directEdge = coord.connectNodes(gId, "in", 0, "out", 0);
    coord.activateGraph(gId);

    auto runOneBlock = [&](float inVal) -> float {
        std::unordered_map<std::string, AudioBuffer> ins;
        std::unordered_map<std::string, AudioBuffer> outs;
        ins.emplace("in", AudioBuffer(2, 64));
        outs.emplace("out", AudioBuffer(2, 64));
        for (uint32_t s = 0; s < 64; ++s) {
            ins.at("in").channel(0)[s] = inVal;
            ins.at("in").channel(1)[s] = inVal;
        }
        coord.getExecutor(gId)->processBlock(ins, outs);
        return outs.at("out").channel(0)[0];
    };

    ASSERT_NEAR(runOneBlock(1.0f), 1.0f, 1e-5f);

    // Splice gain(0.5) inline onto in -> out
    auto insRes = coord.insertNodeOnEdge(
        gId, createGainNode("g1", {stereo, 0.5f, false, false}), directEdge);
    ASSERT_EQ(insRes.nodeId, std::string("g1"));
    ASSERT_NEAR(runOneBlock(1.0f), 0.5f, 1e-5f);

    // Splice delay(8) inline onto g1 -> out
    auto insDelay = coord.insertNodeOnEdge(
        gId, createDelayNode("d8", {stereo, 8}), insRes.outEdgeId);
    ASSERT_EQ(insDelay.nodeId, std::string("d8"));
    ASSERT_EQ(coord.getOutputLatency(gId, "out"), 8u);

    // Remove g1 with healBypass=true -> in -> d8 -> out
    coord.removeNode(gId, "g1", /*healBypass=*/true);
    ASSERT_EQ(coord.getOutputLatency(gId, "out"), 8u);
    // Run 1 block of 1.0f; sample 8 (after 8-sample delay) must be 1.0f (g1 healed cleanly!)
    std::unordered_map<std::string, AudioBuffer> ins;
    std::unordered_map<std::string, AudioBuffer> outs;
    ins.emplace("in", AudioBuffer(2, 64));
    outs.emplace("out", AudioBuffer(2, 64));
    for (uint32_t s = 0; s < 64; ++s) {
        ins.at("in").channel(0)[s] = 1.0f;
        ins.at("in").channel(1)[s] = 1.0f;
    }
    coord.getExecutor(gId)->processBlock(ins, outs);
    ASSERT_NEAR(outs.at("out").channel(0)[10], 1.0f, 1e-5f);

    coord.deactivateGraph(gId);
}

TEST(Coordinator_LiveRejectsCycleAndPreservesAudio) {
    Coordinator coord;
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    auto gId = coord.createGraph({48000, 64});
    coord.addNode(gId, createInputNode("in", {stereo, ""}));
    coord.addNode(gId, createGainNode("g1", {stereo, 0.5f, false, false}));
    coord.addNode(gId, createGainNode("g2", {stereo, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gId, "in", 0, "g1", 0);
    coord.connectNodes(gId, "g1", 0, "g2", 0);
    coord.connectNodes(gId, "g2", 0, "out", 0);
    coord.activateGraph(gId);

    // Attempt cyclic connection g2 -> g1 (replacing g1's input) -> must throw!
    ASSERT_THROWS(coord.connectNodes(gId, "g2", 0, "g1", 0, /*replaceExisting=*/true));

    // Original graph must still be active and produce 0.25
    std::unordered_map<std::string, AudioBuffer> ins;
    std::unordered_map<std::string, AudioBuffer> outs;
    ins.emplace("in", AudioBuffer(2, 64));
    outs.emplace("out", AudioBuffer(2, 64));
    for (uint32_t s = 0; s < 64; ++s) {
        ins.at("in").channel(0)[s] = 1.0f;
        ins.at("in").channel(1)[s] = 1.0f;
    }
    coord.getExecutor(gId)->processBlock(ins, outs);
    ASSERT_NEAR(outs.at("out").channel(0)[0], 0.25f, 1e-5f);

    coord.deactivateGraph(gId);
}

// ---------------------------------------------------------------------------
// Serialize / Deserialize round-trip
// ---------------------------------------------------------------------------

TEST(Coordinator_SerializeDeserialize) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    coord.addNode(gId, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    coord.addNode(gId, createPluginNode("plug", {"/plugins/WaveShell.vst3", "vst3", "565354415043536170692D3235303020"},
                                        {ChannelFormat::Stereo, 2}));
    coord.addNode(gId, createGainNode("gain", {{ChannelFormat::Stereo, 2}, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    coord.connectNodes(gId, "in", 0, "plug", 0);
    coord.connectNodes(gId, "plug", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);

    auto json = coord.serializeGraph(gId);
    ASSERT_TRUE(!json.empty());

    auto gId2 = coord.deserializeGraph(json);
    ASSERT_TRUE(!gId2.empty());
    ASSERT_TRUE(gId != gId2);

    auto info = coord.getGraphInfo(gId2);
    ASSERT_EQ(info.nodeCount, static_cast<uint32_t>(4));
    ASSERT_EQ(info.edgeCount, static_cast<uint32_t>(3));

    const auto* g2 = coord.getGraph(gId2);
    ASSERT_TRUE(g2 != nullptr);
    const auto* plugNode = g2->findNode("plug");
    ASSERT_TRUE(plugNode != nullptr && plugNode->pluginConfig.has_value());
    ASSERT_EQ(plugNode->pluginConfig->pluginPath, std::string("/plugins/WaveShell.vst3"));
    ASSERT_EQ(plugNode->pluginConfig->pluginUid, std::string("565354415043536170692D3235303020"));
}

// ---------------------------------------------------------------------------
// Multiple graphs
// ---------------------------------------------------------------------------

TEST(Coordinator_MultipleGraphs) {
    Coordinator coord;
    auto g1 = coord.createGraph({48000, 128});
    auto g2 = coord.createGraph({44100, 256});
    ASSERT_TRUE(g1 != g2);

    coord.addNode(g1, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    coord.addNode(g2, createInputNode("in", {{ChannelFormat::Mono, 1}, ""}));

    auto info1 = coord.getGraphInfo(g1);
    auto info2 = coord.getGraphInfo(g2);
    ASSERT_EQ(info1.nodeCount, static_cast<uint32_t>(1));
    ASSERT_EQ(info2.nodeCount, static_cast<uint32_t>(1));

    coord.destroyGraph(g1);
    coord.destroyGraph(g2);
}

// ---------------------------------------------------------------------------
// Plugin graph without host binary or callback must fail (no silent bypass)
// ---------------------------------------------------------------------------

TEST(Coordinator_PluginGraphRequiresHostBinary) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    coord.addNode(gId, createInputNode("in", {stereo, ""}));
    coord.addNode(gId, createPluginNode("p0", {"nonexistent.vst3", "vst3"}, stereo));
    coord.addNode(gId, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gId, "in", 0, "p0", 0);
    coord.connectNodes(gId, "p0", 0, "out", 0);

    ASSERT_THROWS(coord.activateGraph(gId, SlicingStrategy::Performance));
    ASSERT_EQ(coord.getGraphInfo(gId).state, GraphState::Inactive);
    ASSERT_FALSE(coord.isGraphRunning(gId));
}

// ---------------------------------------------------------------------------
// Out-of-process single-slice execution via ProcessSlice + SharedAudioRing
// ---------------------------------------------------------------------------

TEST(Coordinator_SingleSliceOutOfProcess_GainGraph) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found for out-of-process test\n";
        return;
    }

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());

    constexpr uint32_t kBlockSize = 128;
    constexpr uint32_t kChannels = 2;
    auto gId = coord.createGraph({48000, kBlockSize});
    ChannelLayout stereo{ChannelFormat::Stereo, kChannels};
    coord.addNode(gId, createInputNode("in", {stereo, ""}));
    coord.addNode(gId, createGainNode("gain", {stereo, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);

    coord.activateGraph(gId, SlicingStrategy::Performance);
    auto info = coord.getGraphInfo(gId);
    ASSERT_EQ(info.state, GraphState::Active);
    ASSERT_EQ(info.sliceCount, static_cast<uint32_t>(1));
    ASSERT_TRUE(coord.getExecutor(gId) == nullptr);
    ASSERT_TRUE(coord.getAudioRing(gId) != nullptr);
    ASSERT_TRUE(coord.isGraphRunning(gId));

    auto* ring = coord.getAudioRing(gId);
    std::vector<float> inBlock(kBlockSize * kChannels, 0.8f);
    std::vector<float> outBlock(kBlockSize * kChannels, 0.0f);

    ASSERT_TRUE(ring->writeInputBlock(inBlock.data()));

    bool gotOutput = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ring->waitForOutput(std::chrono::milliseconds(50)) &&
            ring->readOutputBlock(outBlock.data())) {
            gotOutput = true;
            break;
        }
        ASSERT_TRUE(coord.isGraphRunning(gId));
    }
    ASSERT_TRUE(gotOutput);

    // Gain(0.5) applied to 0.8f must yield 0.4f on every channel/sample
    for (float sample : outBlock) {
        ASSERT_NEAR(sample, 0.4f, 1e-5f);
    }

    coord.deactivateGraph(gId);
    ASSERT_EQ(coord.getGraphInfo(gId).state, GraphState::Inactive);
    ASSERT_TRUE(coord.getAudioRing(gId) == nullptr);
    ASSERT_FALSE(coord.isGraphRunning(gId));
}

// ---------------------------------------------------------------------------
// Cyclic slice hints must be rejected cleanly before spawning workers
// ---------------------------------------------------------------------------

TEST(Coordinator_RejectsCyclicSliceHints) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    coord.addNode(gId, createInputNode("in", {stereo, ""}));
    auto pa = createPluginNode("plugA", {"/path/a.vst3", "vst3"}, stereo);
    pa.sliceHint = "A";
    coord.addNode(gId, std::move(pa));
    auto pb = createPluginNode("plugB", {"/path/b.vst3", "vst3"}, stereo);
    pb.sliceHint = "B";
    coord.addNode(gId, std::move(pb));
    auto pc = createPluginNode("plugC", {"/path/c.vst3", "vst3"}, stereo);
    pc.sliceHint = "A";
    coord.addNode(gId, std::move(pc));
    coord.addNode(gId, createOutputNode("out", {stereo, ""}));

    coord.connectNodes(gId, "in", 0, "plugA", 0);
    coord.connectNodes(gId, "plugA", 0, "plugB", 0);
    coord.connectNodes(gId, "plugB", 0, "plugC", 0);
    coord.connectNodes(gId, "plugC", 0, "out", 0);

    ASSERT_THROWS(coord.activateGraph(gId, SlicingStrategy::Default));
    ASSERT_EQ(coord.getGraphInfo(gId).state, GraphState::Inactive);
    ASSERT_FALSE(coord.isGraphRunning(gId));
}

// ---------------------------------------------------------------------------
// Out-of-process multi-slice execution across 2 rps-pluginhost workers
// (linear chain & diamond topology via SendNode/ReceiveNode SHM bridges)
// ---------------------------------------------------------------------------

TEST(Coordinator_MultiSliceOutOfProcess_LinearBridge) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found for multi-slice test\n";
        return;
    }

    constexpr uint32_t kSampleRate = 48000;
    constexpr uint32_t kBlockSize = 128;
    constexpr uint32_t kChannels = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kChannels};

    const std::string ioName = "t_lin_io";
    const std::string brName = "t_lin_b0";
    auto ioRing = rps::audio::SharedAudioRing::create(ioName, kSampleRate, kBlockSize, kChannels);
    auto bridgeRing = rps::audio::SharedAudioRing::create(brName, kSampleRate, kBlockSize, kChannels);

    // Slice 0: in -> gain0(0.5) -> __send_0
    Graph slice0({kSampleRate, kBlockSize});
    slice0.addNode(createInputNode("in", {stereo, ioName}));
    slice0.addNode(createGainNode("gain0", {stereo, 0.5f, false, false}));
    slice0.addNode(createSendNode("__send_0", {stereo, brName}));
    slice0.addEdge("in", 0, "gain0", 0);
    slice0.addEdge("gain0", 0, "__send_0", 0);

    // Slice 1: __recv_0 -> gain1(0.5) -> out
    Graph slice1({kSampleRate, kBlockSize});
    slice1.addNode(createReceiveNode("__recv_0", {stereo, brName}));
    slice1.addNode(createGainNode("gain1", {stereo, 0.5f, false, false}));
    slice1.addNode(createOutputNode("out", {stereo, ioName}));
    slice1.addEdge("__recv_0", 0, "gain1", 0);
    slice1.addEdge("gain1", 0, "out", 0);

    ProcessSlice ps0, ps1;
    ps0.setSliceId("test_lin_0");
    ps1.setSliceId("test_lin_1");
    ASSERT_TRUE(ps0.launch(hostBin.string(), GraphSerializer::toJson(slice0), {}));
    ASSERT_TRUE(ps1.launch(hostBin.string(), GraphSerializer::toJson(slice1), {}));

    std::vector<float> inBlock(kBlockSize * kChannels, 0.8f);
    std::vector<float> outBlock(kBlockSize * kChannels, 0.0f);

    for (int b = 0; b < 4; ++b) {
        ASSERT_TRUE(ioRing->writeInputBlock(inBlock.data()));
        bool gotOutput = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ioRing->waitForOutput(std::chrono::milliseconds(50)) &&
                ioRing->readOutputBlock(outBlock.data())) {
                gotOutput = true;
                break;
            }
            ASSERT_TRUE(ps0.isRunning());
            ASSERT_TRUE(ps1.isRunning());
        }
        ASSERT_TRUE(gotOutput);
        // 0.8 * 0.5 (slice 0) * 0.5 (slice 1) == 0.2
        for (float sample : outBlock) {
            ASSERT_NEAR(sample, 0.2f, 1e-5f);
        }
    }

    ps0.terminate();
    ps1.terminate();
    ASSERT_FALSE(ps0.isRunning());
    ASSERT_FALSE(ps1.isRunning());
    ioRing.reset();
    bridgeRing.reset();
    rps::audio::SharedAudioRing::remove(ioName);
    rps::audio::SharedAudioRing::remove(brName);
}

TEST(Coordinator_MultiSliceOutOfProcess_DiamondTwoBridges) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found for multi-slice diamond test\n";
        return;
    }

    constexpr uint32_t kSampleRate = 48000;
    constexpr uint32_t kBlockSize = 128;
    constexpr uint32_t kChannels = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kChannels};

    const std::string ioName = "t_dia_io";
    const std::string b0Name = "t_dia_b0";
    const std::string b1Name = "t_dia_b1";
    auto ioRing = rps::audio::SharedAudioRing::create(ioName, kSampleRate, kBlockSize, kChannels);
    auto b0Ring = rps::audio::SharedAudioRing::create(b0Name, kSampleRate, kBlockSize, kChannels);
    auto b1Ring = rps::audio::SharedAudioRing::create(b1Name, kSampleRate, kBlockSize, kChannels);

    // Slice 0: in -> gainA(0.5) -> __send_0 (b0), AND in -> __send_1 (b1)
    Graph slice0({kSampleRate, kBlockSize});
    slice0.addNode(createInputNode("in", {stereo, ioName}));
    slice0.addNode(createGainNode("gainA", {stereo, 0.5f, false, false}));
    slice0.addNode(createSendNode("__send_0", {stereo, b0Name}));
    slice0.addNode(createSendNode("__send_1", {stereo, b1Name}));
    slice0.addEdge("in", 0, "gainA", 0);
    slice0.addEdge("gainA", 0, "__send_0", 0);
    slice0.addEdge("in", 0, "__send_1", 0);

    // Slice 1: __recv_0 -> mixer:0, __recv_1 -> gainB(0.25) -> mixer:1, mixer -> out
    Graph slice1({kSampleRate, kBlockSize});
    slice1.addNode(createReceiveNode("__recv_0", {stereo, b0Name}));
    slice1.addNode(createReceiveNode("__recv_1", {stereo, b1Name}));
    slice1.addNode(createGainNode("gainB", {stereo, 0.25f, false, false}));
    slice1.addNode(createMixerNode("mixer", {stereo, 2, {1.0f, 1.0f}}));
    slice1.addNode(createOutputNode("out", {stereo, ioName}));
    slice1.addEdge("__recv_0", 0, "mixer", 0);
    slice1.addEdge("__recv_1", 0, "gainB", 0);
    slice1.addEdge("gainB", 0, "mixer", 1);
    slice1.addEdge("mixer", 0, "out", 0);

    ProcessSlice ps0, ps1;
    ps0.setSliceId("test_dia_0");
    ps1.setSliceId("test_dia_1");
    ASSERT_TRUE(ps0.launch(hostBin.string(), GraphSerializer::toJson(slice0), {}));
    ASSERT_TRUE(ps1.launch(hostBin.string(), GraphSerializer::toJson(slice1), {}));

    std::vector<float> inBlock(kBlockSize * kChannels, 0.8f);
    std::vector<float> outBlock(kBlockSize * kChannels, 0.0f);

    for (int b = 0; b < 4; ++b) {
        ASSERT_TRUE(ioRing->writeInputBlock(inBlock.data()));
        bool gotOutput = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ioRing->waitForOutput(std::chrono::milliseconds(50)) &&
                ioRing->readOutputBlock(outBlock.data())) {
                gotOutput = true;
                break;
            }
            ASSERT_TRUE(ps0.isRunning());
            ASSERT_TRUE(ps1.isRunning());
        }
        ASSERT_TRUE(gotOutput);
        // 0.8 * 0.5 (branch A) + 0.8 * 0.25 (branch B) == 0.6
        for (float sample : outBlock) {
            ASSERT_NEAR(sample, 0.6f, 1e-5f);
        }
    }

    ps0.terminate();
    ps1.terminate();
    ioRing.reset();
    b0Ring.reset();
    b1Ring.reset();
    rps::audio::SharedAudioRing::remove(ioName);
    rps::audio::SharedAudioRing::remove(b0Name);
    rps::audio::SharedAudioRing::remove(b1Name);
}

// ---------------------------------------------------------------------------
// Slice 5: Live dynamic mutation (atomic off-RT hot-swap with crossfade)
// ---------------------------------------------------------------------------

TEST(Coordinator_LiveSwap_ActiveSingleSlice) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found for live-swap test\n";
        return;
    }

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());

    constexpr uint32_t kBlockSize = 128;
    constexpr uint32_t kChannels = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kChannels};

    auto gId = coord.createGraph({48000, kBlockSize});
    coord.addNode(gId, createInputNode("in", {stereo, ""}));
    coord.addNode(gId, createGainNode("gain", {stereo, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);

    coord.activateGraph(gId, SlicingStrategy::Performance);
    auto* ring = coord.getAudioRing(gId);
    ASSERT_TRUE(ring != nullptr);

    std::vector<float> inBlock(kBlockSize * kChannels, 0.8f);
    std::vector<float> outBlock(kBlockSize * kChannels, 0.0f);

    auto roundTrip = [&]() {
        ASSERT_TRUE(ring->writeInputBlock(inBlock.data()));
        bool got = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ring->waitForOutput(std::chrono::milliseconds(50)) &&
                ring->readOutputBlock(outBlock.data())) {
                got = true;
                break;
            }
            ASSERT_TRUE(coord.isGraphRunning(gId));
        }
        ASSERT_TRUE(got);
    };

    // Before live swap: 0.8 * 0.5 == 0.4
    roundTrip();
    for (float s : outBlock) {
        ASSERT_NEAR(s, 0.4f, 1e-5f);
    }

    // Build mutated topology: in -> gain(0.25) -> gain2(0.5) -> out (expected 0.1)
    Graph updated({48000, kBlockSize});
    updated.addNode(createInputNode("in", {stereo, ""}));
    updated.addNode(createGainNode("gain", {stereo, 0.25f, false, false}));
    updated.addNode(createGainNode("gain2", {stereo, 0.5f, false, false}));
    updated.addNode(createOutputNode("out", {stereo, ""}));
    updated.addEdge("in", 0, "gain", 0);
    updated.addEdge("gain", 0, "gain2", 0);
    updated.addEdge("gain2", 0, "out", 0);

    // Hot-swap WITHOUT deactivating!
    coord.swapActiveGraph(gId, std::move(updated));
    ASSERT_TRUE(coord.isGraphRunning(gId));
    ASSERT_EQ(coord.getGraphInfo(gId).nodeCount, 4u);

    // First block after swap has 64-sample linear crossfade from 0.4 -> 0.1, ending at 0.1
    roundTrip();
    ASSERT_TRUE(outBlock[0] > 0.1f && outBlock[0] < 0.4f);
    ASSERT_NEAR(outBlock.back(), 0.1f, 1e-5f);

    // Second block after swap is steady-state 0.1 across all samples
    roundTrip();
    for (float s : outBlock) {
        ASSERT_NEAR(s, 0.1f, 1e-5f);
    }

    coord.deactivateGraph(gId);
}

// ---------------------------------------------------------------------------
// Cross-slice PDC: 2-process diamond with asymmetric latency across bridge
// ---------------------------------------------------------------------------

TEST(Coordinator_MultiSliceOutOfProcess_CrossSlicePdc_ImpulseAligned) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found for cross-slice PDC test\n";
        return;
    }

    constexpr uint32_t kSampleRate = 48000;
    constexpr uint32_t kBlockSize = 64;
    constexpr uint32_t kChannels = 2;
    constexpr uint32_t kUpstreamDelay = 10;
    ChannelLayout stereo{ChannelFormat::Stereo, kChannels};

    const std::string ioName = "t_pdc_io";
    const std::string b0Name = "t_pdc_b0";
    const std::string b1Name = "t_pdc_b1";
    auto ioRing = rps::audio::SharedAudioRing::create(ioName, kSampleRate, kBlockSize, kChannels);
    auto b0Ring = rps::audio::SharedAudioRing::create(b0Name, kSampleRate, kBlockSize, kChannels);
    auto b1Ring = rps::audio::SharedAudioRing::create(b1Name, kSampleRate, kBlockSize, kChannels);

    // Slice 0: in -> dlyA(10 samples) -> __send_0 (b0), AND in -> __send_1 (b1)
    Graph slice0({kSampleRate, kBlockSize});
    slice0.addNode(createInputNode("in", {stereo, ioName}));
    slice0.addNode(createDelayNode("dlyA", {stereo, kUpstreamDelay}));
    slice0.addNode(createSendNode("__send_0", {stereo, b0Name}));
    slice0.addNode(createSendNode("__send_1", {stereo, b1Name}));
    slice0.addEdge("in", 0, "dlyA", 0);
    slice0.addEdge("dlyA", 0, "__send_0", 0);
    slice0.addEdge("in", 0, "__send_1", 0);

    // Slice 1: __recv_0 (b0) -> mixer:0, __recv_1 (b1) -> gainB(1.0) -> mixer:1, mixer -> out
    // Slice 1 must read b0's published latency (10) & b1's (0) and splice a 10-sample PDC DelayNode!
    Graph slice1({kSampleRate, kBlockSize});
    slice1.addNode(createReceiveNode("__recv_0", {stereo, b0Name}));
    slice1.addNode(createReceiveNode("__recv_1", {stereo, b1Name}));
    slice1.addNode(createGainNode("gainB", {stereo, 1.0f, false, false}));
    slice1.addNode(createMixerNode("mixer", {stereo, 2, {1.0f, 1.0f}}));
    slice1.addNode(createOutputNode("out", {stereo, ioName}));
    slice1.addEdge("__recv_0", 0, "mixer", 0);
    slice1.addEdge("__recv_1", 0, "gainB", 0);
    slice1.addEdge("gainB", 0, "mixer", 1);
    slice1.addEdge("mixer", 0, "out", 0);

    ProcessSlice ps0, ps1;
    ps0.setSliceId("test_pdc_0");
    ps1.setSliceId("test_pdc_1");
    ASSERT_TRUE(ps0.launch(hostBin.string(), GraphSerializer::toJson(slice0), {}));
    ASSERT_TRUE(ps1.launch(hostBin.string(), GraphSerializer::toJson(slice1), {}));

    // Wait for Slice 1 to finish cross-slice PDC handshake and publish cumulative latency == 10
    uint32_t pubLat = 0, pubGen = 0;
    auto readyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool published = false;
    while (std::chrono::steady_clock::now() < readyDeadline) {
        if (ioRing->readPublishedLatency(pubLat, pubGen)) {
            published = true;
            break;
        }
        ASSERT_TRUE(ps0.isRunning());
        ASSERT_TRUE(ps1.isRunning());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(published);
    ASSERT_EQ(pubLat, kUpstreamDelay);

    // Feed unit impulse at frame 5 (block 0) and collect 2 blocks of output
    std::vector<float> capturedL;
    for (int b = 0; b < 2; ++b) {
        std::vector<float> inBlock(kBlockSize * kChannels, 0.0f);
        if (b == 0) {
            inBlock[5 * kChannels + 0] = 1.0f;
            inBlock[5 * kChannels + 1] = 1.0f;
        }
        ASSERT_TRUE(ioRing->writeInputBlock(inBlock.data()));

        std::vector<float> outBlock(kBlockSize * kChannels, 0.0f);
        bool gotOutput = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ioRing->waitForOutput(std::chrono::milliseconds(50)) &&
                ioRing->readOutputBlock(outBlock.data())) {
                gotOutput = true;
                break;
            }
            ASSERT_TRUE(ps0.isRunning());
            ASSERT_TRUE(ps1.isRunning());
        }
        ASSERT_TRUE(gotOutput);
        for (uint32_t s = 0; s < kBlockSize; ++s) {
            capturedL.push_back(outBlock[s * kChannels + 0]);
        }
    }

    // Both branches must align at exact frame 5 + 10 = 15 (summing to 2.0, zero comb/echo!)
    for (size_t i = 0; i < capturedL.size(); ++i) {
        const float expected = (i == 15) ? 2.0f : 0.0f;
        ASSERT_NEAR(capturedL[i], expected, 1e-5f);
    }

    ps0.terminate();
    ps1.terminate();
    ioRing.reset();
    b0Ring.reset();
    b1Ring.reset();
    rps::audio::SharedAudioRing::remove(ioName);
    rps::audio::SharedAudioRing::remove(b0Name);
    rps::audio::SharedAudioRing::remove(b1Name);
}

TEST(Coordinator_MultiSliceOutOfProcess_RuntimeLatencyRecompensation) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found for runtime PDC test\n";
        return;
    }

    constexpr uint32_t kSampleRate = 48000;
    constexpr uint32_t kBlockSize = 64;
    constexpr uint32_t kChannels = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kChannels};

    const std::string ioName = "t_rt_io";
    const std::string b0Name = "t_rt_b0";
    const std::string b1Name = "t_rt_b1";
    auto ioRing = rps::audio::SharedAudioRing::create(ioName, kSampleRate, kBlockSize, kChannels);
    auto b0Ring = rps::audio::SharedAudioRing::create(b0Name, kSampleRate, kBlockSize, kChannels);
    auto b1Ring = rps::audio::SharedAudioRing::create(b1Name, kSampleRate, kBlockSize, kChannels);

    // Initially upstream reports 0 latency on both bridges
    b0Ring->publishLatency(0);
    b1Ring->publishLatency(0);

    Graph slice1({kSampleRate, kBlockSize});
    slice1.addNode(createReceiveNode("__recv_0", {stereo, b0Name}));
    slice1.addNode(createReceiveNode("__recv_1", {stereo, b1Name}));
    slice1.addNode(createMixerNode("mixer", {stereo, 2, {1.0f, 1.0f}}));
    slice1.addNode(createOutputNode("out", {stereo, ioName}));
    slice1.addEdge("__recv_0", 0, "mixer", 0);
    slice1.addEdge("__recv_1", 0, "mixer", 1);
    slice1.addEdge("mixer", 0, "out", 0);

    ProcessSlice ps1;
    ps1.setSliceId("test_rt_1");
    ASSERT_TRUE(ps1.launch(hostBin.string(), GraphSerializer::toJson(slice1), {}));

    // Wait for initial latency == 0 to be published on ioRing
    uint32_t pubLat = 999, pubGen = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ioRing->readPublishedLatency(pubLat, pubGen)) break;
        ASSERT_TRUE(ps1.isRunning());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(pubLat, 0u);
    const uint32_t genBefore = pubGen;

    // Simulate runtime upstream latency jump on bridge 0: 0 -> 12 samples!
    b0Ring->publishLatency(12);

    // Wait for Slice 1 to detect bridge latency change, recompute PDC, hot-swap, and publish 12
    bool updated = false;
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ioRing->readPublishedLatency(pubLat, pubGen) && pubGen > genBefore && pubLat == 12u) {
            updated = true;
            break;
        }
        ASSERT_TRUE(ps1.isRunning());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(updated);

    // Flush one silent block to complete any 64-sample swap crossfade
    std::vector<float> zeroBlk(kBlockSize * kChannels, 0.0f);
    std::vector<float> outBlk(kBlockSize * kChannels, 0.0f);
    ASSERT_TRUE(b0Ring->writeInputBlock(zeroBlk.data()));
    ASSERT_TRUE(b1Ring->writeInputBlock(zeroBlk.data()));
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool gotFlush = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (ioRing->waitForOutput(std::chrono::milliseconds(50)) &&
            ioRing->readOutputBlock(outBlk.data())) {
            gotFlush = true;
            break;
        }
    }
    ASSERT_TRUE(gotFlush);

    // Now feed impulse on b0 already delayed by 12 (frame 16) and dry on b1 (frame 4).
    // Because Slice 1 dynamically inserted a 12-sample DelayNode on b1, both arrive at frame 16!
    std::vector<float> b0Blk(kBlockSize * kChannels, 0.0f);
    std::vector<float> b1Blk(kBlockSize * kChannels, 0.0f);
    b0Blk[16 * kChannels + 0] = 1.0f;
    b0Blk[16 * kChannels + 1] = 1.0f;
    b1Blk[4 * kChannels + 0] = 1.0f;
    b1Blk[4 * kChannels + 1] = 1.0f;
    ASSERT_TRUE(b0Ring->writeInputBlock(b0Blk.data()));
    ASSERT_TRUE(b1Ring->writeInputBlock(b1Blk.data()));

    bool gotImpulse = false;
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ioRing->waitForOutput(std::chrono::milliseconds(50)) &&
            ioRing->readOutputBlock(outBlk.data())) {
            gotImpulse = true;
            break;
        }
    }
    ASSERT_TRUE(gotImpulse);

    for (uint32_t s = 0; s < kBlockSize; ++s) {
        const float expected = (s == 16) ? 2.0f : 0.0f;
        ASSERT_NEAR(outBlk[s * kChannels + 0], expected, 1e-5f);
    }

    ps1.terminate();
    ioRing.reset();
    b0Ring.reset();
    b1Ring.reset();
    rps::audio::SharedAudioRing::remove(ioName);
    rps::audio::SharedAudioRing::remove(b0Name);
    rps::audio::SharedAudioRing::remove(b1Name);
}

TEST(Coordinator_ListGraphsAndTelemetryPreview) {
    Coordinator coord;
    auto g1 = coord.createGraph({48000, 128});
    coord.setGraphName(g1, "PDC Diamond");
    auto g2 = coord.createGraph({96000, 256});
    coord.setGraphName(g2, "Empty");

    auto listed = coord.listGraphs();
    ASSERT_EQ(listed.size(), 2u);

    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    coord.addNode(g1, createInputNode("in", {stereo, ""}));
    coord.addNode(g1, createDelayNode("delay_wet", {stereo, 24}));
    coord.addNode(g1, createGainNode("dry_gain", {stereo, 0.5f, false, false}));
    coord.addNode(g1, createMixerNode("mix", {stereo, 2, {1.0f, 1.0f}}));
    coord.addNode(g1, createOutputNode("out", {stereo, ""}));

    coord.connectNodes(g1, "in", 0, "delay_wet", 0);
    coord.connectNodes(g1, "in", 0, "dry_gain", 0);
    coord.connectNodes(g1, "delay_wet", 0, "mix", 0);
    auto dryToMixEdge = coord.connectNodes(g1, "dry_gain", 0, "mix", 1);
    coord.connectNodes(g1, "mix", 0, "out", 0);

    auto tel = coord.getGraphTelemetry(g1);
    ASSERT_EQ(tel.sampleRate, 48000u);
    ASSERT_EQ(tel.blockSize, 128u);
    ASSERT_EQ(tel.totalOutputLatencySamples, 24u);
    ASSERT_EQ(tel.nodeOwnLatency.at("delay_wet"), 24u);
    ASSERT_EQ(tel.nodeCumulativeLatency.at("delay_wet"), 24u);
    ASSERT_EQ(tel.nodeCumulativeLatency.at("dry_gain"), 0u);
    ASSERT_EQ(tel.nodeCumulativeLatency.at("mix"), 24u);
    ASSERT_EQ(tel.nodeCumulativeLatency.at("out"), 24u);
    ASSERT_EQ(tel.pdcNodes.size(), 1u);
    ASSERT_EQ(tel.pdcNodes[0].delaySamples, 24u);
    ASSERT_TRUE(tel.edgeTelemetry.contains(dryToMixEdge));
    ASSERT_EQ(tel.edgeTelemetry.at(dryToMixEdge).pdcDelaySamples, 24u);
    ASSERT_TRUE(!tel.edgeTelemetry.at(dryToMixEdge).pdcNodeId.empty());
}

TEST(Coordinator_LiveOutOfProcessTelemetry_PdcAndSlicePid) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::printf(" [SKIP: rps-pluginhost not found]");
        return;
    }

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());
    auto gid = coord.createGraph({48000, 64});
    ChannelLayout stereo{ChannelFormat::Stereo, 2};

    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    coord.addNode(gid, createDelayNode("delay16", {stereo, 16}));
    coord.addNode(gid, createGainNode("dry", {stereo, 1.0f, false, false}));
    coord.addNode(gid, createMixerNode("mix", {stereo, 2, {1.0f, 1.0f}}));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));

    coord.connectNodes(gid, "in", 0, "delay16", 0);
    coord.connectNodes(gid, "in", 0, "dry", 0);
    coord.connectNodes(gid, "delay16", 0, "mix", 0);
    auto dryEdge = coord.connectNodes(gid, "dry", 0, "mix", 1);
    coord.connectNodes(gid, "mix", 0, "out", 0);

    // Activate out-of-process (single slice running real rps-pluginhost.exe)
    coord.activateGraph(gid, SlicingStrategy::Performance);

    // Wait briefly until the worker publishes latency & answers GetSliceMetricsCommand
    GraphTelemetry tel;
    bool gotLive = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        tel = coord.getGraphTelemetry(gid);
        if (tel.telemetryGeneration >= 1 &&
            tel.totalOutputLatencySamples == 16u &&
            tel.edgeTelemetry.contains(dryEdge) &&
            tel.edgeTelemetry.at(dryEdge).pdcDelaySamples == 16u) {
            gotLive = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(gotLive);
    ASSERT_EQ(tel.slices.size(), 1u);
    ASSERT_EQ(tel.slices[0].state, "running");
    ASSERT_TRUE(tel.slices[0].pid > 0);
    ASSERT_EQ(tel.nodeOwnLatency.at("delay16"), 16u);
    ASSERT_EQ(tel.nodeCumulativeLatency.at("mix"), 16u);
    ASSERT_EQ(tel.nodeCumulativeLatency.at("out"), 16u);
    ASSERT_EQ(tel.pdcNodes.size(), 1u);
    ASSERT_EQ(tel.pdcNodes[0].delaySamples, 16u);
    ASSERT_EQ(tel.edgeTelemetry.at(dryEdge).pdcDelaySamples, 16u);

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);
}

TEST(Coordinator_LiveEdit_OutOfProcess_Performance) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::printf(" [SKIP: rps-pluginhost not found]");
        return;
    }

    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBs = 64;
    constexpr uint32_t kCh = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kCh};

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());
    auto gid = coord.createGraph({kSr, kBs});
    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));
    auto directEdge = coord.connectNodes(gid, "in", 0, "out", 0);
    coord.activateGraph(gid, SlicingStrategy::Performance);

    auto* ring = coord.getAudioRing(gid);
    ASSERT_TRUE(ring != nullptr);
    const int64_t initialPid = coord.getGraphTelemetry(gid).slices[0].pid;
    ASSERT_TRUE(initialPid > 0);

    auto pumpAndReadTail = [&](float inVal) -> float {
        std::vector<float> inBlk(kBs * kCh, inVal);
        std::vector<float> outBlk(kBs * kCh, 0.0f);
        // Pump 3 blocks so any 64-sample crossfade settles cleanly
        for (int b = 0; b < 3; ++b) {
            ASSERT_TRUE(ring->writeInputBlock(inBlk.data()));
            bool got = false;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                if (ring->waitForOutput(std::chrono::milliseconds(50)) &&
                    ring->readOutputBlock(outBlk.data())) {
                    got = true;
                    break;
                }
            }
            ASSERT_TRUE(got);
        }
        return outBlk[(kBs - 1) * kCh];
    };

    // Baseline pass-through: 1.0
    ASSERT_NEAR(pumpAndReadTail(1.0f), 1.0f, 1e-4f);

    // Live splice gain(0.5) onto in -> out
    auto ins = coord.insertNodeOnEdge(
        gid, createGainNode("g1", {stereo, 0.5f, false, false}), directEdge);
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.5f, 1e-4f);

    // Live add dormant gain2(0.5) -> audio still 0.5
    coord.addNode(gid, createGainNode("g2", {stereo, 0.5f, false, false}));
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.5f, 1e-4f);

    // Wire g1 -> g2 -> out via replaceExisting=true -> audio becomes 0.25
    coord.connectNodes(gid, "g1", 0, "g2", 0);
    coord.connectNodes(gid, "g2", 0, "out", 0, /*replaceExisting=*/true);
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.25f, 1e-4f);

    // Heal-remove g1 -> in -> g2 -> out -> audio becomes 0.5
    coord.removeNode(gid, "g1", /*healBypass=*/true);
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.5f, 1e-4f);

    // Same worker PID throughout!
    auto tel = coord.getGraphTelemetry(gid);
    ASSERT_EQ(tel.slices.size(), 1u);
    ASSERT_EQ(tel.slices[0].pid, initialPid);

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);
}

TEST(Coordinator_LiveEdit_OutOfProcess_MultiSlice) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::printf(" [SKIP: rps-pluginhost not found]");
        return;
    }

    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBs = 64;
    constexpr uint32_t kCh = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kCh};

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());
    auto gid = coord.createGraph({kSr, kBs});
    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    auto gA = createGainNode("gA", {stereo, 0.5f, false, false});
    gA.sliceHint = "sliceA";
    coord.addNode(gid, std::move(gA));
    auto gB = createGainNode("gB", {stereo, 0.5f, false, false});
    gB.sliceHint = "sliceB";
    coord.addNode(gid, std::move(gB));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gid, "in", 0, "gA", 0);
    coord.connectNodes(gid, "gA", 0, "gB", 0);
    auto bToOut = coord.connectNodes(gid, "gB", 0, "out", 0);

    // Activate 2-slice graph (sliceA -> sliceB)
    coord.activateGraph(gid, SlicingStrategy::Default);
    auto* ring = coord.getAudioRing(gid);
    ASSERT_TRUE(ring != nullptr);

    auto findPidForNode = [&](const std::string& nodeId) -> int64_t {
        auto tel = coord.getGraphTelemetry(gid);
        auto it = tel.nodeSliceIndex.find(nodeId);
        if (it == tel.nodeSliceIndex.end() || it->second < 0) return 0;
        const auto idx = static_cast<size_t>(it->second);
        return idx < tel.slices.size() ? tel.slices[idx].pid : 0;
    };

    const int64_t pidA = findPidForNode("gA");
    const int64_t pidB = findPidForNode("gB");
    ASSERT_TRUE(pidA > 0);
    ASSERT_TRUE(pidB > 0);
    ASSERT_TRUE(pidA != pidB);

    auto pumpAndReadTail = [&](float inVal) -> float {
        std::vector<float> inBlk(kBs * kCh, inVal);
        std::vector<float> outBlk(kBs * kCh, 0.0f);
        for (int b = 0; b < 4; ++b) {
            ASSERT_TRUE(ring->writeInputBlock(inBlk.data()));
            bool got = false;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                if (ring->waitForOutput(std::chrono::milliseconds(50)) &&
                    ring->readOutputBlock(outBlk.data())) {
                    got = true;
                    break;
                }
            }
            ASSERT_TRUE(got);
        }
        return outBlk[(kBs - 1) * kCh];
    };

    // Baseline 2-slice chain: 1.0 * 0.5 * 0.5 = 0.25
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.25f, 1e-4f);

    // 1. Live splice a 3rd slice ("sliceC", gain=0.5) onto gB -> out (triggers SPSC OutputNode handoff B -> C!)
    auto gC = createGainNode("gC", {stereo, 0.5f, false, false});
    gC.sliceHint = "sliceC";
    coord.insertNodeOnEdge(gid, std::move(gC), bToOut);

    ASSERT_EQ(coord.getGraphInfo(gid).sliceCount, 3u);
    ASSERT_EQ(findPidForNode("gA"), pidA); // Untouched sliceA preserved exact PID!
    ASSERT_EQ(findPidForNode("gB"), pidB); // Surviving sliceB preserved exact PID!
    const int64_t pidC = findPidForNode("gC");
    ASSERT_TRUE(pidC > 0 && pidC != pidA && pidC != pidB);
    // 3-slice chain: 1.0 * 0.5 * 0.5 * 0.5 = 0.125
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.125f, 1e-4f);

    // 2. Live heal-remove gC (terminates sliceC first and hands OutputNode cleanly back to sliceB!)
    coord.removeNode(gid, "gC", /*healBypass=*/true);
    ASSERT_EQ(coord.getGraphInfo(gid).sliceCount, 2u);
    ASSERT_EQ(findPidForNode("gA"), pidA);
    ASSERT_EQ(findPidForNode("gB"), pidB);
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.25f, 1e-4f);

    // 3. Live heal-remove gB (collapses 2 slices -> 1 slice, keeping sliceA alive with same PID!)
    coord.removeNode(gid, "gB", /*healBypass=*/true);
    ASSERT_EQ(coord.getGraphInfo(gid).sliceCount, 1u);
    ASSERT_EQ(findPidForNode("gA"), pidA);
    ASSERT_NEAR(pumpAndReadTail(1.0f), 0.5f, 1e-4f);

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);
}

TEST(Coordinator_LiveBypass_OutOfProcess_SingleAndMultiSlice) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::printf(" [SKIP: rps-pluginhost not found]");
        return;
    }

    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBs = 64;
    constexpr uint32_t kCh = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kCh};

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());

    // --- 1. Multi-slice (Default): in -> gA(0.5, sliceA) -> gB(0.5, sliceB) -> out ---
    auto gid = coord.createGraph({kSr, kBs});
    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    auto gA = createGainNode("gA", {stereo, 0.5f, false, false});
    gA.sliceHint = "sliceA";
    coord.addNode(gid, std::move(gA));
    auto gB = createGainNode("gB", {stereo, 0.5f, false, false});
    gB.sliceHint = "sliceB";
    coord.addNode(gid, std::move(gB));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gid, "in", 0, "gA", 0);
    coord.connectNodes(gid, "gA", 0, "gB", 0);
    coord.connectNodes(gid, "gB", 0, "out", 0);

    coord.activateGraph(gid, SlicingStrategy::Default);
    auto* ring = coord.getAudioRing(gid);
    ASSERT_TRUE(ring != nullptr);

    auto findPidForNode = [&](const std::string& graphId, const std::string& nodeId) -> int64_t {
        auto tel = coord.getGraphTelemetry(graphId);
        auto it = tel.nodeSliceIndex.find(nodeId);
        if (it == tel.nodeSliceIndex.end() || it->second < 0) return 0;
        const auto idx = static_cast<size_t>(it->second);
        return idx < tel.slices.size() ? tel.slices[idx].pid : 0;
    };

    const int64_t pidA = findPidForNode(gid, "gA");
    const int64_t pidB = findPidForNode(gid, "gB");
    ASSERT_TRUE(pidA > 0 && pidB > 0 && pidA != pidB);

    auto pumpAndReadTail = [&](rps::audio::SharedAudioRing* r, float inVal) -> float {
        std::vector<float> inBlk(kBs * kCh, inVal);
        std::vector<float> outBlk(kBs * kCh, 0.0f);
        for (int b = 0; b < 4; ++b) {
            ASSERT_TRUE(r->writeInputBlock(inBlk.data()));
            bool got = false;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                if (r->waitForOutput(std::chrono::milliseconds(50)) &&
                    r->readOutputBlock(outBlk.data())) {
                    got = true;
                    break;
                }
            }
            ASSERT_TRUE(got);
        }
        return outBlk[(kBs - 1) * kCh];
    };

    // Baseline: 1.0 * 0.5 * 0.5 = 0.25
    ASSERT_NEAR(pumpAndReadTail(ring, 1.0f), 0.25f, 1e-4f);

    // Lock-free live bypass gA -> output becomes 0.5, PIDs unchanged
    coord.setNodeBypass(gid, "gA", true);
    ASSERT_NEAR(pumpAndReadTail(ring, 1.0f), 0.5f, 1e-4f);
    ASSERT_EQ(findPidForNode(gid, "gA"), pidA);
    ASSERT_EQ(findPidForNode(gid, "gB"), pidB);
    {
        auto tel = coord.getGraphTelemetry(gid);
        ASSERT_TRUE(tel.nodeBypassed.at("gA"));
        ASSERT_TRUE(!tel.nodeBypassed.at("gB"));
    }

    // Lock-free live bypass gB -> output becomes 1.0
    coord.setNodeBypass(gid, "gB", true);
    ASSERT_NEAR(pumpAndReadTail(ring, 1.0f), 1.0f, 1e-4f);
    ASSERT_TRUE(coord.getGraphTelemetry(gid).nodeBypassed.at("gB"));

    // Un-bypass both -> returns cleanly to 0.25
    coord.setNodeBypass(gid, "gA", false);
    coord.setNodeBypass(gid, "gB", false);
    ASSERT_NEAR(pumpAndReadTail(ring, 1.0f), 0.25f, 1e-4f);
    ASSERT_EQ(findPidForNode(gid, "gA"), pidA);
    ASSERT_EQ(findPidForNode(gid, "gB"), pidB);

    // Unsupported nodes (Input / Output) reject bypass cleanly
    ASSERT_THROWS(coord.setNodeBypass(gid, "in", true));
    ASSERT_THROWS(coord.setNodeBypass(gid, "out", true));

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);

    // --- 2. Single-slice (Performance): DelayNode(16) live bypass switches 16-sample delay -> 0 delay ---
    auto gid2 = coord.createGraph({kSr, kBs});
    coord.addNode(gid2, createInputNode("in", {stereo, ""}));
    coord.addNode(gid2, createDelayNode("dly", {stereo, 16}));
    coord.addNode(gid2, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gid2, "in", 0, "dly", 0);
    coord.connectNodes(gid2, "dly", 0, "out", 0);
    coord.activateGraph(gid2, SlicingStrategy::Performance);

    auto* ring2 = coord.getAudioRing(gid2);
    ASSERT_TRUE(ring2 != nullptr);
    const int64_t pidDly = findPidForNode(gid2, "dly");
    ASSERT_TRUE(pidDly > 0);

    auto sendImpulse = [&]() -> std::vector<float> {
        // Flush 2 blocks of silence so fades & delay rings settle
        std::vector<float> zeroBlk(kBs * kCh, 0.0f);
        std::vector<float> outBlk(kBs * kCh, 0.0f);
        for (int b = 0; b < 2; ++b) {
            ASSERT_TRUE(ring2->writeInputBlock(zeroBlk.data()));
            ASSERT_TRUE(ring2->waitForOutput(std::chrono::seconds(5)));
            ASSERT_TRUE(ring2->readOutputBlock(outBlk.data()));
        }
        std::vector<float> impBlk(kBs * kCh, 0.0f);
        impBlk[4 * kCh] = 1.0f;
        impBlk[4 * kCh + 1] = 1.0f;
        ASSERT_TRUE(ring2->writeInputBlock(impBlk.data()));
        ASSERT_TRUE(ring2->waitForOutput(std::chrono::seconds(5)));
        ASSERT_TRUE(ring2->readOutputBlock(outBlk.data()));
        return outBlk;
    };

    auto activeOut = sendImpulse();
    ASSERT_NEAR(activeOut[4 * kCh], 0.0f, 1e-4f);
    ASSERT_NEAR(activeOut[20 * kCh], 1.0f, 1e-4f);

    coord.setNodeBypass(gid2, "dly", true);
    auto bypassedOut = sendImpulse();
    ASSERT_NEAR(bypassedOut[4 * kCh], 1.0f, 1e-4f);
    ASSERT_NEAR(bypassedOut[20 * kCh], 0.0f, 1e-4f);
    ASSERT_EQ(findPidForNode(gid2, "dly"), pidDly);

    coord.deactivateGraph(gid2);
    coord.destroyGraph(gid2);
}

TEST(Coordinator_LiveParallelFanIn_SingleAndMultiSlice) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::printf(" [SKIP: rps-pluginhost not found]");
        return;
    }

    constexpr uint32_t kSr = 48000;
    constexpr uint32_t kBs = 64;
    constexpr uint32_t kCh = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kCh};

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());

    // Multi-slice (Default): in -> gA(1.0, sliceA, 0 smp) -> out, then live-add parallel dB(16 smp, sliceB) -> out!
    auto gid = coord.createGraph({kSr, kBs});
    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    auto gA = createGainNode("gA", {stereo, 1.0f, false, false});
    gA.sliceHint = "sliceA";
    coord.addNode(gid, std::move(gA));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));
    auto eAToOut = coord.connectNodes(gid, "gA", 0, "out", 0);
    coord.connectNodes(gid, "in", 0, "gA", 0);

    coord.activateGraph(gid, SlicingStrategy::Default);
    auto* ring = coord.getAudioRing(gid);
    ASSERT_TRUE(ring != nullptr);

    auto sendImpulse = [&]() -> std::vector<float> {
        std::vector<float> zeroBlk(kBs * kCh, 0.0f);
        std::vector<float> outBlk(kBs * kCh, 0.0f);
        for (int b = 0; b < 3; ++b) {
            ASSERT_TRUE(ring->writeInputBlock(zeroBlk.data()));
            ASSERT_TRUE(ring->waitForOutput(std::chrono::seconds(5)));
            ASSERT_TRUE(ring->readOutputBlock(outBlk.data()));
        }
        std::vector<float> impBlk(kBs * kCh, 0.0f);
        impBlk[4 * kCh] = 1.0f;
        impBlk[4 * kCh + 1] = 1.0f;
        ASSERT_TRUE(ring->writeInputBlock(impBlk.data()));
        ASSERT_TRUE(ring->waitForOutput(std::chrono::seconds(5)));
        ASSERT_TRUE(ring->readOutputBlock(outBlk.data()));
        return outBlk;
    };

    // Baseline single branch: impulse at frame 4 with amplitude 1.0
    auto baseOut = sendImpulse();
    ASSERT_NEAR(baseOut[4 * kCh], 1.0f, 1e-4f);

    // Live-add second parallel branch in sliceB with 16-sample delay and wire directly into out:0!
    auto dB = createDelayNode("dB", {stereo, 16});
    dB.sliceHint = "sliceB";
    coord.addNode(gid, std::move(dB));
    coord.connectNodes(gid, "in", 0, "dB", 0);
    coord.connectNodes(gid, "dB", 0, "out", 0, /*replaceExisting=*/false);

    // Exact duplicate edge (dB:0 -> out:0 again) must be rejected cleanly
    ASSERT_THROWS(coord.connectNodes(gid, "dB", 0, "out", 0, /*replaceExisting=*/false));

    // Wait for live telemetry to publish PDC +16 smp on eAToOut (gA -> out)
    bool pdcReady = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        auto tel = coord.getGraphTelemetry(gid);
        if (tel.totalOutputLatencySamples == 16u &&
            tel.edgeTelemetry.contains(eAToOut) &&
            tel.edgeTelemetry.at(eAToOut).pdcDelaySamples == 16u) {
            pdcReady = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(pdcReady);

    // Both parallel slices sum phase-aligned at frame 4 + 16 = 20 with amplitude 2.0!
    auto sumOut = sendImpulse();
    ASSERT_NEAR(sumOut[4 * kCh], 0.0f, 1e-4f);
    ASSERT_NEAR(sumOut[20 * kCh], 2.0f, 1e-4f);

    // Heal-delete single-node parallel branch dB: must NOT inject raw dry in -> out wire!
    coord.removeNode(gid, "dB", /*healBypass=*/true);
    auto afterDel = sendImpulse();
    ASSERT_NEAR(afterDel[4 * kCh], 1.0f, 1e-4f);
    ASSERT_NEAR(afterDel[20 * kCh], 0.0f, 1e-4f);

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);
}

// ---------------------------------------------------------------------------
// Live DelayNode (with live PDC), MixerNode gains, and session-only Delta
// ---------------------------------------------------------------------------

TEST(Coordinator_LiveDelta_InProcess_And_SessionOnly) {
    constexpr uint32_t kBs = 64;
    Coordinator coord;
    auto gid = coord.createGraph({48000, kBs});
    auto stereo = ChannelLayout{ChannelFormat::Stereo, 2};
    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    coord.addNode(gid, createPluginNode("plug", {"dummy.vst3", "vst3"}, stereo));
    coord.addNode(gid, createGainNode("g", {stereo, 0.5f, false, false}));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));
    coord.connectNodes(gid, "in", 0, "plug", 0);
    coord.connectNodes(gid, "plug", 0, "g", 0);
    coord.connectNodes(gid, "g", 0, "out", 0);

    // Non-plugin node must reject Delta
    ASSERT_THROWS(coord.setNodeDelta(gid, "g", true));

    // Toggle Delta on plugin before activation
    coord.setNodeDelta(gid, "plug", true);
    auto tel = coord.getGraphTelemetry(gid);
    ASSERT_TRUE(tel.nodeDelta.at("plug"));
    ASSERT_TRUE(!tel.nodeBypassed.at("plug"));

    // Serialization MUST keep delta session-only (not persisted to JSON)
    const auto jsonStr = coord.serializeGraph(gid);
    auto gid2 = coord.deserializeGraph(jsonStr);
    auto tel2 = coord.getGraphTelemetry(gid2);
    ASSERT_TRUE(!tel2.nodeDelta.at("plug"));
    coord.destroyGraph(gid2);

    // Activate in-process with 0.25x callback -> Delta outputs (0.25 - 1.0) = -0.75 * 0.5 (gain) = -0.375
    coord.activateGraph(gid, SlicingStrategy::Performance,
        [](const std::string&, const AudioBuffer& in, AudioBuffer& out) -> bool {
            for (uint32_t ch = 0; ch < in.numChannels(); ++ch) {
                for (uint32_t s = 0; s < in.blockSize(); ++s) {
                    out.channel(ch)[s] = in.channel(ch)[s] * 0.25f;
                }
            }
            return true;
        });

    auto* exec = coord.getExecutor(gid);
    ASSERT_TRUE(exec != nullptr);
    AudioBuffer inBuf(2, kBs);
    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t s = 0; s < kBs; ++s) inBuf.channel(ch)[s] = 1.0f;
    }
    std::unordered_map<std::string, AudioBuffer> ins;
    ins.emplace("in", std::move(inBuf));
    std::unordered_map<std::string, AudioBuffer> outs;
    outs.emplace("out", AudioBuffer(2, kBs));

    exec->processBlock(ins, outs);
    exec->processBlock(ins, outs);
    ASSERT_NEAR(outs.at("out").channel(0)[kBs - 1], -0.375f, 1e-4f);

    // Enabling bypass clears delta mutually
    coord.setNodeBypass(gid, "plug", true);
    auto telAfterByp = coord.getGraphTelemetry(gid);
    ASSERT_TRUE(telAfterByp.nodeBypassed.at("plug"));
    ASSERT_TRUE(!telAfterByp.nodeDelta.at("plug"));

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);
}

TEST(Coordinator_LiveSetNodeDelay_AndSetNodeMixerGains) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found\n";
        return;
    }

    constexpr uint32_t kBs = 128;
    constexpr uint32_t kCh = 2;
    auto stereo = ChannelLayout{ChannelFormat::Stereo, kCh};

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());
    auto gid = coord.createGraph({48000, kBs});

    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    coord.addNode(gid, createDelayNode("dly", {stereo, 16}));
    coord.addNode(gid, createGainNode("dry", {stereo, 1.0f, false, false}));
    coord.addNode(gid, createMixerNode("mix", {stereo, 2, {1.0f, 1.0f}}));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));

    coord.connectNodes(gid, "in", 0, "dly", 0);
    coord.connectNodes(gid, "in", 0, "dry", 0);
    coord.connectNodes(gid, "dly", 0, "mix", 0);
    coord.connectNodes(gid, "dry", 0, "mix", 1);
    coord.connectNodes(gid, "mix", 0, "out", 0);

    coord.activateGraph(gid, SlicingStrategy::Performance);
    auto* ring = coord.getAudioRing(gid);
    ASSERT_TRUE(ring != nullptr);

    // Wait for worker ready
    std::vector<float> zeroBlk(kBs * kCh, 0.0f);
    std::vector<float> outBlk(kBs * kCh, 0.0f);
    bool ready = false;
    for (int i = 0; i < 40 && !ready; ++i) {
        if (ring->writeInputBlock(zeroBlk.data()) && ring->waitForOutput(std::chrono::milliseconds(100))) {
            ready = ring->readOutputBlock(outBlk.data());
        }
    }
    ASSERT_TRUE(ready);

    auto measureImpulse = [&]() -> std::vector<float> {
        for (int f = 0; f < 3; ++f) {
            ASSERT_TRUE(ring->writeInputBlock(zeroBlk.data()));
            ASSERT_TRUE(ring->waitForOutput(std::chrono::milliseconds(2000)));
            ASSERT_TRUE(ring->readOutputBlock(outBlk.data()));
        }
        std::vector<float> imp(kBs * kCh, 0.0f);
        imp[4 * kCh] = 1.0f;
        imp[4 * kCh + 1] = 1.0f;
        ASSERT_TRUE(ring->writeInputBlock(imp.data()));
        ASSERT_TRUE(ring->waitForOutput(std::chrono::milliseconds(2000)));
        std::vector<float> res(kBs * kCh, 0.0f);
        ASSERT_TRUE(ring->readOutputBlock(res.data()));
        return res;
    };

    // Initial delay=16 with mixer gains [1.0, 1.0]: PDC aligns dry branch to 16 -> single 2.0 impulse at frame 20
    auto r1 = measureImpulse();
    ASSERT_NEAR(r1[20 * kCh], 2.0f, 1e-4f);
    ASSERT_NEAR(r1[4 * kCh], 0.0f, 1e-4f);

    // Live DelayNode change -> 40 samples; PDC must re-compensate dry branch to 40 live!
    coord.setNodeDelay(gid, "dly", 40);
    auto telAfterDelay = coord.getGraphTelemetry(gid);
    ASSERT_EQ(telAfterDelay.nodeOwnLatency.at("dly"), static_cast<uint32_t>(40));
    ASSERT_EQ(telAfterDelay.totalOutputLatencySamples, static_cast<uint32_t>(40));

    auto r2 = measureImpulse();
    ASSERT_NEAR(r2[44 * kCh], 2.0f, 1e-4f);
    ASSERT_NEAR(r2[20 * kCh], 0.0f, 1e-4f);

    // Live MixerNode gains update -> [0.25, 0.50] => aligned sum 0.75 at frame 44
    coord.setNodeMixerGains(gid, "mix", {0.25f, 0.50f});
    auto r3 = measureImpulse();
    ASSERT_NEAR(r3[44 * kCh], 0.75f, 1e-4f);

    // Invalid mutations must throw cleanly without disturbing audio
    ASSERT_THROWS(coord.setNodeDelay(gid, "dly", 999999));
    ASSERT_THROWS(coord.setNodeDelay(gid, "dry", 10));
    ASSERT_THROWS(coord.setNodeMixerGains(gid, "mix", {1.0f})); // wrong count

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);
}

TEST(Coordinator_SliceHealthMonitoring_AutoRestart_And_ManualRestart) {
    auto hostBin = findHostBinary();
    if (hostBin.empty()) {
        std::cout << "  [SKIP] rps-pluginhost binary not found\n";
        return;
    }

    constexpr uint32_t kBs = 128;
    constexpr uint32_t kCh = 2;
    auto stereo = ChannelLayout{ChannelFormat::Stereo, kCh};

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());
    auto gid = coord.createGraph({48000, kBs});

    auto inN = createInputNode("in", {stereo, ""});
    inN.sliceHint = "sliceA";
    auto g1 = createGainNode("g1", {stereo, 0.5f, false, false});
    g1.sliceHint = "sliceA";
    auto g2 = createGainNode("g2", {stereo, 0.5f, false, false});
    g2.sliceHint = "sliceB";
    auto outN = createOutputNode("out", {stereo, ""});
    outN.sliceHint = "sliceB";

    coord.addNode(gid, std::move(inN));
    coord.addNode(gid, std::move(g1));
    coord.addNode(gid, std::move(g2));
    coord.addNode(gid, std::move(outN));
    coord.connectNodes(gid, "in", 0, "g1", 0);
    coord.connectNodes(gid, "g1", 0, "g2", 0);
    coord.connectNodes(gid, "g2", 0, "out", 0);

    SliceRecoveryPolicy policy;
    policy.autoRestartOnCrash = true;
    policy.maxRestarts = 2;
    policy.initialBackoffMs = 50;
    policy.maxBackoffMs = 150;
    policy.healthyResetSeconds = 60;
    coord.setSliceRecoveryPolicy(gid, policy);

    std::mutex evMtx;
    std::condition_variable evCv;
    std::vector<GraphHealthEvent> events;
    const uint64_t subId = coord.subscribeGraphEvents(gid, [&](const GraphHealthEvent& ev) {
        std::lock_guard lk(evMtx);
        events.push_back(ev);
        evCv.notify_all();
    });

    auto waitForEventCount = [&](GraphHealthEventType type, size_t minCount, int timeoutMs = 8000) -> bool {
        std::unique_lock lk(evMtx);
        return evCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
            size_t cnt = 0;
            for (const auto& e : events) {
                if (e.type == type) ++cnt;
            }
            return cnt >= minCount;
        });
    };

    coord.activateGraph(gid, SlicingStrategy::Default);
    auto* ring = coord.getAudioRing(gid);
    ASSERT_TRUE(ring != nullptr);

    auto verifyAudioGain = [&](float expected) {
        std::vector<float> ones(kBs * kCh, 1.0f);
        std::vector<float> out(kBs * kCh, 0.0f);
        bool matched = false;
        for (int i = 0; i < 40; ++i) {
            if (!ring->writeInputBlock(ones.data())) {
                // Drain stale output if ring was temporarily full during restart
                if (ring->waitForOutput(std::chrono::milliseconds(50))) {
                    (void)ring->readOutputBlock(out.data());
                }
                continue;
            }
            if (ring->waitForOutput(std::chrono::milliseconds(500)) &&
                ring->readOutputBlock(out.data())) {
                if (std::abs(out[(kBs - 1) * kCh] - expected) < 1e-3f) {
                    matched = true;
                    break;
                }
            }
        }
        ASSERT_TRUE(matched);
    };

    verifyAudioGain(0.25f);

    auto tel0 = coord.getGraphTelemetry(gid);
    ASSERT_EQ(tel0.slices.size(), static_cast<size_t>(2));
    int64_t pidA = 0;
    int64_t pidB = 0;
    std::string sliceIdB;
    for (const auto& s : tel0.slices) {
        bool hasG2 = std::find(s.nodeIds.begin(), s.nodeIds.end(), "g2") != s.nodeIds.end();
        if (hasG2) {
            pidB = s.pid;
            sliceIdB = s.sliceId;
        } else {
            pidA = s.pid;
        }
    }
    ASSERT_TRUE(pidA > 0 && pidB > 0 && !sliceIdB.empty());

    // 1. Kill sliceB externally -> auto-restart must recover sliceB while keeping sliceA untouched
    killProcessHard(pidB);
    ASSERT_TRUE(waitForEventCount(GraphHealthEventType::SliceCrashed, 1));
    ASSERT_TRUE(waitForEventCount(GraphHealthEventType::SliceRestarting, 1));
    ASSERT_TRUE(waitForEventCount(GraphHealthEventType::SliceRestarted, 1));

    auto tel1 = coord.getGraphTelemetry(gid);
    int64_t newPidA = 0;
    int64_t newPidB = 0;
    uint32_t restartsB = 0;
    for (const auto& s : tel1.slices) {
        if (s.sliceId == sliceIdB) {
            newPidB = s.pid;
            restartsB = s.restartCount;
        } else {
            newPidA = s.pid;
        }
    }
    ASSERT_EQ(newPidA, pidA);
    ASSERT_TRUE(newPidB > 0 && newPidB != pidB);
    ASSERT_EQ(restartsB, static_cast<uint32_t>(1));
    verifyAudioGain(0.25f);

    // 2. Manual restartSlice resets consecutive counter and produces a new PID cleanly
    auto manRes = coord.restartSlice(gid, sliceIdB);
    ASSERT_TRUE(manRes.newPid > 0 && manRes.newPid != newPidB);
    verifyAudioGain(0.25f);

    // 3. Crash-loop cap: kill sliceB maxRestarts + 1 times rapidly -> emits SliceFailedPermanently
    int64_t curPidB = manRes.newPid;
    for (uint32_t k = 1; k <= 2; ++k) {
        killProcessHard(curPidB);
        ASSERT_TRUE(waitForEventCount(GraphHealthEventType::SliceRestarted, 2 + k));
        auto telK = coord.getGraphTelemetry(gid);
        for (const auto& s : telK.slices) {
            if (s.sliceId == sliceIdB) curPidB = s.pid;
        }
        ASSERT_TRUE(curPidB > 0);
    }
    // 3rd consecutive crash hits maxRestarts == 2 -> SliceFailedPermanently
    killProcessHard(curPidB);
    ASSERT_TRUE(waitForEventCount(GraphHealthEventType::SliceFailedPermanently, 1));

    coord.deactivateGraph(gid);
    ASSERT_TRUE(waitForEventCount(GraphHealthEventType::GraphDeactivated, 1));
    coord.unsubscribeGraphEvents(gid, subId);
    coord.destroyGraph(gid);
}
