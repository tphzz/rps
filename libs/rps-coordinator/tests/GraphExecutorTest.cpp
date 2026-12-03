#include "TestFramework.hpp"
#include "AllocationGuard.hpp"
#include <atomic>
#include <cmath>
#include <thread>
#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/coordinator/Graph.hpp>
#include <rps/coordinator/GraphNode.hpp>
#include <rps/coordinator/AudioBuffer.hpp>

using namespace rps::coordinator;

namespace {

ChannelLayout stereoLayout() {
    return {ChannelFormat::Stereo, 2};
}

constexpr uint32_t kBlockSize = 8;

AudioBuffer makeTestBuffer(float value) {
    AudioBuffer buf(2, kBlockSize);
    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            buf.channel(ch)[i] = value;
        }
    }
    return buf;
}

/// Pre-allocate an output map for "out" node (required by processOutputNode).
std::unordered_map<std::string, AudioBuffer> makeOutputMap(uint32_t channels = 2) {
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("out", AudioBuffer(channels, kBlockSize));
    return outputs;
}

} // anonymous namespace

TEST(GraphExecutor_Passthrough) {
    // input -> output (direct passthrough)
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    ASSERT_TRUE(outputs.contains("out"));
    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 1.0f, 1e-6);
        }
    }
}

TEST(GraphExecutor_GainNode) {
    // input -> gain(0.5) -> output
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createGainNode("gain", {stereoLayout(), 0.5f, false, false}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "gain", 0);
    g.addEdge("gain", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    ASSERT_TRUE(outputs.contains("out"));
    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 0.5f, 1e-6);
        }
    }
}

TEST(GraphExecutor_GainNode_Mute) {
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createGainNode("gain", {stereoLayout(), 1.0f, true, false})); // mute=true
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "gain", 0);
    g.addEdge("gain", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 0.0f, 1e-6);
        }
    }
}

TEST(GraphExecutor_GainNode_Bypass) {
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createGainNode("gain", {stereoLayout(), 0.5f, false, true})); // bypass=true
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "gain", 0);
    g.addEdge("gain", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    // Bypass should pass audio through unmodified (gain = 0.5 but bypassed)
    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 1.0f, 1e-6);
        }
    }
}

TEST(GraphExecutor_MixerNode_SumsInputs) {
    // in1(1.0) -> mixer -> output
    // in2(2.0) -> mixer -> output
    // Expected: 3.0 per sample
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in1", {stereoLayout(), ""}));
    g.addNode(createInputNode("in2", {stereoLayout(), ""}));
    MixerNodeConfig mixCfg;
    mixCfg.outputLayout = stereoLayout();
    mixCfg.numInputs = 2;
    g.addNode(createMixerNode("mix", mixCfg));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in1", 0, "mix", 0);
    g.addEdge("in2", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in1", makeTestBuffer(1.0f));
    inputs.emplace("in2", makeTestBuffer(2.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 3.0f, 1e-6);
        }
    }
}

TEST(GraphExecutor_MixerNode_WithGains) {
    // in1(1.0) * 0.5 + in2(1.0) * 0.3 = 0.8
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in1", {stereoLayout(), ""}));
    g.addNode(createInputNode("in2", {stereoLayout(), ""}));
    MixerNodeConfig mixCfg;
    mixCfg.outputLayout = stereoLayout();
    mixCfg.numInputs = 2;
    mixCfg.inputGains = {0.5f, 0.3f};
    g.addNode(createMixerNode("mix", mixCfg));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in1", 0, "mix", 0);
    g.addEdge("in2", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in1", makeTestBuffer(1.0f));
    inputs.emplace("in2", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 0.8f, 1e-5);
        }
    }
}

TEST(GraphExecutor_FanOut_GainAndMixer) {
    // input(1.0) -> gain(0.5) -> mixer -> output
    // input(1.0) ------------>  mixer -> output
    // Expected: 0.5 + 1.0 = 1.5
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createGainNode("gain", {stereoLayout(), 0.5f, false, false}));
    MixerNodeConfig mixCfg;
    mixCfg.outputLayout = stereoLayout();
    mixCfg.numInputs = 2;
    g.addNode(createMixerNode("mix", mixCfg));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "gain", 0);
    g.addEdge("gain", 0, "mix", 0);
    g.addEdge("in", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 1.5f, 1e-5);
        }
    }
}

TEST(GraphExecutor_PluginCallback) {
    // input -> plugin (doubles audio) -> output
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createPluginNode("plugin", {"test.vst3", "vst3"}, stereoLayout()));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "plugin", 0);
    g.addEdge("plugin", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g, [](const std::string& /*nodeId*/,
                       const AudioBuffer& input,
                       AudioBuffer& output) -> bool {
        // Simple "plugin" that doubles the audio
        for (uint32_t ch = 0; ch < input.numChannels(); ++ch) {
            for (uint32_t i = 0; i < input.blockSize(); ++i) {
                output.channel(ch)[i] = input.channel(ch)[i] * 2.0f;
            }
        }
        return true;
    });

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 2.0f, 1e-6);
        }
    }
}

