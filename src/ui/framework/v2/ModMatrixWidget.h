#pragma once

// ModMatrixWidget.h — Compact visual Modulation Matrix + LFO panel for
// YAWN instruments (Sampler, Multisampler, SubtractiveSynth, FMSynth,
// WavetableSynth, GranularSynth, KarplusStrong).
//
// Displays:
//   - "MOD MATRIX" header
//   - Built-in LFO row: [Shape pill] + [Rate horizontal drag bar (0.1–20 Hz)]
//   - 2 modulation routing rows: [Source pill] → [Target pill] [Bipolar depth bar]
//
// Works cleanly in both full GUI builds and YAWN_TEST_BUILD (rendering
// compiles out under YAWN_TEST_BUILD while layout & hit-testing remain active).

#include "ui/framework/v2/Widget.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/framework/v2/Theme.h"
#include "instruments/ModMatrix.h"

#ifndef YAWN_TEST_BUILD
#include "ui/Renderer.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>

namespace yawn {
namespace ui {
namespace fw2 {

class ModMatrixWidget : public Widget {
public:
    static constexpr float kPreferredWidth = 248.0f;
    static constexpr float kMinHeight      = 144.0f;
    static constexpr int   kNumSlots       = 2;

    // Parameter offsets relative to m_baseParam (8 contiguous parameters).
    static constexpr int kOffLfoShape = 0;
    static constexpr int kOffLfoRate  = 1;
    static constexpr int kOffMod1Src  = 2;
    static constexpr int kOffMod1Dst  = 3;
    static constexpr int kOffMod1Amt  = 4;
    static constexpr int kOffMod2Src  = 5;
    static constexpr int kOffMod2Dst  = 6;
    static constexpr int kOffMod2Amt  = 7;

    struct SlotState {
        int   src    = 0;
        int   dst    = 0;
        float amount = 0.0f; // [-1, +1]
    };

    ModMatrixWidget() {
        setName("ModMatrixWidget");
        setAutoCaptureOnUnhandledPress(false);
    }

    void setBaseParam(int baseParam) { m_baseParam = baseParam; }
    int  baseParam() const { return m_baseParam; }

    void setOnParamChange(std::function<void(int, float)> cb) {
        m_onParamChange = std::move(cb);
    }

    void syncFromValues(int lfoShape, float lfoRate,
                        int m1Src, int m1Dst, float m1Amt,
                        int m2Src, int m2Dst, float m2Amt) {
        m_lfoShape = std::clamp(lfoShape, 0, static_cast<int>(instruments::ModLfoShape::Count) - 1);
        if (m_drag != DragTarget::LfoRate)
            m_lfoRate = std::clamp(lfoRate, 0.1f, 20.0f);
        m_slots[0].src = std::clamp(m1Src, 0, static_cast<int>(instruments::ModSource::Count) - 1);
        m_slots[0].dst = std::clamp(m1Dst, 0, static_cast<int>(instruments::ModTarget::Count) - 1);
        if (m_drag != DragTarget::Slot0Amt)
            m_slots[0].amount = std::clamp(m1Amt, -1.0f, 1.0f);
        m_slots[1].src = std::clamp(m2Src, 0, static_cast<int>(instruments::ModSource::Count) - 1);
        m_slots[1].dst = std::clamp(m2Dst, 0, static_cast<int>(instruments::ModTarget::Count) - 1);
        if (m_drag != DragTarget::Slot1Amt)
            m_slots[1].amount = std::clamp(m2Amt, -1.0f, 1.0f);
    }

