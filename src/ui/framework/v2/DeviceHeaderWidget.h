#pragma once
// fw2::DeviceHeaderWidget — header strip for device strips in the
// detail panel's device chain.
//
// Renders the colored-stripe + expand toggle + bypass pill + device name
// + preset drop-down + optional remove button. Owns its own hit-test
// rects so clicks route to the right callback. Fires either the matching
// button callback, or onDragStart if the click landed on the device-name
// area (for chain reordering).
//
// Migrated from v1 fw::DeviceHeaderWidget. Paint uses ctx.textMetrics +
// direct pixel sizes instead of v1's scale-against-Theme::kFontSize.

#include "ui/framework/v2/Widget.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/framework/v2/Theme.h"
#include "ui/Theme.h"
#include "util/Logger.h"
#ifndef YAWN_TEST_BUILD
#include "ui/Renderer.h"
#endif

#include <cmath>
#include <functional>
#include <string>
#include <utility>

namespace yawn {
namespace ui {
namespace fw2 {

class DeviceHeaderWidget : public Widget {
public:
    using ActionCallback      = std::function<void()>;
    using ToggleCallback      = std::function<void(bool)>;
    using PresetClickCallback = std::function<void(float x, float y)>;

    enum class DeviceType { Instrument, AudioEffect, MidiEffect, Utility };

    DeviceHeaderWidget() {
        setName("DeviceHeaderWidget");
        setAutoCaptureOnUnhandledPress(false);
    }

    // ─── Configuration ──────────────────────────────────────────────────
    void setDeviceName(const std::string& name) { m_name = name; }
    void setDeviceType(DeviceType type)         { m_type = type; }
    void setBypassed(bool b)                    { m_bypassed = b; }
    bool isBypassed() const                     { return m_bypassed; }
    void setExpanded(bool e)                    { m_expanded = e; }
    bool isExpanded() const                     { return m_expanded; }
    void setRemovable(bool r)                   { m_removable = r; }
    void setPresetName(const std::string& n)    { m_presetName = n; }

    // ─── Callbacks ──────────────────────────────────────────────────────
    void setOnExpandToggle(ToggleCallback cb)     { m_onExpandToggle = std::move(cb); }
    void setOnBypassToggle(ToggleCallback cb)     { m_onBypassToggle = std::move(cb); }
    void setOnRemove(ActionCallback cb)            { m_onRemove      = std::move(cb); }
    void setOnDragStart(ActionCallback cb)         { m_onDragStart   = std::move(cb); }
    void setOnPresetClick(PresetClickCallback cb)  { m_onPresetClick = std::move(cb); }
    void setOnOpenEditor(ActionCallback cb)         { m_onOpenEditor = std::move(cb); }
    void setEditorButtonVisible(bool v)             { m_showEditor = v; }
    bool editorButtonVisible() const                { return m_showEditor; }

    // ─── Device-type stripe color ──────────────────────────────────────
    Color deviceColor() const {
        switch (m_type) {
            case DeviceType::Instrument:  return {60, 120, 200, 255};
            case DeviceType::AudioEffect: return {180, 80, 200, 255};
            case DeviceType::MidiEffect:  return {200, 160, 60, 255};
            case DeviceType::Utility:     return {100, 180, 100, 255};
        }
        return {180, 80, 200, 255};
    }

    static constexpr float kHeaderH = 24.0f;
    static constexpr float kBtnSize = 16.0f;
    static constexpr float kBypassW = 24.0f;
    static constexpr float kStripeH = 3.0f;

    // fw2 TextMetrics takes actual pixel sizes. The v1 widget used a
    // `pt / Theme::kFontSize(=26)` scale against a 48-px font bake,
    // yielding ~22/18/16 px at pt={12,10,9}. The button rows are only
    // 19 px tall (kHeaderH - kStripeH - 2) so kFsSmall can't exceed ~18
    // without clipping the glyph box vertically.
    static constexpr float kFsMed   = 20.0f;
    static constexpr float kFsSmall = 16.0f;
    static constexpr float kFsTiny  = 14.0f;

    // Hit-test rects (public so tests can inspect; kept in sync by
    // onLayout + render).
    Rect expandBtnRect() const { return m_expandBtn; }
    Rect bypassBtnRect() const { return m_bypassBtn; }
    Rect removeBtnRect() const { return m_removeBtn; }
    Rect presetBtnRect() const { return m_presetBtn; }
    Rect editorBtnRect() const { return m_editorBtn; }

