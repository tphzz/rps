#include <rps/audio/SharedAudioRing.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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

void testCreateOpenHeaderMatch() {
    const std::string name = "ta_hdr_01";
    auto server = rps::audio::SharedAudioRing::create(name, 48000, 128, 2, 8);
    auto client = rps::audio::SharedAudioRing::open(name);

    CHECK(client->header().version == 1);
    CHECK(client->header().sampleRate == 48000);
    CHECK(client->header().blockSize == 128);
    CHECK(client->header().numChannels == 2);
    CHECK(client->header().ringBlocks == 8);
    CHECK(client->blockSizeBytes() == 128u * 2u * sizeof(float));

    server->headerMut().latencySamples = 321;
    CHECK(client->header().latencySamples == 321);

    client.reset();
    server.reset();
    rps::audio::SharedAudioRing::remove(name);
}

void testBackpressureAndBidirectional() {
    const std::string name = "ta_bp_02";
    constexpr uint32_t kBs = 64;
    constexpr uint32_t kCh = 2;
    constexpr uint32_t kDepth = 4;

    auto server = rps::audio::SharedAudioRing::create(name, 48000, kBs, kCh, kDepth);
    auto client = rps::audio::SharedAudioRing::open(name);

    std::vector<float> buf(kBs * kCh, 0.0f);
    // Empty reads must return false immediately
    CHECK(!client->readInputBlock(buf.data()));
    CHECK(!server->readOutputBlock(buf.data()));

    // Fill input ring to capacity
    for (uint32_t i = 0; i < kDepth; ++i) {
        std::fill(buf.begin(), buf.end(), static_cast<float>(i + 1));
        CHECK(server->writeInputBlock(buf.data()));
    }
    // Ring full: next write must return false
    CHECK(!server->writeInputBlock(buf.data()));

    // Drain input ring and echo doubled values to output ring
    for (uint32_t i = 0; i < kDepth; ++i) {
        std::vector<float> r(kBs * kCh, 0.0f);
        CHECK(client->readInputBlock(r.data()));
        CHECK(std::fabs(r[0] - static_cast<float>(i + 1)) < 1e-6f);
        for (float& s : r) s *= 2.0f;
        CHECK(client->writeOutputBlock(r.data()));
    }
    CHECK(!client->readInputBlock(buf.data()));

    // Read doubled values back on server
    for (uint32_t i = 0; i < kDepth; ++i) {
        std::vector<float> r(kBs * kCh, 0.0f);
        CHECK(server->readOutputBlock(r.data()));
        CHECK(std::fabs(r[0] - static_cast<float>((i + 1) * 2)) < 1e-6f);
    }
    CHECK(!server->readOutputBlock(buf.data()));

    client.reset();
    server.reset();
    rps::audio::SharedAudioRing::remove(name);
}

void testCrossThreadEventSignaling() {
    const std::string name = "ta_thr_03";
    constexpr uint32_t kBs = 128;
    constexpr uint32_t kCh = 2;
    constexpr uint32_t kBlocks = 500;

    auto server = rps::audio::SharedAudioRing::create(name, 48000, kBs, kCh, 8);
    auto client = rps::audio::SharedAudioRing::open(name);

    std::atomic<bool> workerOk{true};
    std::thread worker([&]() {
        std::vector<float> tmp(kBs * kCh, 0.0f);
        for (uint32_t b = 0; b < kBlocks; ++b) {
            bool got = false;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (client->readInputBlock(tmp.data())) {
                    got = true;
                    break;
                }
                client->waitForInput(std::chrono::milliseconds(10));
            }
            if (!got) {
                workerOk.store(false);
                return;
            }
            for (float& s : tmp) s = s * 0.5f + 1.0f;
            while (!client->writeOutputBlock(tmp.data())) {
                std::this_thread::yield();
            }
        }
    });

    std::vector<float> inBuf(kBs * kCh, 0.0f);
    std::vector<float> outBuf(kBs * kCh, 0.0f);
    for (uint32_t b = 0; b < kBlocks; ++b) {
        std::fill(inBuf.begin(), inBuf.end(), static_cast<float>(b));
        while (!server->writeInputBlock(inBuf.data())) {
            std::this_thread::yield();
        }
        bool got = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (server->readOutputBlock(outBuf.data())) {
                got = true;
                break;
            }
            server->waitForOutput(std::chrono::milliseconds(10));
        }
        CHECK(got);
        const float expected = static_cast<float>(b) * 0.5f + 1.0f;
        CHECK(std::fabs(outBuf[0] - expected) < 1e-5f);
        CHECK(std::fabs(outBuf.back() - expected) < 1e-5f);
    }

    worker.join();
    CHECK(workerOk.load());

    client.reset();
    server.reset();
    rps::audio::SharedAudioRing::remove(name);
}