TEST(GraphExecutor_ChannelRouter) {
    // 4-channel input -> router (take channels 0,1) -> stereo output
    ChannelLayout quadLayout{ChannelFormat::Quad, 4};
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {quadLayout, ""}));
    ChannelRouterNodeConfig routerCfg;
    routerCfg.inputLayout = quadLayout;
    routerCfg.outputLayout = stereoLayout();
    routerCfg.routing = {0, 1};
    g.addNode(createChannelRouterNode("router", routerCfg));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "router", 0);
    g.addEdge("router", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    AudioBuffer input(4, kBlockSize);
    for (uint32_t i = 0; i < kBlockSize; ++i) {
        input.channel(0)[i] = 1.0f;  // L
        input.channel(1)[i] = 2.0f;  // R
        input.channel(2)[i] = 3.0f;  // Ls
        input.channel(3)[i] = 4.0f;  // Rs
    }

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", std::move(input));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    // Output should be channels 0 and 1 from the input
    for (uint32_t i = 0; i < kBlockSize; ++i) {
        ASSERT_NEAR(outputs["out"].channel(0)[i], 1.0f, 1e-6); // L
        ASSERT_NEAR(outputs["out"].channel(1)[i], 2.0f, 1e-6); // R
    }
}

TEST(GraphExecutor_TwoPluginsInSeries) {
    // input -> plugin_a (×2) -> plugin_b (×3) -> output
    // Expected: 1.0 × 2 × 3 = 6.0
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createPluginNode("pA", {"a.vst3", "vst3"}, stereoLayout()));
    g.addNode(createPluginNode("pB", {"b.vst3", "vst3"}, stereoLayout()));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "pA", 0);
    g.addEdge("pA", 0, "pB", 0);
    g.addEdge("pB", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g, [](const std::string& nodeId,
                       const AudioBuffer& input,
                       AudioBuffer& output) -> bool {
        float multiplier = (nodeId == "pA") ? 2.0f : 3.0f;
        for (uint32_t ch = 0; ch < input.numChannels(); ++ch) {
            for (uint32_t i = 0; i < input.blockSize(); ++i) {
                output.channel(ch)[i] = input.channel(ch)[i] * multiplier;
            }
        }
        return true;
    });

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 6.0f, 1e-5);
        }
    }
}

TEST(GraphExecutor_NotPreparedThrows) {
    GraphExecutor exec;
    std::unordered_map<std::string, AudioBuffer> inputs, outputs;
    ASSERT_THROWS(exec.processBlock(inputs, outputs));
}

// ---------------------------------------------------------------------------
// Phase 5: Parallel executor tests
// ---------------------------------------------------------------------------

TEST(GraphExecutor_DiamondGraph_ParallelMatchesSerial) {
    // in(1.0) -> gain_a(×0.5) -> mixer -> out
    // in(1.0) -> gain_b(×0.3) -> mixer -> out
    // Expected: 0.5 + 0.3 = 0.8

    auto buildDiamond = []() {
        Graph g(Graph::Config{48000, kBlockSize});
        g.addNode(createInputNode("in", {stereoLayout(), ""}));
        g.addNode(createGainNode("gain_a", {stereoLayout(), 0.5f, false, false}));
        g.addNode(createGainNode("gain_b", {stereoLayout(), 0.3f, false, false}));
        MixerNodeConfig mixCfg;
        mixCfg.outputLayout = stereoLayout();
        mixCfg.numInputs = 2;
        g.addNode(createMixerNode("mix", mixCfg));
        g.addNode(createOutputNode("out", {stereoLayout(), ""}));
        g.addEdge("in", 0, "gain_a", 0);
        g.addEdge("in", 0, "gain_b", 0);
        g.addEdge("gain_a", 0, "mix", 0);
        g.addEdge("gain_b", 0, "mix", 1);
        g.addEdge("mix", 0, "out", 0);
        return g;
    };

    // Serial execution
    auto g1 = buildDiamond();
    GraphExecutor serialExec;
    serialExec.setParallelEnabled(false);
    serialExec.prepare(g1);
    ASSERT_FALSE(serialExec.isParallel());

    std::unordered_map<std::string, AudioBuffer> inputs1;
    inputs1.emplace("in", makeTestBuffer(1.0f));
    auto serialOutputs = makeOutputMap();
    serialExec.processBlock(inputs1, serialOutputs);

    // Parallel execution
    auto g2 = buildDiamond();
    GraphExecutor parallelExec;
    parallelExec.setParallelEnabled(true);
    parallelExec.setThreadCount(2);
    parallelExec.prepare(g2);
    ASSERT_TRUE(parallelExec.isParallel());

    std::unordered_map<std::string, AudioBuffer> inputs2;
    inputs2.emplace("in", makeTestBuffer(1.0f));
    auto parallelOutputs = makeOutputMap();
    parallelExec.processBlock(inputs2, parallelOutputs);

    // Results must match bit-for-bit
    ASSERT_TRUE(serialOutputs.contains("out"));
    ASSERT_TRUE(parallelOutputs.contains("out"));
    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(serialOutputs["out"].channel(ch)[i],
                        parallelOutputs["out"].channel(ch)[i], 1e-7);
            ASSERT_NEAR(serialOutputs["out"].channel(ch)[i], 0.8f, 1e-5);
        }
    }
}

