#include "TestFramework.hpp"
#include "AllocationGuard.hpp"
#include <rps/coordinator/PdcInserter.hpp>
#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/coordinator/LatencyCalculator.hpp>

#include <deque>
#include <vector>

using namespace rps::coordinator;

namespace {

ChannelLayout stereo() {
    return {ChannelFormat::Stereo, 2};
}

} // namespace

TEST(DelayNode_ExactSampleDelay_AcrossBlocks) {
    constexpr uint32_t kBlockSize = 8;
    constexpr uint32_t kDelay = 11; // Spans > 1 block

    Graph g({48000, kBlockSize});
    g.addNode(createInputNode("in", {stereo(), ""}));
    g.addNode(createDelayNode("dly", {stereo(), kDelay}));
    g.addNode(createOutputNode("out", {stereo(), ""}));
    g.addEdge("in", 0, "dly", 0);
    g.addEdge("dly", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", AudioBuffer(2, kBlockSize));
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("out", AudioBuffer(2, kBlockSize));

    std::vector<float> capturedL;
    std::vector<float> capturedR;

    // Feed impulse at global sample 3 (block 0, sample 3)
    for (uint32_t b = 0; b < 4; ++b) {
        inputs.at("in").clear();
        if (b == 0) {
            inputs.at("in").channel(0)[3] = 1.0f;
            inputs.at("in").channel(1)[3] = -0.5f;
        }
        outputs.at("out").clear();
        {
            rps::test::ScopedNoAlloc noAlloc;
            exec.processBlock(inputs, outputs);
            ASSERT_EQ(noAlloc.allocations(), static_cast<uint64_t>(0));
        }
        for (uint32_t s = 0; s < kBlockSize; ++s) {
            capturedL.push_back(outputs.at("out").channel(0)[s]);
            capturedR.push_back(outputs.at("out").channel(1)[s]);
        }
    }

    // Impulse must arrive at exact sample 3 + 11 = 14
    for (size_t i = 0; i < capturedL.size(); ++i) {
        float expL = (i == 14) ? 1.0f : 0.0f;
        float expR = (i == 14) ? -0.5f : 0.0f;
        ASSERT_NEAR(capturedL[i], expL, 1e-6f);
        ASSERT_NEAR(capturedR[i], expR, 1e-6f);
    }
}

TEST(DelayNode_ZeroDelay_Passthrough) {
    constexpr uint32_t kBlockSize = 8;
    Graph g({48000, kBlockSize});
    g.addNode(createInputNode("in", {stereo(), ""}));
    g.addNode(createDelayNode("dly", {stereo(), 0}));
    g.addNode(createOutputNode("out", {stereo(), ""}));
    g.addEdge("in", 0, "dly", 0);
    g.addEdge("dly", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", AudioBuffer(2, kBlockSize));
    inputs.at("in").channel(0)[2] = 0.75f;
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("out", AudioBuffer(2, kBlockSize));

    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[2], 0.75f, 1e-6f);
}

TEST(PdcInserter_AsymmetricDiamond_ImpulseAligned) {
    // Parallel diamond:
    //   in -> plugA (10 samples latency) -> mix:0 -> out
    //   in -> gainB (0 samples latency)  -> mix:1 -> out
    // PdcInserter must splice a 10-sample DelayNode between gainB and mix:1.
    constexpr uint32_t kBlockSize = 8;
    constexpr uint32_t kPluginLatency = 10;

    Graph g({48000, kBlockSize});
    g.addNode(createInputNode("in", {stereo(), ""}));
    auto pA = createPluginNode("plugA", {"lat.vst3", "vst3"}, stereo());
    pA.latencySamples = kPluginLatency;
    g.addNode(std::move(pA));
    g.addNode(createGainNode("gainB", {stereo(), 1.0f, false, false}));
    g.addNode(createMixerNode("mix", {stereo(), 2, {1.0f, 1.0f}}));
    g.addNode(createOutputNode("out", {stereo(), ""}));

    g.addEdge("in", 0, "plugA", 0);
    g.addEdge("in", 0, "gainB", 0);
    g.addEdge("plugA", 0, "mix", 0);
    g.addEdge("gainB", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    auto pdc = PdcInserter::insert(g);
    ASSERT_EQ(pdc.insertedCount, 1u);
    ASSERT_EQ(pdc.maxOutputLatency, kPluginLatency);
    ASSERT_TRUE(g.validate().valid);

    // Simulate plugA's 10-sample internal delay in a zero-alloc ring buffer
    std::vector<float> plugRingL(kPluginLatency, 0.0f);
    std::vector<float> plugRingR(kPluginLatency, 0.0f);
    uint32_t plugPos = 0;

    GraphExecutor exec;
    exec.setParallelEnabled(false);
    exec.prepare(g, [&](const std::string& nodeId, const AudioBuffer& in, AudioBuffer& out) -> bool {
        if (nodeId != "plugA") return false;
        for (uint32_t s = 0; s < in.blockSize(); ++s) {
            out.channel(0)[s] = plugRingL[plugPos];
            out.channel(1)[s] = plugRingR[plugPos];
            plugRingL[plugPos] = in.channel(0)[s];
            plugRingR[plugPos] = in.channel(1)[s];
            if (++plugPos == kPluginLatency) plugPos = 0;
        }
        return true;
    });

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", AudioBuffer(2, kBlockSize));
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("out", AudioBuffer(2, kBlockSize));

    std::vector<float> outStream;
    for (uint32_t b = 0; b < 4; ++b) {
        inputs.at("in").clear();
        if (b == 0) {
            inputs.at("in").channel(0)[2] = 1.0f;
            inputs.at("in").channel(1)[2] = 1.0f;
        }
        outputs.at("out").clear();
        exec.processBlock(inputs, outputs);
        for (uint32_t s = 0; s < kBlockSize; ++s) {
            outStream.push_back(outputs.at("out").channel(0)[s]);
        }
    }

    // Both branches arrive simultaneously at sample 2 + 10 = 12, summing to 2.0 (zero comb/echo!)
    for (size_t i = 0; i < outStream.size(); ++i) {
        float expected = (i == 12) ? 2.0f : 0.0f;
        ASSERT_NEAR(outStream[i], expected, 1e-6f);
    }
}

TEST(PdcInserter_EqualLatency_NoOp) {
    Graph g({48000, 128});
    g.addNode(createInputNode("in", {stereo(), ""}));
    auto pA = createPluginNode("pA", {"a.vst3", "vst3"}, stereo());
    pA.latencySamples = 64;
    auto pB = createPluginNode("pB", {"b.vst3", "vst3"}, stereo());
    pB.latencySamples = 64;
    g.addNode(std::move(pA));
    g.addNode(std::move(pB));
    g.addNode(createMixerNode("mix", {stereo(), 2, {1.0f, 1.0f}}));
    g.addNode(createOutputNode("out", {stereo(), ""}));

    g.addEdge("in", 0, "pA", 0);
    g.addEdge("in", 0, "pB", 0);
    g.addEdge("pA", 0, "mix", 0);
    g.addEdge("pB", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    auto pdc = PdcInserter::insert(g);
    ASSERT_EQ(pdc.insertedCount, 0u);
    ASSERT_EQ(pdc.maxOutputLatency, 64u);
}

TEST(PdcInserter_CascadedMixers_AlignsAllStages) {
    // Stage 1: pA (32) + dry (0) -> mix1 (max = 32; inserts 32-sample delay on dry)
    // Stage 2: mix1 -> pC (16, total 48) + direct (0) -> mix2 (max = 48; inserts 48-sample delay on direct)
    Graph g({48000, 128});
    g.addNode(createInputNode("in", {stereo(), ""}));
    auto pA = createPluginNode("pA", {"a.vst3", "vst3"}, stereo());
    pA.latencySamples = 32;
    auto pC = createPluginNode("pC", {"c.vst3", "vst3"}, stereo());
    pC.latencySamples = 16;
    g.addNode(std::move(pA));
    g.addNode(std::move(pC));
    g.addNode(createGainNode("dry", {stereo(), 1.0f, false, false}));
    g.addNode(createGainNode("direct", {stereo(), 1.0f, false, false}));
    g.addNode(createMixerNode("mix1", {stereo(), 2, {1.0f, 1.0f}}));
    g.addNode(createMixerNode("mix2", {stereo(), 2, {1.0f, 1.0f}}));
    g.addNode(createOutputNode("out", {stereo(), ""}));

    g.addEdge("in", 0, "pA", 0);
    g.addEdge("in", 0, "dry", 0);
    g.addEdge("pA", 0, "mix1", 0);
    g.addEdge("dry", 0, "mix1", 1);
    g.addEdge("mix1", 0, "pC", 0);
    g.addEdge("in", 0, "direct", 0);
    g.addEdge("pC", 0, "mix2", 0);
    g.addEdge("direct", 0, "mix2", 1);
    g.addEdge("mix2", 0, "out", 0);

    auto pdc = PdcInserter::insert(g);
    ASSERT_EQ(pdc.insertedCount, 2u);
    ASSERT_EQ(pdc.maxOutputLatency, 48u);
    ASSERT_TRUE(g.validate().valid);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "out"), 48u);
}

TEST(PdcInserter_MultiOutput_AlignsShorterOutput) {
    // Two independent outputs:
    //   in -> dlyA (12 samples) -> outA
    //   in -> gainB (0 samples) -> outB
    // With alignOutputs=true, outB must receive a 12-sample DelayNode so both outputs peak together.
    constexpr uint32_t kBlockSize = 8;
    Graph g({48000, kBlockSize});
    g.addNode(createInputNode("in", {stereo(), ""}));
    g.addNode(createDelayNode("dlyA", {stereo(), 12}));
    g.addNode(createGainNode("gainB", {stereo(), 1.0f, false, false}));
    g.addNode(createOutputNode("outA", {stereo(), ""}));
    g.addNode(createOutputNode("outB", {stereo(), ""}));

    g.addEdge("in", 0, "dlyA", 0);
    g.addEdge("dlyA", 0, "outA", 0);
    g.addEdge("in", 0, "gainB", 0);
    g.addEdge("gainB", 0, "outB", 0);

    auto pdc = PdcInserter::insert(g, /*alignOutputs=*/true);
    ASSERT_EQ(pdc.insertedCount, 1u);
    ASSERT_EQ(pdc.maxOutputLatency, 12u);
    ASSERT_TRUE(g.validate().valid);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "outA"), 12u);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "outB"), 12u);

    GraphExecutor exec;
    exec.setParallelEnabled(false);
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", AudioBuffer(2, kBlockSize));
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("outA", AudioBuffer(2, kBlockSize));
    outputs.emplace("outB", AudioBuffer(2, kBlockSize));

    std::vector<float> streamA, streamB;
    for (uint32_t b = 0; b < 4; ++b) {
        inputs.at("in").clear();
        if (b == 0) {
            inputs.at("in").channel(0)[2] = 1.0f;
            inputs.at("in").channel(1)[2] = 1.0f;
        }
        outputs.at("outA").clear();
        outputs.at("outB").clear();
        exec.processBlock(inputs, outputs);
        for (uint32_t s = 0; s < kBlockSize; ++s) {
            streamA.push_back(outputs.at("outA").channel(0)[s]);
            streamB.push_back(outputs.at("outB").channel(0)[s]);
        }
    }

    for (size_t i = 0; i < streamA.size(); ++i) {
        const float expected = (i == 14) ? 1.0f : 0.0f;
        ASSERT_NEAR(streamA[i], expected, 1e-6f);
        ASSERT_NEAR(streamB[i], expected, 1e-6f);
    }
}