    // ─── Layout ─────────────────────────────────────────────────────────

    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({c.maxW, kHeaderH});
    }

    void onLayout(Rect bounds, UIContext& ctx) override {
        Widget::onLayout(bounds, ctx);
        const float x = bounds.x, y = bounds.y, w = bounds.w;
        if (!m_expanded || w < 96.0f) {
            // Compact non-overlapping layout for collapsed (60px) strips:
            // [expand 16px] [bypass 20px] [remove 15px]
            m_expandBtn = {x + 3,  y + 4, 16.0f, kBtnSize};
            m_bypassBtn = {x + 20, y + 4, 20.0f, kBtnSize};
            m_removeBtn = m_removable ? Rect{x + w - 18, y + 4, 15.0f, kBtnSize}
                                      : Rect{};
            m_editorBtn = {};
            m_presetBtn = {};
            return;
        }
        m_expandBtn = {x + 4,  y + 4, kBtnSize, kBtnSize};
        m_bypassBtn = {x + 22, y + 4, kBypassW, kBtnSize};
        m_removeBtn = m_removable ? Rect{x + w - 20, y + 4, kBtnSize, kBtnSize}
                                   : Rect{};
        const float buttonRight = m_removable ? (x + w - 24) : (x + w - 4);
        m_editorBtn = m_showEditor ? Rect{buttonRight - 30, y + 4, 28, kBtnSize}
                                   : Rect{};
        recomputePresetRect(bounds, ctx);
    }