    void updateParamValue(int paramIndex, float value) {
        if (m_baseParam < 0) return;
        const int off = paramIndex - m_baseParam;
        if (off < 0 || off > kOffMod2Amt) return;
        switch (off) {
            case kOffLfoShape:
                m_lfoShape = std::clamp(static_cast<int>(std::round(value)), 0, 4);
                break;
            case kOffLfoRate:
                if (m_drag != DragTarget::LfoRate)
                    m_lfoRate = std::clamp(value, 0.1f, 20.0f);
                break;
            case kOffMod1Src:
                m_slots[0].src = std::clamp(static_cast<int>(std::round(value)), 0, 5);
                break;
            case kOffMod1Dst:
                m_slots[0].dst = std::clamp(static_cast<int>(std::round(value)), 0, 5);
                break;
            case kOffMod1Amt:
                if (m_drag != DragTarget::Slot0Amt)
                    m_slots[0].amount = std::clamp(value, -1.0f, 1.0f);
                break;
            case kOffMod2Src:
                m_slots[1].src = std::clamp(static_cast<int>(std::round(value)), 0, 5);
                break;
            case kOffMod2Dst:
                m_slots[1].dst = std::clamp(static_cast<int>(std::round(value)), 0, 5);
                break;
            case kOffMod2Amt:
                if (m_drag != DragTarget::Slot1Amt)
                    m_slots[1].amount = std::clamp(value, -1.0f, 1.0f);
                break;
            default: break;
        }
    }

    // Accessors for testing & inspection
    int   lfoShape() const { return m_lfoShape; }
    float lfoRate()  const { return m_lfoRate; }
    int   slotSource(int i) const { return (i >= 0 && i < kNumSlots) ? m_slots[i].src : 0; }
    int   slotTarget(int i) const { return (i >= 0 && i < kNumSlots) ? m_slots[i].dst : 0; }
    float slotAmount(int i) const { return (i >= 0 && i < kNumSlots) ? m_slots[i].amount : 0.0f; }

    // Hit-test sub-rects in global coordinates (also useful for tests)
    Rect lfoShapeRect() const { return m_lfoShapeRect; }
    Rect lfoRateRect()  const { return m_lfoRateRect; }
    Rect slotSrcRect(int i) const { return (i >= 0 && i < kNumSlots) ? m_slotRects[i].src : Rect{}; }
    Rect slotDstRect(int i) const { return (i >= 0 && i < kNumSlots) ? m_slotRects[i].dst : Rect{}; }
    Rect slotAmtRect(int i) const { return (i >= 0 && i < kNumSlots) ? m_slotRects[i].amt : Rect{}; }

    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({kPreferredWidth, std::max(kMinHeight, c.minH)});
    }

    void onLayout(Rect bounds, UIContext& ctx) override {
        Widget::onLayout(bounds, ctx);
        computeSubRects();
    }