TEST(PdcInserter_StripAndReinsert_DynamicLatencyChange) {
    Graph g({48000, 128});
    g.addNode(createInputNode("in", {stereo(), ""}));
    auto pA = createPluginNode("pA", {"a.vst3", "vst3"}, stereo());
    pA.latencySamples = 10;
    g.addNode(std::move(pA));
    g.addNode(createGainNode("dry", {stereo(), 1.0f, false, false}));
    g.addNode(createMixerNode("mix", {stereo(), 2, {1.0f, 1.0f}}));
    g.addNode(createOutputNode("out", {stereo(), ""}));
    g.addEdge("in", 0, "pA", 0);
    g.addEdge("in", 0, "dry", 0);
    g.addEdge("pA", 0, "mix", 0);
    g.addEdge("dry", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    auto pdc1 = PdcInserter::insert(g);
    ASSERT_EQ(pdc1.insertedCount, 1u);
    ASSERT_EQ(pdc1.maxOutputLatency, 10u);

    // Simulate runtime plugin latency jump: 10 -> 35 samples
    g.findNodeMut("pA")->latencySamples = 35;
    uint32_t stripped = PdcInserter::stripPdcNodes(g);
    ASSERT_EQ(stripped, 1u);
    ASSERT_TRUE(g.validate().valid);

    auto pdc2 = PdcInserter::insert(g);
    ASSERT_EQ(pdc2.insertedCount, 1u);
    ASSERT_EQ(pdc2.maxOutputLatency, 35u);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "out"), 35u);
    const auto* newDelay = g.findNode(pdc2.insertedNodeIds[0]);
    ASSERT_TRUE(newDelay != nullptr && newDelay->delayConfig.has_value());
    ASSERT_EQ(newDelay->delayConfig->delaySamples, 35u);
}

