#include <rps/coordinator/Coordinator.hpp>
#include <rps/coordinator/GraphExecutor.hpp>
#include <rps/coordinator/GraphNode.hpp>
#include <rps/audio/SharedAudioRing.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

using namespace rps::coordinator;

namespace {

std::filesystem::path findHostBinary(const char* argv0) {
    namespace fs = std::filesystem;
    const std::string hostName =
#ifdef _WIN32
        "rps-pluginhost.exe";
#else
        "rps-pluginhost";
#endif
    std::error_code ec;
    fs::path exeDir = fs::weakly_canonical(fs::path(argv0), ec).parent_path();
    const std::vector<fs::path> candidates = {
        exeDir / hostName,
        exeDir / ".." / ".." / "apps" / "rps-pluginhost" / hostName,
        exeDir / ".." / ".." / "apps" / "rps-pluginhost" / "Release" / hostName,
        fs::current_path(ec) / "apps" / "rps-pluginhost" / hostName,
        fs::current_path(ec) / ".." / ".." / "apps" / "rps-pluginhost" / hostName,
    };
    for (const auto& c : candidates) {
        if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) {
            return fs::canonical(c, ec);
        }
    }
    return {};
}

struct BenchConfig {
    uint32_t sampleRate = 48000;
    uint32_t blockSize = 128;
    uint32_t warmupBlocks = 200;
    uint32_t measureBlocks = 2000;
};

struct Stats {
    double p50Us = 0.0;
    double p95Us = 0.0;
    double p99Us = 0.0;
    double maxUs = 0.0;
    uint32_t misses = 0;
};

