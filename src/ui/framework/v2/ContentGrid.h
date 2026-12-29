#pragma once
// fw2::ContentGrid — Decoupled, collapsible 2-row dock layout.
//
// Layout:
//   ┌───────────────────────────┬───────────────┐
//   │  topLeft (Session / Arr)  │ topRight      │  ← Independent vertical divider (vTopRatio)
//   │                           │ (Browser)     │    + collapsible Browser dock
//   ╞═══════════════════════════╧═══════════════╡  ← Full-width horizontal divider (hRatio)
//   │  bottomLeft (Mixer)             │ botRight│    + collapsible Mixer dock
//   │                                 │ (Ret/M) │  ← Independent vertical divider (vBotRatio)
//   └─────────────────────────────────┴─────────┘
//
// Improvements over the legacy coupled 2×2 crosshair:
//   • Browser width and Return/Master width resize independently.
//   • Browser and Mixer rows can each collapse to a slim clickable restore strip,
//     giving the remaining panels the full space.
//   • Proper captureMouse()/releaseMouse() on divider drags + focus-loss guard.
//   • Simultaneous 4-way corner drag when vertical & horizontal dividers meet.
//   • Double-click any divider to reset it to its default ratio.

#include "Widget.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>

namespace yawn {
namespace ui {
namespace fw2 {

class ContentGrid : public Widget {
public:
    static constexpr float kDefaultHRatio    = 0.62f;
    static constexpr float kDefaultVTopRatio = 0.74f;
    static constexpr float kDefaultVBotRatio = 0.78f;

    ContentGrid() {
        setName("ContentGrid");
        setAutoCaptureOnUnhandledPress(false);
    }

    void setChildren(Widget* topLeft, Widget* topRight,
                     Widget* bottomLeft, Widget* bottomRight) {
        m_tl = topLeft;
        m_tr = topRight;
        m_bl = bottomLeft;
        m_br = bottomRight;
    }

    void setTopLeft(Widget* w) { m_tl = w; invalidate(); }

    void setDividerRatios(float hRatio, float vRatio) {
        setDividerRatios(hRatio, vRatio, vRatio);
    }

    void setDividerRatios(float hRatio, float vTopRatio, float vBotRatio) {
        m_hRatio    = std::clamp(hRatio,    0.1f, 0.9f);
        m_vTopRatio = std::clamp(vTopRatio, 0.1f, 0.9f);
        m_vBotRatio = std::clamp(vBotRatio, 0.1f, 0.9f);
        invalidate();
    }

    float hDividerRatio()    const { return m_hRatio; }
    float vDividerRatio()    const { return m_vTopRatio; }
    float vTopDividerRatio() const { return m_vTopRatio; }
    float vBotDividerRatio() const { return m_vBotRatio; }

    // ─── Collapsible docks ──────────────────────────────────────────────
    void setBrowserCollapsed(bool collapsed) {
        if (m_browserCollapsed == collapsed) return;
        m_browserCollapsed = collapsed;
        if (m_tr) m_tr->setVisible(!collapsed);
        invalidate();
        if (m_bounds.w > 0 && m_bounds.h > 0) reflowChildren();
        if (m_onLayoutChanged) m_onLayoutChanged();
    }
    bool isBrowserCollapsed() const { return m_browserCollapsed; }

    void setMixerCollapsed(bool collapsed) {
        if (m_mixerCollapsed == collapsed) return;
        m_mixerCollapsed = collapsed;
        if (m_bl) m_bl->setVisible(!collapsed);
        if (m_br) m_br->setVisible(!collapsed);
        invalidate();
        if (m_bounds.w > 0 && m_bounds.h > 0) reflowChildren();
        if (m_onLayoutChanged) m_onLayoutChanged();
    }
    bool isMixerCollapsed() const { return m_mixerCollapsed; }

    void setOnLayoutChanged(std::function<void()> cb) {
        m_onLayoutChanged = std::move(cb);
    }

    // ─── Cursor hints (queried by App for SDL cursor shape) ─────────────
    bool wantsHorizontalResize() const {
        return m_hoverVTop || m_hoverVBot || m_dragVTop || m_dragVBot;
    }
    bool wantsVerticalResize() const {
        return m_hoverH || m_dragH;
    }
    bool isDraggingDivider() const {
        return m_dragH || m_dragVTop || m_dragVBot;
    }