TEST(PdcInserter_DoesNotCrossAlignSendNodes) {
    // Upstream slice with two SendNodes at different latencies must NOT equalize SendNodes;
    // their individual latencies propagate across bridges to downstream convergence nodes.
    Graph g({48000, 128});
    g.addNode(createInputNode("in", {stereo(), ""}));
    g.addNode(createDelayNode("dly", {stereo(), 16}));
    g.addNode(createSendNode("__send_0", {stereo(), "b0"}));
    g.addNode(createSendNode("__send_1", {stereo(), "b1"}));
    g.addEdge("in", 0, "dly", 0);
    g.addEdge("dly", 0, "__send_0", 0);
    g.addEdge("in", 0, "__send_1", 0);

    auto pdc = PdcInserter::insert(g, /*alignOutputs=*/true);
    ASSERT_EQ(pdc.insertedCount, 0u);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "__send_0"), 16u);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "__send_1"), 0u);
}

TEST(PdcInserter_FanInOnSinglePort_AndMultiOutputAlignment) {
    // 1. Three parallel branches (0, 20, 60 smp) converging directly onto outA:0 (no Mixer!)
    //    AND a slower sibling output outB (100 smp) -> outA's branches must ALL end up at 100 smp
    //    with NO chained __pdc_* -> __pdc_* nodes!
    Graph g({48000, 64});
    g.addNode(createInputNode("in", {stereo(), ""}));
    g.addNode(createGainNode("b0", {stereo(), 1.0f, false, false}));
    g.addNode(createDelayNode("b20", {stereo(), 20}));
    g.addNode(createDelayNode("b60", {stereo(), 60}));
    g.addNode(createDelayNode("slowB", {stereo(), 100}));
    g.addNode(createOutputNode("outA", {stereo(), ""}));
    g.addNode(createOutputNode("outB", {stereo(), ""}));

    g.addEdge("in", 0, "b0", 0);
    g.addEdge("in", 0, "b20", 0);
    g.addEdge("in", 0, "b60", 0);
    g.addEdge("b0", 0, "outA", 0);
    g.addEdge("b20", 0, "outA", 0);
    g.addEdge("b60", 0, "outA", 0);

    g.addEdge("in", 0, "slowB", 0);
    g.addEdge("slowB", 0, "outB", 0);

    auto pdc = PdcInserter::insert(g, /*alignOutputs=*/true);
    ASSERT_EQ(pdc.maxOutputLatency, 100u);
    ASSERT_EQ(pdc.insertedCount, 3u); // One PDC delay per branch into outA (100, 80, 40)
    ASSERT_TRUE(g.validate().valid);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "outA"), 100u);
    ASSERT_EQ(LatencyCalculator::computeForOutput(g, "outB"), 100u);

    // Verify no __pdc_* node feeds another __pdc_* node
    for (const auto& e : g.edges()) {
        ASSERT_FALSE(e.sourceNodeId.starts_with("__pdc_") && e.destNodeId.starts_with("__pdc_"));
    }

    // Verify impulse arrives simultaneously on outA (sum=3.0) and outB (1.0) at sample 4 + 100 = 104
    GraphExecutor exec;
    exec.prepare(g);
    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", AudioBuffer(2, 64));
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("outA", AudioBuffer(2, 64));
    outputs.emplace("outB", AudioBuffer(2, 64));

    std::vector<float> streamA, streamB;
    for (uint32_t b = 0; b < 3; ++b) {
        inputs.at("in").clear();
        if (b == 0) {
            inputs.at("in").channel(0)[4] = 1.0f;
            inputs.at("in").channel(1)[4] = 1.0f;
        }
        outputs.at("outA").clear();
        outputs.at("outB").clear();
        exec.processBlock(inputs, outputs);
        for (uint32_t s = 0; s < 64; ++s) {
            streamA.push_back(outputs.at("outA").channel(0)[s]);
            streamB.push_back(outputs.at("outB").channel(0)[s]);
        }
    }
    for (size_t i = 0; i < streamA.size(); ++i) {
        ASSERT_NEAR(streamA[i], (i == 104) ? 3.0f : 0.0f, 1e-5f);
        ASSERT_NEAR(streamB[i], (i == 104) ? 1.0f : 0.0f, 1e-5f);
    }

    // Stripping PDC nodes restores the clean original 3 fan-in edges onto outA:0
    uint32_t stripped = PdcInserter::stripPdcNodes(g);
    ASSERT_EQ(stripped, 3u);
    ASSERT_EQ(g.edgesTo("outA").size(), 3u);
    ASSERT_TRUE(g.validate().valid);
}