double percentile(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0.0;
    const double idx = q * static_cast<double>(sorted.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = static_cast<size_t>(std::ceil(idx));
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

Stats summarize(std::vector<double>& samplesUs, double budgetUs) {
    Stats st;
    for (double v : samplesUs) {
        if (v > budgetUs) ++st.misses;
    }
    std::sort(samplesUs.begin(), samplesUs.end());
    st.p50Us = percentile(samplesUs, 0.50);
    st.p95Us = percentile(samplesUs, 0.95);
    st.p99Us = percentile(samplesUs, 0.99);
    st.maxUs = samplesUs.empty() ? 0.0 : samplesUs.back();
    return st;
}

Stats benchInProcess(const BenchConfig& cfg, uint32_t parallelBranches) {
    constexpr uint32_t kCh = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kCh};
    Graph g({cfg.sampleRate, cfg.blockSize});
    g.addNode(createInputNode("in", {stereo, ""}));
    g.addNode(createOutputNode("out", {stereo, ""}));

    for (uint32_t i = 0; i < parallelBranches; ++i) {
        const std::string nid = "g" + std::to_string(i);
        g.addNode(createGainNode(nid, {stereo, 1.0f / static_cast<float>(parallelBranches), false, false}));
        g.addEdge("in", 0, nid, 0);
        g.addEdge(nid, 0, "out", 0);
    }

    GraphExecutor exec;
    exec.prepare(g);

    std::unordered_map<std::string, AudioBuffer> inputs;
    std::unordered_map<std::string, AudioBuffer> outputs;
    inputs.emplace("in", AudioBuffer(kCh, cfg.blockSize));
    outputs.emplace("out", AudioBuffer(kCh, cfg.blockSize));
    for (uint32_t ch = 0; ch < kCh; ++ch) {
        float* ptr = inputs.at("in").channel(ch);
        for (uint32_t s = 0; s < cfg.blockSize; ++s) {
            ptr[s] = 0.25f;
        }
    }

    for (uint32_t b = 0; b < cfg.warmupBlocks; ++b) {
        exec.processBlock(inputs, outputs);
    }

    std::vector<double> timesUs;
    timesUs.reserve(cfg.measureBlocks);
    for (uint32_t b = 0; b < cfg.measureBlocks; ++b) {
        const auto t0 = std::chrono::steady_clock::now();
        exec.processBlock(inputs, outputs);
        const auto t1 = std::chrono::steady_clock::now();
        timesUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    const double budgetUs =
        (static_cast<double>(cfg.blockSize) * 1'000'000.0) / static_cast<double>(cfg.sampleRate);
    return summarize(timesUs, budgetUs);
}

Stats benchWorkerChain(const std::filesystem::path& hostBin,
                       const BenchConfig& cfg,
                       uint32_t numSlices) {
    constexpr uint32_t kCh = 2;
    ChannelLayout stereo{ChannelFormat::Stereo, kCh};

    Coordinator coord;
    coord.setHostBinaryPath(hostBin.string());
    const auto gid = coord.createGraph({cfg.sampleRate, cfg.blockSize});
    coord.addNode(gid, createInputNode("in", {stereo, ""}));
    coord.addNode(gid, createOutputNode("out", {stereo, ""}));

    std::string prev = "in";
    for (uint32_t i = 0; i < numSlices; ++i) {
        const std::string nid = "g" + std::to_string(i);
        auto node = createGainNode(nid, {stereo, 1.0f, false, false});
        node.sliceHint = "s" + std::to_string(i);
        coord.addNode(gid, std::move(node));
        coord.connectNodes(gid, prev, 0, nid, 0);
        prev = nid;
    }
    coord.connectNodes(gid, prev, 0, "out", 0);

    coord.activateGraph(gid, SlicingStrategy::Default);
    auto* ring = coord.getAudioRing(gid);
    if (!ring) {
        std::fprintf(stderr, "Failed to obtain audio ring for %u-slice chain\n", numSlices);
        return {};
    }

    std::vector<float> inBlk(static_cast<size_t>(cfg.blockSize) * kCh, 0.25f);
    std::vector<float> outBlk(static_cast<size_t>(cfg.blockSize) * kCh, 0.0f);

    auto pumpOnce = [&]() -> bool {
        if (!ring->writeInputBlock(inBlk.data())) return false;
        if (!ring->waitForOutput(std::chrono::seconds(5))) return false;
        return ring->readOutputBlock(outBlk.data());
    };

    for (uint32_t b = 0; b < cfg.warmupBlocks; ++b) {
        if (!pumpOnce()) {
            std::fprintf(stderr, "Warmup timeout in %u-slice chain\n", numSlices);
            coord.deactivateGraph(gid);
            coord.destroyGraph(gid);
            return {};
        }
    }

    std::vector<double> timesUs;
    timesUs.reserve(cfg.measureBlocks);
    for (uint32_t b = 0; b < cfg.measureBlocks; ++b) {
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = pumpOnce();
        const auto t1 = std::chrono::steady_clock::now();
        if (!ok) {
            std::fprintf(stderr, "Measurement timeout at block %u in %u-slice chain\n", b, numSlices);
            break;
        }
        timesUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    coord.deactivateGraph(gid);
    coord.destroyGraph(gid);

    const double budgetUs =
        (static_cast<double>(cfg.blockSize) * 1'000'000.0) / static_cast<double>(cfg.sampleRate);
    return summarize(timesUs, budgetUs);
}

void printRow(const char* label, const BenchConfig& cfg, double budgetUs, const Stats& st) {
    const double pctBudget = (budgetUs > 0.0) ? (100.0 * st.p99Us / budgetUs) : 0.0;
    std::printf("| %-28s | %4u | %7.1f | %6.1f | %6.1f | %6.1f | %7.1f | %5.1f%% | %4u / %u |\n",
                label, cfg.blockSize, budgetUs,
                st.p50Us, st.p95Us, st.p99Us, st.maxUs,
                pctBudget, st.misses, cfg.measureBlocks);
    std::fflush(stdout);
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        spdlog::set_level(spdlog::level::warn);

        uint32_t measureBlocks = 2000;
        if (argc >= 2 && argv[1] != nullptr) {
            uint32_t parsed = 0;
            const char* begin = argv[1];
            const char* end = begin + std::strlen(begin);
            const auto [ptr, ec] = std::from_chars(begin, end, parsed);
            if (ec == std::errc{} && ptr == end && parsed >= 100 && parsed <= 50000) {
                measureBlocks = parsed;
            }
        }
        constexpr uint32_t kWarmupBlocks = 200;
        constexpr uint32_t kSr = 48000;

        const auto hostBin = findHostBinary(argc > 0 ? argv[0] : "rps-audio-hop-bench");
        if (hostBin.empty()) {
            std::fprintf(stderr, "Error: rps-pluginhost binary not found next to benchmark.\n");
            return 1;
        }

        std::printf("# RPS Multi-Process Audio Hop Benchmark (48 kHz, stereo, %u blocks after %u warmup)\n\n",
                    measureBlocks, kWarmupBlocks);
        std::printf("| Topology                     |   BS |  Budget |    p50 |    p95 |    p99 |     max | p99/Bdg | Misses      |\n");
        std::printf("|------------------------------|------|---------|--------|--------|--------|---------|---------|-------------|\n");

        for (uint32_t bs : {64u, 128u, 256u}) {
            const BenchConfig cfg{kSr, bs, kWarmupBlocks, measureBlocks};
            const double budgetUs = (static_cast<double>(bs) * 1'000'000.0) / static_cast<double>(kSr);
            printRow("In-process (1 serial node)", cfg, budgetUs, benchInProcess(cfg, 1));
            printRow("In-process (8 parallel)", cfg, budgetUs, benchInProcess(cfg, 8));
            printRow("1 worker (2 ring hops)", cfg, budgetUs, benchWorkerChain(hostBin, cfg, 1));
            printRow("2 workers (3 ring hops)", cfg, budgetUs, benchWorkerChain(hostBin, cfg, 2));
            printRow("4 workers (5 ring hops)", cfg, budgetUs, benchWorkerChain(hostBin, cfg, 4));
            printRow("8 workers (9 ring hops)", cfg, budgetUs, benchWorkerChain(hostBin, cfg, 8));
        }

        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "Benchmark fatal error: %s\n", ex.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "Benchmark unknown fatal error\n");
        return 1;
    }
}
