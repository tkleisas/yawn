// UI v2 — paint functions for Label, FwButton, FwFader.
//
// Lives in the main executable (not yawn_core) because it touches both
// v1 Renderer2D and v1 Font directly — both pull glad/gl.h. The
// corresponding widget *logic* is in yawn_core and stays render-less;
// these paint functions are looked up by widget typeid through the
// Painter registry at render time.
//
// registerAllFw2Painters() is called once from App::setupUI (after the
// renderer + font adapter are wired) to populate the registry.

#include "ui/framework/v2/Painter.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/framework/v2/Theme.h"
#include "ui/framework/v2/Label.h"
#include "ui/framework/v2/Button.h"
#include "ui/framework/v2/Fader.h"
#include "ui/framework/v2/DropDown.h"
#include "ui/framework/v2/Tooltip.h"
#include "ui/framework/v2/ContextMenu.h"
#include "ui/framework/v2/Dialog.h"
#include "ui/framework/v2/DragManager.h"
#include "ui/framework/v2/Toggle.h"
#include "ui/framework/v2/Checkbox.h"
#include "ui/framework/v2/Crossfader.h"
#include "ui/framework/v2/Knob.h"
#include "ui/framework/v2/MenuBar.h"
#include "ui/framework/v2/Meter.h"
#include "ui/framework/v2/NumberInput.h"
#include "ui/framework/v2/Pan.h"
#include "ui/framework/v2/ScrollBar.h"
#include "ui/framework/v2/StepSelector.h"
#include "ui/framework/v2/TextInput.h"
#include "ui/framework/v2/ProgressBar.h"
#include "ui/framework/v2/RadioGroup.h"
#include "ui/framework/v2/ScrollView.h"
#include "ui/framework/v2/TabView.h"
#include "ui/framework/v2/SplitView.h"
#include "ui/framework/v2/ContentGrid.h"
#include "ui/panels/GeneratorPanel.h"

#include <cmath>

#include "ui/Renderer.h"
#include "ui/Theme.h"

#include <algorithm>
#include <chrono>