    void cancelDrag() {
        if (m_drag != DragTarget::None) {
            m_drag = DragTarget::None;
            releaseMouse();
        }
    }

#ifdef YAWN_TEST_BUILD
    void render(UIContext&) override {}
#else
    void render(UIContext& ctx) override {
        if (!isVisible() || !ctx.renderer) return;
        computeSubRects();
        auto& r = *ctx.renderer;
        auto* tm = ctx.textMetrics;
        const auto& pal = theme().palette;

        // Card container matching GroupedKnobBody section cards
        r.drawRoundedRectWithBorder(
            m_bounds.x, m_bounds.y + 1.0f,
            m_bounds.w, m_bounds.h - 2.0f,
            5.0f, pal.controlBg, pal.borderSubtle, 1.0f);

        const float headerFs = 8.0f * (48.0f / 26.0f);
        const float cellFs   = 8.2f * (48.0f / 26.0f);
        const float microFs  = 7.0f * (48.0f / 26.0f);

        if (tm) {
            tm->drawText(r, "MOD MATRIX", m_bounds.x + 8.0f, m_bounds.y + 3.0f,
                         headerFs, pal.accent);
        }

        // ── LFO strip ────────────────────────────────────────────────
        if (tm) {
            const float lh = tm->lineHeight(microFs);
            const float ty = m_lfoShapeRect.y + (m_lfoShapeRect.h - lh) * 0.5f - lh * 0.14f;
            tm->drawText(r, "LFO", m_bounds.x + 8.0f, ty, microFs, pal.textSecondary);
        }

        // LFO shape pill
        drawPill(r, tm, m_lfoShapeRect, instruments::kModLfoShapeLabels[m_lfoShape],
                 cellFs, /*active*/true, /*accentTint*/false);

        // LFO rate horizontal log bar
        {
            const Rect& rb = m_lfoRateRect;
            r.drawRoundedRectWithBorder(rb.x, rb.y, rb.w, rb.h, 4.0f,
                                        pal.panelBg, pal.borderSubtle, 1.0f);
            const float norm = rateToNorm(m_lfoRate);
            const float fillW = std::max(0.0f, (rb.w - 2.0f) * norm);
            if (fillW > 1.0f) {
                r.drawRoundedRectAA(rb.x + 1.0f, rb.y + 1.0f, fillW, rb.h - 2.0f, 3.0f,
                                    Color(pal.accent.r, pal.accent.g, pal.accent.b, 85));
            }
            if (tm) {
                char buf[24];
                if (m_lfoRate >= 10.0f) std::snprintf(buf, sizeof(buf), "%.1f Hz", m_lfoRate);
                else                     std::snprintf(buf, sizeof(buf), "%.2f Hz", m_lfoRate);
                drawCenteredText(r, tm, rb, buf, cellFs, pal.textPrimary);
            }
        }

        // Subtle divider below LFO strip
        const float divY = m_lfoShapeRect.y + m_lfoShapeRect.h + 6.0f;
        r.drawRect(m_bounds.x + 8.0f, divY, m_bounds.w - 16.0f, 1.0f, pal.borderSubtle);

        // Column micro-labels
        if (tm) {
            const float colY = divY + 3.0f;
            tm->drawText(r, "SRC",   m_slotRects[0].src.x + 2.0f, colY, microFs, pal.textSecondary);
            tm->drawText(r, "DST",   m_slotRects[0].dst.x + 2.0f, colY, microFs, pal.textSecondary);
            tm->drawText(r, "DEPTH", m_slotRects[0].amt.x + 2.0f, colY, microFs, pal.textSecondary);
        }

        // ── Routing rows ─────────────────────────────────────────────
        for (int i = 0; i < kNumSlots; ++i) {
            const auto& sl = m_slots[i];
            const auto& sr = m_slotRects[i];
            const bool active = (sl.src != 0 && sl.dst != 0 && std::fabs(sl.amount) > 0.005f);

            // Row number badge
            if (tm) {
                char num[4];
                std::snprintf(num, sizeof(num), "%d", i + 1);
                const float lh = tm->lineHeight(microFs);
                const float ty = sr.src.y + (sr.src.h - lh) * 0.5f - lh * 0.14f;
                tm->drawText(r, num, m_bounds.x + 8.0f, ty, microFs,
                             active ? pal.accent : pal.textSecondary);
            }

            drawPill(r, tm, sr.src, instruments::kModSourceLabels[sl.src],
                     cellFs, sl.src != 0, active);

            // Arrow between SRC and DST
            if (tm) {
                const Rect arrowR{sr.src.x + sr.src.w, sr.src.y,
                                  sr.dst.x - (sr.src.x + sr.src.w), sr.src.h};
                drawCenteredText(r, tm, arrowR, "->", microFs,
                                 active ? pal.accent : pal.textSecondary);
            }

            drawPill(r, tm, sr.dst, instruments::kModTargetLabels[sl.dst],
                     cellFs, sl.dst != 0, active);

            // Bipolar depth bar
            const Rect& ab = sr.amt;
            r.drawRoundedRectWithBorder(ab.x, ab.y, ab.w, ab.h, 4.0f,
                                        pal.panelBg,
                                        active ? Color(pal.accent.r, pal.accent.g, pal.accent.b, 140)
                                               : pal.borderSubtle,
                                        1.0f);
            const float cx = ab.x + ab.w * 0.5f;
            const float halfW = (ab.w - 4.0f) * 0.5f;
            const float fillW = std::fabs(sl.amount) * halfW;
            if (fillW > 0.8f) {
                if (sl.amount > 0.0f) {
                    r.drawRoundedRectAA(cx, ab.y + 2.0f, fillW, ab.h - 4.0f, 2.0f,
                                        Color(pal.accent.r, pal.accent.g, pal.accent.b, 175));
                } else {
                    r.drawRoundedRectAA(cx - fillW, ab.y + 2.0f, fillW, ab.h - 4.0f, 2.0f,
                                        Color(pal.modulation.r, pal.modulation.g, pal.modulation.b, 175));
                }
            }
            // Center zero tick
            r.drawRect(cx - 0.5f, ab.y + 2.0f, 1.0f, ab.h - 4.0f, pal.borderSubtle);

            if (tm) {
                char buf[16];
                const int pct = static_cast<int>(std::round(sl.amount * 100.0f));
                if (pct > 0)      std::snprintf(buf, sizeof(buf), "+%d%%", pct);
                else if (pct < 0) std::snprintf(buf, sizeof(buf), "%d%%",  pct);
                else              std::snprintf(buf, sizeof(buf), "0%%");
                drawCenteredText(r, tm, ab, buf, cellFs, active ? pal.textPrimary : pal.textSecondary);
            }
        }
    }
#endif