TEST(GraphExecutor_WideGraph_8Chains) {
    // 8 parallel input->gain chains merging at a mixer -> output
    // Each gain multiplies by (i+1)*0.1: 0.1, 0.2, ..., 0.8
    // Expected sum: 0.1+0.2+...+0.8 = 3.6
    Graph g(Graph::Config{48000, kBlockSize});

    MixerNodeConfig mixCfg;
    mixCfg.outputLayout = stereoLayout();
    mixCfg.numInputs = 8;
    g.addNode(createMixerNode("mix", mixCfg));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("mix", 0, "out", 0);

    for (int i = 0; i < 8; ++i) {
        auto inId = "in" + std::to_string(i);
        auto gId = "g" + std::to_string(i);
        float gain = static_cast<float>(i + 1) * 0.1f;
        g.addNode(createInputNode(inId, {stereoLayout(), ""}));
        g.addNode(createGainNode(gId, {stereoLayout(), gain, false, false}));
        g.addEdge(inId, 0, gId, 0);
        g.addEdge(gId, 0, "mix", static_cast<uint32_t>(i));
    }

    GraphExecutor exec;
    exec.setParallelEnabled(true);
    exec.setThreadCount(4);
    exec.prepare(g);
    ASSERT_TRUE(exec.isParallel());

    // Wavefronts should have parallel branches
    auto& waves = exec.wavefronts();
    ASSERT_TRUE(waves.size() >= 3u); // at least: inputs, gains, mixer+out

    std::unordered_map<std::string, AudioBuffer> inputs;
    for (int i = 0; i < 8; ++i) {
        inputs.emplace("in" + std::to_string(i), makeTestBuffer(1.0f));
    }

    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    ASSERT_TRUE(outputs.contains("out"));
    float expected = 0.1f + 0.2f + 0.3f + 0.4f + 0.5f + 0.6f + 0.7f + 0.8f;
    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], expected, 1e-4);
        }
    }
}

TEST(GraphExecutor_SerialFallback_SimpleChain) {
    // A simple chain should auto-detect as serial (no parallel overhead)
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createGainNode("gain", {stereoLayout(), 0.5f, false, false}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "gain", 0);
    g.addEdge("gain", 0, "out", 0);

    GraphExecutor exec;
    exec.setParallelEnabled(true); // allow parallel, but graph is serial
    exec.prepare(g);
    ASSERT_FALSE(exec.isParallel()); // should auto-detect serial

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(1.0f));
    auto outputs = makeOutputMap();
    exec.processBlock(inputs, outputs);

    for (uint32_t ch = 0; ch < 2; ++ch) {
        for (uint32_t i = 0; i < kBlockSize; ++i) {
            ASSERT_NEAR(outputs["out"].channel(ch)[i], 0.5f, 1e-6);
        }
    }
}

TEST(GraphExecutor_ParallelPlugin_MultiBlock) {
    // Diamond with plugin callbacks, run multiple blocks to stress the thread pool
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createPluginNode("pA", {"a.vst3", "vst3"}, stereoLayout()));
    g.addNode(createPluginNode("pB", {"b.vst3", "vst3"}, stereoLayout()));
    MixerNodeConfig mixCfg;
    mixCfg.outputLayout = stereoLayout();
    mixCfg.numInputs = 2;
    g.addNode(createMixerNode("mix", mixCfg));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "pA", 0);
    g.addEdge("in", 0, "pB", 0);
    g.addEdge("pA", 0, "mix", 0);
    g.addEdge("pB", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    GraphExecutor exec;
    exec.setParallelEnabled(true);
    exec.setThreadCount(2);
    exec.prepare(g, [](const std::string& nodeId,
                       const AudioBuffer& input,
                       AudioBuffer& output) -> bool {
        float mult = (nodeId == "pA") ? 2.0f : 3.0f;
        for (uint32_t ch = 0; ch < input.numChannels(); ++ch) {
            for (uint32_t i = 0; i < input.blockSize(); ++i) {
                output.channel(ch)[i] = input.channel(ch)[i] * mult;
            }
        }
        return true;
    });
    ASSERT_TRUE(exec.isParallel());

    // Run 100 blocks to stress the thread pool
    for (int block = 0; block < 100; ++block) {
        std::unordered_map<std::string, AudioBuffer> inputs;
        inputs.emplace("in", makeTestBuffer(1.0f));
        auto outputs = makeOutputMap();
        exec.processBlock(inputs, outputs);

        // Expected: 1.0*2 + 1.0*3 = 5.0
        ASSERT_TRUE(outputs.contains("out"));
        for (uint32_t ch = 0; ch < 2; ++ch) {
            for (uint32_t i = 0; i < kBlockSize; ++i) {
                ASSERT_NEAR(outputs["out"].channel(ch)[i], 5.0f, 1e-5);
            }
        }
    }
}