void testPublishAndReadLatencyGeneration() {
    const std::string name = "ta_lat_04";
    auto server = rps::audio::SharedAudioRing::create(name, 48000, 128, 2, 4);
    auto client = rps::audio::SharedAudioRing::open(name);

    uint32_t lat = 999, gen = 999;
    CHECK(!client->readPublishedLatency(lat, gen));

    server->publishLatency(256);
    CHECK(client->readPublishedLatency(lat, gen));
    CHECK(lat == 256);
    CHECK(gen == 1);

    server->publishLatency(512);
    uint32_t lat2 = 0, gen2 = 0;
    CHECK(client->readPublishedLatency(lat2, gen2));
    CHECK(lat2 == 512);
    CHECK(gen2 == 2);

    client.reset();
    server.reset();
    rps::audio::SharedAudioRing::remove(name);
}

void testStaleFastPathEventSignalStillWaits() {
    const std::string name = "ta_stale_05";
    auto server = rps::audio::SharedAudioRing::create(name, 48000, 64, 2, 4);
    auto client = rps::audio::SharedAudioRing::open(name);

    std::vector<float> blk(64 * 2, 0.25f);
    std::vector<float> out(64 * 2, 0.0f);

    // 1) Output direction: consume block 1 via fast path so auto-reset output event stays signaled.
    CHECK(client->writeOutputBlock(blk.data()));
    CHECK(server->waitForOutput(std::chrono::milliseconds(100)));
    CHECK(server->readOutputBlock(out.data()));

    // Now ring is empty while the output event is still signaled from block 1.
    // Producer writes block 2 after 30ms; waitForOutput(1000ms) MUST NOT return false immediately.
    std::thread outProducer([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        (void)client->writeOutputBlock(blk.data());
    });
    CHECK(server->waitForOutput(std::chrono::milliseconds(1000)));
    CHECK(server->readOutputBlock(out.data()));
    outProducer.join();

    // 2) Input direction: consume block 1 via fast path so auto-reset input event stays signaled.
    CHECK(server->writeInputBlock(blk.data()));
    CHECK(client->waitForInput(std::chrono::milliseconds(100)));
    CHECK(client->readInputBlock(out.data()));

    std::thread inProducer([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        (void)server->writeInputBlock(blk.data());
    });
    CHECK(client->waitForInput(std::chrono::milliseconds(1000)));
    CHECK(client->readInputBlock(out.data()));
    inProducer.join();

    client.reset();
    server.reset();
    rps::audio::SharedAudioRing::remove(name);
}

} // namespace

int main() {
    std::printf("=== rps-audio unit tests ===\n\n");
    runTest("SharedAudioRing_CreateOpen_HeaderMatch", testCreateOpenHeaderMatch);
    runTest("SharedAudioRing_BackpressureAndBidirectional", testBackpressureAndBidirectional);
    runTest("SharedAudioRing_CrossThread_EventSignaling", testCrossThreadEventSignaling);
    runTest("SharedAudioRing_PublishAndReadLatencyGeneration", testPublishAndReadLatencyGeneration);
    runTest("SharedAudioRing_StaleFastPathEventSignal_StillWaits", testStaleFastPathEventSignalStillWaits);
    std::printf("\n  Results: %d passed, %d failed, %d total\n",
                g_passed, g_failed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