    // Test & inspection helpers
    Rect browserRestoreRect() const { return m_browserRestoreRect; }
    Rect mixerRestoreRect()   const { return m_mixerRestoreRect; }
    float vTopDivX()          const { return m_vTopDivX; }
    float vBotDivX()          const { return m_vBotDivX; }
    float hDivY()             const { return m_hDivY; }

    // ─── Measure / Layout ───────────────────────────────────────────────

    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({c.maxW, c.maxH});
    }

    void onLayout(Rect bounds, UIContext& ctx) override {
        // Preserve secondary panes' pixel sizes when overall container size changes
        // (e.g. window resize or bottom DetailPanel / PianoRoll open/close).
        if (m_lastH > kDividerSize && bounds.h > kDividerSize &&
            bounds.h != m_lastH && !m_mixerCollapsed) {
            const float botPx = m_lastH - m_hRatio * m_lastH - kDividerSize;
            m_hRatio = std::clamp(
                (bounds.h - kDividerSize - botPx) / bounds.h, 0.05f, 0.95f);
        }
        if (m_lastW > kDividerSize && bounds.w > kDividerSize &&
            bounds.w != m_lastW) {
            if (!m_browserCollapsed) {
                const float rightTopPx = m_lastW - m_vTopRatio * m_lastW - kDividerSize;
                m_vTopRatio = std::clamp(
                    (bounds.w - kDividerSize - rightTopPx) / bounds.w, 0.05f, 0.95f);
            }
            if (!m_mixerCollapsed) {
                const float rightBotPx = m_lastW - m_vBotRatio * m_lastW - kDividerSize;
                m_vBotRatio = std::clamp(
                    (bounds.w - kDividerSize - rightBotPx) / bounds.w, 0.05f, 0.95f);
            }
        }
        m_lastW = bounds.w;
        m_lastH = bounds.h;
        m_bounds = bounds;

        layoutChildren(ctx, /*invalidateChildren*/false);
    }

    // ─── Render ─────────────────────────────────────────────────────────

    void render(UIContext& ctx) override {
        if (m_tl && m_tl->isVisible()) m_tl->render(ctx);
        if (!m_browserCollapsed && m_tr && m_tr->isVisible()) m_tr->render(ctx);
        if (!m_mixerCollapsed) {
            if (m_bl && m_bl->isVisible()) m_bl->render(ctx);
            if (m_br && m_br->isVisible()) m_br->render(ctx);
        }

        // Registered painter draws dividers & collapsed restore strips on top.
        Widget::render(ctx);
    }

    // ─── Mouse events ───────────────────────────────────────────────────

    bool onMouseDown(MouseEvent& e) override {
        const float mx = e.x, my = e.y;

        // 1. Collapsed dock restore strips
        if (m_browserCollapsed && m_browserRestoreRect.contains(mx, my)) {
            setBrowserCollapsed(false);
            return true;
        }
        if (m_mixerCollapsed && m_mixerRestoreRect.contains(mx, my)) {
            setMixerCollapsed(false);
            return true;
        }

        // 2. Divider hit-testing
        const bool onH = !m_mixerCollapsed
            && std::fabs(my - (m_hDivY + kDividerSize * 0.5f)) < kHitZone
            && mx >= m_bounds.x && mx < m_bounds.x + m_bounds.w;

        const float topEndY = m_mixerCollapsed
            ? (m_bounds.y + m_bounds.h - kCollapsedStrip)
            : m_hDivY;
        const bool onVTop = !m_browserCollapsed
            && std::fabs(mx - (m_vTopDivX + kDividerSize * 0.5f)) < kHitZone
            && my >= m_bounds.y && my < topEndY + kHitZone;

        const bool onVBot = !m_mixerCollapsed
            && std::fabs(mx - (m_vBotDivX + kDividerSize * 0.5f)) < kHitZone
            && my >= m_hDivY - kHitZone && my < m_bounds.y + m_bounds.h;

        if (onH || onVTop || onVBot) {
            // Double-click resets the clicked divider(s) to default ratios.
            if (e.clickCount >= 2) {
                if (onH)    m_hRatio    = kDefaultHRatio;
                if (onVTop) m_vTopRatio = kDefaultVTopRatio;
                if (onVBot) m_vBotRatio = kDefaultVBotRatio;
                reflowChildren();
                if (m_onLayoutChanged) m_onLayoutChanged();
                return true;
            }

            m_dragH    = onH;
            m_dragVTop = onVTop;
            m_dragVBot = onVBot && !onVTop; // avoid grabbing both unless genuinely distinct
            if (onH && onVTop && onVBot && std::fabs(m_vTopDivX - m_vBotDivX) < kHitZone) {
                m_dragVTop = true;
                m_dragVBot = true;
            }
            m_dragStartMX        = mx;
            m_dragStartMY        = my;
            m_dragStartHRatio    = m_hRatio;
            m_dragStartVTopRatio = m_vTopRatio;
            m_dragStartVBotRatio = m_vBotRatio;
            captureMouse();
            return true;
        }

        // 3. Forward click to visible child quadrant
        if (m_tl && m_tl->isVisible() && m_tl->bounds().contains(mx, my))
            return m_tl->dispatchMouseDown(e);
        if (!m_browserCollapsed && m_tr && m_tr->isVisible() && m_tr->bounds().contains(mx, my))
            return m_tr->dispatchMouseDown(e);
        if (!m_mixerCollapsed) {
            if (m_bl && m_bl->isVisible() && m_bl->bounds().contains(mx, my))
                return m_bl->dispatchMouseDown(e);
            if (m_br && m_br->isVisible() && m_br->bounds().contains(mx, my))
                return m_br->dispatchMouseDown(e);
        }
        return false;
    }