TEST(GraphExecutor_ParallelWaves_MultiBlock) {
    // Consecutive waves with 8/8/4/4 nodes; eight workers also exercise idle workers.
    for (uint32_t threadCount : {1u, 2u, 8u}) {
        Graph g(Graph::Config{48000, kBlockSize});
        MixerNodeConfig masterConfig;
        masterConfig.outputLayout = stereoLayout();
        masterConfig.numInputs = 4;
        g.addNode(createMixerNode("master", masterConfig));
        g.addNode(createOutputNode("out", {stereoLayout(), ""}));
        g.addEdge("master", 0, "out", 0);

        std::unordered_map<std::string, AudioBuffer> inputs;
        for (uint32_t branch = 0; branch < 8; ++branch) {
            auto inputId = "in" + std::to_string(branch);
            auto pluginId = "p" + std::to_string(branch);
            g.addNode(createInputNode(inputId, {stereoLayout(), ""}));
            g.addNode(createPluginNode(pluginId, {"test.clap", "clap"}, stereoLayout()));
            g.addEdge(inputId, 0, pluginId, 0);
            inputs.emplace(inputId, makeTestBuffer(0.0f));
        }
        for (uint32_t pair = 0; pair < 4; ++pair) {
            auto mixerId = "mix" + std::to_string(pair);
            auto pluginId = "q" + std::to_string(pair);
            MixerNodeConfig pairConfig;
            pairConfig.outputLayout = stereoLayout();
            pairConfig.numInputs = 2;
            g.addNode(createMixerNode(mixerId, pairConfig));
            g.addNode(createPluginNode(pluginId, {"test.clap", "clap"}, stereoLayout()));
            g.addEdge("p" + std::to_string(pair * 2), 0, mixerId, 0);
            g.addEdge("p" + std::to_string(pair * 2 + 1), 0, mixerId, 1);
            g.addEdge(mixerId, 0, pluginId, 0);
            g.addEdge(pluginId, 0, "master", pair);
        }

        std::atomic<uint32_t> pluginCalls{0};
        GraphExecutor exec;
        exec.setThreadCount(threadCount);
        exec.prepare(g, [&](const std::string& nodeId, const AudioBuffer& input,
                            AudioBuffer& output) {
            if (nodeId == "p0" || nodeId == "q0") {
                std::this_thread::yield();
            }
            for (uint32_t channel = 0; channel < input.numChannels(); ++channel) {
                for (uint32_t sample = 0; sample < input.blockSize(); ++sample) {
                    output.channel(channel)[sample] = input.channel(channel)[sample];
                }
            }
            pluginCalls.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
        ASSERT_TRUE(exec.isParallel());
        auto outputs = makeOutputMap();

        for (uint32_t block = 0; block < 512; ++block) {
            float value = static_cast<float>(block % 16 + 1);
            for (auto& [_, buffer] : inputs) {
                for (uint32_t channel = 0; channel < buffer.numChannels(); ++channel) {
                    for (uint32_t sample = 0; sample < buffer.blockSize(); ++sample) {
                        buffer.channel(channel)[sample] = value;
                    }
                }
            }
            exec.processBlock(inputs, outputs);
            ASSERT_EQ(pluginCalls.load(std::memory_order_relaxed), (block + 1) * 12);
            for (uint32_t channel = 0; channel < 2; ++channel) {
                for (uint32_t sample = 0; sample < kBlockSize; ++sample) {
                    ASSERT_NEAR(outputs.at("out").channel(channel)[sample], value * 8.0f, 1e-5);
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Slice 3: Speaker-layout-aware ITU-R BS.775-3 downmix tests
// ---------------------------------------------------------------------------

TEST(GraphExecutor_Downmix_51ToStereo_ITU) {
    // 5.1 layout: 0:L, 1:C, 2:R, 3:LFE, 4:Ls, 5:Rs
    // ITU-R BS.775-3: L_out = L + 0.7071*C + 0.7071*Ls, R_out = R + 0.7071*C + 0.7071*Rs (LFE omitted)
    ChannelLayout layout51{ChannelFormat::Surround_5_1, 6};
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {layout51, ""}));
    g.addNode(createDownmixNode("dm", {layout51, stereoLayout()}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "dm", 0);
    g.addEdge("dm", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    AudioBuffer inBuf(6, kBlockSize);
    for (uint32_t s = 0; s < kBlockSize; ++s) {
        inBuf.channel(0)[s] = 1.0f;  // L
        inBuf.channel(1)[s] = 0.5f;  // C
        inBuf.channel(2)[s] = 0.25f; // R
        inBuf.channel(3)[s] = 9.0f;  // LFE (must be excluded)
        inBuf.channel(4)[s] = 0.2f;  // Ls
        inBuf.channel(5)[s] = 0.4f;  // Rs
    }
    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", std::move(inBuf));
    auto outputs = makeOutputMap(2);

    {
        rps::test::ScopedNoAlloc noAlloc;
        exec.processBlock(inputs, outputs);
        ASSERT_EQ(noAlloc.allocations(), static_cast<uint64_t>(0));
    }

    const float kInvSqrt2 = 0.70710678f;
    const float expL = 1.0f + kInvSqrt2 * 0.5f + kInvSqrt2 * 0.2f;
    const float expR = 0.25f + kInvSqrt2 * 0.5f + kInvSqrt2 * 0.4f;
    for (uint32_t s = 0; s < kBlockSize; ++s) {
        ASSERT_NEAR(outputs.at("out").channel(0)[s], expL, 1e-5f);
        ASSERT_NEAR(outputs.at("out").channel(1)[s], expR, 1e-5f);
    }
}

TEST(GraphExecutor_Downmix_StereoToMono_ITU) {
    ChannelLayout mono{ChannelFormat::Mono, 1};
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createDownmixNode("dm", {stereoLayout(), mono}));
    g.addNode(createOutputNode("out", {mono, ""}));
    g.addEdge("in", 0, "dm", 0);
    g.addEdge("dm", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    AudioBuffer inBuf(2, kBlockSize);
    for (uint32_t s = 0; s < kBlockSize; ++s) {
        inBuf.channel(0)[s] = 0.6f;
        inBuf.channel(1)[s] = 0.4f;
    }
    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", std::move(inBuf));
    auto outputs = makeOutputMap(1);

    exec.processBlock(inputs, outputs);
    const float expected = 0.70710678f * (0.6f + 0.4f);
    for (uint32_t s = 0; s < kBlockSize; ++s) {
        ASSERT_NEAR(outputs.at("out").channel(0)[s], expected, 1e-5f);
    }
}

// ---------------------------------------------------------------------------
// Slice 3: Verified zero-allocation RT hot path (serial & parallel)
// ---------------------------------------------------------------------------

TEST(GraphExecutor_ZeroAlloc_SerialAndParallel) {
    // Build a diamond graph exercising Input, Gain, Delay, ChannelRouter, Mixer, Plugin, Output
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createGainNode("gA", {stereoLayout(), 0.5f, false, false}));
    g.addNode(createDelayNode("dA", {stereoLayout(), 4}));
    g.addNode(createChannelRouterNode("rB", {stereoLayout(), stereoLayout(), {1, 0}}));
    g.addNode(createPluginNode("pB", {"noop.vst3", "vst3"}, stereoLayout()));
    g.addNode(createMixerNode("mix", {stereoLayout(), 2, {1.0f, 1.0f}}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));

    g.addEdge("in", 0, "gA", 0);
    g.addEdge("gA", 0, "dA", 0);
    g.addEdge("in", 0, "rB", 0);
    g.addEdge("rB", 0, "pB", 0);
    g.addEdge("dA", 0, "mix", 0);
    g.addEdge("pB", 0, "mix", 1);
    g.addEdge("mix", 0, "out", 0);

    for (bool parallel : {false, true}) {
        GraphExecutor exec;
        exec.setParallelEnabled(parallel);
        if (parallel) exec.setThreadCount(2);
        exec.prepare(g, [](const std::string&, const AudioBuffer& in, AudioBuffer& out) -> bool {
            out.copyFrom(in);
            return true;
        });
        ASSERT_EQ(exec.isParallel(), parallel);

        std::unordered_map<std::string, AudioBuffer> inputs;
        inputs.emplace("in", makeTestBuffer(0.5f));
        auto outputs = makeOutputMap(2);

        // Warm up once, then enforce zero heap allocations across 32 consecutive blocks
        exec.processBlock(inputs, outputs);
        {
            rps::test::ScopedNoAlloc noAlloc;
            for (int b = 0; b < 32; ++b) {
                exec.processBlock(inputs, outputs);
            }
            ASSERT_EQ(noAlloc.allocations(), static_cast<uint64_t>(0));
        }
    }
}

// ---------------------------------------------------------------------------
// Universal Node Bypass (Latency-Compensated, Click-Free, Zero-Alloc)
// ---------------------------------------------------------------------------

TEST(GraphExecutor_PluginNode_LatencyCompensatedBypass) {
    constexpr uint32_t kBs = 64;
    constexpr uint32_t kLat = 16;

    Graph g(Graph::Config{48000, kBs});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    auto plug = createPluginNode("plug", {"lat16.vst3", "vst3"}, stereoLayout());
    plug.latencySamples = kLat;
    g.addNode(std::move(plug));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "plug", 0);
    g.addEdge("plug", 0, "out", 0);

    // Mock plugin: delays audio by kLat samples and scales by 0.25x, also tracks last input peak
    std::vector<std::vector<float>> plugRing(2, std::vector<float>(kLat, 0.0f));
    size_t plugWrite = 0;
    float lastPluginInputPeak = 0.0f;

    GraphExecutor exec;
    exec.prepare(g, [&](const std::string&, const AudioBuffer& in, AudioBuffer& out) -> bool {
        float peak = 0.0f;
        for (uint32_t ch = 0; ch < in.numChannels(); ++ch) {
            const float* src = in.channel(ch);
            float* dst = out.channel(ch);
            size_t wp = plugWrite;
            for (uint32_t s = 0; s < in.blockSize(); ++s) {
                peak = std::max(peak, std::abs(src[s]));
                dst[s] = plugRing[ch][wp] * 0.25f;
                plugRing[ch][wp] = src[s];
                wp = (wp + 1) % kLat;
            }
        }
        plugWrite = (plugWrite + in.blockSize()) % kLat;
        lastPluginInputPeak = peak;
        return true;
    });

    auto makeBuf = [](float val) {
        AudioBuffer b(2, kBs);
        for (uint32_t ch = 0; ch < 2; ++ch) {
            for (uint32_t s = 0; s < kBs; ++s) b.channel(ch)[s] = val;
        }
        return b;
    };

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeBuf(1.0f));
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("out", AudioBuffer(2, kBs));

    // Warm up 2 blocks -> active wet output steady at 0.25
    exec.processBlock(inputs, outputs);
    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], 0.25f, 1e-4f);
    ASSERT_TRUE(!exec.isNodeBypassed("plug"));

    // Toggle bypass ON -> smooth 64-sample linear crossfade from 0.25 to 1.0 (no click!)
    ASSERT_TRUE(exec.setNodeBypass("plug", true));
    ASSERT_TRUE(exec.isNodeBypassed("plug"));
    exec.processBlock(inputs, outputs);
    float prev = 0.25f;
    for (uint32_t s = 0; s < kBs; ++s) {
        float cur = outputs.at("out").channel(0)[s];
        ASSERT_TRUE(cur >= prev - 1e-4f);
        ASSERT_TRUE((cur - prev) <= 0.025f);
        prev = cur;
    }
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], 1.0f, 1e-4f);

    // Flush to zeros while bypassed, then send a single dry impulse at frame 4
    inputs.at("in").clear();
    exec.processBlock(inputs, outputs);
    exec.processBlock(inputs, outputs);
    // Plugin must have been fed silence while fully bypassed
    ASSERT_NEAR(lastPluginInputPeak, 0.0f, 1e-6f);

    inputs.at("in").clear();
    inputs.at("in").channel(0)[4] = 1.0f;
    inputs.at("in").channel(1)[4] = 1.0f;
    exec.processBlock(inputs, outputs);
    // Dry impulse must arrive delayed by EXACTLY kLat (4 + 16 = 20) with unity amplitude!
    ASSERT_NEAR(outputs.at("out").channel(0)[4], 0.0f, 1e-5f);
    ASSERT_NEAR(outputs.at("out").channel(0)[4 + kLat], 1.0f, 1e-5f);
    ASSERT_NEAR(outputs.at("out").channel(1)[4 + kLat], 1.0f, 1e-5f);

    // Toggle bypass OFF -> restores wet 0.25 output cleanly
    ASSERT_TRUE(exec.setNodeBypass("plug", false));
    ASSERT_TRUE(!exec.isNodeBypassed("plug"));
    inputs.at("in") = makeBuf(1.0f);
    exec.processBlock(inputs, outputs);
    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], 0.25f, 1e-4f);
}

