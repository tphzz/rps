#include <rps/gui/ToolbarLayout.hpp>

#include <cstdio>
#include <stdexcept>
#include <string>

namespace {

using rps::gui::ToolbarButtonSlot;
using rps::gui::ToolbarItem;
using rps::gui::ToolbarLayoutPlan;
using rps::gui::ToolbarMetrics;
using rps::gui::ToolbarMode;
using rps::gui::computeToolbarLayout;

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        throw std::runtime_error(std::string("Assertion failed at line ") +
                                 std::to_string(line) + ": " + expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

int modeRank(ToolbarMode mode) {
    switch (mode) {
        case ToolbarMode::Overflow: return 0;
        case ToolbarMode::IconOnly: return 1;
        case ToolbarMode::Compact:  return 2;
        case ToolbarMode::Full:     return 3;
    }
    return -1;
}

void verifyInvariants(float width, const ToolbarLayoutPlan& plan) {
    int countPresets = 0;
    int countDelta = 0;
    int countBypass = 0;
    int countLevels = 0;
    int countOverflow = 0;

    for (size_t i = 0; i < plan.slotCount; ++i) {
        const ToolbarButtonSlot& s = plan.slots[i];
        CHECK(s.width > 0.0f);
        CHECK(s.x >= -1e-4f);
        if (width >= 1.0f) {
            CHECK(s.x + s.width <= width + 1e-4f);
        }
        if (i > 0) {
            const ToolbarButtonSlot& prev = plan.slots[i - 1];
            CHECK(prev.x + prev.width <= s.x + 1e-4f);
        }
        switch (s.item) {
            case ToolbarItem::Presets:      ++countPresets; break;
            case ToolbarItem::Delta:        ++countDelta; break;
            case ToolbarItem::Bypass:       ++countBypass; break;
            case ToolbarItem::OutputLevels: ++countLevels; break;
            case ToolbarItem::Overflow:     ++countOverflow; break;
        }
    }

    // Every logical control is accounted for exactly once (visible XOR overflowed)
    CHECK(countPresets + (plan.overflowPresets ? 1 : 0) == 1);
    CHECK(countDelta + (plan.overflowDelta ? 1 : 0) == 1);
    CHECK(countBypass + (plan.overflowBypass ? 1 : 0) == 1);
    CHECK(countLevels + (plan.overflowLevels ? 1 : 0) == 1);

    if (width > 0.0f) {
        CHECK((countOverflow == 1) == plan.hasOverflow());
    } else {
        CHECK(plan.slotCount == 0);
        CHECK(plan.hasOverflow());
    }
}

void testWidthSweepInvariants() {
    const ToolbarMetrics m{};
    int prevRank = -1;
    for (int w = 0; w <= 1000; ++w) {
        const float fw = static_cast<float>(w);
        const ToolbarLayoutPlan plan = computeToolbarLayout(fw, m);
        verifyInvariants(fw, plan);
        const int rank = modeRank(plan.mode);
        CHECK(rank >= prevRank);
        prevRank = rank;
    }
    CHECK(prevRank == modeRank(ToolbarMode::Full));
}

void testSpecificPluginWidths() {
    const ToolbarMetrics m{};

    // Standard wide plugin (e.g. FabFilter Pro-Q at 900 px or 500 px) -> Full
    {
        const auto plan = computeToolbarLayout(500.0f, m);
        verifyInvariants(500.0f, plan);
        CHECK(plan.mode == ToolbarMode::Full);
        CHECK(plan.slotCount == 4);
        CHECK(!plan.hasOverflow());
        for (size_t i = 0; i < plan.slotCount; ++i) {
            CHECK(plan.slots[i].showLabel);
            CHECK(!plan.slots[i].compactLabel);
        }
    }

    // Narrow plugin like Kilohearts kHs Compressor (~273 px) -> Compact with generous center gap
    {
        const auto plan = computeToolbarLayout(273.0f, m);
        verifyInvariants(273.0f, plan);
        CHECK(plan.mode == ToolbarMode::Compact);
        CHECK(plan.slotCount == 4);
        CHECK(!plan.hasOverflow());
        CHECK(plan.slots[0].item == ToolbarItem::Presets);
        CHECK(plan.slots[0].showLabel);
        CHECK(plan.slots[1].item == ToolbarItem::Delta);
        CHECK(!plan.slots[1].showLabel);
        CHECK(plan.slots[2].item == ToolbarItem::Bypass);
        CHECK(plan.slots[2].showLabel && plan.slots[2].compactLabel);
        CHECK(plan.slots[3].item == ToolbarItem::OutputLevels);
        CHECK(plan.slots[3].showLabel && plan.slots[3].compactLabel);
        const float centerGap = plan.slots[1].x - (plan.slots[0].x + plan.slots[0].width);
        CHECK(centerGap >= 40.0f);
    }

    // Very narrow utility strip (150 px) -> IconOnly with all 4 controls directly clickable
    {
        const auto plan = computeToolbarLayout(150.0f, m);
        verifyInvariants(150.0f, plan);
        CHECK(plan.mode == ToolbarMode::IconOnly);
        CHECK(plan.slotCount == 4);
        CHECK(!plan.hasOverflow());
        for (size_t i = 0; i < plan.slotCount; ++i) {
            CHECK(!plan.slots[i].showLabel);
        }
    }

    // Ultra-narrow (100 px) -> Overflow keeping Presets + Bypass + Overflow
    {
        const auto plan = computeToolbarLayout(100.0f, m);
        verifyInvariants(100.0f, plan);
        CHECK(plan.mode == ToolbarMode::Overflow);
        CHECK(plan.slotCount == 3);
        CHECK(plan.slots[0].item == ToolbarItem::Presets);
        CHECK(plan.slots[1].item == ToolbarItem::Bypass);
        CHECK(plan.slots[2].item == ToolbarItem::Overflow);
        CHECK(!plan.overflowPresets);
        CHECK(plan.overflowDelta);
        CHECK(!plan.overflowBypass);
        CHECK(plan.overflowLevels);
    }

    // Extreme narrow (70 px) -> Overflow keeping Presets + Overflow
    {
        const auto plan = computeToolbarLayout(70.0f, m);
        verifyInvariants(70.0f, plan);
        CHECK(plan.mode == ToolbarMode::Overflow);
        CHECK(plan.slotCount == 2);
        CHECK(plan.slots[0].item == ToolbarItem::Presets);
        CHECK(plan.slots[1].item == ToolbarItem::Overflow);
        CHECK(!plan.overflowPresets);
        CHECK(plan.overflowDelta);
        CHECK(plan.overflowBypass);
        CHECK(plan.overflowLevels);
    }

    // Degenerate tiny width (40 px) -> Single Overflow button containing all 4 controls
    {
        const auto plan = computeToolbarLayout(40.0f, m);
        verifyInvariants(40.0f, plan);
        CHECK(plan.mode == ToolbarMode::Overflow);
        CHECK(plan.slotCount == 1);
        CHECK(plan.slots[0].item == ToolbarItem::Overflow);
        CHECK(plan.overflowPresets && plan.overflowDelta && plan.overflowBypass && plan.overflowLevels);
    }

    // Zero and negative widths stay safe
    {
        const auto zeroPlan = computeToolbarLayout(0.0f, m);
        verifyInvariants(0.0f, zeroPlan);
        const auto negPlan = computeToolbarLayout(-25.0f, m);
        verifyInvariants(-25.0f, negPlan);
    }
}

void testHiDpiScaledMetrics() {
    ToolbarMetrics m{};
    const float scale = 2.0f;
    m.presetsFullTextW *= scale;
    m.deltaFullTextW *= scale;
    m.bypassFullTextW *= scale;
    m.levelsFullTextW *= scale;
    m.presetsCompactTextW *= scale;
    m.bypassCompactTextW *= scale;
    m.levelsCompactTextW *= scale;
    m.iconSize *= scale;
    m.iconTextGap *= scale;
    m.fullOuterPadX *= scale;
    m.fullFramePadX *= scale;
    m.fullItemSpacingX *= scale;
    m.fullMinCenterGap *= scale;
    m.compactOuterPadX *= scale;
    m.compactFramePadX *= scale;
    m.compactItemSpacingX *= scale;
    m.compactMinCenterGap *= scale;
    m.iconOuterPadX *= scale;
    m.iconFramePadX *= scale;
    m.iconItemSpacingX *= scale;
    m.iconMinCenterGap *= scale;
    m.iconButtonMinW *= scale;

    int prevRank = -1;
    for (int w = 0; w <= 1600; w += 5) {
        const float fw = static_cast<float>(w);
        const auto plan = computeToolbarLayout(fw, m);
        verifyInvariants(fw, plan);
        const int rank = modeRank(plan.mode);
        CHECK(rank >= prevRank);
        prevRank = rank;
    }
    CHECK(prevRank == modeRank(ToolbarMode::Full));
}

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

} // namespace

int main() {
    std::printf("Running rps-gui toolbar layout tests...\n");
    runTest("ToolbarLayout_WidthSweepInvariants", testWidthSweepInvariants);
    runTest("ToolbarLayout_SpecificPluginWidths", testSpecificPluginWidths);
    runTest("ToolbarLayout_HiDpiScaledMetrics", testHiDpiScaledMetrics);

    std::printf("\nSummary: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