    // ─── Input handling ──────────────────────────────────────────────

    bool onMouseDown(MouseEvent& e) override {
        computeSubRects();
        const float gx = e.x;
        const float gy = e.y;
        const int stepDir = (e.button == MouseButton::Right) ? -1 : 1;

        if (hit(m_lfoShapeRect, gx, gy)) {
            const int n = static_cast<int>(instruments::ModLfoShape::Count);
            m_lfoShape = (m_lfoShape + stepDir + n) % n;
            emitParam(kOffLfoShape, static_cast<float>(m_lfoShape));
            return true;
        }
        if (hit(m_lfoRateRect, gx, gy)) {
            if (e.clickCount >= 2) {
                m_lfoRate = 2.0f;
                emitParam(kOffLfoRate, m_lfoRate);
                return true;
            }
            m_drag = DragTarget::LfoRate;
            m_dragStartX = gx;
            m_dragStartVal = rateToNorm(m_lfoRate);
            setRateFromX(gx);
            captureMouse();
            return true;
        }

        for (int i = 0; i < kNumSlots; ++i) {
            if (hit(m_slotRects[i].src, gx, gy)) {
                const int n = static_cast<int>(instruments::ModSource::Count);
                m_slots[i].src = (m_slots[i].src + stepDir + n) % n;
                emitParam(i == 0 ? kOffMod1Src : kOffMod2Src,
                          static_cast<float>(m_slots[i].src));
                return true;
            }
            if (hit(m_slotRects[i].dst, gx, gy)) {
                const int n = static_cast<int>(instruments::ModTarget::Count);
                m_slots[i].dst = (m_slots[i].dst + stepDir + n) % n;
                emitParam(i == 0 ? kOffMod1Dst : kOffMod2Dst,
                          static_cast<float>(m_slots[i].dst));
                return true;
            }
            if (hit(m_slotRects[i].amt, gx, gy)) {
                if (e.clickCount >= 2) {
                    m_slots[i].amount = 0.0f;
                    emitParam(i == 0 ? kOffMod1Amt : kOffMod2Amt, 0.0f);
                    return true;
                }
                m_drag = (i == 0) ? DragTarget::Slot0Amt : DragTarget::Slot1Amt;
                m_dragStartX = gx;
                m_dragStartVal = m_slots[i].amount;
                setSlotAmountFromX(i, gx);
                captureMouse();
                return true;
            }
        }
        return false;
    }

    bool onMouseMove(MouseMoveEvent& e) override {
        if (m_drag == DragTarget::None) return false;
        if (!hasMouseCapture()) {
            m_drag = DragTarget::None;
            return false;
        }
        const bool fine = (e.modifiers & ModifierKey::Shift) != 0;
        if (m_drag == DragTarget::LfoRate) {
            if (fine) {
                const float dx = (e.x - m_dragStartX) / std::max(40.0f, m_lfoRateRect.w * 4.0f);
                const float norm = std::clamp(m_dragStartVal + dx, 0.0f, 1.0f);
                m_lfoRate = normToRate(norm);
                emitParam(kOffLfoRate, m_lfoRate);
            } else {
                setRateFromX(e.x);
            }
            return true;
        }
        const int idx = (m_drag == DragTarget::Slot0Amt) ? 0 : 1;
        if (fine) {
            const float dx = (e.x - m_dragStartX) / std::max(40.0f, m_slotRects[idx].amt.w * 2.0f);
            m_slots[idx].amount = std::clamp(m_dragStartVal + dx, -1.0f, 1.0f);
            emitParam(idx == 0 ? kOffMod1Amt : kOffMod2Amt, m_slots[idx].amount);
        } else {
            setSlotAmountFromX(idx, e.x);
        }
        return true;
    }