    // ─── Rendering ──────────────────────────────────────────────────────

#ifdef YAWN_TEST_BUILD
    void render(UIContext&) override {}
#else
    void render(UIContext& ctx) override {
        if (!isVisible()) return;
        if (!ctx.renderer) return;
        auto& r = *ctx.renderer;

        // Preset rect depends on font metrics — keep it up-to-date in
        // case DPI/font changed after the last onLayout.
        recomputePresetRect(m_bounds, ctx);

        const auto& pal = theme().palette;
        const auto& met = theme().metrics;
        const float x = m_bounds.x, y = m_bounds.y, w = m_bounds.w;

        // Subtle elevated header band + bottom hairline divider.
        const Color bg = m_bypassed ? pal.controlBg : pal.surface;
        r.drawRoundedRectAA(x + 1.5f, y + 1.5f, w - 3.0f, kHeaderH - 1.5f,
                            std::max(0.0f, met.cornerRadius - 1.0f), bg);
        r.drawRect(x + 2.0f, y + kHeaderH - 1.0f, w - 4.0f, 1.0f, pal.borderSubtle);

        // Category accent stripe along the top edge.
        Color stripe = deviceColor();
        if (m_bypassed) { stripe.r /= 2; stripe.g /= 2; stripe.b /= 2; }
        r.drawRoundedRectAA(x + 4.0f, y + 2.0f, w - 8.0f, kStripeH, 1.5f, stripe);

        auto* tm = ctx.textMetrics;

        const bool compact = (!m_expanded || w < 96.0f);

        // Expand/collapse toggle
        const char* tog = m_expanded ? "\xe2\x96\xbc" : "\xe2\x96\xb6";
        if (tm) tm->drawText(r, tog, m_expandBtn.x, m_expandBtn.y,
                              kFsSmall, pal.textSecondary);

        // Bypass pill — crisp AA rounded pill using semantic theme colors.
        const Color bpBg  = m_bypassed ? pal.controlBg : pal.accentActive;
        const Color bpBrd = m_bypassed ? pal.borderSubtle : pal.accent;
        const Color bpTxt = m_bypassed ? pal.textDim : pal.textPrimary;
        r.drawRoundedRectWithBorder(
            m_bypassBtn.x, m_bypassBtn.y, m_bypassBtn.w, m_bypassBtn.h,
            4.0f, bpBg, bpBrd, 1.0f);
        if (tm) {
            const char* bpLabel = m_bypassed ? "Off" : "On";
            const float bpFs = compact ? 12.0f : kFsTiny;
            const float bpLabelW = tm->textWidth(bpLabel, bpFs);
            tm->drawText(r, bpLabel,
                          m_bypassBtn.x + (m_bypassBtn.w - bpLabelW) * 0.5f,
                          m_bypassBtn.y + 3, bpFs, bpTxt);
        }

        // Device name (clipped so long names never overwrite Preset / UI / X)
        if (!compact) {
            const Color nameC = m_bypassed ? pal.textDim : pal.textPrimary;
            const float nameX = m_bypassBtn.x + m_bypassBtn.w + 6.0f;
            float nameMaxRight = m_removable ? (m_removeBtn.x - 4.0f) : (x + w - 4.0f);
            if (m_showEditor && m_editorBtn.w > 0)
                nameMaxRight = std::min(nameMaxRight, m_editorBtn.x - 4.0f);
            if (m_presetBtn.w > 0)
                nameMaxRight = std::min(nameMaxRight, m_presetBtn.x - 4.0f);
            const float nameAvailW = std::max(0.0f, nameMaxRight - nameX);
            if (tm && nameAvailW > 4.0f) {
                r.pushClip(nameX, y, nameAvailW, kHeaderH);
                tm->drawText(r, m_name, nameX, m_expandBtn.y, kFsMed, nameC);
                r.popClip();
            }
        }

        // VST3 editor button
        if (!compact && m_showEditor && m_editorBtn.w > 0) {
            r.drawRoundedRectWithBorder(
                m_editorBtn.x, m_editorBtn.y, m_editorBtn.w, m_editorBtn.h,
                4.0f, pal.controlBg, pal.modulation, 1.0f);
            if (tm) {
                const float tw = tm->textWidth("UI", kFsTiny);
                tm->drawText(r, "UI",
                             m_editorBtn.x + (m_editorBtn.w - tw) * 0.5f,
                             m_editorBtn.y + 3, kFsTiny, pal.modulation);
            }
        }

        // Remove button
        if (m_removable && m_removeBtn.w > 0) {
            r.drawRoundedRectWithBorder(
                m_removeBtn.x, m_removeBtn.y, m_removeBtn.w, m_removeBtn.h,
                4.0f, pal.controlBg, pal.borderSubtle, 1.0f);
            if (tm) {
                const float tw = tm->textWidth("X", kFsSmall);
                tm->drawText(r, "X",
                              m_removeBtn.x + (m_removeBtn.w - tw) * 0.5f,
                              m_removeBtn.y + 3,
                              kFsSmall, pal.error);
            }
        }

        // Preset drop-down pill.
        if (!compact && m_presetBtn.w > 0) {
            r.drawRoundedRectWithBorder(
                m_presetBtn.x, m_presetBtn.y, m_presetBtn.w, m_presetBtn.h,
                4.0f, pal.controlBg, pal.border, 1.0f);
            if (tm) {
                const std::string label = presetButtonLabel();
                const Color tc = pal.textSecondary;
                const float tx     = m_presetBtn.x + 4;
                const float availW = m_presetBtn.w - 8.0f;
                const float labelW = tm->textWidth(label, kFsSmall);
                if (labelW <= availW || availW <= 0.0f) {
                    m_presetMarqueeFrame = 0.0f;
                    tm->drawText(r, label, tx, m_expandBtn.y, kFsSmall, tc);
                } else {
                    r.pushClip(m_presetBtn.x + 2, m_presetBtn.y,
                               m_presetBtn.w - 4, m_presetBtn.h);
                    constexpr float kPauseFrames = 60.0f;  // ~1s at 60 Hz
                    constexpr float kPxPerFrame  = 0.5f;   // ~30 px/s
                    const float maxOff   = labelW - availW + 8.0f;
                    const float scrollFr = maxOff / kPxPerFrame;
                    const float totalFr  = scrollFr + 2.0f * kPauseFrames;
                    const float t = std::fmod(m_presetMarqueeFrame, totalFr);
                    float off;
                    if (t < kPauseFrames)                 off = 0.0f;
                    else if (t < kPauseFrames + scrollFr) off = (t - kPauseFrames) * kPxPerFrame;
                    else                                  off = maxOff;
                    tm->drawText(r, label, tx - off, m_expandBtn.y, kFsSmall, tc);
                    r.popClip();
                    m_presetMarqueeFrame += 1.0f;
                }
            }
        }
    }
#endif

    // ─── Interaction ────────────────────────────────────────────────────

