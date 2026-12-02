#include "TestFramework.hpp"
#include <rps/coordinator/Coordinator.hpp>
#include <rps/coordinator/GraphNode.hpp>
#include <rps/coordinator/GraphSerializer.hpp>
#include <rps/coordinator/ProcessSlice.hpp>
#include <rps/audio/SharedAudioRing.hpp>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

using namespace rps::coordinator;

namespace {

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
// Cannot modify active graph
// ---------------------------------------------------------------------------

TEST(Coordinator_CannotModifyActiveGraph) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    coord.addNode(gId, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    coord.addNode(gId, createGainNode("gain", {{ChannelFormat::Stereo, 2}, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);
    coord.activateGraph(gId);

    ASSERT_THROWS(coord.addNode(gId, createGainNode("g2", {{ChannelFormat::Stereo, 2}, 1.0f, false, false})));
    ASSERT_THROWS(coord.removeNode(gId, "gain"));
    ASSERT_THROWS(coord.connectNodes(gId, "in", 0, "out", 0));

    coord.deactivateGraph(gId);
}

// ---------------------------------------------------------------------------
// Serialize / Deserialize round-trip
// ---------------------------------------------------------------------------

TEST(Coordinator_SerializeDeserialize) {
    Coordinator coord;
    auto gId = coord.createGraph({48000, 128});
    coord.addNode(gId, createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    coord.addNode(gId, createGainNode("gain", {{ChannelFormat::Stereo, 2}, 0.5f, false, false}));
    coord.addNode(gId, createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    coord.connectNodes(gId, "in", 0, "gain", 0);
    coord.connectNodes(gId, "gain", 0, "out", 0);

    auto json = coord.serializeGraph(gId);
    ASSERT_TRUE(!json.empty());

    auto gId2 = coord.deserializeGraph(json);
    ASSERT_TRUE(!gId2.empty());
    ASSERT_TRUE(gId != gId2);

    auto info = coord.getGraphInfo(gId2);
    ASSERT_EQ(info.nodeCount, static_cast<uint32_t>(3));
    ASSERT_EQ(info.edgeCount, static_cast<uint32_t>(2));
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