    bool onMouseUp(MouseEvent&) override {
        if (m_drag != DragTarget::None) {
            m_drag = DragTarget::None;
            releaseMouse();
            return true;
        }
        return false;
    }

    bool onScroll(ScrollEvent& e) override {
        computeSubRects();
        const int dir = (e.dy > 0.0f) ? 1 : (e.dy < 0.0f ? -1 : 0);
        if (dir == 0) return false;
        const bool fine = (e.modifiers & ModifierKey::Shift) != 0;

        if (hit(m_lfoShapeRect, e.x, e.y)) {
            const int n = static_cast<int>(instruments::ModLfoShape::Count);
            m_lfoShape = (m_lfoShape + dir + n) % n;
            emitParam(kOffLfoShape, static_cast<float>(m_lfoShape));
            return true;
        }
        if (hit(m_lfoRateRect, e.x, e.y)) {
            const float norm = std::clamp(rateToNorm(m_lfoRate) + dir * (fine ? 0.01f : 0.05f), 0.0f, 1.0f);
            m_lfoRate = normToRate(norm);
            emitParam(kOffLfoRate, m_lfoRate);
            return true;
        }
        for (int i = 0; i < kNumSlots; ++i) {
            if (hit(m_slotRects[i].src, e.x, e.y)) {
                const int n = static_cast<int>(instruments::ModSource::Count);
                m_slots[i].src = (m_slots[i].src + dir + n) % n;
                emitParam(i == 0 ? kOffMod1Src : kOffMod2Src, static_cast<float>(m_slots[i].src));
                return true;
            }
            if (hit(m_slotRects[i].dst, e.x, e.y)) {
                const int n = static_cast<int>(instruments::ModTarget::Count);
                m_slots[i].dst = (m_slots[i].dst + dir + n) % n;
                emitParam(i == 0 ? kOffMod1Dst : kOffMod2Dst, static_cast<float>(m_slots[i].dst));
                return true;
            }
            if (hit(m_slotRects[i].amt, e.x, e.y)) {
                m_slots[i].amount = std::clamp(m_slots[i].amount + dir * (fine ? 0.01f : 0.05f), -1.0f, 1.0f);
                emitParam(i == 0 ? kOffMod1Amt : kOffMod2Amt, m_slots[i].amount);
                return true;
            }
        }
        return false;
    }

private:
    enum class DragTarget { None, LfoRate, Slot0Amt, Slot1Amt };
    struct SlotRects { Rect src, dst, amt; };

    static bool hit(const Rect& r, float x, float y) {
        return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
    }

    // Log mapping between [0.1, 20.0] Hz and [0, 1]
    static float rateToNorm(float hz) {
        const float clamped = std::clamp(hz, 0.1f, 20.0f);
        return std::log(clamped / 0.1f) / std::log(200.0f);
    }
    static float normToRate(float norm) {
        return 0.1f * std::pow(200.0f, std::clamp(norm, 0.0f, 1.0f));
    }

    void setRateFromX(float gx) {
        const float norm = std::clamp((gx - m_lfoRateRect.x) / std::max(1.0f, m_lfoRateRect.w), 0.0f, 1.0f);
        m_lfoRate = normToRate(norm);
        emitParam(kOffLfoRate, m_lfoRate);
    }