    bool onMouseMove(MouseMoveEvent& e) override {
        const float mx = e.x, my = e.y;

        if (m_dragH || m_dragVTop || m_dragVBot) {
            // Focus-loss / external capture release guard
            if (!hasMouseCapture()) {
                m_dragH = m_dragVTop = m_dragVBot = false;
                return false;
            }
            bool changed = false;
            if (m_dragH && m_bounds.h > kDividerSize) {
                const float delta = my - m_dragStartMY;
                const float newRatio = m_dragStartHRatio + delta / m_bounds.h;
                m_hRatio = std::clamp(newRatio,
                                      kMinTop / m_bounds.h,
                                      1.0f - (kMinBottom + kDividerSize) / m_bounds.h);
                changed = true;
            }
            if (m_dragVTop && m_bounds.w > kDividerSize) {
                const float delta = mx - m_dragStartMX;
                const float newRatio = m_dragStartVTopRatio + delta / m_bounds.w;
                m_vTopRatio = std::clamp(newRatio,
                                         kMinLeft / m_bounds.w,
                                         1.0f - (kMinRight + kDividerSize) / m_bounds.w);
                changed = true;
            }
            if (m_dragVBot && m_bounds.w > kDividerSize) {
                const float delta = mx - m_dragStartMX;
                const float newRatio = m_dragStartVBotRatio + delta / m_bounds.w;
                m_vBotRatio = std::clamp(newRatio,
                                         kMinLeft / m_bounds.w,
                                         1.0f - (kMinRight + kDividerSize) / m_bounds.w);
                changed = true;
            }
            if (changed) reflowChildren();
            return true;
        }

        // Forward to any descendant holding mouse capture (faders, knobs, scrollbars)
        if (Widget* cap = capturedWidget(); cap && cap != this) {
            const Rect& cb = cap->bounds();
            const bool inside = cb.x >= m_bounds.x
                             && cb.x + cb.w <= m_bounds.x + m_bounds.w
                             && cb.y >= m_bounds.y
                             && cb.y + cb.h <= m_bounds.y + m_bounds.h;
            if (inside) {
                MouseMoveEvent ce = e;
                ce.lx = e.x - cb.x;
                ce.ly = e.y - cb.y;
                cap->dispatchMouseMove(ce);
                return true;
            }
        }

        // Hover state for dividers & restore strips
        m_hoverBrowserRestore = m_browserCollapsed && m_browserRestoreRect.contains(mx, my);
        m_hoverMixerRestore   = m_mixerCollapsed   && m_mixerRestoreRect.contains(mx, my);

        m_hoverH = !m_mixerCollapsed
            && std::fabs(my - (m_hDivY + kDividerSize * 0.5f)) < kHitZone
            && mx >= m_bounds.x && mx < m_bounds.x + m_bounds.w;

        const float topEndY = m_mixerCollapsed
            ? (m_bounds.y + m_bounds.h - kCollapsedStrip)
            : m_hDivY;
        m_hoverVTop = !m_browserCollapsed
            && std::fabs(mx - (m_vTopDivX + kDividerSize * 0.5f)) < kHitZone
            && my >= m_bounds.y && my < topEndY + kHitZone;

        m_hoverVBot = !m_mixerCollapsed
            && std::fabs(mx - (m_vBotDivX + kDividerSize * 0.5f)) < kHitZone
            && my >= m_hDivY - kHitZone && my < m_bounds.y + m_bounds.h;

        return m_hoverH || m_hoverVTop || m_hoverVBot ||
               m_hoverBrowserRestore || m_hoverMixerRestore;
    }

