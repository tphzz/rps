#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rps::gui {

/// Responsive layout tier for the single-row plugin host toolbar.
enum class ToolbarMode : uint8_t {
    Full,      ///< Icons + full labels: [Presets] ... [Delta] [Bypass] [Output Levels]
    Compact,   ///< Icons + short labels: [Presets] ... [Delta-icon] [Byp] [Lvl]
    IconOnly,  ///< Pure vector icons for all four controls
    Overflow   ///< Ultra-narrow fallback folding secondary controls into an overflow menu
};

/// Logical controls hosted by the plugin window top toolbar.
enum class ToolbarItem : uint8_t {
    Presets,
    Delta,
    Bypass,
    OutputLevels,
    Overflow
};

/// Measured text and style metrics passed into computeToolbarLayout().
/// All values are in logical UI pixels for the current font / DPI scale.
struct ToolbarMetrics {
    // Full label widths (from ImGui::CalcTextSize)
    float presetsFullTextW = 49.0f;   // "Presets"
    float deltaFullTextW = 35.0f;     // "Delta"
    float bypassFullTextW = 42.0f;    // "Bypass"
    float levelsFullTextW = 91.0f;    // "Output Levels"

    // Compact label widths
    float presetsCompactTextW = 49.0f; // "Presets"
    float bypassCompactTextW = 21.0f;  // "Byp"
    float levelsCompactTextW = 21.0f;  // "Lvl"

    // Icon & spacing geometry
    float iconSize = 12.0f;
    float iconTextGap = 5.0f;

    float fullOuterPadX = 6.0f;
    float fullFramePadX = 6.0f;
    float fullItemSpacingX = 6.0f;
    float fullMinCenterGap = 8.0f;

    float compactOuterPadX = 6.0f;
    float compactFramePadX = 5.0f;
    float compactItemSpacingX = 4.0f;
    float compactMinCenterGap = 6.0f;

    float iconOuterPadX = 4.0f;
    float iconFramePadX = 4.0f;
    float iconItemSpacingX = 4.0f;
    float iconMinCenterGap = 6.0f;
    float iconButtonMinW = 24.0f;
};

/// Positioned button slot inside the single-row toolbar (coordinates relative to toolbar origin).
struct ToolbarButtonSlot {
    ToolbarItem item = ToolbarItem::Presets;
    float x = 0.0f;
    float width = 0.0f;
    bool showLabel = false;
    bool compactLabel = false;
};

/// Complete non-overlapping layout plan for a given toolbar width.
struct ToolbarLayoutPlan {
    ToolbarMode mode = ToolbarMode::Full;
    float outerPadX = 6.0f;
    float framePadX = 6.0f;
    float itemSpacingX = 6.0f;

    std::array<ToolbarButtonSlot, 4> slots{};
    size_t slotCount = 0;

    bool overflowPresets = false;
    bool overflowDelta = false;
    bool overflowBypass = false;
    bool overflowLevels = false;

    [[nodiscard]] bool hasOverflow() const noexcept {
        return overflowPresets || overflowDelta || overflowBypass || overflowLevels;
    }
};

