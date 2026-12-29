#pragma once

// MidiMonitorLayout.h — Shared exact layout geometry for the BrowserPanel
// MIDI Monitor tab (toolbar buttons + filter toggle pills). Used by both
// BrowserPanel::paintMidiTab() and BrowserPanel::onMouseDown() so visual
// bounds and click hit-targets match 1:1.

#include "ui/framework/v2/Theme.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/framework/v2/Widget.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace yawn {
namespace ui {
namespace fw2 {

struct MidiMonitorLayout {
    bool  valid = false;
    float toolY = 0.0f;
    float toolH = 20.0f;
    Rect  pauseBtn{};
    Rect  clearBtn{};
    Rect  autoBtn{};
    Rect  clockToggle{};
    Rect  sysexToggle{};
    Rect  rtToggle{};
    Rect  vkbdToggle{};
    float listY = 0.0f;

    static bool hit(const Rect& rc, float mx, float my) {
        return mx >= rc.x && mx < rc.x + rc.w &&
               my >= rc.y && my < rc.y + rc.h;
    }

    void compute(TextMetrics* tm, float x, float y, float w) {
        const float scale  = theme().metrics.fontSizeSmall;
        const float fScale = scale * 0.92f;
        const float textH  = tm ? tm->lineHeight(scale) : 14.0f;
        const float fTextH = tm ? tm->lineHeight(fScale) : 13.0f;
        auto measure = [&](const char* s, float fs) -> float {
            if (tm) return tm->textWidth(s, fs);
            return static_cast<float>(std::strlen(s)) * (fs * 0.56f);
        };

        valid = true;
        toolY = y + 3.0f;
        toolH = std::max(20.0f, textH + 6.0f);

        const float padX   = 6.0f;
        const float gap    = 4.0f;
        const float autoW  = std::max(40.0f, measure("Auto",  scale) + 12.0f);
        const float clearW = std::max(42.0f, measure("Clear", scale) + 12.0f);
        const float pauseW = std::max(46.0f, measure("Paused", scale) + 12.0f);

        float bx = x + w - padX;
        bx -= autoW;
        autoBtn = {bx, toolY, autoW, toolH};
        bx -= gap + clearW;
        clearBtn = {bx, toolY, clearW, toolH};
        bx -= gap + pauseW;
        pauseBtn = {bx, toolY, pauseW, toolH};

        // Filter pills row (wraps cleanly onto a 2nd row if panel is narrow)
        const float pillH    = std::max(18.0f, fTextH + 5.0f);
        const float dotPad   = 18.0f; // left pad + indicator dot + gap + right pad
        const float maxRight = x + w - padX;
        float fx = x + padX;
        float fy = toolY + toolH + 4.0f;

        auto placePill = [&](const char* label) -> Rect {
            const float pw = std::ceil(measure(label, fScale) + dotPad + 6.0f);
            if (fx > x + padX && fx + pw > maxRight) {
                fx = x + padX;
                fy += pillH + 3.0f;
            }
            Rect rc{fx, fy, pw, pillH};
            fx += pw + 4.0f;
            return rc;
        };

        clockToggle = placePill("Clock");
        sysexToggle = placePill("SysEx");
        rtToggle    = placePill("RT Msgs");
        vkbdToggle  = placePill("V-Kbd");

        listY = fy + pillH + 4.0f;
    }
};

} // namespace fw2
} // namespace ui
} // namespace yawn