TEST(GraphExecutor_DelayNode_Bypass) {
    constexpr uint32_t kBs = 64;
    constexpr uint32_t kDelay = 16;

    Graph g(Graph::Config{48000, kBs});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createDelayNode("dly", {stereoLayout(), kDelay}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "dly", 0);
    g.addEdge("dly", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", AudioBuffer(2, kBs));
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("out", AudioBuffer(2, kBs));

    // Active: impulse at frame 4 arrives at frame 4 + 16 = 20
    inputs.at("in").clear();
    inputs.at("in").channel(0)[4] = 1.0f;
    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[4], 0.0f, 1e-5f);
    ASSERT_NEAR(outputs.at("out").channel(0)[4 + kDelay], 1.0f, 1e-5f);

    // Bypass ON: flush + complete 64-sample fade, then impulse arrives immediately at frame 4 (0 delay)
    ASSERT_TRUE(exec.setNodeBypass("dly", true));
    inputs.at("in").clear();
    exec.processBlock(inputs, outputs);
    exec.processBlock(inputs, outputs);

    inputs.at("in").clear();
    inputs.at("in").channel(0)[4] = 1.0f;
    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[4], 1.0f, 1e-5f);
    ASSERT_NEAR(outputs.at("out").channel(0)[4 + kDelay], 0.0f, 1e-5f);
}