    void setSlotAmountFromX(int idx, float gx) {
        const Rect& ab = m_slotRects[idx].amt;
        const float norm = std::clamp((gx - ab.x) / std::max(1.0f, ab.w), 0.0f, 1.0f);
        float amt = norm * 2.0f - 1.0f;
        // Gentle center snap within ±2% so zeroing is effortless
        if (std::fabs(amt) < 0.025f) amt = 0.0f;
        m_slots[idx].amount = amt;
        emitParam(idx == 0 ? kOffMod1Amt : kOffMod2Amt, amt);
    }

    void emitParam(int offset, float value) {
        if (m_onParamChange && m_baseParam >= 0)
            m_onParamChange(m_baseParam + offset, value);
    }

    void computeSubRects() {
        const float x = m_bounds.x;
        const float y = m_bounds.y;
        const float w = m_bounds.w;
        const float pad = 8.0f;
        const float innerW = std::max(120.0f, w - pad * 2.0f);

        // LFO strip
        const float lfoY = y + 24.0f;
        const float rowH = 26.0f;
        const float lfoLblW = 28.0f;
        const float shapeW  = 46.0f;
        const float gap     = 6.0f;
        m_lfoShapeRect = {x + pad + lfoLblW, lfoY, shapeW, rowH};
        const float rateX = m_lfoShapeRect.x + shapeW + gap;
        m_lfoRateRect  = {rateX, lfoY, std::max(40.0f, (x + w - pad) - rateX), rowH};

        // Routing rows
        const float rowsTop = lfoY + rowH + 24.0f;
        const float rowPitch = 34.0f;
        const float numW = 14.0f;
        const float srcW = 48.0f;
        const float arrW = 14.0f;
        const float dstW = 54.0f;
        const float amtGap = 6.0f;
        const float srcX = x + pad + numW;
        const float dstX = srcX + srcW + arrW;
        const float amtX = dstX + dstW + amtGap;
        const float amtW = std::max(48.0f, (x + pad + innerW) - amtX);

        for (int i = 0; i < kNumSlots; ++i) {
            const float ry = rowsTop + i * rowPitch;
            m_slotRects[i].src = {srcX, ry, srcW, rowH};
            m_slotRects[i].dst = {dstX, ry, dstW, rowH};
            m_slotRects[i].amt = {amtX, ry, amtW, rowH};
        }
    }

#ifndef YAWN_TEST_BUILD
    static void drawCenteredText(Renderer2D& r, TextMetrics* tm, const Rect& box,
                                 const char* text, float fs, Color col) {
        if (!tm || !text) return;
        const float tw = tm->textWidth(text, fs);
        const float lh = tm->lineHeight(fs);
        const float tx = box.x + (box.w - tw) * 0.5f;
        const float ty = box.y + (box.h - lh) * 0.5f - lh * 0.14f;
        tm->drawText(r, text, tx, ty, fs, col);
    }

    static void drawPill(Renderer2D& r, TextMetrics* tm, const Rect& box,
                         const char* text, float fs, bool nonZero, bool accentTint) {
        const auto& pal = theme().palette;
        const Color bg = accentTint
            ? Color(pal.accent.r, pal.accent.g, pal.accent.b, 44)
            : pal.panelBg;
        const Color border = accentTint
            ? Color(pal.accent.r, pal.accent.g, pal.accent.b, 165)
            : pal.borderSubtle;
        const Color fg = nonZero ? pal.textPrimary : pal.textSecondary;
        r.drawRoundedRectWithBorder(box.x, box.y, box.w, box.h, 4.0f, bg, border, 1.0f);
        drawCenteredText(r, tm, box, text, fs, fg);
    }
#endif

    int                         m_baseParam = -1;
    int                         m_lfoShape  = 0;
    float                       m_lfoRate   = 2.0f;
    std::array<SlotState, kNumSlots> m_slots{};

    Rect                        m_lfoShapeRect{};
    Rect                        m_lfoRateRect{};
    std::array<SlotRects, kNumSlots> m_slotRects{};

    DragTarget                  m_drag = DragTarget::None;
    float                       m_dragStartX = 0.0f;
    float                       m_dragStartVal = 0.0f;

    std::function<void(int, float)> m_onParamChange;
};

} // namespace fw2
} // namespace ui
} // namespace yawn