    bool onMouseUp(MouseEvent& e) override {
        const bool wasDragging = m_dragH || m_dragVTop || m_dragVBot;
        if (wasDragging) {
            m_dragH = m_dragVTop = m_dragVBot = false;
            releaseMouse();
            if (m_onLayoutChanged) m_onLayoutChanged();
            return true;
        }
        if (Widget* cap = capturedWidget(); cap && cap != this) {
            const Rect& cb = cap->bounds();
            const bool inside = cb.x >= m_bounds.x
                             && cb.x + cb.w <= m_bounds.x + m_bounds.w
                             && cb.y >= m_bounds.y
                             && cb.y + cb.h <= m_bounds.y + m_bounds.h;
            if (inside) {
                MouseEvent ce = e;
                ce.lx = e.x - cb.x;
                ce.ly = e.y - cb.y;
                cap->dispatchMouseUp(ce);
                return true;
            }
        }
        return false;
    }

    bool onScroll(ScrollEvent& e) override {
        const float mx = e.x, my = e.y;
        if (m_tl && m_tl->isVisible() && m_tl->bounds().contains(mx, my))
            return m_tl->dispatchScroll(e);
        if (!m_browserCollapsed && m_tr && m_tr->isVisible() && m_tr->bounds().contains(mx, my))
            return m_tr->dispatchScroll(e);
        if (!m_mixerCollapsed) {
            if (m_bl && m_bl->isVisible() && m_bl->bounds().contains(mx, my))
                return m_bl->dispatchScroll(e);
            if (m_br && m_br->isVisible() && m_br->bounds().contains(mx, my))
                return m_br->dispatchScroll(e);
        }
        return false;
    }

    // ─── Painter data (read by Fw2Painters.cpp) ─────────────────────────

    struct PaintData {
        float vTopDivX = 0, vBotDivX = 0, hDivY = 0;
        float bx = 0, by = 0, bw = 0, bh = 0;
        float topH = 0;
        bool  hoverH = false, hoverVTop = false, hoverVBot = false;
        bool  dragH  = false, dragVTop  = false, dragVBot  = false;
        bool  browserCollapsed = false;
        bool  mixerCollapsed   = false;
        bool  hoverBrowserRestore = false;
        bool  hoverMixerRestore   = false;
        Rect  browserRestoreRect{};
        Rect  mixerRestoreRect{};
        float divSize = 4.0f;
    };

    PaintData paintData() const {
        const float topH = m_mixerCollapsed
            ? std::max(0.0f, m_bounds.h - kCollapsedStrip)
            : std::max(0.0f, m_hDivY - m_bounds.y);
        return {m_vTopDivX, m_vBotDivX, m_hDivY,
                m_bounds.x, m_bounds.y, m_bounds.w, m_bounds.h,
                topH,
                m_hoverH, m_hoverVTop, m_hoverVBot,
                m_dragH, m_dragVTop, m_dragVBot,
                m_browserCollapsed, m_mixerCollapsed,
                m_hoverBrowserRestore, m_hoverMixerRestore,
                m_browserRestoreRect, m_mixerRestoreRect,
                kDividerSize};
    }

private:
    Widget* m_tl = nullptr;
    Widget* m_tr = nullptr;
    Widget* m_bl = nullptr;
    Widget* m_br = nullptr;

    float m_hRatio    = kDefaultHRatio;
    float m_vTopRatio = kDefaultVTopRatio;
    float m_vBotRatio = kDefaultVBotRatio;

    bool m_browserCollapsed = false;
    bool m_mixerCollapsed   = false;

    float m_vTopDivX = 0;
    float m_vBotDivX = 0;
    float m_hDivY    = 0;

    Rect m_browserRestoreRect{};
    Rect m_mixerRestoreRect{};

    float m_lastW = 0;
    float m_lastH = 0;

    bool  m_dragH = false, m_dragVTop = false, m_dragVBot = false;
    float m_dragStartMX = 0, m_dragStartMY = 0;
    float m_dragStartHRatio = 0, m_dragStartVTopRatio = 0, m_dragStartVBotRatio = 0;

