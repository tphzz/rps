#include "TestFramework.hpp"
#include <rps/coordinator/GraphSlicer.hpp>
#include <rps/coordinator/GraphNode.hpp>

using namespace rps::coordinator;

// Helper: build a simple chain: in → plugin → out
static Graph makeSimpleChain(const std::string& pluginHint = "") {
    Graph g({48000, 128});
    auto in = createInputNode("in", {{ChannelFormat::Stereo, 2}, ""});
    g.addNode(std::move(in));
    auto plug = createPluginNode("eq", {"/path/eq.vst3", "vst3"}, {ChannelFormat::Stereo, 2});
    plug.sliceHint = pluginHint;
    g.addNode(std::move(plug));
    auto out = createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""});
    g.addNode(std::move(out));
    g.addEdge("in", 0, "eq", 0);
    g.addEdge("eq", 0, "out", 0);
    return g;
}

// Helper: build a 2-plugin chain with different slice hints
// in → pluginA → pluginB → out
static Graph makeTwoPluginChain(const std::string& hintA = "",
                                 const std::string& hintB = "") {
    Graph g({48000, 128});
    g.addNode(createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    auto pa = createPluginNode("plugA", {"/path/a.vst3", "vst3"}, {ChannelFormat::Stereo, 2});
    pa.sliceHint = hintA;
    g.addNode(std::move(pa));
    auto pb = createPluginNode("plugB", {"/path/b.vst3", "vst3"}, {ChannelFormat::Stereo, 2});
    pb.sliceHint = hintB;
    g.addNode(std::move(pb));
    g.addNode(createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    g.addEdge("in", 0, "plugA", 0);
    g.addEdge("plugA", 0, "plugB", 0);
    g.addEdge("plugB", 0, "out", 0);
    return g;
}

// Helper: build a diamond graph
// in → plugA → mixer → out
// in → plugB → mixer
static Graph makeDiamond(const std::string& hintA = "",
                          const std::string& hintB = "") {
    Graph g({48000, 128});
    g.addNode(createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    auto pa = createPluginNode("plugA", {"/path/a.vst3", "vst3"}, {ChannelFormat::Stereo, 2});
    pa.sliceHint = hintA;
    g.addNode(std::move(pa));
    auto pb = createPluginNode("plugB", {"/path/b.vst3", "vst3"}, {ChannelFormat::Stereo, 2});
    pb.sliceHint = hintB;
    g.addNode(std::move(pb));
    g.addNode(createMixerNode("mixer", {{ChannelFormat::Stereo, 2}, 2, {1.0f, 1.0f}}));
    g.addNode(createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    g.addEdge("in", 0, "plugA", 0);
    g.addEdge("in", 0, "plugB", 0);
    g.addEdge("plugA", 0, "mixer", 0);
    g.addEdge("plugB", 0, "mixer", 1);
    g.addEdge("mixer", 0, "out", 0);
    return g;
}

// ---------------------------------------------------------------------------
// Performance strategy — entire graph stays in one slice
// ---------------------------------------------------------------------------

TEST(GraphSlicer_Performance_SingleSlice) {
    auto g = makeTwoPluginChain("slice1", "slice2");
    auto result = sliceGraph(g, SlicingStrategy::Performance);
    ASSERT_TRUE(result.isSingleSlice());
    ASSERT_EQ(result.slices.size(), static_cast<size_t>(1));
    ASSERT_EQ(result.bridges.size(), static_cast<size_t>(0));
    ASSERT_EQ(result.slices[0].nodeCount(), g.nodeCount());
}

// ---------------------------------------------------------------------------
// Default strategy — same hint = same slice
// ---------------------------------------------------------------------------

TEST(GraphSlicer_Default_SameHint_SingleSlice) {
    auto g = makeTwoPluginChain("slice1", "slice1");
    auto result = sliceGraph(g, SlicingStrategy::Default);
    // Same hint → everything in one slice
    ASSERT_TRUE(result.isSingleSlice());
    ASSERT_EQ(result.bridges.size(), static_cast<size_t>(0));
}

TEST(GraphSlicer_Default_DifferentHints_TwoSlices) {
    auto g = makeTwoPluginChain("sliceA", "sliceB");
    auto result = sliceGraph(g, SlicingStrategy::Default);
    ASSERT_EQ(result.slices.size(), static_cast<size_t>(2));
    // One bridge between the two slices (plugA → plugB cross-slice edge)
    ASSERT_TRUE(result.bridges.size() >= 1);
    // Each slice should have at least the plugin + send/recv node
    for (const auto& slice : result.slices) {
        ASSERT_TRUE(slice.nodeCount() >= 2);
    }
}

TEST(GraphSlicer_Default_EmptyHint_MainSlice) {
    // Both plugins have empty hint → all in main slice
    auto g = makeTwoPluginChain("", "");
    auto result = sliceGraph(g, SlicingStrategy::Default);
    ASSERT_TRUE(result.isSingleSlice());
}

// ---------------------------------------------------------------------------
// CrashIsolation strategy — one slice per plugin
// ---------------------------------------------------------------------------

TEST(GraphSlicer_CrashIsolation_TwoPlugins_TwoSlices) {
    auto g = makeTwoPluginChain();
    auto result = sliceGraph(g, SlicingStrategy::CrashIsolation);
    ASSERT_EQ(result.slices.size(), static_cast<size_t>(2));
    ASSERT_TRUE(result.bridges.size() >= 1);
}

TEST(GraphSlicer_CrashIsolation_Diamond_TwoSlices) {
    auto g = makeDiamond();
    auto result = sliceGraph(g, SlicingStrategy::CrashIsolation);
    ASSERT_EQ(result.slices.size(), static_cast<size_t>(2));
    // At least 2 bridges: in→plugA and in→plugB are in different slices
    ASSERT_TRUE(result.bridges.size() >= 1);
}

// ---------------------------------------------------------------------------
// Bridge correctness — Send/Receive node properties
// ---------------------------------------------------------------------------

TEST(GraphSlicer_BridgeHasSendAndReceive) {
    auto g = makeTwoPluginChain("sliceA", "sliceB");
    auto result = sliceGraph(g, SlicingStrategy::Default);

    for (const auto& bridge : result.bridges) {
        // Send node exists in source slice
        const auto* sendNode = result.slices[bridge.sourceSlice].findNode(bridge.sendNodeId);
        ASSERT_TRUE(sendNode != nullptr);
        ASSERT_EQ(sendNode->type, NodeType::Send);

        // Receive node exists in dest slice
        const auto* recvNode = result.slices[bridge.destSlice].findNode(bridge.receiveNodeId);
        ASSERT_TRUE(recvNode != nullptr);
        ASSERT_EQ(recvNode->type, NodeType::Receive);

        // SHM names match
        ASSERT_TRUE(sendNode->sendConfig.has_value());
        ASSERT_TRUE(recvNode->receiveConfig.has_value());
        ASSERT_EQ(sendNode->sendConfig->shmName, bridge.shmName);
        ASSERT_EQ(recvNode->receiveConfig->shmName, bridge.shmName);
    }
}

// ---------------------------------------------------------------------------
// Edge case: no plugins
// ---------------------------------------------------------------------------

TEST(GraphSlicer_NoPlugins_SingleSlice) {
    Graph g({48000, 128});
    g.addNode(createInputNode("in", {{ChannelFormat::Stereo, 2}, ""}));
    g.addNode(createGainNode("gain", {{ChannelFormat::Stereo, 2}, 0.5f, false, false}));
    g.addNode(createOutputNode("out", {{ChannelFormat::Stereo, 2}, ""}));
    g.addEdge("in", 0, "gain", 0);
    g.addEdge("gain", 0, "out", 0);

    auto result = sliceGraph(g, SlicingStrategy::CrashIsolation);
    ASSERT_TRUE(result.isSingleSlice());
}

// ---------------------------------------------------------------------------
// Single plugin — CrashIsolation should still be one slice
// ---------------------------------------------------------------------------

TEST(GraphSlicer_CrashIsolation_SinglePlugin_OneSlice) {
    auto g = makeSimpleChain();
    auto result = sliceGraph(g, SlicingStrategy::CrashIsolation);
    ASSERT_TRUE(result.isSingleSlice());
    ASSERT_FALSE(result.hasSliceCycle());
}

// ---------------------------------------------------------------------------
// Determinism, prefix-scoped bridge names, and slice-DAG cycle detection
// ---------------------------------------------------------------------------

TEST(GraphSlicer_Deterministic_Diamond_Acyclic) {
    auto g = makeDiamond();
    auto r1 = sliceGraph(g, SlicingStrategy::CrashIsolation, "g0_a1b2c3");
    auto r2 = sliceGraph(g, SlicingStrategy::CrashIsolation, "g0_a1b2c3");

    ASSERT_EQ(r1.slices.size(), static_cast<size_t>(2));
    ASSERT_FALSE(r1.hasSliceCycle());
    ASSERT_EQ(r1.bridges.size(), r2.bridges.size());
    ASSERT_TRUE(r1.bridges.size() >= 2);

    for (size_t i = 0; i < r1.bridges.size(); ++i) {
        ASSERT_EQ(r1.bridges[i].sourceSlice, r2.bridges[i].sourceSlice);
        ASSERT_EQ(r1.bridges[i].destSlice, r2.bridges[i].destSlice);
        ASSERT_EQ(r1.bridges[i].shmName, r2.bridges[i].shmName);
        ASSERT_TRUE(r1.bridges[i].shmName.starts_with("g0_a1b2c3_b"));
        // Bridges on a diamond must flow strictly forward (no slice cycles)
        ASSERT_TRUE(r1.bridges[i].sourceSlice < r1.bridges[i].destSlice);
    }
}

TEST(GraphSlicer_BridgePrefix_NoCollisions) {
    auto g = makeTwoPluginChain("sliceA", "sliceB");
    auto r1 = sliceGraph(g, SlicingStrategy::Default, "g0_111111");
    auto r2 = sliceGraph(g, SlicingStrategy::Default, "g1_222222");

    ASSERT_EQ(r1.bridges.size(), static_cast<size_t>(1));
    ASSERT_EQ(r2.bridges.size(), static_cast<size_t>(1));
    ASSERT_TRUE(r1.bridges[0].shmName != r2.bridges[0].shmName);
    ASSERT_TRUE(r1.bridges[0].shmName.starts_with("g0_111111_b"));
    ASSERT_TRUE(r2.bridges[0].shmName.starts_with("g1_222222_b"));
}

TEST(GraphSlicer_CyclicSliceHints_Detected) {
    // in -> plugA(hint="A") -> plugB(hint="B") -> plugC(hint="A") -> out
    // Forces Slice A -> Slice B -> Slice A, which is a cycle between slices.
    Graph g({48000, 128});
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    g.addNode(createInputNode("in", {stereo, ""}));
    auto pa = createPluginNode("plugA", {"/path/a.vst3", "vst3"}, stereo);
    pa.sliceHint = "A";
    g.addNode(std::move(pa));
    auto pb = createPluginNode("plugB", {"/path/b.vst3", "vst3"}, stereo);
    pb.sliceHint = "B";
    g.addNode(std::move(pb));
    auto pc = createPluginNode("plugC", {"/path/c.vst3", "vst3"}, stereo);
    pc.sliceHint = "A";
    g.addNode(std::move(pc));
    g.addNode(createOutputNode("out", {stereo, ""}));

    g.addEdge("in", 0, "plugA", 0);
    g.addEdge("plugA", 0, "plugB", 0);
    g.addEdge("plugB", 0, "plugC", 0);
    g.addEdge("plugC", 0, "out", 0);

    auto result = sliceGraph(g, SlicingStrategy::Default, "g0_cyc");
    ASSERT_EQ(result.slices.size(), static_cast<size_t>(2));
    ASSERT_TRUE(result.hasSliceCycle());
}

TEST(GraphSlicer_StableSliceKeysAndBridgeReuse) {
    // in -> plugA -> plugB -> out (CrashIsolation)
    auto g = makeTwoPluginChain();
    uint32_t nextIdx = 0;
    auto r1 = sliceGraph(g, SlicingStrategy::CrashIsolation, "g0_abcde", {}, &nextIdx);
    ASSERT_EQ(r1.slices.size(), static_cast<size_t>(2));
    ASSERT_EQ(r1.sliceKeys.size(), static_cast<size_t>(2));
    ASSERT_EQ(r1.sliceKeys[0], std::string("plugin:plugA"));
    ASSERT_EQ(r1.sliceKeys[1], std::string("plugin:plugB"));
    ASSERT_EQ(r1.bridges.size(), static_cast<size_t>(1));
    ASSERT_EQ(r1.bridges[0].shmName, std::string("g0_abcde_b0"));
    ASSERT_EQ(nextIdx, 1u);

    // Add plugC after plugB: in -> plugA -> plugB -> plugC -> out
    // Bridge plugA->plugB MUST reuse "g0_abcde_b0", while plugB->plugC gets "g0_abcde_b1"
    std::unordered_map<std::string, std::string> reuse;
    for (const auto& b : r1.bridges) {
        reuse[b.logicalKey()] = b.shmName;
    }
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    g.addNode(createPluginNode("plugC", {"/path/c.vst3", "vst3"}, stereo));
    // Rewire plugB -> plugC -> out
    for (const auto& e : g.edges()) {
        if (e.sourceNodeId == "plugB" && e.destNodeId == "out") {
            g.removeEdge(e.id);
            break;
        }
    }
    g.addEdge("plugB", 0, "plugC", 0);
    g.addEdge("plugC", 0, "out", 0);

    auto r2 = sliceGraph(g, SlicingStrategy::CrashIsolation, "g0_abcde", reuse, &nextIdx);
    ASSERT_EQ(r2.slices.size(), static_cast<size_t>(3));
    ASSERT_EQ(r2.sliceKeys[0], std::string("plugin:plugA"));
    ASSERT_EQ(r2.sliceKeys[1], std::string("plugin:plugB"));
    ASSERT_EQ(r2.sliceKeys[2], std::string("plugin:plugC"));
    ASSERT_EQ(r2.bridges.size(), static_cast<size_t>(2));
    ASSERT_EQ(r2.bridges[0].shmName, std::string("g0_abcde_b0")); // Reused!
    ASSERT_EQ(r2.bridges[1].shmName, std::string("g0_abcde_b1")); // Monotonic new!
    ASSERT_EQ(nextIdx, 2u);
}

TEST(GraphSlicer_DisconnectedOutputColocatesWithInput) {
    // Dormant plugA (slice 0) + wired in -> plugB (slice 1), disconnected out
    Graph g({48000, 128});
    ChannelLayout stereo{ChannelFormat::Stereo, 2};
    g.addNode(createInputNode("in", {stereo, ""}));
    g.addNode(createPluginNode("plugA", {"/path/a.vst3", "vst3"}, stereo));
    g.addNode(createPluginNode("plugB", {"/path/b.vst3", "vst3"}, stereo));
    g.addNode(createOutputNode("out", {stereo, ""}));
    g.addEdge("in", 0, "plugB", 0);

    auto res = sliceGraph(g, SlicingStrategy::CrashIsolation);
    ASSERT_EQ(res.slices.size(), static_cast<size_t>(2));
    // Whichever slice owns "in" must also own disconnected "out"
    size_t inSlice = 99, outSlice = 99;
    for (size_t i = 0; i < res.slices.size(); ++i) {
        if (res.slices[i].findNode("in")) inSlice = i;
        if (res.slices[i].findNode("out")) outSlice = i;
    }
    ASSERT_TRUE(inSlice < 2);
    ASSERT_EQ(inSlice, outSlice);
}
