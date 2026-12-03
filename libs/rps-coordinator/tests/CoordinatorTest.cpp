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