    bool m_hoverH = false, m_hoverVTop = false, m_hoverVBot = false;
    bool m_hoverBrowserRestore = false, m_hoverMixerRestore = false;

    std::function<void()> m_onLayoutChanged;

    static constexpr float kDividerSize    = 4.0f;
    static constexpr float kHitZone        = 6.0f;
    static constexpr float kCollapsedStrip = 16.0f;
    static constexpr float kMinLeft        = 200.0f;
    static constexpr float kMinRight       = 150.0f;
    static constexpr float kMinTop         = 100.0f;
    static constexpr float kMinBottom      = 80.0f;

    static float computeVerticalSplit(float w, float ratio) {
        float leftW = std::max(kMinLeft, ratio * w);
        float rightW = w - leftW - kDividerSize;
        if (rightW < kMinRight) {
            rightW = kMinRight;
            leftW  = std::max(0.0f, w - rightW - kDividerSize);
        }
        return leftW;
    }

    void recomputeDividers() {
        const float x = m_bounds.x, y = m_bounds.y;
        const float w = m_bounds.w, h = m_bounds.h;

        float topH = h;
        if (m_mixerCollapsed) {
            topH = std::max(0.0f, h - kCollapsedStrip);
            m_hDivY = y + topH;
            m_mixerRestoreRect = {x, y + topH, w, std::min(kCollapsedStrip, h)};
        } else {
            topH = std::max(kMinTop, m_hRatio * h);
            float botH = h - topH - kDividerSize;
            if (botH < kMinBottom) {
                botH = kMinBottom;
                topH = std::max(0.0f, h - botH - kDividerSize);
            }
            m_hDivY = y + topH;
            m_mixerRestoreRect = {};
        }

        if (m_browserCollapsed) {
            const float stripW = std::min(kCollapsedStrip, w);
            m_vTopDivX = x + std::max(0.0f, w - stripW);
            m_browserRestoreRect = {m_vTopDivX, y, stripW, topH};
        } else {
            m_vTopDivX = x + computeVerticalSplit(w, m_vTopRatio);
            m_browserRestoreRect = {};
        }

        m_vBotDivX = x + computeVerticalSplit(w, m_vBotRatio);
    }

    void layoutChildren(UIContext& ctx, bool invalidateChildren) {
        recomputeDividers();

        const float x = m_bounds.x, y = m_bounds.y;
        const float w = m_bounds.w, h = m_bounds.h;
        const float topH = m_mixerCollapsed
            ? std::max(0.0f, h - kCollapsedStrip)
            : std::max(0.0f, m_hDivY - y);

        auto place = [&](Widget* child, float wx, float wy, float ww, float wh) {
            if (!child) return;
            if (invalidateChildren) child->invalidate();
            child->measure(Constraints::tight(ww, wh), ctx);
            child->layout(Rect{wx, wy, ww, wh}, ctx);
        };

        if (m_browserCollapsed) {
            const float leftW = std::max(0.0f, m_vTopDivX - x);
            place(m_tl, x, y, leftW, topH);
            if (m_tr) m_tr->setVisible(false);
        } else {
            const float leftTopW  = std::max(0.0f, m_vTopDivX - x);
            const float rightTopX = m_vTopDivX + kDividerSize;
            const float rightTopW = std::max(0.0f, (x + w) - rightTopX);
            place(m_tl, x, y, leftTopW, topH);
            if (m_tr) {
                m_tr->setVisible(true);
                place(m_tr, rightTopX, y, rightTopW, topH);
            }
        }

        if (m_mixerCollapsed) {
            if (m_bl) m_bl->setVisible(false);
            if (m_br) m_br->setVisible(false);
        } else {
            const float botY      = m_hDivY + kDividerSize;
            const float botH      = std::max(0.0f, (y + h) - botY);
            const float leftBotW  = std::max(0.0f, m_vBotDivX - x);
            const float rightBotX = m_vBotDivX + kDividerSize;
            const float rightBotW = std::max(0.0f, (x + w) - rightBotX);
            if (m_bl) {
                m_bl->setVisible(true);
                place(m_bl, x, botY, leftBotW, botH);
            }
            if (m_br) {
                m_br->setVisible(true);
                place(m_br, rightBotX, botY, rightBotW, botH);
            }
        }
    }

    void reflowChildren() {
        layoutChildren(UIContext::global(), /*invalidateChildren*/true);
    }
};

} // namespace fw2
} // namespace ui
} // namespace yawn