/// Compute a strictly non-overlapping single-row toolbar layout for @p toolbarWidth.
///
/// Guarantees:
/// - Every emitted slot fits inside [0, toolbarWidth] whenever toolbarWidth >= minimum single icon width.
/// - Adjacent slots never overlap: slots[i].x + slots[i].width <= slots[i+1].x.
/// - Every toolbar action (Presets, Delta, Bypass, OutputLevels) appears either in @c slots
///   or in the @c overflow* flags (never duplicated and never lost).
[[nodiscard]] inline ToolbarLayoutPlan computeToolbarLayout(float toolbarWidth,
                                                            const ToolbarMetrics& m) noexcept {
    ToolbarLayoutPlan plan{};

    const auto iconTextW = [&](float textW, float framePadX, float gap) noexcept -> float {
        return std::ceil(framePadX * 2.0f + m.iconSize + gap + std::max(0.0f, textW));
    };
    const auto iconOnlyW = [&](float framePadX) noexcept -> float {
        return std::ceil(std::max(m.iconButtonMinW, framePadX * 2.0f + m.iconSize));
    };

    const auto pushSlot = [&](ToolbarItem item, float x, float w,
                              bool showLabel, bool compactLabel) noexcept {
        if (plan.slotCount < plan.slots.size()) {
            plan.slots[plan.slotCount++] = ToolbarButtonSlot{item, x, w, showLabel, compactLabel};
        }
    };

    // --- Tier 1: Full (Icons + full labels) ---
    {
        const float pad = m.fullOuterPadX;
        const float sp = m.fullItemSpacingX;
        const float pW = iconTextW(m.presetsFullTextW, m.fullFramePadX, m.iconTextGap);
        const float dW = iconTextW(m.deltaFullTextW, m.fullFramePadX, m.iconTextGap);
        const float bW = iconTextW(m.bypassFullTextW, m.fullFramePadX, m.iconTextGap);
        const float lW = iconTextW(m.levelsFullTextW, m.fullFramePadX, m.iconTextGap);
        const float rightW = dW + sp + bW + sp + lW;
        const float requiredW = pad * 2.0f + pW + m.fullMinCenterGap + rightW;

        if (toolbarWidth >= requiredW) {
            const float rightEdge = toolbarWidth - pad;
            const float lX = rightEdge - lW;
            const float bX = lX - sp - bW;
            const float dX = bX - sp - dW;

            plan.mode = ToolbarMode::Full;
            plan.outerPadX = pad;
            plan.framePadX = m.fullFramePadX;
            plan.itemSpacingX = sp;
            pushSlot(ToolbarItem::Presets, pad, pW, true, false);
            pushSlot(ToolbarItem::Delta, dX, dW, true, false);
            pushSlot(ToolbarItem::Bypass, bX, bW, true, false);
            pushSlot(ToolbarItem::OutputLevels, lX, lW, true, false);
            return plan;
        }
    }

    // --- Tier 2: Compact (Presets + Delta-icon + Byp + Lvl) ---
    {
        const float pad = m.compactOuterPadX;
        const float sp = m.compactItemSpacingX;
        const float compactGap = std::max(3.0f, m.iconTextGap - 1.0f);
        const float pW = iconTextW(m.presetsCompactTextW, m.compactFramePadX, compactGap);
        const float dW = iconOnlyW(m.compactFramePadX);
        const float bW = iconTextW(m.bypassCompactTextW, m.compactFramePadX, compactGap);
        const float lW = iconTextW(m.levelsCompactTextW, m.compactFramePadX, compactGap);
        const float rightW = dW + sp + bW + sp + lW;
        const float requiredW = pad * 2.0f + pW + m.compactMinCenterGap + rightW;

        if (toolbarWidth >= requiredW) {
            const float rightEdge = toolbarWidth - pad;
            const float lX = rightEdge - lW;
            const float bX = lX - sp - bW;
            const float dX = bX - sp - dW;

            plan.mode = ToolbarMode::Compact;
            plan.outerPadX = pad;
            plan.framePadX = m.compactFramePadX;
            plan.itemSpacingX = sp;
            pushSlot(ToolbarItem::Presets, pad, pW, true, true);
            pushSlot(ToolbarItem::Delta, dX, dW, false, true);
            pushSlot(ToolbarItem::Bypass, bX, bW, true, true);
            pushSlot(ToolbarItem::OutputLevels, lX, lW, true, true);
            return plan;
        }
    }

    // --- Tier 3: IconOnly (All 4 controls as compact vector symbol buttons) ---
    const float iconPad = m.iconOuterPadX;
    const float iconSp = m.iconItemSpacingX;
    const float iconW = iconOnlyW(m.iconFramePadX);

    {
        const float rightW = iconW * 3.0f + iconSp * 2.0f;
        const float requiredW = iconPad * 2.0f + iconW + m.iconMinCenterGap + rightW;

        if (toolbarWidth >= requiredW) {
            const float rightEdge = toolbarWidth - iconPad;
            const float lX = rightEdge - iconW;
            const float bX = lX - iconSp - iconW;
            const float dX = bX - iconSp - iconW;

            plan.mode = ToolbarMode::IconOnly;
            plan.outerPadX = iconPad;
            plan.framePadX = m.iconFramePadX;
            plan.itemSpacingX = iconSp;
            pushSlot(ToolbarItem::Presets, iconPad, iconW, false, false);
            pushSlot(ToolbarItem::Delta, dX, iconW, false, false);
            pushSlot(ToolbarItem::Bypass, bX, iconW, false, false);
            pushSlot(ToolbarItem::OutputLevels, lX, iconW, false, false);
            return plan;
        }
    }

    // --- Tier 4: Overflow (Ultra-narrow fallback; strictly non-overlapping) ---
    plan.mode = ToolbarMode::Overflow;
    plan.outerPadX = iconPad;
    plan.framePadX = m.iconFramePadX;
    plan.itemSpacingX = iconSp;

    const float overflowGap = std::min(m.iconMinCenterGap, iconSp);
    const float req3 = iconPad * 2.0f + iconW + overflowGap + iconW + iconSp + iconW;
    if (toolbarWidth >= req3) {
        // Fit: [Presets] ... [Bypass] [Overflow(Delta, OutputLevels)]
        const float rightEdge = toolbarWidth - iconPad;
        const float oX = rightEdge - iconW;
        const float bX = oX - iconSp - iconW;

        pushSlot(ToolbarItem::Presets, iconPad, iconW, false, false);
        pushSlot(ToolbarItem::Bypass, bX, iconW, false, false);
        pushSlot(ToolbarItem::Overflow, oX, iconW, false, false);
        plan.overflowDelta = true;
        plan.overflowLevels = true;
        return plan;
    }

    const float req2 = iconPad * 2.0f + iconW + overflowGap + iconW;
    if (toolbarWidth >= req2) {
        // Fit: [Presets] ... [Overflow(Delta, Bypass, OutputLevels)]
        const float rightEdge = toolbarWidth - iconPad;
        const float oX = rightEdge - iconW;

        pushSlot(ToolbarItem::Presets, iconPad, iconW, false, false);
        pushSlot(ToolbarItem::Overflow, oX, iconW, false, false);
        plan.overflowDelta = true;
        plan.overflowBypass = true;
        plan.overflowLevels = true;
        return plan;
    }

    // Extreme narrow: single centered [Overflow(All)] button if any positive width exists
    plan.overflowPresets = true;
    plan.overflowDelta = true;
    plan.overflowBypass = true;
    plan.overflowLevels = true;
    if (toolbarWidth > 0.0f) {
        const float w = std::min(iconW, std::max(1.0f, toolbarWidth - iconPad * 2.0f));
        const float x = std::max(0.0f, std::floor((toolbarWidth - w) * 0.5f));
        pushSlot(ToolbarItem::Overflow, x, w, false, false);
    }
    return plan;
}

} // namespace rps::gui
