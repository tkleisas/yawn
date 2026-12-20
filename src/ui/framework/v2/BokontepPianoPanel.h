#pragma once

// BokontepPianoPanel.h — Live Physics Visualizer widget for the built-in
// Bokontep Piano instrument, styled after BokontepPianoVST:
//   - Top: vibrating string + exciter (hammer / pluck / bow / e-bow)
//   - Middle: Grand / Upright enclosure with live lid angle
//   - Bottom: 24-band sympathetic harp resonance bars + active voice meter

#include "ui/framework/v2/Widget.h"
#include "ui/framework/v2/Theme.h"
#include "ui/framework/v2/UIContext.h"
#ifndef YAWN_TEST_BUILD
#include "ui/Renderer.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace yawn {
namespace ui {
namespace fw2 {

class BokontepPianoDisplayWidget : public Widget {
public:
    BokontepPianoDisplayWidget() { setName("BokontepPianoDisplay"); }

    bool alignsToKnobGrid() const override { return true; }

    void updateState(bool isUpright, int exciterMode, float strikePos,
                     float lidPos, int activeVoices, float sustainAmt,
                     float outputLevel, const std::array<float, 24>& sympBands) {
        m_isUpright    = isUpright;
        m_exciterMode  = exciterMode;
        m_strikePos    = strikePos;
        m_lidPos       = lidPos;
        m_activeVoices = activeVoices;
        m_sustainAmt   = sustainAmt;
        m_levelSmooth  = m_levelSmooth * 0.78f + outputLevel * 0.22f;
        m_phase       += 0.28f;
        for (size_t i = 0; i < 24; ++i) {
            m_bands[i] = m_bands[i] * 0.75f + sympBands[i] * 0.25f;
        }
    }

    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({210.0f, 150.0f});
    }

#ifdef YAWN_TEST_BUILD
    void render(UIContext&) override {}
#else
    void render(UIContext& ctx) override {
        if (!isVisible() || !ctx.renderer) return;
        auto& r = *ctx.renderer;
        auto* tm = ctx.textMetrics;

        const auto& pal = theme().palette;
        const float x = m_bounds.x, y = m_bounds.y;
        const float w = m_bounds.w, h = m_bounds.h;
        if (w < 40.0f || h < 40.0f) return;

        // Outer recessed card
        r.drawRoundedRectWithBorder(x, y, w, h, 6.0f, pal.controlBg, pal.borderSubtle, 1.0f);

        const float pad = 6.0f;
        const float hdrH = 16.0f;
        const float smallFs = std::min(12.0f, theme().metrics.fontSizeSmall * 0.85f);

        // Header: model + voice count + sustain dot
        if (tm) {
            static const char* kExcNames[] = {"HAMMER", "PLUCK", "BOWED", "E-BOW"};
            const int em = std::clamp(m_exciterMode, 0, 3);
            char leftHdr[48];
            std::snprintf(leftHdr, sizeof(leftHdr), "%s | %s",
                          m_isUpright ? "UPRIGHT" : "GRAND", kExcNames[em]);
            tm->drawText(r, leftHdr, x + pad, y + 3.0f, smallFs, pal.accent);

            char vBuf[24];
            std::snprintf(vBuf, sizeof(vBuf), "%d/64", m_activeVoices);
            const float vw = tm->textWidth(vBuf, smallFs);
            tm->drawText(r, vBuf, x + w - pad - vw, y + 3.0f, smallFs, pal.textSecondary);
        }

        const float innerY = y + hdrH + 4.0f;
        const float innerH = h - hdrH - pad - 4.0f;
        const float topH   = innerH * 0.48f;
        const float botH   = innerH - topH - 4.0f;

        // ── Top-left: Vibrating String + Exciter ──
        const float strW = (w - pad * 3.0f) * 0.60f;
        const float encW = (w - pad * 3.0f) - strW;
        const float strX = x + pad;
        const float encX = strX + strW + pad;

        r.drawRoundedRectWithBorder(strX, innerY, strW, topH, 4.0f, pal.background, pal.borderSubtle, 1.0f);
        {
            const float sx0 = strX + 8.0f;
            const float sx1 = strX + strW - 8.0f;
            const float sy  = innerY + topH * 0.46f;
            const float amp = std::min(topH * 0.28f, (1.5f + m_levelSmooth * 18.0f));

            // Bridge & nut posts
            r.drawLineAA(sx0, sy - 7.0f, sx0, sy + 7.0f, pal.textSecondary, 2.0f);
            r.drawLineAA(sx1, sy - 7.0f, sx1, sy + 7.0f, pal.textSecondary, 2.0f);

            // Animated modal string wave
            constexpr int kSegs = 24;
            float px = sx0, py = sy;
            for (int i = 1; i <= kSegs; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(kSegs);
                const float nx = sx0 + (sx1 - sx0) * t;
                const float env = std::sin(t * 3.14159265f);
                const float wave = std::sin(m_phase + t * 6.283185f) * 0.65f
                                 + std::sin(m_phase * 1.7f + t * 12.566f) * 0.35f;
                const float ny = sy + env * wave * amp;
                r.drawLineAA(px, py, nx, ny, pal.textPrimary, 1.6f);
                px = nx; py = ny;
            }

            // Exciter marker at strikePosition
            const float ex = sx0 + (sx1 - sx0) * std::clamp(m_strikePos, 0.05f, 0.45f);
            const float ey = innerY + topH - 7.0f;
            r.drawCircleAA(ex, ey, 3.5f, pal.accent);
        }

        // ── Top-right: Grand / Upright Enclosure with live lid angle ──
        r.drawRoundedRectWithBorder(encX, innerY, encW, topH, 4.0f, pal.background, pal.borderSubtle, 1.0f);
        {
            const float cx = encX + encW * 0.5f;
            const float bodyW = std::min(encW - 14.0f, 44.0f);
            const float bodyH = topH * 0.34f;
            const float bodyX = cx - bodyW * 0.5f;
            const float bodyY = innerY + topH - bodyH - 7.0f;

            // Piano body
            r.drawRoundedRectWithBorder(bodyX, bodyY, bodyW, bodyH, 3.0f,
                                        pal.accentActive.withAlpha(110), pal.accent, 1.2f);
            // Legs
            r.drawLineAA(bodyX + 4.0f, bodyY + bodyH, bodyX + 4.0f, innerY + topH - 2.0f, pal.textSecondary, 1.5f);
            r.drawLineAA(bodyX + bodyW - 4.0f, bodyY + bodyH, bodyX + bodyW - 4.0f, innerY + topH - 2.0f, pal.textSecondary, 1.5f);

            // Lid angle driven live by lidPosition
            const float lidAngle = 0.08f + std::clamp(m_lidPos, 0.0f, 1.0f) * 0.85f;
            const float lidLen   = bodyW * 0.88f;
            const float lx0 = bodyX + 2.0f;
            const float ly0 = bodyY;
            const float lx1 = lx0 + std::cos(lidAngle) * lidLen;
            const float ly1 = ly0 - std::sin(lidAngle) * lidLen;
            r.drawLineAA(lx0, ly0, lx1, ly1, pal.textPrimary, 2.0f);
            // Lid prop stick
            r.drawLineAA(bodyX + bodyW * 0.72f, bodyY,
                         lx0 + (lx1 - lx0) * 0.65f, ly0 + (ly1 - ly0) * 0.65f,
                         pal.textSecondary, 1.0f);
        }

        // ── Bottom: 24-band Sympathetic Harp Resonance Bars ──
        const float harpY = innerY + topH + 4.0f;
        const float harpW = w - pad * 2.0f;
        r.drawRoundedRectWithBorder(x + pad, harpY, harpW, botH, 4.0f, pal.background, pal.borderSubtle, 1.0f);
        {
            const float bx0 = x + pad + 5.0f;
            const float bw  = harpW - 10.0f;
            const float bh  = botH - 8.0f;
            const float by1 = harpY + botH - 4.0f;
            const float step = bw / 24.0f;
            for (int i = 0; i < 24; ++i) {
                const float frac = static_cast<float>(i) / 23.0f;
                const float maxBarH = bh * (1.0f - frac * 0.45f);
                const float bx = bx0 + i * step + step * 0.25f;
                const float barW = std::max(1.5f, step * 0.45f);
                // Passive string bar
                r.drawRoundedRectAA(bx, by1 - maxBarH, barW, maxBarH, 1.0f, pal.elevated);
                // Active sympathetic glow
                const float energy = std::clamp(m_bands[static_cast<size_t>(i)] * 3.5f, 0.0f, 1.0f);
                if (energy > 0.02f) {
                    const Color glow = Color::lerp(pal.accentActive, pal.accent, energy);
                    r.drawRoundedRectAA(bx, by1 - maxBarH * energy, barW, maxBarH * energy, 1.0f, glow);
                }
            }
            // Sustain pedal badge when held
            if (m_sustainAmt > 0.1f && tm) {
                const float sw = tm->textWidth("SUS", smallFs);
                r.drawRoundedRectAA(x + w - pad - sw - 8.0f, harpY + 2.0f,
                                    sw + 6.0f, smallFs + 3.0f, 3.0f, pal.accentActive);
                tm->drawText(r, "SUS", x + w - pad - sw - 5.0f, harpY + 2.0f,
                             smallFs, pal.textPrimary);
            }
        }
    }
#endif

private:
    bool  m_isUpright    = false;
    int   m_exciterMode  = 0;
    float m_strikePos    = 0.125f;
    float m_lidPos       = 0.90f;
    int   m_activeVoices = 0;
    float m_sustainAmt   = 0.0f;
    float m_levelSmooth  = 0.0f;
    float m_phase        = 0.0f;
    std::array<float, 24> m_bands{};
};

} // namespace fw2
} // namespace ui
} // namespace yawn