TEST(GraphExecutor_ZeroAlloc_BypassToggle) {
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    auto plug = createPluginNode("plug", {"noop.vst3", "vst3"}, stereoLayout());
    plug.latencySamples = 16;
    g.addNode(std::move(plug));
    g.addNode(createGainNode("gain", {stereoLayout(), 0.5f, false, false}));
    g.addNode(createDelayNode("dly", {stereoLayout(), 8}));
    g.addNode(createChannelRouterNode("router", {stereoLayout(), stereoLayout(), {1, 0}}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));

    g.addEdge("in", 0, "plug", 0);
    g.addEdge("plug", 0, "gain", 0);
    g.addEdge("gain", 0, "dly", 0);
    g.addEdge("dly", 0, "router", 0);
    g.addEdge("router", 0, "out", 0);

    GraphExecutor exec;
    exec.prepare(g, [](const std::string&, const AudioBuffer& in, AudioBuffer& out) -> bool {
        out.copyFrom(in);
        return true;
    });

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeTestBuffer(0.75f));
    auto outputs = makeOutputMap(2);

    // Warm up once, then toggle bypass across all 4 node types with zero heap allocations
    exec.processBlock(inputs, outputs);
    {
        rps::test::ScopedNoAlloc noAlloc;
        for (int b = 0; b < 16; ++b) {
            bool byp = (b % 2) == 0;
            exec.setNodeBypass("plug", byp);
            exec.setNodeBypass("gain", byp);
            exec.setNodeBypass("dly", byp);
            exec.setNodeBypass("router", byp);
            exec.processBlock(inputs, outputs);
        }
        ASSERT_EQ(noAlloc.allocations(), static_cast<uint64_t>(0));
    }
}