namespace yawn {
namespace ui {
namespace fw2 {

namespace {

// ─── Helpers ────────────────────────────────────────────────────────

Color textColorFromToken(TextColorToken tok, const ThemePalette& p) {
    switch (tok) {
        case TextColorToken::Primary:   return p.textPrimary;
        case TextColorToken::Secondary: return p.textSecondary;
        case TextColorToken::Dim:       return p.textDim;
    }
    return p.textPrimary;
}

// Draw centered text inside [boxX, boxX + boxW]; if the string is wider
// than the box, clip to the box and smoothly ping-pong scroll left↔right
// (pause → glide → pause → glide back) so labels never overlap neighbors.
void drawClippedMarqueeText(Renderer2D& r, const TextMetrics& tm,
                            const std::string& text,
                            float boxX, float boxW, float textY,
                            float fontSize, Color color) {
    if (text.empty() || boxW <= 2.0f) return;
    const float tw = tm.textWidth(text, fontSize);
    const float lh = tm.lineHeight(fontSize);
    const float pad = 2.0f;
    const float availW = boxW - pad * 2.0f;
    if (tw <= availW || availW <= 2.0f) {
        const float tx = boxX + (boxW - tw) * 0.5f;
        tm.drawText(r, text, tx, textY, fontSize, color);
        return;
    }

    const float overflow = tw - availW;
    constexpr float kSpeedPxPerSec = 22.0f;
    constexpr float kPauseSec      = 1.2f;
    const float glideSec = overflow / kSpeedPxPerSec;
    const float halfCycle = kPauseSec + glideSec;
    const float totalCycle = halfCycle * 2.0f;

    static const auto kStartTime = std::chrono::steady_clock::now();
    const float elapsed = std::chrono::duration<float>(
        std::chrono::steady_clock::now() - kStartTime).count();
    const float phase = std::fmod(elapsed, totalCycle);

    float offset = 0.0f;
    if (phase < kPauseSec) {
        offset = 0.0f;
    } else if (phase < halfCycle) {
        offset = ((phase - kPauseSec) / glideSec) * overflow;
    } else if (phase < halfCycle + kPauseSec) {
        offset = overflow;
    } else {
        offset = overflow * (1.0f - (phase - halfCycle - kPauseSec) / glideSec);
    }

    r.pushClip(boxX + 1.0f, textY - 2.0f, boxW - 2.0f, lh + 6.0f);
    tm.drawText(r, text, boxX + pad - offset, textY, fontSize, color);
    r.popClip();
}

// ─── Label ──────────────────────────────────────────────────────────

void paintLabel(Widget& w, UIContext& ctx) {
    if (!ctx.renderer || !ctx.textMetrics) return;
    auto& lbl = static_cast<Label&>(w);
    const Rect& b = lbl.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& pal = theme().palette;
    const ThemeMetrics& met = theme().metrics;

    const float fontSize = met.fontSize * lbl.fontScale();
    const std::string shown = lbl.effectiveText(b.w, ctx);
    const float tw = ctx.textMetrics->textWidth(shown, fontSize);
    const float lh = ctx.textMetrics->lineHeight(fontSize);

    // Horizontal alignment within bounds.
    float tx = b.x;
    switch (lbl.hAlign()) {
        case TextAlign::Start:  tx = b.x; break;
        case TextAlign::Center: tx = b.x + (b.w - tw) * 0.5f; break;
        case TextAlign::End:    tx = b.x + b.w - tw; break;
    }
    // Vertical alignment — the -0.15 * lh nudge matches v1's baseline
    // offset so v1 and v2 labels look visually identical during the
    // transition period.
    float ty = b.y;
    switch (lbl.vAlign()) {
        case VerticalAlign::Top:    ty = b.y; break;
        case VerticalAlign::Middle: ty = b.y + (b.h - lh) * 0.5f - lh * 0.15f; break;
        case VerticalAlign::Bottom: ty = b.y + b.h - lh; break;
    }

    const Color color = lbl.colorOverride().value_or(
        textColorFromToken(lbl.colorToken(), pal));

    // Clip truncation mode draws the full text inside a scissor so it
    // hard-cuts at widget bounds; None + Ellipsis already returned an
    // appropriately-sized string from effectiveText().
    const bool needsClip = (lbl.truncation() == Truncation::Clip);
    if (needsClip) ctx.renderer->pushClip(b.x, b.y, b.w, b.h);

    ctx.textMetrics->drawText(*ctx.renderer, shown, tx, ty, fontSize, color);

    if (needsClip) ctx.renderer->popClip();
}

// ─── Button ─────────────────────────────────────────────────────────

void paintButton(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& btn = static_cast<FwButton&>(w);
    const Rect& b = btn.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // State-driven background + border color.
    Color bg = p.panelBg;
    Color borderCol = p.border;
    if (!btn.isEnabled()) {
        bg = p.controlBg;
        borderCol = p.borderSubtle;
    } else if (btn.isHighlighted()) {
        bg = btn.accentColor().value_or(p.accentActive);
        borderCol = btn.accentColor().value_or(p.accent);
    } else if (btn.isPressed()) {
        bg = p.controlActive;
        borderCol = p.accent;
    } else if (btn.isHovered()) {
        bg = p.controlHover;
        borderCol = Color::lerp(p.border, p.accent, 0.35f);
    }

    ctx.renderer->drawRoundedRectWithBorder(
        b.x, b.y, b.w, b.h, m.cornerRadius, bg, borderCol, m.borderWidth);

    // Label centered (with clipped ping-pong marquee if wider than button).
    if (ctx.textMetrics && !btn.label().empty()) {
        const float fontSize = m.fontSize;
        const float lh = ctx.textMetrics->lineHeight(fontSize);
        const float ty = b.y + (b.h - lh) * 0.5f - lh * 0.15f;

        Color textColor = p.textPrimary;
        if (!btn.isEnabled()) textColor = p.textDim;
        else if (btn.isHighlighted() && btn.accentColor().has_value())
            textColor = p.textOnAccent;

        drawClippedMarqueeText(*ctx.renderer, *ctx.textMetrics, btn.label(),
                               b.x + 2.0f, b.w - 4.0f, ty, fontSize, textColor);
    }
}

// ─── Fader ──────────────────────────────────────────────────────────

void paintFader(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& f = static_cast<FwFader&>(w);
    const Rect& b = f.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const FaderMetrics& fm = f.visualMetrics();

    // Track — rounded vertical groove centered horizontally.
    const float trackX = b.x + (b.w - fm.trackWidth) * 0.5f;
    const Color trackBg = f.trackColor().value_or(p.elevated);
    const float trackR = fm.trackWidth * 0.5f;
    ctx.renderer->drawRoundedRectAA(trackX, b.y, fm.trackWidth, b.h, trackR, trackBg);

    // Value fill — colored portion of track from bottom up to handle.
    const float range = f.max() - f.min();
    const float norm  = (range > 0.0f) ? (f.value() - f.min()) / range : 0.0f;
    const float fillH = (b.h - fm.handleHeight) * norm + fm.handleHeight * 0.5f;
    const float fillY = b.y + b.h - fillH;
    Color fillColor = p.accent;
    if (!f.isEnabled())      fillColor = p.textDim;
    else if (f.isPressed())  fillColor = p.accentHover;
    else if (f.isHovered())  fillColor = p.accentHover;
    ctx.renderer->drawRoundedRectAA(trackX, fillY, fm.trackWidth, fillH, trackR, fillColor);

    // Handle — crisp AA rounded cap with center indicator line.
    const float handleX = b.x + (b.w - fm.handleWidth) * 0.5f;
    const float handleY = b.y + (b.h - fm.handleHeight) * (1.0f - norm);
    const Color capBg = f.isPressed() ? p.elevated : p.surface;
    const Color capBorder = f.isPressed() || f.isHovered() ? fillColor : p.border;
    ctx.renderer->drawRoundedRectWithBorder(
        handleX, handleY, fm.handleWidth, fm.handleHeight, 3.0f, capBg, capBorder, 1.2f);
    ctx.renderer->drawLineAA(
        handleX + 3.0f, handleY + fm.handleHeight * 0.5f,
        handleX + fm.handleWidth - 3.0f, handleY + fm.handleHeight * 0.5f,
        fillColor, 1.5f);
}

} // anon

// ─── Registration ──────────────────────────────────────────────────

// ─── DropDown (closed button + open popup) ──────────────────────────

static void paintDropDownButton(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& dd = static_cast<FwDropDown&>(w);
    const Rect& b = dd.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // State → background + border (Bokontep-style rounded combo box).
    Color bg = p.panelBg;
    Color borderCol = p.border;
    if (!dd.isEnabled()) {
        bg = p.controlBg;
        borderCol = p.borderSubtle;
    } else if (dd.isOpen() || dd.isPressed()) {
        bg = p.surface;
        borderCol = p.accent;
    } else if (dd.isHovered()) {
        bg = p.controlHover;
        borderCol = Color::lerp(p.border, p.accent, 0.35f);
    }

    ctx.renderer->drawRoundedRectWithBorder(
        b.x, b.y, b.w, b.h, m.cornerRadius, bg, borderCol, m.borderWidth);

    const float fontSize = m.fontSize;
    const float pad      = m.baseUnit * 2.0f;

    // Label or placeholder.
    const std::string shown =
        (dd.selectedIndex() >= 0) ? dd.selectedLabel() : dd.placeholder();
    Color textColor = (dd.selectedIndex() >= 0) ? p.textPrimary : p.textSecondary;
    if (!dd.isEnabled()) textColor = p.textDim;

    if (ctx.textMetrics && !shown.empty()) {
        const float lh = ctx.textMetrics->lineHeight(fontSize);
        const float tx = b.x + pad;
        const float ty = b.y + (b.h - lh) * 0.5f - lh * 0.15f;
        // Clip label to the area left of the glyph so long items
        // don't run into the ▾ / ▴.
        ctx.renderer->pushClip(b.x, b.y,
                                b.w - pad * 1.5f - fontSize, b.h);
        ctx.textMetrics->drawText(*ctx.renderer, shown, tx, ty, fontSize, textColor);
        ctx.renderer->popClip();
    }

    // Dropdown chevron — warm accent stroke (Bokontep ComboBox style).
    if (ctx.renderer) {
        const float gx = b.x + b.w - pad - fontSize * 0.45f;
        const float gy = b.y + b.h * 0.5f;
        const float gw = fontSize * 0.28f;
        const float gh = fontSize * 0.16f;
        Color gc = dd.isEnabled() ? p.accent : p.textDim;
        if (dd.isOpen() && dd.popupOpensUpward()) {
            ctx.renderer->drawLineAA(gx - gw, gy + gh, gx, gy - gh, gc, 1.8f);
            ctx.renderer->drawLineAA(gx, gy - gh, gx + gw, gy + gh, gc, 1.8f);
        } else {
            ctx.renderer->drawLineAA(gx - gw, gy - gh, gx, gy + gh, gc, 1.8f);
            ctx.renderer->drawLineAA(gx, gy + gh, gx + gw, gy - gh, gc, 1.8f);
        }
    }
}

static void paintDropDownPopup(const FwDropDown& dd, UIContext& ctx) {
    if (!ctx.renderer) return;
    const Rect& b = dd.popupBounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // Drop shadow + AA rounded popup body & border.
    ctx.renderer->drawRoundedRectAA(b.x + 2.0f, b.y + 4.0f, b.w, b.h,
                                     m.cornerRadius, p.dropShadow);
    ctx.renderer->drawRoundedRectWithBorder(
        b.x, b.y, b.w, b.h, m.cornerRadius, p.elevated, p.border, m.borderWidth);

    // Items — scissor to popup body so overlong text doesn't bleed.
    ctx.renderer->pushClip(b.x, b.y, b.w, b.h);

    const float ih       = dd.itemHeight();
    const float pad      = m.baseUnit * 0.5f;
    const float textPad  = m.baseUnit * 2.0f;
    const float fontSize = m.fontSize;

    const auto& items    = dd.items();
    const int   rows     = std::min(static_cast<int>(items.size()),
                                     dd.maxVisibleItems());
    const int   startIdx = dd.scrollOffset();
    const int   selIdx   = dd.selectedIndex();
    const int   hlIdx    = dd.highlightedIndex();
    const Color accent   = dd.accentColor().value_or(p.accent);

    for (int row = 0; row < rows; ++row) {
        const int idx = startIdx + row;
        if (idx < 0 || idx >= static_cast<int>(items.size())) break;
        const auto& it = items[idx];
        const float ry = b.y + pad + row * ih;

        if (it.separator) {
            // Divider row: thin line centered vertically.
            const float ly = ry + ih * 0.5f;
            ctx.renderer->drawLine(b.x + textPad, ly,
                                    b.x + b.w - textPad, ly,
                                    p.borderSubtle, 1.0f);
            continue;
        }

        // Hover / highlight background.
        if (idx == hlIdx && it.enabled) {
            ctx.renderer->drawRect(b.x + 1.0f, ry,
                                    b.w - 2.0f, ih,
                                    accent.withAlpha(80));
        }
        // Selected indicator — left stripe.
        if (idx == selIdx) {
            ctx.renderer->drawRect(b.x + 1.0f, ry, 3.0f, ih, accent);
        }

        // Label.
        if (ctx.textMetrics && !it.label.empty()) {
            const float lh = ctx.textMetrics->lineHeight(fontSize);
            const float tx = b.x + textPad;
            const float ty = ry + (ih - lh) * 0.5f - lh * 0.15f;
            Color col = it.enabled ? p.textPrimary : p.textDim;
            ctx.textMetrics->drawText(*ctx.renderer, it.label, tx, ty, fontSize, col);
        }
    }

    // Scroll indicators — subtle ▲ / ▼ overlays on the right edge of
    // the first / last row when more items exist in that direction.
    // Works alongside wheel scroll + hover auto-scroll so users can
    // see that the list extends past the viewport.
    {
        const int totalItems = static_cast<int>(items.size());
        const bool hasMoreAbove = startIdx > 0;
        const bool hasMoreBelow = startIdx + rows < totalItems;
        if (hasMoreAbove || hasMoreBelow) {
            const float arrowW = fontSize * 0.45f;
            const float arrowH = fontSize * 0.35f;
            const float cx     = b.x + b.w - textPad;
            const Color arrowC = p.textSecondary;
            if (hasMoreAbove) {
                const float cy = b.y + pad + ih * 0.5f;
                ctx.renderer->drawTriangle(
                    cx - arrowW * 0.5f, cy + arrowH * 0.5f,
                    cx + arrowW * 0.5f, cy + arrowH * 0.5f,
                    cx,                 cy - arrowH * 0.5f,
                    arrowC);
            }
            if (hasMoreBelow) {
                const float cy = b.y + b.h - pad - ih * 0.5f;
                ctx.renderer->drawTriangle(
                    cx - arrowW * 0.5f, cy - arrowH * 0.5f,
                    cx + arrowW * 0.5f, cy - arrowH * 0.5f,
                    cx,                 cy + arrowH * 0.5f,
                    arrowC);
            }
        }
    }

    ctx.renderer->popClip();
}

// ─── Tooltip ────────────────────────────────────────────────────────

static void paintTooltip(const Rect& b, const std::string& text, UIContext& ctx) {
    if (!ctx.renderer) return;
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // Subtle drop shadow so the bubble visually detaches from the
    // widget it's pointing at.
    ctx.renderer->drawRoundedRect(b.x + 1.5f, b.y + 2.0f, b.w, b.h,
                                   m.cornerRadius, p.dropShadow);
    ctx.renderer->drawRoundedRect(b.x, b.y, b.w, b.h, m.cornerRadius, p.elevated);
    ctx.renderer->drawRectOutline(b.x, b.y, b.w, b.h, p.border, m.borderWidth);

    if (ctx.textMetrics && !text.empty()) {
        const float fontSize = m.fontSizeSmall;
        const float padX     = m.baseUnit * 2.0f;
        const float padY     = m.baseUnit * 0.75f;
        const float lh       = ctx.textMetrics->lineHeight(fontSize);
        const float tx       = b.x + padX;
        // Same baseline nudge as Label/Button so the bubble's text sits
        // visually centred within padY..padY+lh.
        const float ty       = b.y + padY - lh * 0.15f;
        ctx.textMetrics->drawText(*ctx.renderer, text, tx, ty, fontSize, p.textPrimary);
    }
}

// ─── ContextMenu ────────────────────────────────────────────────────

static void paintContextMenuLevels(
    const std::vector<ContextMenuManager::Level>& levels,
    UIContext& ctx) {
    if (!ctx.renderer || levels.empty()) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    for (const auto& L : levels) {
        const Rect& b = L.bounds;

        // Drop shadow + AA rounded body & border.
        ctx.renderer->drawRoundedRectAA(b.x + 2.0f, b.y + 4.0f, b.w, b.h,
                                         m.cornerRadius, p.dropShadow);
        ctx.renderer->drawRoundedRectWithBorder(
            b.x, b.y, b.w, b.h, m.cornerRadius, p.elevated, p.border, m.borderWidth);

        // Clip items to body so long labels don't bleed.
        ctx.renderer->pushClip(b.x, b.y, b.w, b.h);

        const float padX       = m.baseUnit * 2.0f;
        const float padY       = m.baseUnit * 0.5f;
        const float leftMarker = m.fontSize;          // space for check/radio indicator
        const float arrowW     = m.fontSize * 0.75f;
        const float rowH       = ContextMenuManager::rowHeight();
        const float sepH       = ContextMenuManager::separatorRowHeight();

        float rowY = b.y + padY - L.scrollOffset;
        for (int i = 0; i < static_cast<int>(L.entries.size()); ++i) {
            const MenuEntry& e = L.entries[i];

            if (e.kind == MenuEntryKind::Separator) {
                const float ly = rowY + sepH * 0.5f;
                // borderSubtle ({55,55,58}) is 3 RGB units off the
                // elevated popup bg — effectively invisible. Use the
                // same border color as the popup outline.
                ctx.renderer->drawLine(b.x + padX, ly,
                                        b.x + b.w - padX, ly,
                                        p.border, 1.0f);
                rowY += sepH;
                continue;
            }

            const bool selectable = (e.kind != MenuEntryKind::Header) && e.enabled;
            const bool highlighted = (i == L.highlighted) && selectable;

            // Row background on hover/highlight.
            if (highlighted) {
                ctx.renderer->drawRect(b.x + 1.0f, rowY,
                                        b.w - 2.0f, rowH,
                                        p.accent.withAlpha(80));
            }

            // Check / radio indicator on the left gutter.
            if ((e.kind == MenuEntryKind::Checkable || e.kind == MenuEntryKind::Radio) &&
                e.checked) {
                // Draw a small filled circle for Radio, checkmark-ish
                // rect for Checkable. Simplified; we can upgrade to
                // glyph rendering later.
                const float cx = b.x + padX + leftMarker * 0.5f;
                const float cy = rowY + rowH * 0.5f;
                if (e.kind == MenuEntryKind::Radio) {
                    ctx.renderer->drawFilledCircle(cx, cy, 3.0f, p.accent, 12);
                } else {
                    ctx.renderer->drawRect(cx - 3.0f, cy - 3.0f, 6.0f, 6.0f, p.accent);
                }
            }

            // Label.
            if (ctx.textMetrics && !e.label.empty()) {
                const float fontSize = m.fontSize;
                const float lh = ctx.textMetrics->lineHeight(fontSize);
                const float tx = b.x + padX + leftMarker;
                const float ty = rowY + (rowH - lh) * 0.5f - lh * 0.15f;
                Color col = e.enabled ? p.textPrimary : p.textDim;
                if (e.kind == MenuEntryKind::Header) col = p.textSecondary;
                ctx.textMetrics->drawText(*ctx.renderer, e.label, tx, ty, fontSize, col);
            }

            // Shortcut text, right-aligned (with room for a submenu arrow).
            if (ctx.textMetrics && !e.shortcut.empty()) {
                const float fontSize = m.fontSize;
                const float lh = ctx.textMetrics->lineHeight(fontSize);
                const float sw = ctx.textMetrics->textWidth(e.shortcut, fontSize);
                const float tx = b.x + b.w - padX - arrowW - sw;
                const float ty = rowY + (rowH - lh) * 0.5f - lh * 0.15f;
                ctx.textMetrics->drawText(*ctx.renderer, e.shortcut, tx, ty,
                                           fontSize, p.textSecondary);
            }

            // Submenu chevron ▸.
            if (e.kind == MenuEntryKind::Submenu) {
                const float cx = b.x + b.w - padX - arrowW * 0.5f;
                const float cy = rowY + rowH * 0.5f;
                const float w  = arrowW * 0.55f;
                const float h  = arrowW * 0.5f;
                Color c = e.enabled ? p.textPrimary : p.textDim;
                // Triangle pointing right.
                ctx.renderer->drawTriangle(
                    cx - w * 0.5f, cy - h * 0.5f,
                    cx - w * 0.5f, cy + h * 0.5f,
                    cx + w * 0.5f, cy,
                    c);
            }

            rowY += rowH;
        }

        // Scroll affordances — small chevrons when there's hidden content
        // above / below. drawn last so they sit on top of clipped rows.
        const float maxScroll = std::max(0.0f, L.contentHeight - b.h);
        if (maxScroll > 0.5f) {
            const float cw = m.fontSize * 0.5f;
            const float cx = b.x + b.w * 0.5f;
            if (L.scrollOffset > 0.5f) {                 // ▲ more above
                const float cy = b.y + 4.0f;
                ctx.renderer->drawTriangle(cx - cw, cy + cw, cx + cw, cy + cw, cx, cy,
                                           p.textSecondary);
            }
            if (L.scrollOffset < maxScroll - 0.5f) {     // ▼ more below
                const float cy = b.y + b.h - 4.0f;
                ctx.renderer->drawTriangle(cx - cw, cy - cw, cx + cw, cy - cw, cx, cy,
                                           p.textSecondary);
            }
        }

        ctx.renderer->popClip();
    }
}

// ─── Dialog ─────────────────────────────────────────────────────────

static void paintDialog(const DialogManager::State& s, UIContext& ctx) {
    if (!ctx.renderer) return;
    const Rect& b = s.bounds;
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // Drop shadow + AA rounded body & border.
    ctx.renderer->drawRoundedRectAA(b.x + 3.0f, b.y + 5.0f, b.w, b.h,
                                     m.cornerRadius + 2.0f, p.dropShadow);
    ctx.renderer->drawRoundedRectWithBorder(
        b.x, b.y, b.w, b.h, m.cornerRadius + 2.0f, p.panelBg, p.border, m.borderWidth);

    // Clip text to body interior.
    ctx.renderer->pushClip(b.x, b.y, b.w, b.h);

    const float padX     = m.baseUnit * 4.0f;
    const float padY     = m.baseUnit * 3.0f;
    const float rowGap   = m.baseUnit * 2.0f;
    const float fontSize = m.fontSize;
    const float titleSz  = m.fontSizeLarge;

    float y = b.y + padY;

    // Icon — centered horizontally above the title row.
    if (s.spec.iconTextureId != 0 && s.spec.iconSize > 0.0f) {
        const float ic = s.spec.iconSize;
        const float ix = b.x + (b.w - ic) * 0.5f;
        ctx.renderer->drawTexturedQuad(
            ix, y, ic, ic,
            0.0f, 0.0f, 1.0f, 1.0f,
            Color{255, 255, 255, 255},
            static_cast<GLuint>(s.spec.iconTextureId));
        y += ic + rowGap;
    }

    // Title bar.
    if (!s.spec.title.empty() && ctx.textMetrics) {
        const float lh = ctx.textMetrics->lineHeight(titleSz);
        ctx.textMetrics->drawText(*ctx.renderer, s.spec.title,
                                   b.x + padX, y - lh * 0.15f,
                                   titleSz, p.textPrimary);
        y += lh + rowGap;
    }

    // Message — one line per '\n', clipped to the scroll region and
    // offset by the current scroll position. msgRect spans the full
    // body when nothing overflows, so short dialogs render unchanged;
    // tall ones scroll while the title + buttons stay pinned.
    if (!s.spec.message.empty() && ctx.textMetrics && s.msgRect.h > 0.0f) {
        const float lh = ctx.textMetrics->lineHeight(fontSize);
        ctx.renderer->pushClip(s.msgRect.x, s.msgRect.y, s.msgRect.w, s.msgRect.h);
        float my = s.msgRect.y - s.scrollOffset;
        std::string line;
        for (size_t i = 0; i <= s.spec.message.size(); ++i) {
            const bool eol = (i == s.spec.message.size() || s.spec.message[i] == '\n');
            if (!eol) { line.push_back(s.spec.message[i]); continue; }
            if (my + lh >= s.msgRect.y && my <= s.msgRect.y + s.msgRect.h)
                ctx.textMetrics->drawText(*ctx.renderer, line,
                                           b.x + padX, my - lh * 0.15f,
                                           fontSize, p.textSecondary);
            my += lh;
            line.clear();
        }
        ctx.renderer->popClip();

        // Scrollbar — only when the message overflows its region.
        // The earlier 3 px / alpha-30 styling was effectively invisible
        // against the dark body (finding: shortcuts dialog read as
        // "cut off with no scrollbar"). Wider, more opaque, and paired
        // with ▲/▼ affordances below so the scrollability is obvious.
        const float maxS = s.scrollMax();
        if (maxS > 0.0f && s.msgContentH > 0.0f) {
            const float trackX = b.x + b.w - 9.0f;
            const float trackY = s.msgRect.y;
            const float trackH = s.msgRect.h;
            ctx.renderer->drawRect(trackX, trackY, 4.0f, trackH,
                                   Color{255, 255, 255, 45});
            const float thumbH = std::max(20.0f,
                trackH * (s.msgRect.h / s.msgContentH));
            const float thumbY = trackY + (trackH - thumbH) * (s.scrollOffset / maxS);
            ctx.renderer->drawRect(trackX, thumbY, 4.0f, thumbH,
                                   Color{255, 255, 255, 160});
        }
    }

    // Scroll affordance chevrons — same idiom as the context menu:
    // ▲ at the top when content is scrolled off above, ▼ at the
    // bottom while more remains below. Drawn over the clipped text.
    if (!s.spec.message.empty() && ctx.textMetrics && s.msgRect.h > 0.0f) {
        const float maxS = s.scrollMax();
        if (maxS > 0.0f) {
            const float cw = m.fontSize * 0.5f;
            const float cx = b.x + b.w * 0.5f;
            if (s.scrollOffset > 0.5f) {                 // ▲ more above
                const float cy = s.msgRect.y + 4.0f;
                ctx.renderer->drawTriangle(cx - cw, cy + cw, cx + cw, cy + cw, cx, cy,
                                           p.textSecondary);
            }
            if (s.scrollOffset < maxS - 0.5f) {          // ▼ more below
                const float cy = s.msgRect.y + s.msgRect.h - 4.0f;
                ctx.renderer->drawTriangle(cx - cw, cy - cw, cx + cw, cy - cw, cx, cy,
                                           p.textSecondary);
            }
        }
    }

    // Buttons — rects already computed by layoutBody.
    for (size_t i = 0; i < s.spec.buttons.size(); ++i) {
        const DialogButton& btn = s.spec.buttons[i];
        const Rect& r = s.buttonRects[i];
        const bool hovered = (static_cast<int>(i) == s.hoveredButton);
        const bool pressed = (static_cast<int>(i) == s.pressedButton);

        Color bg = p.controlBg;
        if (btn.primary) {
            bg = p.accent;
            if (pressed)      bg = p.accentActive;
            else if (hovered) bg = p.accentHover;
        } else {
            if (pressed)      bg = p.controlActive;
            else if (hovered) bg = p.controlHover;
        }

        ctx.renderer->drawRoundedRect(r.x, r.y, r.w, r.h, m.cornerRadius, bg);
        ctx.renderer->drawRectOutline(r.x, r.y, r.w, r.h, p.border, m.borderWidth);

        if (ctx.textMetrics && !btn.label.empty()) {
            const float lh = ctx.textMetrics->lineHeight(fontSize);
            const float tw = ctx.textMetrics->textWidth(btn.label, fontSize);
            const float tx = r.x + (r.w - tw) * 0.5f;
            const float ty = r.y + (r.h - lh) * 0.5f - lh * 0.15f;
            const Color tc = btn.primary ? p.textOnAccent : p.textPrimary;
            ctx.textMetrics->drawText(*ctx.renderer, btn.label, tx, ty, fontSize, tc);
        }
    }

    ctx.renderer->popClip();
}

// ─── Drag ghost ─────────────────────────────────────────────────────

static void paintDragGhost(const DragPayload& payload,
                            float cursorX, float cursorY,
                            UIContext& ctx) {
    if (!ctx.renderer || !ctx.textMetrics) return;
    if (payload.kind == DragPayload::Kind::None) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // Build the label string (kind prefix + payload label).
    const char* prefix = "";
    switch (payload.kind) {
        case DragPayload::Kind::AudioClip: prefix = "Audio: "; break;
        case DragPayload::Kind::MidiLoop:  prefix = "MIDI: ";  break;
        case DragPayload::Kind::None:      prefix = "";        break;
    }
    std::string text = std::string(prefix) +
        (payload.label.empty() ? "(unnamed)" : payload.label);

    // Geometry: small pill, anchored slightly down-right of the
    // cursor so it doesn't sit on top of whatever the user is
    // pointing at.
    const float fs   = m.fontSize;
    const float tw   = ctx.textMetrics->textWidth(text, fs);
    const float lh   = ctx.textMetrics->lineHeight(fs);
    const float padX = 8.0f;
    const float padY = 4.0f;
    const float w    = tw + padX * 2.0f;
    const float h    = lh + padY * 2.0f;
    const float x    = cursorX + 14.0f;
    const float y    = cursorY + 14.0f;

    // Drop shadow + body.
    ctx.renderer->drawRoundedRect(x + 1.5f, y + 2.5f, w, h,
                                   m.cornerRadius, p.dropShadow);
    ctx.renderer->drawRoundedRect(x, y, w, h,
                                   m.cornerRadius, p.accent);
    ctx.renderer->drawRectOutline(x, y, w, h, p.border, m.borderWidth);

    ctx.textMetrics->drawText(*ctx.renderer, text,
                               x + padX, y + padY - lh * 0.15f,
                               fs, p.textOnAccent);

    // Clone badge: small "+" pill stuck to the top-right of the
    // ghost when Ctrl is held. Tells the user "release will copy
    // (clone), not move". Pulled live from DragManager so it
    // updates as soon as the user grabs / releases the modifier.
    if (DragManager::instance().ctrlHeld()) {
        const float badge = 16.0f;
        const float bx = x + w - badge * 0.5f;
        const float by = y - badge * 0.5f;
        ctx.renderer->drawRoundedRect(bx + 1.0f, by + 1.5f, badge, badge,
                                       badge * 0.5f, p.dropShadow);
        ctx.renderer->drawRoundedRect(bx, by, badge, badge,
                                       badge * 0.5f, Color{60, 180, 90, 255});
        const float plusFs = m.fontSizeSmall;
        const float pw = ctx.textMetrics->textWidth("+", plusFs);
        const float plh = ctx.textMetrics->lineHeight(plusFs);
        ctx.textMetrics->drawText(*ctx.renderer, "+",
                                   bx + (badge - pw) * 0.5f,
                                   by + (badge - plh) * 0.5f - plh * 0.15f,
                                   plusFs, Color{255, 255, 255, 255});
    }
}

// DragManager static helper — defined here (not in DragManager.cpp)
// because yawn_core can't pull in glad/gl.h via Renderer.h. Painters
// already live in the main exe target with full Renderer access.
void DragManager::renderDropHighlight(const Rect& b, UIContext& ctx) {
    auto& dm = instance();
    if (!dm.isDraggingAudioClip() || !ctx.renderer) return;
    const float cx = dm.currentX();
    const float cy = dm.currentY();
    if (cx < b.x || cx >= b.x + b.w ||
        cy < b.y || cy >= b.y + b.h) return;
    ctx.renderer->drawRect(b.x, b.y, b.w, b.h, Color{0, 200, 240, 25});
    ctx.renderer->drawRectOutline(b.x, b.y, b.w, b.h,
                                   Color{0, 220, 255, 220}, 2.0f);
}

// ─── Toggle ─────────────────────────────────────────────────────────

static void paintToggle(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& tog = static_cast<FwToggle&>(w);
    const Rect& b = tog.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;
    const Color accent = tog.accentColor().value_or(p.accent);

    if (tog.variant() == ToggleVariant::Switch) {
        // Pill track + knob + optional label below. Compact: pill is a
        // fixed ~18 px tall so it reads the same as a knob disc in a
        // device knob-grid cell instead of stretching to fill the
        // whole cell height.
        const float kTrackH   = 18.0f;
        const float kTrackW   = std::min(b.w, 34.0f);  // horizontal pill, not full-width
        const bool  hasLabel  = !tog.label().empty() && ctx.textMetrics;
        const float labelLh   = hasLabel ? ctx.textMetrics->lineHeight(m.fontSize) : 0.0f;
        // Vertically center the pill, leaving room for the label below
        // if there is one.
        const float vContent  = kTrackH + (hasLabel ? labelLh + m.baseUnit * 0.5f : 0.0f);
        const float topPad    = std::max(0.0f, (b.h - vContent) * 0.5f);
        const float trackX    = b.x + (b.w - kTrackW) * 0.5f;
        const float trackY    = b.y + topPad;
        const float radius    = kTrackH * 0.5f;

        Color trackCol = tog.state() ? p.accentActive : p.controlBg;
        Color trackBorder = tog.state() ? accent : p.border;
        if (!tog.isEnabled()) {
            trackCol = p.controlBg;
            trackBorder = p.borderSubtle;
        } else if (tog.isPressed()) {
            trackCol = tog.state() ? accent : p.controlActive;
        } else if (tog.isHovered()) {
            trackCol = tog.state() ? Color::lerp(p.accentActive, accent, 0.35f) : p.controlHover;
        }

        ctx.renderer->drawRoundedRectWithBorder(
            trackX, trackY, kTrackW, kTrackH, radius, trackCol, trackBorder, m.borderWidth);

        const float knobR  = kTrackH * 0.38f;
        const float knobCY = trackY + kTrackH * 0.5f;
        const float inset  = kTrackH * 0.14f;
        const float knobCX = tog.state()
            ? (trackX + kTrackW - inset - knobR)
            : (trackX + inset + knobR);
        const Color knobCol = tog.isEnabled()
            ? (tog.state() ? p.textPrimary : p.textSecondary)
            : p.textDim;
        ctx.renderer->drawCircleAA(knobCX, knobCY, knobR, knobCol);

        if (hasLabel) {
            const float fontSize = m.fontSize;
            const float ty       = trackY + kTrackH + m.baseUnit * 0.5f - labelLh * 0.15f;
            const Color tc       = tog.isEnabled() ? p.textPrimary : p.textDim;
            drawClippedMarqueeText(*ctx.renderer, *ctx.textMetrics, tog.label(),
                                   b.x, b.w, ty, fontSize, tc);
        }
        return;
    }

    // Button variant — Bokontep-style pill toggle (muted gold fill + warm border when active).
    const bool hasCustomAccent = tog.accentColor().has_value();
    Color bg = tog.state()
        ? (hasCustomAccent ? accent : p.accentActive)
        : p.panelBg;
    Color borderCol = tog.state() ? accent : p.border;
    if (!tog.isEnabled()) {
        bg = p.controlBg;
        borderCol = p.borderSubtle;
    } else if (tog.isPressed()) {
        bg = tog.state() ? accent : p.controlActive;
    } else if (tog.isHovered()) {
        bg = tog.state()
            ? Color::lerp(bg, p.accentHover, 0.25f)
            : p.controlHover;
    }

    ctx.renderer->drawRoundedRectWithBorder(
        b.x, b.y, b.w, b.h, m.cornerRadius, bg, borderCol, m.borderWidth);

    if (ctx.textMetrics && !tog.label().empty()) {
        const float fontSize = m.fontSize;
        const float lh = ctx.textMetrics->lineHeight(fontSize);
        const float ty = b.y + (b.h - lh) * 0.5f - lh * 0.15f;
        Color textColor = p.textSecondary;
        if (!tog.isEnabled()) textColor = p.textDim;
        else if (tog.state()) textColor = hasCustomAccent ? p.textOnAccent : p.textPrimary;
        else if (tog.isHovered()) textColor = p.textPrimary;
        drawClippedMarqueeText(*ctx.renderer, *ctx.textMetrics, tog.label(),
                               b.x + 2.0f, b.w - 4.0f, ty, fontSize, textColor);
    }
}

// ─── Checkbox ───────────────────────────────────────────────────────

static void paintCheckbox(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& cb = static_cast<FwCheckbox&>(w);
    const Rect& b = cb.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;
    const Color accent = cb.accentColor().value_or(p.accent);

    const float boxSize = m.controlHeight * 0.6f;
    const float boxX    = b.x;
    const float boxY    = b.y + (b.h - boxSize) * 0.5f;
    const CheckState s  = cb.state();

    // Box background + border.
    Color boxBg = p.controlBg;
    if (!cb.isEnabled())        boxBg = Color{50, 50, 53, 255};
    else if (s == CheckState::On || s == CheckState::Indeterminate) boxBg = accent;
    else if (cb.isPressed())    boxBg = p.controlActive;
    else if (cb.isHovered())    boxBg = p.controlHover;

    ctx.renderer->drawRoundedRect(boxX, boxY, boxSize, boxSize,
                                   m.cornerRadius * 0.5f, boxBg);
    ctx.renderer->drawRectOutline(boxX, boxY, boxSize, boxSize,
                                   p.border, m.borderWidth);

    // Glyph — checkmark (On) or horizontal bar (Indeterminate).
    if (s == CheckState::On) {
        // Simple two-segment checkmark. Stroke from (0.22, 0.52) →
        // (0.45, 0.72) → (0.78, 0.32) in unit coordinates within the
        // box.
        const Color tc = cb.isEnabled() ? p.textOnAccent : p.textDim;
        const float x0 = boxX + boxSize * 0.22f, y0 = boxY + boxSize * 0.52f;
        const float x1 = boxX + boxSize * 0.45f, y1 = boxY + boxSize * 0.72f;
        const float x2 = boxX + boxSize * 0.78f, y2 = boxY + boxSize * 0.32f;
        ctx.renderer->drawLine(x0, y0, x1, y1, tc, 1.5f);
        ctx.renderer->drawLine(x1, y1, x2, y2, tc, 1.5f);
    } else if (s == CheckState::Indeterminate) {
        const Color tc = cb.isEnabled() ? p.textOnAccent : p.textDim;
        const float barW = boxSize * 0.55f;
        const float barH = std::max(2.0f, boxSize * 0.12f);
        const float barX = boxX + (boxSize - barW) * 0.5f;
        const float barY = boxY + (boxSize - barH) * 0.5f;
        ctx.renderer->drawRect(barX, barY, barW, barH, tc);
    }

    // Label right of box.
    if (ctx.textMetrics && !cb.label().empty()) {
        const float fontSize = m.fontSize;
        const float gap      = m.baseUnit;
        const float lh       = ctx.textMetrics->lineHeight(fontSize);
        const float tx       = boxX + boxSize + gap;
        const float ty       = b.y + (b.h - lh) * 0.5f - lh * 0.15f;
        const Color tc = cb.isEnabled() ? p.textPrimary : p.textDim;
        ctx.textMetrics->drawText(*ctx.renderer, cb.label(), tx, ty, fontSize, tc);
    }
}

// ─── Knob ───────────────────────────────────────────────────────────

namespace {

// Arc geometry: 300° sweep starting at 7 o'clock (angle 210° cw from
// top) and ending at 5 o'clock (angle 510° which wraps to 150°).
// Wrap-mode knobs use a 360° sweep starting at 12 o'clock instead
// (see kWrap*Deg) — visually signals "this parameter wraps around"
// and matches v1 FwKnob360's layout.
// Angle here is "degrees clockwise from top", so:
//   x = cx + r * sin(angle)
//   y = cy - r * cos(angle)
constexpr float kArcStartDeg  = 210.0f;
constexpr float kArcSweepDeg  = 300.0f;
constexpr float kWrapStartDeg = 0.0f;      // top (12 o'clock)
constexpr float kWrapSweepDeg = 360.0f;

inline void angleToPoint(float cx, float cy, float r, float deg,
                          float& outX, float& outY) {
    const float rad = deg * 3.14159265358979f / 180.0f;
    outX = cx + r * std::sin(rad);
    outY = cy - r * std::cos(rad);
}

// Stroke an arc as a series of wedge-quad triangles between the inner
// and outer radius, from degFrom to degTo. Segments ~10° each.
void fillArc(Renderer2D& r, float cx, float cy,
              float innerR, float outerR,
              float degFrom, float degTo,
              Color color) {
    if (outerR <= 0.0f || innerR >= outerR) return;
    if (degFrom == degTo) return;
    const float step = (degTo > degFrom) ? 4.0f : -4.0f;
    const int   nSegs = static_cast<int>(std::ceil(std::abs(degTo - degFrom) / 4.0f));
    if (nSegs <= 0) return;

    float prevIx, prevIy, prevOx, prevOy;
    angleToPoint(cx, cy, innerR, degFrom, prevIx, prevIy);
    angleToPoint(cx, cy, outerR, degFrom, prevOx, prevOy);
    for (int i = 1; i <= nSegs; ++i) {
        const float a = degFrom + step * static_cast<float>(i);
        float ix, iy, ox, oy;
        angleToPoint(cx, cy, innerR, a, ix, iy);
        angleToPoint(cx, cy, outerR, a, ox, oy);
        r.drawTriangle(prevIx, prevIy, prevOx, prevOy, ox, oy, color);
        r.drawTriangle(prevIx, prevIy, ox,     oy,     ix, iy, color);
        prevIx = ix; prevIy = iy;
        prevOx = ox; prevOy = oy;
    }
}

} // anon

static void paintKnob(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& k = static_cast<FwKnob&>(w);
    const Rect& b = k.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;
    const Color accent = k.accentColor().value_or(p.accent);

    // Layout: knob disc centred horizontally; label + value below.
    // The requested diameter comes from setDiameter() or a theme
    // default, but we MUST stay within the laid-out bounds — callers
    // pack knobs into tight grids (device params, mixer sends) and
    // the disc + label + value rows together have to fit inside `b`.
    // Shrink the disc if needed so the label/value rows don't spill
    // into the next cell.
    const float fontSizeLbl = m.fontSize;
    const float fontSizeVal = m.fontSizeSmall;
    const float lhLbl = ctx.textMetrics ? ctx.textMetrics->lineHeight(fontSizeLbl)
                                          : fontSizeLbl * 1.2f;
    const float lhVal = ctx.textMetrics ? ctx.textMetrics->lineHeight(fontSizeVal)
                                          : fontSizeVal * 1.2f;
    const float gap   = m.baseUnit * 0.5f;
    float belowDisc = 0.0f;
    if (k.showLabel() && !k.label().empty()) belowDisc += gap + lhLbl;
    if (k.showValue())                        belowDisc += gap + lhVal;

    float discDiameter = (k.diameter() > 0.0f) ? k.diameter()
                                                  : (m.controlHeight * 1.6f);
    // Fit inside bounds: width, AND remaining height after label/value.
    const float maxDiscH = std::max(8.0f, b.h - belowDisc);
    discDiameter = std::min(discDiameter, std::min(b.w, maxDiscH));
    const float discR        = discDiameter * 0.5f;
    const float cx           = b.x + b.w * 0.5f;
    const float cy           = b.y + discR;

    // Bokontep-style rotary knob: smooth SDF rounded-cap arc track +
    // active value arc + recessed inner cap with crisp border + AA pointer.
    constexpr float kDegToRad = 3.14159265358979f / 180.0f;
    const float arcThickness = std::max(2.6f, discDiameter * 0.105f);
    const float arcCenterR   = discR - arcThickness * 0.5f - 0.5f;
    const float outerR       = discR;
    const float innerR       = std::max(3.0f, arcCenterR - arcThickness * 0.5f - 1.5f);

    const bool  wrap         = k.wrapMode();
    const float arcStartDeg  = wrap ? kWrapStartDeg : kArcStartDeg;
    const float arcSweepDeg  = wrap ? kWrapSweepDeg : kArcSweepDeg;

    // Background track arc (rounded caps).
    const Color trackCol = k.isEnabled() ? p.elevated : p.controlBg;
    ctx.renderer->drawArcAA(
        cx, cy, arcCenterR,
        (arcStartDeg - 90.0f) * kDegToRad,
        arcSweepDeg * kDegToRad,
        arcThickness, trackCol);

    // Value → normalized t ∈ [0, 1].
    const float range = k.max() - k.min();
    const float t = (range > 0.0f) ? (k.value() - k.min()) / range : 0.0f;

    // Active value arc (rounded caps, brightens slightly on hover/drag).
    if (!wrap) {
        float fillFromDeg, fillToDeg;
        if (k.bipolar()) {
            const float mid = arcStartDeg + arcSweepDeg * 0.5f;
            const float cur = arcStartDeg + arcSweepDeg * t;
            fillFromDeg = std::min(mid, cur);
            fillToDeg   = std::max(mid, cur);
        } else {
            fillFromDeg = arcStartDeg;
            fillToDeg   = arcStartDeg + arcSweepDeg * t;
        }
        Color fillColor = k.isEnabled() ? accent : p.textDim;
        if (k.isEnabled() && (k.isDragging() || k.isHovered())) {
            fillColor = Color::lerp(fillColor, Color{255, 255, 255}, 0.15f);
        }
        const float sweepDeg = fillToDeg - fillFromDeg;
        if (sweepDeg > 0.5f) {
            ctx.renderer->drawArcAA(
                cx, cy, arcCenterR,
                (fillFromDeg - 90.0f) * kDegToRad,
                sweepDeg * kDegToRad,
                arcThickness, fillColor);
        }
    }

    // Inner knob cap (recessed slate disc + crisp border ring).
    const float capR = innerR;
    const Color capFill = k.isDragging() ? p.surface : p.panelBg;
    const Color capBorder = k.isDragging() ? accent : p.border;
    ctx.renderer->drawCircleAA(cx, cy, capR, capFill);
    ctx.renderer->drawCircleOutlineAA(cx, cy, capR, capBorder, 1.2f);

    // Detent tick marks.
    if (!k.detents().empty() && range > 0.0f) {
        const Color tickCol = k.isEnabled() ? p.textSecondary : p.textDim;
        for (const auto& d : k.detents()) {
            float dt = (d.value - k.min()) / range;
            if (dt < 0.0f || dt > 1.0f) continue;
            const float dDeg = arcStartDeg + arcSweepDeg * dt;
            float tx0, ty0, tx1, ty1;
            angleToPoint(cx, cy, outerR,        dDeg, tx0, ty0);
            angleToPoint(cx, cy, outerR + 3.0f, dDeg, tx1, ty1);
            ctx.renderer->drawLineAA(tx0, ty0, tx1, ty1, tickCol, 1.2f);
        }
    }

    // Crisp anti-aliased pointer tick.
    const float indicatorR0 = capR * 0.28f;
    const float indicatorR1 = capR * 0.84f;
    const float indDeg      = arcStartDeg + arcSweepDeg * t;
    float ix0, iy0, ix1, iy1;
    angleToPoint(cx, cy, indicatorR0, indDeg, ix0, iy0);
    angleToPoint(cx, cy, indicatorR1, indDeg, ix1, iy1);
    const Color indCol = k.isEnabled() ? p.textPrimary : p.textDim;
    ctx.renderer->drawLineAA(ix0, iy0, ix1, iy1, indCol,
                              std::max(1.8f, discDiameter * 0.055f));

    // Modulation overlay — smooth AA outer arc + dot marker.
    if (k.modulatedValue()) {
        const float modT = (range > 0.0f)
            ? (*k.modulatedValue() - k.min()) / range : 0.0f;
        const float modDeg = arcStartDeg + arcSweepDeg * modT;
        const Color modCol = k.modulationColor().value_or(p.modulation);
        const float modSweep = modDeg - indDeg;
        if (std::abs(modSweep) > 0.5f) {
            ctx.renderer->drawArcAA(
                cx, cy, outerR + 1.5f,
                (indDeg - 90.0f) * kDegToRad,
                modSweep * kDegToRad,
                std::max(1.8f, arcThickness * 0.55f), modCol);
        }
        float dotX, dotY;
        angleToPoint(cx, cy, outerR + 1.5f, modDeg, dotX, dotY);
        ctx.renderer->drawCircleAA(dotX, dotY, std::max(2.0f, arcThickness * 0.45f), modCol);
    }

    // Label + value text below the disc (clipped + slow ping-pong marquee
    // when a label or value exceeds the cell width so neighbors never collide).
    float textY = b.y + discDiameter + m.baseUnit * 0.5f;
    if (k.showLabel() && !k.label().empty() && ctx.textMetrics) {
        const float fontSize = m.fontSize;
        const float lh       = ctx.textMetrics->lineHeight(fontSize);
        const Color tc = k.isEnabled() ? p.textPrimary : p.textDim;
        drawClippedMarqueeText(*ctx.renderer, *ctx.textMetrics, k.label(),
                               b.x, b.w, textY - lh * 0.15f, fontSize, tc);
        textY += lh + m.baseUnit * 0.25f;
    }
    if (k.showValue() && ctx.textMetrics) {
        const float fontSize = m.fontSizeSmall;
        const float lh       = ctx.textMetrics->lineHeight(fontSize);
        const bool editing   = k.isEditing();
        const std::string vs = editing ? k.editBuffer() : k.formattedValue();
        const float tw       = ctx.textMetrics->textWidth(vs, fontSize);
        const float tx       = b.x + (b.w - tw) * 0.5f;
        const float ty       = textY - lh * 0.15f;
        if (editing) {
            const float padX = m.baseUnit * 0.75f;
            const float padY = m.baseUnit * 0.1f;
            const float fieldW = std::max(tw, discDiameter * 0.6f) + padX * 2.0f;
            const float fieldX = b.x + (b.w - fieldW) * 0.5f;
            const float fieldY = ty - padY;
            const float fieldH = lh + padY * 2.0f;
            ctx.renderer->drawRoundedRectWithBorder(
                fieldX, fieldY, fieldW, fieldH, 4.0f, p.elevated, accent, 1.2f);
        }
        const Color tc = editing
            ? p.textPrimary
            : (k.isEnabled() ? p.textSecondary : p.textDim);
        if (editing) {
            ctx.textMetrics->drawText(*ctx.renderer, vs, tx, ty, fontSize, tc);
        } else {
            drawClippedMarqueeText(*ctx.renderer, *ctx.textMetrics, vs,
                                   b.x, b.w, ty, fontSize, tc);
        }

        if (editing) {
            // Caret — a 1px vertical bar at the end of the buffer.
            // Static (no blink) for simplicity; users see it as "the
            // typing cursor" regardless.
            const float caretX = tx + tw + 1.0f;
            const float caretY0 = ty;
            const float caretY1 = ty + lh * 0.9f;
            ctx.renderer->drawLine(caretX, caretY0, caretX, caretY1, accent,
                                    1.5f);
        }
    }
}

// ─── Step Selector ──────────────────────────────────────────────────

static void paintStepSelector(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& s = static_cast<FwStepSelector&>(w);
    const Rect& b = s.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;
    const float fontSize  = m.fontSize;
    const float smallFS   = m.fontSizeSmall;

    // Label (above display, dim).
    float displayY = b.y;
    float displayH = b.h;
    if (!s.label().empty() && ctx.textMetrics) {
        const float lh = ctx.textMetrics->lineHeight(smallFS);
        const float tw = ctx.textMetrics->textWidth(s.label(), smallFS);
        const float tx = b.x + (b.w - tw) * 0.5f;
        ctx.textMetrics->drawText(*ctx.renderer, s.label(),
                                   tx, b.y + 1.0f, smallFS, p.textSecondary);
        const float consumed = lh + m.baseUnit * 0.25f;
        displayY += consumed;
        displayH -= consumed;
    }

    // Display background.
    ctx.renderer->drawRect(b.x, displayY, b.w, displayH,
                            s.isEnabled() ? p.controlBg : Color{40, 40, 45, 255});
    ctx.renderer->drawRectOutline(b.x, displayY, b.w, displayH, p.border, 1.0f);

    // Value text centred.
    if (ctx.textMetrics) {
        const std::string val = s.formattedValue();
        const float lh = ctx.textMetrics->lineHeight(fontSize);
        const float tw = ctx.textMetrics->textWidth(val, fontSize);
        const float tx = b.x + (b.w - tw) * 0.5f;
        const float ty = displayY + (displayH - lh) * 0.5f - lh * 0.15f;
        const Color tc = s.isEnabled() ? p.textPrimary : p.textDim;
        ctx.textMetrics->drawText(*ctx.renderer, val, tx, ty, fontSize, tc);
    }

    // Arrow glyphs — small filled triangles drawn into the arrow
    // strips. Dimmer when the value is at an endpoint (and no wrap).
    const float arrowW = s.arrowWidth();
    const bool  atMin  = !s.wrap() && s.value() <= s.min();
    const bool  atMax  = !s.wrap() && s.value() >= s.max();
    const Color lc = (s.isEnabled() && !atMin) ? p.textPrimary : p.textDim;
    const Color rc = (s.isEnabled() && !atMax) ? p.textPrimary : p.textDim;

    const float cyA = displayY + displayH * 0.5f;
    const float triH = displayH * 0.25f;
    const float triW = arrowW * 0.35f;
    // Left arrow: ◀
    const float lx = b.x + arrowW * 0.5f;
    ctx.renderer->drawTriangle(lx + triW * 0.5f, cyA - triH,
                                lx + triW * 0.5f, cyA + triH,
                                lx - triW * 0.5f, cyA, lc);
    // Right arrow: ▶
    const float rx = b.x + b.w - arrowW * 0.5f;
    ctx.renderer->drawTriangle(rx - triW * 0.5f, cyA - triH,
                                rx - triW * 0.5f, cyA + triH,
                                rx + triW * 0.5f, cyA, rc);
}

// ─── Pan ────────────────────────────────────────────────────────────

static void paintPan(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& p = static_cast<FwPan&>(w);
    const Rect& b = p.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& pal = theme().palette;

    // Track — thin horizontal strip, vertically centred.
    const float trackH = std::min(b.h, 4.0f);
    const float trackY = b.y + (b.h - trackH) * 0.5f;
    ctx.renderer->drawRect(b.x, trackY, b.w, trackH,
                            p.isEnabled() ? pal.controlBg : Color{40, 40, 45, 255});

    // Center tick — a small vertical nub at the midpoint so users can
    // see the "0 pan" position at a glance.
    const float cx = b.x + b.w * 0.5f;
    ctx.renderer->drawRect(cx - 0.5f, b.y + b.h * 0.2f, 1.0f, b.h * 0.6f,
                            pal.border);

    // Filled portion from center to thumb.
    const float t = p.value();                          // -1..+1
    const float thumbCx = cx + t * (b.w * 0.5f - 4.0f); // keep thumb inside
    const Color fillCol = p.thumbColor().value_or(pal.accent);
    if (t >= 0.0f) {
        ctx.renderer->drawRect(cx, trackY, thumbCx - cx, trackH,
                                p.isEnabled() ? fillCol : pal.textDim);
    } else {
        ctx.renderer->drawRect(thumbCx, trackY, cx - thumbCx, trackH,
                                p.isEnabled() ? fillCol : pal.textDim);
    }

    // Thumb — small square centred on the current value.
    const float thumbW = 6.0f;
    const float thumbH = std::min(b.h - 2.0f, 12.0f);
    ctx.renderer->drawRect(thumbCx - thumbW * 0.5f,
                            b.y + (b.h - thumbH) * 0.5f,
                            thumbW, thumbH,
                            p.isEnabled() ? fillCol : pal.textDim);
    ctx.renderer->drawRectOutline(thumbCx - thumbW * 0.5f,
                                   b.y + (b.h - thumbH) * 0.5f,
                                   thumbW, thumbH, pal.border, 1.0f);
}

// ─── Crossfader ────────────────────────────────────────────────────

static void paintCrossfader(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& xf = static_cast<FwCrossfader&>(w);
    const Rect& b = xf.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    const float pad    = xf.trackPadding();
    const float trackX = b.x + pad;
    const float trackW = std::max(1.0f, b.w - pad * 2.0f);

    // End labels — "A" left, "B" right, in the track-padding area.
    if (ctx.textMetrics) {
        const float fs = m.fontSize;
        const float lh = ctx.textMetrics->lineHeight(fs);
        const float ty = b.y + (b.h - lh) * 0.5f - lh * 0.15f;

        const Color aCol = xf.isEnabled() ? xf.colorA() : p.textDim;
        const Color bCol = xf.isEnabled() ? xf.colorB() : p.textDim;

        const std::string& la = xf.labelA();
        const std::string& lb = xf.labelB();
        if (!la.empty()) {
            const float tw = ctx.textMetrics->textWidth(la, fs);
            ctx.textMetrics->drawText(*ctx.renderer, la,
                                       b.x + (pad - tw) * 0.5f, ty, fs, aCol);
        }
        if (!lb.empty()) {
            const float tw = ctx.textMetrics->textWidth(lb, fs);
            ctx.textMetrics->drawText(*ctx.renderer, lb,
                                       b.x + b.w - pad + (pad - tw) * 0.5f,
                                       ty, fs, bCol);
        }
    }

    // Track.
    const float trackH = std::min(b.h, 6.0f);
    const float trackY = b.y + (b.h - trackH) * 0.5f;
    ctx.renderer->drawRect(trackX, trackY, trackW, trackH, p.controlBg);

    // Filled halves. frac = 1.0 (all A) at left → handle at trackX.
    const float frac = xf.value() / 100.0f;           // 1 = full A
    const float handleX = trackX + (1.0f - frac) * trackW;
    const Color colA = xf.isEnabled() ? xf.colorA() : p.textDim;
    const Color colB = xf.isEnabled() ? xf.colorB() : p.textDim;
    // Left half — A side
    ctx.renderer->drawRect(trackX, trackY, handleX - trackX, trackH, colA);
    // Right half — B side
    ctx.renderer->drawRect(handleX, trackY,
                            trackX + trackW - handleX, trackH, colB);

    // Handle — small vertical bar at the current position.
    const float handleW = 6.0f;
    const float handleH = std::min(b.h - 2.0f, 16.0f);
    ctx.renderer->drawRect(handleX - handleW * 0.5f,
                            b.y + (b.h - handleH) * 0.5f,
                            handleW, handleH, p.textPrimary);
    ctx.renderer->drawRectOutline(handleX - handleW * 0.5f,
                                   b.y + (b.h - handleH) * 0.5f,
                                   handleW, handleH, p.border, 1.0f);
}

// ─── ScrollBar ─────────────────────────────────────────────────────

static void paintScrollBar(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& sb = static_cast<FwScrollBar&>(w);
    const Rect& b = sb.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;

    // Track.
    ctx.renderer->drawRect(b.x, b.y, b.w, b.h, p.controlBg);

    // Thumb. Hidden when contentSize <= viewport (nothing to scroll).
    const float tw = sb.thumbWidth();
    if (tw <= 0.0f) return;
    const float tx = sb.thumbX();

    Color thumbCol = p.controlActive;
    if (!sb.isEnabled())   thumbCol = p.textDim;
    else if (sb.isDragging()) thumbCol = p.accent;
    else if (sb.isHovered())  thumbCol = p.controlHover;

    // Small vertical inset so the thumb doesn't touch the track edges.
    const float inset = 1.0f;
    ctx.renderer->drawRect(tx, b.y + inset, tw, b.h - inset * 2.0f, thumbCol);
}

// ─── Meter ──────────────────────────────────────────────────────────

static void paintMeter(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& m = static_cast<FwMeter&>(w);
    const Rect& b = m.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& pal = theme().palette;

    // Two bars, side-by-side, with a 2 px gap.
    const float halfW = b.w * 0.5f - 1.0f;
    const Color bg{20, 20, 22, 255};
    ctx.renderer->drawRect(b.x, b.y, halfW, b.h, bg);
    ctx.renderer->drawRect(b.x + halfW + 2.0f, b.y, halfW, b.h, bg);

    // Peak heights (bottom-up fill).
    const float hL = FwMeter::dbToHeight(m.peakL()) * b.h;
    const float hR = FwMeter::dbToHeight(m.peakR()) * b.h;
    ctx.renderer->drawRect(b.x, b.y + b.h - hL, halfW, hL,
                            m.isEnabled() ? FwMeter::meterColor(m.peakL())
                                          : pal.textDim);
    ctx.renderer->drawRect(b.x + halfW + 2.0f, b.y + b.h - hR, halfW, hR,
                            m.isEnabled() ? FwMeter::meterColor(m.peakR())
                                          : pal.textDim);
}

// ─── NumberInput ───────────────────────────────────────────────────

static void paintNumberInput(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& n = static_cast<FwNumberInput&>(w);
    const Rect& b = n.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // Background — accent-tinted while editing so the text-entry
    // state is obviously different from the drag-to-change state.
    Color bg = n.isEnabled() ? p.controlBg : Color{40, 40, 45, 255};
    if (n.isEditing())        bg = p.elevated;
    else if (n.isPressed())   bg = p.controlActive;
    else if (n.isHovered())   bg = p.controlHover;
    ctx.renderer->drawRect(b.x, b.y, b.w, b.h, bg);
    ctx.renderer->drawRectOutline(b.x, b.y, b.w, b.h,
                                   n.isEditing() ? p.accent : p.border,
                                   n.isEditing() ? 1.5f : 1.0f);

    // Text — edit buffer while typing, formatted value otherwise.
    if (!ctx.textMetrics) return;
    const float fs = m.fontSize;
    const float lh = ctx.textMetrics->lineHeight(fs);
    const bool editing = n.isEditing();
    const std::string display =
        editing ? n.editBuffer() : n.formattedValue();
    const float tw = ctx.textMetrics->textWidth(display, fs);
    const float tx = b.x + (b.w - tw) * 0.5f;
    const float ty = b.y + (b.h - lh) * 0.5f - lh * 0.15f;
    const Color tc = n.isEnabled() ? p.textPrimary : p.textDim;
    ctx.textMetrics->drawText(*ctx.renderer, display, tx, ty, fs, tc);

    if (editing) {
        // Caret — thin vertical bar at end of buffer.
        const float caretX  = tx + tw + 1.0f;
        const float caretY0 = ty;
        const float caretY1 = ty + lh * 0.9f;
        ctx.renderer->drawLine(caretX, caretY0, caretX, caretY1, p.accent,
                                1.5f);
    }
}

// ─── TextInput ──────────────────────────────────────────────────────

static void paintTextInput(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& t = static_cast<FwTextInput&>(w);
    const Rect& b = t.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;

    // Background: elevated while editing, recessed controlBg otherwise.
    const bool  editing = t.isEditing();
    Color bg = t.isEnabled() ? p.controlBg : p.background;
    if (editing)              bg = p.surface;
    else if (t.isHovered())   bg = p.controlHover;
    ctx.renderer->drawRoundedRectWithBorder(
        b.x, b.y, b.w, b.h, m.cornerRadius,
        bg, editing ? p.accent : p.border, editing ? 1.5f : m.borderWidth);

    // Text / placeholder.
    if (!ctx.textMetrics) return;
    const float fs     = m.fontSize;
    const float lh     = ctx.textMetrics->lineHeight(fs);
    const float padX   = m.baseUnit;
    const float tx0    = b.x + padX;
    // Text top (v1 Font::drawText interprets y as the glyph-bounding-
    // box top). The -0.15 lh shim counteracts stbtt's baseline offset
    // so text visually centres.
    const float ty     = b.y + (b.h - lh) * 0.5f - lh * 0.15f;

    const bool showPlaceholder = !editing && t.text().empty() && !t.placeholder().empty();
    const std::string& display = showPlaceholder ? t.placeholder() : t.text();
    const Color tc =
        showPlaceholder ? p.textDim :
        (t.isEnabled() ? p.textPrimary : p.textDim);

    // Horizontal scroll: while editing, keep the caret in view by sliding
    // the text left/right so a string longer than the field stays editable.
    // The caret offset (caretRel) is measured from the text start; we clamp
    // a persisted scroll so the caret never leaves [0, viewW].
    float drawX    = tx0;
    float caretRel = 0.0f;
    if (editing) {
        int c = t.cursor();   // back up to a codepoint boundary, defensively
        while (c > 0 &&
                (static_cast<unsigned char>(t.text()[c]) & 0xC0) == 0x80)
            --c;
        caretRel = ctx.textMetrics->textWidth(t.text().substr(0, c), fs);
        const float viewW = std::max(0.0f, b.w - padX * 2.0f);
        float scroll = t.scrollPx();
        if (caretRel < scroll)              scroll = caretRel;          // caret left of view
        else if (caretRel > scroll + viewW) scroll = caretRel - viewW;  // caret right of view
        if (scroll < 0.0f) scroll = 0.0f;
        t.setScrollPx(scroll);
        drawX = tx0 - scroll;
    } else {
        t.setScrollPx(0.0f);
    }

    // Clip so scrolled / long text doesn't escape the box.
    ctx.renderer->pushClip(b.x + padX * 0.5f, b.y, b.w - padX, b.h);

    // Selection highlight behind the text (prompt defaults start
    // selected so typing replaces them).
    if (editing && t.hasSelection()) {
        const int s0 = t.selectionStart();
        const int s1 = t.selectionEnd();
        const float sx = drawX + ctx.textMetrics->textWidth(
            t.text().substr(0, size_t(s0)), fs);
        const float ex = drawX + ctx.textMetrics->textWidth(
            t.text().substr(0, size_t(s1)), fs);
        Color sel = p.accent;
        sel.a = 90;
        ctx.renderer->drawRect(sx, b.y + 2.0f, std::max(1.0f, ex - sx),
                               b.h - 4.0f, sel);
    }

    ctx.textMetrics->drawText(*ctx.renderer, display, drawX, ty, fs, tc);

    // Caret at cursor position while editing. Size + centre it to match the
    // glyph cap-to-baseline range, vertically centred inside the field.
    if (editing) {
        const float caretX = drawX + caretRel;
        const float caretH = lh * 0.75f;
        const float caretY = b.y + (b.h - caretH) * 0.5f;
        ctx.renderer->drawLine(caretX, caretY, caretX, caretY + caretH,
                                p.accent, 1.5f);
    }
    ctx.renderer->popClip();
}

// ─── MenuBar ────────────────────────────────────────────────────────

static void paintMenuBar(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& mb = static_cast<FwMenuBar&>(w);
    const Rect& b = mb.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;
    const float fs = m.fontSize;

    // Bar background + bottom hairline separator (theme-driven).
    ctx.renderer->drawRect(b.x, b.y, b.w, b.h, p.background);
    ctx.renderer->drawRect(b.x, b.y + b.h - 1.0f, b.w, 1.0f, p.borderSubtle);

    // Per-title strips with smooth AA pill highlight.
    const int openIdx  = mb.openIndex();
    const int hoverIdx = mb.hoverIndex();
    for (int i = 0; i < static_cast<int>(mb.titleStrips().size()); ++i) {
        const auto& s = mb.titleStrips()[i];
        const float tx = b.x + s.x;
        const bool active = (i == openIdx);
        const bool hover  = (i == hoverIdx) && !active;
        if (active) {
            ctx.renderer->drawRoundedRectWithBorder(
                tx + 1.0f, b.y + 2.0f, s.w - 2.0f, b.h - 5.0f,
                4.0f, p.accentActive, p.accent, 1.0f);
        } else if (hover) {
            ctx.renderer->drawRoundedRectAA(
                tx + 1.0f, b.y + 2.0f, s.w - 2.0f, b.h - 5.0f,
                4.0f, p.controlHover);
        }
        // Centre the label within its strip.
        if (ctx.textMetrics) {
            const float lh = ctx.textMetrics->lineHeight(fs);
            const float tw = ctx.textMetrics->textWidth(s.label, fs);
            const float cx = tx + (s.w - tw) * 0.5f;
            const float cy = b.y + (b.h - lh) * 0.5f - lh * 0.15f;
            const Color tc = (active || hover) ? p.textPrimary : p.textSecondary;
            ctx.textMetrics->drawText(*ctx.renderer, s.label, cx, cy, fs, tc);
        }
    }
}

// ─── ProgressBar ────────────────────────────────────────────────────

static void paintProgressBar(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& pb = static_cast<FwProgressBar&>(w);
    const Rect& b = pb.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;
    const float radius = m.cornerRadius;

    // Track: background rounded rect.
    Color trackBg = p.controlBg;
    if (!pb.isEnabled()) trackBg = Color{50, 50, 53, 255};
    ctx.renderer->drawRoundedRect(b.x, b.y, b.w, b.h, radius, trackBg);

    if (pb.hasError()) {
        // Full-width fill in error color.
        ctx.renderer->drawRoundedRect(b.x, b.y, b.w, b.h, radius, p.error);
        return;
    }

    // Determine fill color: accent by default, complete-color when at
    // 100%, caller override wins over theme defaults.
    const bool complete = pb.isDeterminate() && pb.value() >= 0.999f;
    Color fillColor;
    if (complete) {
        fillColor = pb.completeColor().value_or(p.success);
    } else {
        fillColor = pb.accentColor().value_or(p.accent);
    }
    if (!pb.isEnabled()) fillColor = Color{100, 100, 100, 255};

    // Apply complete-fade alpha.
    if (complete) {
        const float a = pb.completeAlpha();
        fillColor.a = static_cast<uint8_t>(
            std::clamp(static_cast<float>(fillColor.a) * a, 0.0f, 255.0f));
    }

    if (pb.isDeterminate()) {
        const float v = std::clamp(pb.value(), 0.0f, 1.0f);
        if (pb.orientation() == ProgressOrientation::Horizontal) {
            const float fillW = b.w * v;
            if (fillW > 0.0f)
                ctx.renderer->drawRoundedRect(b.x, b.y, fillW, b.h,
                                               radius, fillColor);
        } else {
            // Vertical: grow bottom-up.
            const float fillH = b.h * v;
            if (fillH > 0.0f)
                ctx.renderer->drawRoundedRect(b.x, b.y + b.h - fillH,
                                               b.w, fillH, radius, fillColor);
        }
        return;
    }

    // Indeterminate: sweep. Phase in [0,1] drives position; we
    // bounce-map to create a ping-pong so the sweep runs back and
    // forth across the track.
    const float phase = pb.sweepPhase();
    const float bounced = 1.0f - std::fabs(phase * 2.0f - 1.0f);   // triangle wave in [0,1]
    const float sweepFrac = 0.25f;   // sweep width as fraction of track
    if (pb.orientation() == ProgressOrientation::Horizontal) {
        const float sweepW = b.w * sweepFrac;
        const float startX = b.x + (b.w - sweepW) * bounced;
        ctx.renderer->drawRoundedRect(startX, b.y, sweepW, b.h,
                                       radius, fillColor);
    } else {
        const float sweepH = b.h * sweepFrac;
        const float startY = b.y + (b.h - sweepH) * bounced;
        ctx.renderer->drawRoundedRect(b.x, startY, b.w, sweepH,
                                       radius, fillColor);
    }
}

// ─── RadioButton ────────────────────────────────────────────────────

static void paintRadioButton(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& rb = static_cast<FwRadioButton&>(w);
    const Rect& b = rb.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;
    const ThemeMetrics& m = theme().metrics;
    const Color accent = rb.accentColor().value_or(p.accent);

    const float circleSize = m.controlHeight * 0.6f;
    const float cx = b.x + circleSize * 0.5f;
    const float cy = b.y + b.h * 0.5f;
    const float r  = circleSize * 0.5f;

    // Outer circle fill.
    Color outerBg = p.controlBg;
    if (!rb.isEnabled())      outerBg = Color{50, 50, 53, 255};
    else if (rb.isPressed())  outerBg = p.controlActive;
    else if (rb.isHovered())  outerBg = p.controlHover;
    ctx.renderer->drawFilledCircle(cx, cy, r, outerBg, 20);

    // Border — accent when selected, normal border otherwise. Simulate
    // stroke by overdrawing a slightly smaller background circle.
    const Color borderColor = rb.isSelected() ? accent : p.border;
    ctx.renderer->drawFilledCircle(cx, cy, r,      borderColor, 20);
    ctx.renderer->drawFilledCircle(cx, cy, r - 1.2f, outerBg,   20);

    // Inner dot when selected.
    if (rb.isSelected()) {
        const Color dot = rb.isEnabled() ? accent : p.textDim;
        ctx.renderer->drawFilledCircle(cx, cy, r * 0.5f, dot, 16);
    }

    // Label right of the circle.
    if (ctx.textMetrics && !rb.label().empty()) {
        const float fontSize = m.fontSize;
        const float gap      = m.baseUnit;
        const float lh       = ctx.textMetrics->lineHeight(fontSize);
        const float tx       = b.x + circleSize + gap;
        const float ty       = b.y + (b.h - lh) * 0.5f - lh * 0.15f;
        const Color tc       = rb.isEnabled() ? p.textPrimary : p.textDim;
        ctx.textMetrics->drawText(*ctx.renderer, rb.label(), tx, ty, fontSize, tc);
    }
}

// ─── ScrollView ─────────────────────────────────────────────────────

static void paintScrollView(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& sv = static_cast<ScrollView&>(w);
    const Rect& b = sv.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p  = theme().palette;
    const ThemeMetrics& tm = theme().metrics;
    const float barT = sv.scrollbarThickness();
    const Size  vp   = sv.viewportSize();

    // Optional solid background.
    if (sv.backgroundColor()) {
        ctx.renderer->drawRect(b.x, b.y, b.w, b.h, *sv.backgroundColor());
    }

    // Clip to the viewport, render the content, unclip.
    ctx.renderer->pushClip(b.x, b.y, vp.w, vp.h);
    if (Widget* content = sv.content()) content->render(ctx);
    ctx.renderer->popClip();

    // Vertical bar along right edge.
    if (sv.showVerticalBar()) {
        const float trackX = b.x + b.w - barT;
        const float trackY = b.y;
        const float trackH = vp.h;
        ctx.renderer->drawRect(trackX, trackY, barT, trackH, p.controlBg);

        const Size cs = sv.contentSize();
        if (cs.h > vp.h && vp.h > 0.0f) {
            const float thumbH = std::max(20.0f, (vp.h / cs.h) * trackH);
            const Point mx = sv.maxScrollOffset();
            const float ratio = (mx.y > 0.0f) ? (sv.scrollOffset().y / mx.y) : 0.0f;
            const float thumbY = trackY + (trackH - thumbH) * ratio;
            ctx.renderer->drawRoundedRect(trackX + 2.0f, thumbY,
                                           barT - 4.0f, thumbH,
                                           tm.cornerRadius, p.border);
        }
    }
    // Horizontal bar along bottom edge.
    if (sv.showHorizontalBar()) {
        const float trackX = b.x;
        const float trackY = b.y + b.h - barT;
        const float trackW = vp.w;
        ctx.renderer->drawRect(trackX, trackY, trackW, barT, p.controlBg);

        const Size cs = sv.contentSize();
        if (cs.w > vp.w && vp.w > 0.0f) {
            const float thumbW = std::max(20.0f, (vp.w / cs.w) * trackW);
            const Point mx = sv.maxScrollOffset();
            const float ratio = (mx.x > 0.0f) ? (sv.scrollOffset().x / mx.x) : 0.0f;
            const float thumbX = trackX + (trackW - thumbW) * ratio;
            ctx.renderer->drawRoundedRect(thumbX, trackY + 2.0f,
                                           thumbW, barT - 4.0f,
                                           tm.cornerRadius, p.border);
        }
    }
}

// ─── TabView ────────────────────────────────────────────────────────

static void paintTabView(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& tv = static_cast<TabView&>(w);
    const Rect& b = tv.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;

    const ThemePalette& p  = theme().palette;
    const ThemeMetrics& tm = theme().metrics;

    // Content area background — same as the parent panel. Painted
    // first so the active-tab content draws on top.
    const Rect content = tv.contentAreaRect();
    ctx.renderer->drawRect(content.x, content.y, content.w, content.h,
                            p.panelBg);

    // Strip background + bottom divider.
    const float stripH = tv.tabStripHeight();
    ctx.renderer->drawRect(b.x, b.y, b.w, stripH, p.background);
    ctx.renderer->drawRect(b.x, b.y + stripH - 1.0f, b.w, 1.0f, p.borderSubtle);

    // Bokontep-style rounded pill tabs.
    const int active = tv.activeTabIndex();
    const int hover  = tv.hoverIndex();
    const float fontSize = tm.fontSize;

    for (int i = 0; i < tv.tabCount(); ++i) {
        const auto& t = tv.tabs()[i];
        const Rect& sr = t.stripRect;
        if (sr.w <= 0.0f) continue;

        const bool isActive = (i == active);
        const bool isHover  = (i == hover) && !isActive;

        const float padX = 2.0f;
        const float padY = 3.0f;
        const float pw = std::max(4.0f, sr.w - padX * 2.0f);
        const float ph = std::max(4.0f, sr.h - padY * 2.0f);

        Color bg = p.panelBg;
        Color borderCol = p.borderSubtle;
        if (isActive) {
            bg = p.accentActive;
            borderCol = p.accent;
        } else if (isHover) {
            bg = p.controlHover;
            borderCol = p.border;
        }
        ctx.renderer->drawRoundedRectWithBorder(
            sr.x + padX, sr.y + padY, pw, ph, tm.cornerRadius,
            bg, borderCol, tm.borderWidth);

        // Label centered.
        if (ctx.textMetrics && !t.label.empty()) {
            const float lh = ctx.textMetrics->lineHeight(fontSize);
            const float tw = ctx.textMetrics->textWidth(t.label, fontSize);
            const float tx = sr.x + (sr.w - tw) * 0.5f;
            const float ty = sr.y + (sr.h - lh) * 0.5f - lh * 0.15f;
            const Color tc = isActive ? p.textPrimary : (isHover ? p.textPrimary : p.textSecondary);
            ctx.textMetrics->drawText(*ctx.renderer, t.label, tx, ty,
                                       fontSize, tc);
        }
    }
}

// ─── SplitView ──────────────────────────────────────────────────────

static void paintSplitView(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& sv = static_cast<SplitView&>(w);
    const Rect d = sv.dividerRect();
    if (d.w <= 0.0f || d.h <= 0.0f) return;

    const ThemePalette& p = theme().palette;

    // Divider fill — accent while dragging, hover tint on mouseover,
    // border color at rest. Caller override wins over theme defaults.
    Color fill = p.border;
    if (sv.isDragging())         fill = p.accent;
    else if (sv.isDividerHover()) fill = p.controlHover;
    if (sv.dividerColor())       fill = *sv.dividerColor();

    ctx.renderer->drawRect(d.x, d.y, d.w, d.h, fill);

    // Grip dots — 3 small circles along the cross-axis centre. Helps
    // users spot the divider as interactive without reading a
    // separate label.
    const bool horiz = (sv.orientation() == SplitOrientation::Horizontal);
    const float cx = d.x + d.w * 0.5f;
    const float cy = d.y + d.h * 0.5f;
    const float spacing = 6.0f;
    const float r       = 1.3f;
    const Color dotCol  = p.textSecondary;
    for (int i = -1; i <= 1; ++i) {
        if (horiz) {
            ctx.renderer->drawFilledCircle(cx, cy + i * spacing, r, dotCol, 8);
        } else {
            ctx.renderer->drawFilledCircle(cx + i * spacing, cy, r, dotCol, 8);
        }
    }
}

// ─── ContentGrid ────────────────────────────────────────────────────
// Paints just the two divider bars (+ intersection) on top of children.
// Children have already been rendered by ContentGrid::render() before
// Widget::render() calls this painter.

static void paintGeneratorPanel(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    const Rect& b = w.bounds();
    if (b.w <= 0.0f || b.h <= 0.0f) return;
    const ThemePalette& p = theme().palette;
    ctx.renderer->drawRect(b.x, b.y, b.w, b.h, p.panelBg);
    ctx.renderer->drawRect(b.x, b.y, b.w, 3.0f, p.accent);
    ctx.renderer->drawRectOutline(b.x, b.y, b.w, b.h, p.border, 1.0f);
}

static void paintContentGrid(Widget& w, UIContext& ctx) {
    if (!ctx.renderer) return;
    auto& cg = static_cast<ContentGrid&>(w);
    const auto& d  = cg.paintData();
    const auto& p  = theme().palette;
    auto& r = *ctx.renderer;

    auto divColor = [&](bool dragging, bool hovered) -> Color {
        if (dragging) return p.accent;
        if (hovered)  return Color(p.accent.r, p.accent.g, p.accent.b, 150);
        return p.borderSubtle;
    };

    // 1. Horizontal divider (when Mixer row is expanded)
    if (!d.mixerCollapsed) {
        const Color hCol = divColor(d.dragH, d.hoverH);
        r.drawRect(d.bx, d.hDivY, d.bw, d.divSize, hCol);
        if (d.hoverH || d.dragH) {
            const float gripW = 36.0f;
            r.drawRoundedRectAA(d.bx + (d.bw - gripW) * 0.5f, d.hDivY + 0.5f,
                                gripW, d.divSize - 1.0f, 1.5f, p.accent);
        }
    }

    // 2. Top-row vertical divider (when Browser is expanded)
    if (!d.browserCollapsed && d.topH > 0.0f) {
        const Color vCol = divColor(d.dragVTop, d.hoverVTop);
        r.drawRect(d.vTopDivX, d.by, d.divSize, d.topH, vCol);
        if (d.hoverVTop || d.dragVTop) {
            const float gripH = 36.0f;
            r.drawRoundedRectAA(d.vTopDivX + 0.5f, d.by + (d.topH - gripH) * 0.5f,
                                d.divSize - 1.0f, gripH, 1.5f, p.accent);
        }
    }

    // 3. Bottom-row vertical divider (when Mixer row is expanded)
    if (!d.mixerCollapsed) {
        const float botY = d.hDivY + d.divSize;
        const float botH = std::max(0.0f, (d.by + d.bh) - botY);
        if (botH > 0.0f) {
            const Color vCol = divColor(d.dragVBot, d.hoverVBot);
            r.drawRect(d.vBotDivX, botY, d.divSize, botH, vCol);
            if (d.hoverVBot || d.dragVBot) {
                const float gripH = std::min(32.0f, botH * 0.5f);
                r.drawRoundedRectAA(d.vBotDivX + 0.5f, botY + (botH - gripH) * 0.5f,
                                    d.divSize - 1.0f, gripH, 1.5f, p.accent);
            }
        }
    }

    // 4. Collapsed Browser restore strip (right edge of top row)
    if (d.browserCollapsed && d.browserRestoreRect.w > 0.0f && d.browserRestoreRect.h > 0.0f) {
        const Rect& rr = d.browserRestoreRect;
        const Color bg = d.hoverBrowserRestore ? p.controlHover : p.controlBg;
        const Color fg = d.hoverBrowserRestore ? p.accent : p.textSecondary;
        r.drawRect(rr.x, rr.y, rr.w, rr.h, bg);
        r.drawRect(rr.x, rr.y, 1.0f, rr.h, p.borderSubtle);
        if (ctx.textMetrics) {
            const float fs = theme().metrics.fontSizeSmall;
            const float tw = ctx.textMetrics->textWidth("<", fs);
            const float lh = ctx.textMetrics->lineHeight(fs);
            ctx.textMetrics->drawText(r, "<",
                rr.x + (rr.w - tw) * 0.5f,
                rr.y + (rr.h - lh) * 0.5f - lh * 0.14f, fs, fg);
        }
    }

    // 5. Collapsed Mixer restore bar (bottom edge)
    if (d.mixerCollapsed && d.mixerRestoreRect.w > 0.0f && d.mixerRestoreRect.h > 0.0f) {
        const Rect& rr = d.mixerRestoreRect;
        const Color bg = d.hoverMixerRestore ? p.controlHover : p.controlBg;
        const Color fg = d.hoverMixerRestore ? p.accent : p.textSecondary;
        r.drawRect(rr.x, rr.y, rr.w, rr.h, bg);
        r.drawRect(rr.x, rr.y, rr.w, 1.0f, p.borderSubtle);
        if (ctx.textMetrics) {
            const float fs = theme().metrics.fontSizeSmall * 0.9f;
            const char* lbl = "^ Mixer";
            const float tw = ctx.textMetrics->textWidth(lbl, fs);
            const float lh = ctx.textMetrics->lineHeight(fs);
            ctx.textMetrics->drawText(r, lbl,
                rr.x + (rr.w - tw) * 0.5f,
                rr.y + (rr.h - lh) * 0.5f - lh * 0.14f, fs, fg);
        }
    }
}

// ─── Registration ──────────────────────────────────────────────────

void registerAllFw2Painters() {
    registerPainter(typeid(Label),      &paintLabel);
    registerPainter(typeid(FwButton),   &paintButton);
    registerPainter(typeid(FwFader),    &paintFader);
    registerPainter(typeid(FwDropDown), &paintDropDownButton);
    registerPainter(typeid(FwToggle),   &paintToggle);
    registerPainter(typeid(FwCheckbox), &paintCheckbox);
    registerPainter(typeid(FwKnob),     &paintKnob);
    registerPainter(typeid(FwStepSelector), &paintStepSelector);
    registerPainter(typeid(FwPan),      &paintPan);
    registerPainter(typeid(FwCrossfader), &paintCrossfader);
    registerPainter(typeid(FwScrollBar), &paintScrollBar);
    registerPainter(typeid(FwMeter),    &paintMeter);
    registerPainter(typeid(FwNumberInput), &paintNumberInput);
    registerPainter(typeid(FwTextInput), &paintTextInput);
    registerPainter(typeid(FwMenuBar),  &paintMenuBar);
    registerPainter(typeid(FwProgressBar), &paintProgressBar);
    registerPainter(typeid(FwRadioButton), &paintRadioButton);
    registerPainter(typeid(ScrollView),    &paintScrollView);
    registerPainter(typeid(TabView),       &paintTabView);
    registerPainter(typeid(SplitView),     &paintSplitView);
    registerPainter(typeid(ContentGrid),   &paintContentGrid);
    registerPainter(typeid(GeneratorPanel), &paintGeneratorPanel);
    // FwRadioGroup has no painter — it overrides render() to paint
    // its buttons directly. Stack is pure layout, also painter-less.
    // DropDown's popup is NOT a registered widget painter — it's a
    // static hook on the class because the popup is an OverlayEntry
    // closure, not a Widget subtree.
    FwDropDown::setPopupPainter(&paintDropDownPopup);
    // TooltipManager uses the same pattern — the overlay entry's paint
    // closure dispatches through this function pointer.
    TooltipManager::setPainter(&paintTooltip);
    // ContextMenuManager: same pattern — one function paints all open
    // levels (root + submenus).
    ContextMenuManager::setPainter(&paintContextMenuLevels);
    // DialogManager: paints the modal body (scrim is already drawn by
    // App via paintModalScrim when hasModalActive()).
    DialogManager::setPainter(&paintDialog);
    // DragManager: paints the cursor-following ghost while a drag
    // is active (audio clip → instrument, etc.).
    DragManager::setPainter(&paintDragGhost);
    // FlexBox has no paint — it's a pure layout container; its
    // children paint themselves via Widget::render recursion.
}

// ─── Modal scrim ────────────────────────────────────────────────────

void paintModalScrim(UIContext& ctx, Rect viewport) {
    if (!ctx.renderer) return;
    ctx.renderer->drawRect(viewport.x, viewport.y, viewport.w, viewport.h,
                            theme().palette.scrim);
}

} // namespace fw2
} // namespace ui
} // namespace yawn