    bool onMouseDown(MouseEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        const float px = e.x, py = e.y;

        // Full-header-height hit test so clicks slightly above/below the
        // 16px visual pill don't miss the button and trigger drag-to-reorder.
        auto hitBtn = [this](const Rect& r, float hx, float hy, float padX = 1.0f) -> bool {
            if (r.w <= 0.0f || r.h <= 0.0f) return false;
            return hx >= r.x - padX && hx < r.x + r.w + padX
                && hy >= m_bounds.y && hy < m_bounds.y + m_bounds.h;
        };

        if (m_removable && hitBtn(m_removeBtn, px, py, 2.0f)) {
            if (m_onRemove) m_onRemove();
            return true;
        }
        if (m_showEditor && hitBtn(m_editorBtn, px, py, 1.0f)) {
            if (m_onOpenEditor) m_onOpenEditor();
            return true;
        }
        if (hitBtn(m_expandBtn, px, py, 1.0f)) {
            m_expanded = !m_expanded;
            if (m_onExpandToggle) m_onExpandToggle(m_expanded);
            return true;
        }
        if (hitBtn(m_bypassBtn, px, py, 1.0f)) {
            m_bypassed = !m_bypassed;
            if (m_onBypassToggle) m_onBypassToggle(m_bypassed);
            return true;
        }
        if (m_presetBtn.w > 0 && hitBtn(m_presetBtn, px, py, 0.0f)) {
            if (m_onPresetClick)
                m_onPresetClick(m_presetBtn.x, m_presetBtn.y + m_presetBtn.h + 2);
            return true;
        }
        if (m_onDragStart) {
            m_onDragStart();
            return true;
        }
        return false;
    }

private:
    std::string m_name;
    std::string m_presetName;
    DeviceType  m_type      = DeviceType::AudioEffect;
    bool        m_bypassed  = false;
    bool        m_expanded  = true;
    bool        m_removable = true;

    ToggleCallback       m_onExpandToggle;
    ToggleCallback       m_onBypassToggle;
    ActionCallback       m_onRemove;
    ActionCallback       m_onDragStart;
    PresetClickCallback  m_onPresetClick;
    ActionCallback       m_onOpenEditor;
    bool                 m_showEditor = false;

    Rect m_expandBtn{};
    Rect m_bypassBtn{};
    Rect m_removeBtn{};
    Rect m_presetBtn{};
    Rect m_editorBtn{};
    float m_presetMarqueeFrame = 0.0f;  // billboard scroll for long preset names

    std::string presetButtonLabel() const {
        const char* pLabel = m_presetName.empty() ? "Preset" : m_presetName.c_str();
        return std::string(pLabel) + " \xe2\x96\xbe";
    }

    void recomputePresetRect(Rect bounds, UIContext& ctx) {
        const float x = bounds.x, y = bounds.y, w = bounds.w;
        if (!m_expanded || w < 96.0f) {
            m_presetBtn = {};
            return;
        }
        const float nameX   = m_bypassBtn.x + m_bypassBtn.w + 6.0f;
        float nameW = 0;
        float labelW = 0;
        if (ctx.textMetrics) {
            nameW  = ctx.textMetrics->textWidth(m_name, kFsMed);
            labelW = ctx.textMetrics->textWidth(presetButtonLabel(), kFsSmall);
        } else {
            // Fallback approximation when text metrics aren't wired up
            // (unit tests). 8 px/char matches the other fw2 widgets'
            // test-mode assumption.
            nameW  = static_cast<float>(m_name.size()) * 8.0f;
            labelW = static_cast<float>(presetButtonLabel().size()) * 8.0f;
        }

        const float maxRight = (m_showEditor && m_editorBtn.w > 0)
                                   ? (m_editorBtn.x - 4.0f)
                                   : (m_removable ? (m_removeBtn.x - 4.0f) : (x + w - 4.0f));
        const float desiredPresetW = labelW + 10.0f;
        // Reserve at least 48px for the device name so preset never crushes it,
        // and hide preset instead of overflowing onto UI / X when too narrow.
        const float minPresetX = nameX + std::min(nameW + 8.0f, std::max(48.0f, (maxRight - nameX) * 0.55f));
        const float availW = maxRight - minPresetX;
        if (availW < 28.0f) {
            m_presetBtn = {};
            return;
        }
        const float presetH = kHeaderH - kStripeH - 2.0f;
        const float presetY = y + kStripeH + 1.0f;
        const float presetW = std::min(desiredPresetW, availW);
        m_presetBtn = {minPresetX, presetY, presetW, presetH};
    }

    static bool hitTestRect(const Rect& r, float px, float py) {
        return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
    }
};

} // namespace fw2
} // namespace ui
} // namespace yawn