// ---------------------------------------------------------------------------
// Multi-Edge Fan-In (Implicit 64-Bit Port Summing, Serial & Parallel, Zero-Alloc)
// ---------------------------------------------------------------------------

TEST(GraphExecutor_FanIn_ImplicitPortSumming_64Bit_ZeroAlloc) {
    // in -> { g1(0.25), g2(0.50), g3(0.75) } -> post(2.0) -> out
    // Both post:0 (3-way fan-in into a processing node) and out:0 (2-way fan-in with dry g4(0.10))
    Graph g(Graph::Config{48000, kBlockSize});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    g.addNode(createGainNode("g1", {stereoLayout(), 0.25f, false, false}));
    g.addNode(createGainNode("g2", {stereoLayout(), 0.50f, false, false}));
    g.addNode(createGainNode("g3", {stereoLayout(), 0.75f, false, false}));
    g.addNode(createGainNode("post", {stereoLayout(), 2.0f, false, false}));
    g.addNode(createGainNode("g4", {stereoLayout(), 0.10f, false, false}));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));

    g.addEdge("in", 0, "g1", 0);
    g.addEdge("in", 0, "g2", 0);
    g.addEdge("in", 0, "g3", 0);
    g.addEdge("in", 0, "g4", 0);
    g.addEdge("g1", 0, "post", 0);
    g.addEdge("g2", 0, "post", 0);
    g.addEdge("g3", 0, "post", 0);
    g.addEdge("post", 0, "out", 0);
    g.addEdge("g4", 0, "out", 0);

    ASSERT_TRUE(g.validate().valid);

    // Expected: ((0.25 + 0.50 + 0.75) * 2.0) + 0.10 = 3.10
    for (bool parallel : {false, true}) {
        GraphExecutor exec;
        exec.setParallelEnabled(parallel);
        if (parallel) exec.setThreadCount(2);
        exec.prepare(g);
        ASSERT_EQ(exec.isParallel(), parallel);

        std::unordered_map<std::string, AudioBuffer> inputs;
        inputs.emplace("in", makeTestBuffer(1.0f));
        auto outputs = makeOutputMap(2);

        exec.processBlock(inputs, outputs);
        {
            rps::test::ScopedNoAlloc noAlloc;
            for (int b = 0; b < 16; ++b) {
                exec.processBlock(inputs, outputs);
            }
            ASSERT_EQ(noAlloc.allocations(), static_cast<uint64_t>(0));
        }

        for (uint32_t ch = 0; ch < 2; ++ch) {
            for (uint32_t s = 0; s < kBlockSize; ++s) {
                ASSERT_NEAR(outputs.at("out").channel(ch)[s], 3.10f, 1e-5f);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Graph-Mode Delta Monitoring (wet - latency-compensated dry, zero-alloc)
// ---------------------------------------------------------------------------

TEST(GraphExecutor_PluginNode_LatencyCompensatedDelta) {
    constexpr uint32_t kBs = 128;
    constexpr uint32_t kLat = 16;

    Graph g(Graph::Config{48000, kBs});
    g.addNode(createInputNode("in", {stereoLayout(), ""}));
    auto plug = createPluginNode("plug", {"lat16_delta.vst3", "vst3"}, stereoLayout());
    plug.latencySamples = kLat;
    g.addNode(std::move(plug));
    g.addNode(createOutputNode("out", {stereoLayout(), ""}));
    g.addEdge("in", 0, "plug", 0);
    g.addEdge("plug", 0, "out", 0);

    // Mock plugin: delays audio by kLat samples and scales by configurable wetScale
    std::vector<std::vector<float>> plugRing(2, std::vector<float>(kLat, 0.0f));
    size_t plugWrite = 0;
    float wetScale = 0.25f;

    GraphExecutor exec;
    exec.prepare(g, [&](const std::string&, const AudioBuffer& in, AudioBuffer& out) -> bool {
        for (uint32_t ch = 0; ch < in.numChannels(); ++ch) {
            const float* src = in.channel(ch);
            float* dst = out.channel(ch);
            size_t wp = plugWrite;
            for (uint32_t s = 0; s < in.blockSize(); ++s) {
                dst[s] = plugRing[ch][wp] * wetScale;
                plugRing[ch][wp] = src[s];
                wp = (wp + 1) % kLat;
            }
        }
        plugWrite = (plugWrite + in.blockSize()) % kLat;
        return true;
    });

    auto makeBuf = [](float val) {
        AudioBuffer b(2, kBs);
        for (uint32_t ch = 0; ch < 2; ++ch) {
            for (uint32_t s = 0; s < kBs; ++s) b.channel(ch)[s] = val;
        }
        return b;
    };

    std::unordered_map<std::string, AudioBuffer> inputs;
    inputs.emplace("in", makeBuf(1.0f));
    std::unordered_map<std::string, AudioBuffer> outputs;
    outputs.emplace("out", AudioBuffer(2, kBs));

    // Warm up 2 blocks -> wet output steady at 0.25
    exec.processBlock(inputs, outputs);
    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], 0.25f, 1e-4f);
    ASSERT_TRUE(!exec.isNodeDelta("plug"));

    // Enable Delta -> smooth 64-sample crossfade from 0.25 to (0.25 - 1.0) = -0.75
    ASSERT_TRUE(exec.setNodeDelta("plug", true));
    ASSERT_TRUE(exec.isNodeDelta("plug"));
    ASSERT_TRUE(!exec.isNodeBypassed("plug"));

    exec.processBlock(inputs, outputs);
    float prev = 0.25f;
    for (uint32_t s = 0; s < kBs; ++s) {
        float cur = outputs.at("out").channel(0)[s];
        ASSERT_TRUE(cur <= prev + 1e-4f);
        ASSERT_TRUE((prev - cur) <= 0.025f);
        prev = cur;
    }
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], -0.75f, 1e-4f);
    ASSERT_NEAR(outputs.at("out").channel(1)[kBs - 1], -0.75f, 1e-4f);

    // Unity gain plugin with 16-sample latency must null to exact 0.0 in Delta mode!
    wetScale = 1.0f;
    exec.processBlock(inputs, outputs);
    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], 0.0f, 1e-5f);
    ASSERT_NEAR(outputs.at("out").channel(1)[kBs - 1], 0.0f, 1e-5f);

    // Mutual exclusion: enabling Bypass clears Delta and fades to dry 1.0
    wetScale = 0.25f;
    ASSERT_TRUE(exec.setNodeBypass("plug", true));
    ASSERT_TRUE(exec.isNodeBypassed("plug"));
    ASSERT_TRUE(!exec.isNodeDelta("plug"));
    exec.processBlock(inputs, outputs);
    exec.processBlock(inputs, outputs);
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], 1.0f, 1e-4f);

    // Enabling Delta again clears Bypass and returns to wet - dry = -0.75 (zero heap allocations)
    {
        rps::test::ScopedNoAlloc noAlloc;
        ASSERT_TRUE(exec.setNodeDelta("plug", true));
        ASSERT_TRUE(exec.isNodeDelta("plug"));
        ASSERT_TRUE(!exec.isNodeBypassed("plug"));
        for (int b = 0; b < 4; ++b) {
            exec.processBlock(inputs, outputs);
        }
        ASSERT_EQ(noAlloc.allocations(), static_cast<uint64_t>(0));
    }
    ASSERT_NEAR(outputs.at("out").channel(0)[kBs - 1], -0.75f, 1e-4f);
}
