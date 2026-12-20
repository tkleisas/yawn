#include "Widget.h"
#include "Painter.h"
#include "Tooltip.h"
#include "util/Logger.h"

#include <algorithm>
#include <cassert>
#include <set>
#include <typeinfo>

namespace yawn {
namespace ui {
namespace fw2 {

namespace {
// Single global capture slot — matches v1's model.
Widget* g_captured = nullptr;
} // anon

Widget::~Widget() {
    // Remove any registered tooltip first so the tooltip manager drops
    // the dangling pointer before we detach from the tree. No-op if the
    // widget never had a tooltip attached.
    TooltipManager::instance().detach(this);

    if (g_captured == this) g_captured = nullptr;
    // Orphan children — the framework is not RAII-owning them.
    for (auto* c : m_children) {
        if (c && c->m_parent == this) c->m_parent = nullptr;
    }
    if (m_parent) {
        auto& siblings = m_parent->m_children;
        siblings.erase(std::remove(siblings.begin(), siblings.end(), this),
                        siblings.end());
        m_parent = nullptr;
    }
}

// ─── Tree ────────────────────────────────────────────────────────────

void Widget::addChild(Widget* child) {
    if (!child || child == this) return;
    if (child->m_parent) child->m_parent->removeChild(child);
    m_children.push_back(child);
    child->m_parent = this;
    invalidate();
}

void Widget::removeChild(Widget* child) {
    if (!child) return;
    auto it = std::find(m_children.begin(), m_children.end(), child);
    if (it != m_children.end()) {
        (*it)->m_parent = nullptr;
        m_children.erase(it);
        invalidate();
    }
}

void Widget::removeAllChildren() {
    if (m_children.empty()) return;
    for (auto* c : m_children) c->m_parent = nullptr;
    m_children.clear();
    invalidate();
}

// ─── Geometry ────────────────────────────────────────────────────────

Rect Widget::globalBounds() const {
    Rect gb = m_bounds;
    for (Widget* p = m_parent; p; p = p->m_parent) {
        gb.x += p->m_bounds.x;
        gb.y += p->m_bounds.y;
    }
    return gb;
}

Point Widget::toLocal(float sx, float sy) const {
    Rect gb = globalBounds();
    return {sx - gb.x, sy - gb.y};
}

Point Widget::toGlobal(float lx, float ly) const {
    Rect gb = globalBounds();
    return {gb.x + lx, gb.y + ly};
}

bool Widget::hitTestGlobal(float sx, float sy) const {
    return globalBounds().contains(sx, sy);
}

// ─── Cache & invalidation ────────────────────────────────────────────

Size Widget::measure(Constraints c, UIContext& ctx) {
    const int epoch = ctx.epoch();
    if (m_measure.globalEpoch == epoch
     && m_measure.lastLocalSeen == m_measure.localVersion
     && m_measure.lastConstraints == c) {
        return m_measure.lastResult;
    }
    Size s = onMeasure(c, ctx);
    ++m_measureCallCount;
    m_measure.lastConstraints = c;
    m_measure.lastResult      = s;
    m_measure.globalEpoch     = epoch;
    m_measure.lastLocalSeen   = m_measure.localVersion;
    return s;
}

void Widget::layout(Rect bounds, UIContext& ctx) {
    if (m_layout.globalEpoch == ctx.epoch()
     && m_layout.lastBounds == bounds
     && m_layout.measureVersion == m_measure.localVersion) {
        // Bounds are stored from last time; nothing to recompute.
        return;
    }
    m_bounds = bounds;
    onLayout(bounds, ctx);
    m_layout.lastBounds      = bounds;
    m_layout.globalEpoch     = ctx.epoch();
    m_layout.measureVersion  = m_measure.localVersion;
}

void Widget::onLayout(Rect bounds, UIContext& ctx) {
    // Default: children share the same bounds (useful for Stack-like
    // subclasses but otherwise a sane fallback).
    (void)bounds; (void)ctx;
    // Subclasses override to position children.
}

bool Widget::measureCacheValid(const Constraints& c, int epoch) const {
    return m_measure.globalEpoch == epoch
        && m_measure.lastLocalSeen == m_measure.localVersion
        && m_measure.lastConstraints == c;
}

void Widget::invalidate() {
    ++m_measure.localVersion;
    m_layout.measureVersion = -1;   // force re-layout on next call

    // Bubble up until first relayout boundary.
    for (Widget* p = m_parent; p; p = p->m_parent) {
        if (p->isRelayoutBoundary()) break;
        ++p->m_measure.localVersion;
        p->m_layout.measureVersion = -1;
    }
}

// ─── Boundaries ──────────────────────────────────────────────────────

bool Widget::isRelayoutBoundary() const {
    if (m_explicitBoundary.isSet) return m_explicitBoundary.value;
    // Auto-detect: fixed-size widgets (flexWeight=0) are boundaries.
    // A flexWeight=0 widget's size doesn't stretch to fill parent,
    // so its own invalidation doesn't need to tell the parent.
    // Note: this is a heuristic. Widgets whose measured size still
    // depends on their children (FlexBox with flex=0, for instance)
    // should explicitly setRelayoutBoundary(false).
    return m_sizePolicy.flexWeight == 0.0f;
}

void Widget::setRelayoutBoundary(bool b) { m_explicitBoundary.set(b); }

// ─── State setters ───────────────────────────────────────────────────

void Widget::setVisible(bool v) {
    if (m_visible != v) {
        if (!v && (m_gesture.pressed || hasMouseCapture())) {
            cancelGesture();
        }
        m_visible = v;
        invalidate();
    }
}

void Widget::setEnabled(bool v) {
    if (m_enabled != v) {
        if (!v && (m_gesture.pressed || hasMouseCapture())) {
            cancelGesture();
        }
        m_enabled = v;
        // Enabled state affects paint only; not layout.
        // No measure invalidation needed.
    }
}

void Widget::setSizePolicy(SizePolicy sp) {
    if (!(sp.flexWeight == m_sizePolicy.flexWeight
       && sp.minSize    == m_sizePolicy.minSize
       && sp.maxSize    == m_sizePolicy.maxSize)) {
        m_sizePolicy = sp;
        invalidate();
    }
}

void Widget::setPadding(Insets p) {
    if (p != m_padding) {
        m_padding = p;
        invalidate();
    }
}

// ─── Mouse capture ───────────────────────────────────────────────────

namespace {
// Walk parent pointers from `descendant` looking for `ancestor`.
// True if `ancestor` is anywhere on `descendant`'s parent chain.
bool isAncestor(const Widget* ancestor, const Widget* descendant) {
    if (!ancestor || !descendant) return false;
    for (const Widget* p = descendant->parent(); p; p = p->parent())
        if (p == ancestor) return true;
    return false;
}
} // anon

void Widget::captureMouse() {
    // ── Ancestor-stomps-descendant guard ──
    //
    // Diagnose the recurring "dial doesn't turn" trap: a self-dispatch
    // container (DetailPanel, DeviceWidget, InstrumentRack…) calls
    // captureMouse() AFTER forwarding the mouseDown to a descendant
    // that has already auto-captured via its gesture state machine.
    // fw2 has a single global capture slot, so the ancestor's capture
    // overwrites the descendant's — the descendant's gesture SM still
    // thinks it's mid-drag (m_gesture.pressed == true), but subsequent
    // mouseMoves route to the ancestor instead of the descendant.
    // Symptom: knob/fader/scrollbar visually frozen during drag.
    //
    // The supported pattern for own-dispatch containers is:
    //   * setAutoCaptureOnUnhandledPress(false) in the constructor, AND
    //   * do NOT call captureMouse() after dispatching to a descendant
    //     — let the descendant's auto-capture stand
    //
    // Containers may still legitimately captureMouse() for THEIR OWN
    // drag (panel resize handle, drag-reorder grip) — those start with
    // no descendant capture in flight, so this guard stays quiet.
    if (g_captured && g_captured != this && isAncestor(this, g_captured)) {
        LOG_WARN("UI",
            "captureMouse stomp: %s overwrote descendant capture %s — "
            "see fw2::Widget capture gotcha. Container should opt out via "
            "setAutoCaptureOnUnhandledPress(false) and not call captureMouse "
            "after dispatching to a descendant.",
            typeid(*this).name(), typeid(*g_captured).name());
        assert(!"ancestor captureMouse stomped descendant capture — "
                "see fw2::Widget::captureMouse comment for the fix");
    }
    g_captured = this;
}
void Widget::releaseMouse()      { if (g_captured == this) g_captured = nullptr; }
bool Widget::hasMouseCapture() const { return g_captured == this; }
Widget* Widget::capturedWidget()     { return g_captured; }

void Widget::cancelGesture() {
    if (m_gesture.pressed && m_gesture.dragging) {
        DragEvent de;
        de.startLocal    = m_gesture.pressLocal;
        de.startScreen   = m_gesture.pressScreen;
        de.currentLocal  = toLocal(m_gesture.lastMoveScreen.x, m_gesture.lastMoveScreen.y);
        de.currentScreen = m_gesture.lastMoveScreen;
        const float dpi  = UIContext::global().dpiScale();
        de.cumDx         = (m_gesture.lastMoveScreen.x - m_gesture.pressScreen.x) / dpi;
        de.cumDy         = (m_gesture.lastMoveScreen.y - m_gesture.pressScreen.y) / dpi;
        de.button        = m_gesture.pressButton;
        de.modifiers     = m_gesture.pressMods;
        m_gesture.pressed  = false;
        m_gesture.dragging = false;
        if (hasMouseCapture()) releaseMouse();
        onDragEnd(de);
        return;
    }
    m_gesture.pressed  = false;
    m_gesture.dragging = false;
    if (hasMouseCapture()) releaseMouse();
}

void Widget::releaseCapturedWidget() {
    Widget* cap = g_captured;
    if (!cap) return;
    if (cap->m_gesture.pressed) {
        cap->cancelGesture();
    } else {
        // Widget captured directly via captureMouse() without using the
        // base gesture SM (e.g. SplineEQDisplayPanel, SplitView): give
        // it a synthetic mouse-up at its last position so its local
        // drag state clears, then ensure capture is released.
        MouseEvent me{};
        me.x = cap->m_gesture.lastMoveScreen.x;
        me.y = cap->m_gesture.lastMoveScreen.y;
        me.lx = me.x - cap->m_bounds.x;
        me.ly = me.y - cap->m_bounds.y;
        me.button = MouseButton::Left;
        cap->dispatchMouseUp(me);
        if (g_captured == cap) g_captured = nullptr;
    }
}

// ─── Rendering ───────────────────────────────────────────────────────

void Widget::render(UIContext& ctx) {
    if (!m_visible) return;
    // Painter registry lookup — main exe registers per-type paint
    // functions at startup. If no painter is registered (e.g. in tests
    // or for pure-container widgets like FlexBox), fall back to the
    // virtual paint() which defaults to a no-op.
    if (PaintFn fn = findPainter(typeid(*this))) fn(*this, ctx);
    else paint(ctx);
    for (auto* child : m_children) {
        if (child) child->render(ctx);
    }
}

// ─── Find widget at ──────────────────────────────────────────────────

Widget* Widget::findWidgetAt(float sx, float sy) {
    if (!m_visible || !m_enabled) return nullptr;
    Point local = toLocal(sx, sy);
    if (!hitTest(local.x, local.y)) return nullptr;
    // Children (back-to-front = topmost first)
    for (int i = static_cast<int>(m_children.size()) - 1; i >= 0; --i) {
        Widget* hit = m_children[i]->findWidgetAt(sx, sy);
        if (hit) return hit;
    }
    return this;
}

// ─── Event dispatch with gesture state machine ───────────────────────

namespace {
bool shouldFireDoubleClick(const Widget::GestureState& gs,
                            const MouseEvent& release) {
    if (gs.lastClickEndMs == 0) return false;
    const uint64_t dt = release.timestampMs - gs.lastClickEndMs;
    if (dt > gesture::kDoubleClickWindowMs) return false;
    Point p{release.x, release.y};
    if (p.distanceTo(gs.lastClickScreen)
        > gesture::kDoubleClickPosToleranceLogical) return false;
    return true;
}

ClickEvent makeClickEvent(const MouseEvent& e, int count) {
    ClickEvent ce;
    ce.local  = {e.lx, e.ly};
    ce.screen = {e.x, e.y};
    ce.button = e.button;
    ce.modifiers = e.modifiers;
    ce.clickCount = count;
    ce.timestampMs = e.timestampMs;
    return ce;
}

DragEvent makeDragEventStart(const Widget::GestureState& gs,
                              const MouseMoveEvent& e, UIContext& ctx) {
    DragEvent de;
    de.startLocal   = gs.pressLocal;
    de.startScreen  = gs.pressScreen;
    de.currentLocal = {e.lx, e.ly};
    de.currentScreen = {e.x, e.y};
    de.dx = (e.x - gs.pressScreen.x) / ctx.dpiScale();
    de.dy = (e.y - gs.pressScreen.y) / ctx.dpiScale();
    de.cumDx = de.dx;
    de.cumDy = de.dy;
    de.button = gs.pressButton;
    de.modifiers = e.modifiers;
    de.timestampMs = e.timestampMs;
    return de;
}

DragEvent makeDragEventContinue(const Widget::GestureState& gs,
                                 const MouseMoveEvent& e, UIContext& ctx) {
    DragEvent de;
    de.startLocal   = gs.pressLocal;
    de.startScreen  = gs.pressScreen;
    de.currentLocal = {e.lx, e.ly};
    de.currentScreen = {e.x, e.y};
    de.dx = (e.x - gs.lastMoveScreen.x) / ctx.dpiScale();
    de.dy = (e.y - gs.lastMoveScreen.y) / ctx.dpiScale();
    de.cumDx = (e.x - gs.pressScreen.x) / ctx.dpiScale();
    de.cumDy = (e.y - gs.pressScreen.y) / ctx.dpiScale();
    de.button = gs.pressButton;
    de.modifiers = e.modifiers;
    de.timestampMs = e.timestampMs;
    return de;
}

DragEvent makeDragEventEnd(const Widget::GestureState& gs,
                            const MouseEvent& e, UIContext& ctx) {
    DragEvent de;
    de.startLocal   = gs.pressLocal;
    de.startScreen  = gs.pressScreen;
    de.currentLocal = {e.lx, e.ly};
    de.currentScreen = {e.x, e.y};
    de.dx = 0;
    de.dy = 0;
    de.cumDx = (e.x - gs.pressScreen.x) / ctx.dpiScale();
    de.cumDy = (e.y - gs.pressScreen.y) / ctx.dpiScale();
    de.button = gs.pressButton;
    de.modifiers = gs.pressMods;
    de.timestampMs = e.timestampMs;
    return de;
}
} // anon

bool Widget::dispatchMouseDown(MouseEvent& e) {
    if (!m_visible || !m_enabled) return false;

    // Raw callback first — gives subclasses a chance to handle the
    // low-level event before the gesture state machine kicks in.
    if (onMouseDown(e) || e.consumed) return true;

    // Opt-out path for container widgets that do their own hit-test
    // + dispatch. With m_autoCaptureOnPress=false, an unhandled
    // press on dead space stays unhandled — no auto-capture, no
    // gesture state machine. This is the supported way to avoid the
    // self-dispatch trap below without sprinkling cap != this guards
    // through every onMouseMove/onMouseUp override.
    if (!m_autoCaptureOnPress) return false;

    // Start gesture state machine.
    m_gesture.pressed    = true;
    m_gesture.dragging   = false;
    m_gesture.pressLocal = {e.lx, e.ly};
    m_gesture.pressScreen = {e.x, e.y};
    m_gesture.lastMoveScreen = m_gesture.pressScreen;
    m_gesture.pressTimeMs = e.timestampMs;
    m_gesture.pressButton = e.button;
    m_gesture.pressMods   = e.modifiers;

    // Capture so we receive follow-up moves + release regardless of
    // pointer position.
    //
    // GOTCHA — self-dispatch / stack overflow:
    // This unconditional capture means *any* widget whose onMouseDown
    // returns false (e.g. clicks landing on dead space inside a
    // container) ends up as Widget::capturedWidget(). A panel that
    // overrides onMouseMove/onMouseUp to forward events to whatever
    // capturedWidget() returns would self-dispatch and stack-overflow,
    // killing the process silently before any crash handler runs.
    //
    // The supported escape hatch for container widgets that do their
    // own hit-test + dispatch is `setAutoCaptureOnUnhandledPress
    // (false)` — the early return above skips THIS code path before
    // the capture happens. All bundled own-dispatch panels
    // (VisualParamsPanel, DetailPanelWidget, MixerPanel, BrowserPanel,
    // ReturnMasterPanel, TransportPanel, PianoRollPanel, ContentGrid)
    // set the flag in their constructors. New panels that hit-test
    // children and dispatch in onMouseMove/onMouseUp must do the same.
    //
    // Belt-and-suspenders: panels can also guard their forwarding
    // sites with `if (Widget* cap = capturedWidget(); cap && cap != this)`
    // — VisualParamsPanel keeps the guard alongside the opt-out so a
    // future regression in either layer is caught by the other.
    captureMouse();
    return true;
}

bool Widget::dispatchMouseUp(MouseEvent& e) {
    if (!m_visible) return false;

    // ── Re-entry guard ──
    // Catches the "panel forwards to capturedWidget which is itself"
    // recursion trap that has bitten us before
    // (VisualParamsPanel, others — see fw2_widget_capture_gotcha
    // memory). Layers 1 + 2 (setAutoCaptureOnUnhandledPress(false)
    // + `cap != this` guard at every forwarding site) are still the
    // primary fixes; this is the fallback that ensures a regression
    // in either of them surfaces as a logged warning instead of a
    // silent stack overflow.
    if (m_inDispatchUp) {
        // One LOG_WARN per widget per process — these traps are rare
        // but when they trip you want one obvious entry, not a flood.
        static thread_local std::set<const Widget*> warned;
        if (warned.insert(this).second) {
            LOG_WARN("fw2", "dispatchMouseUp re-entered for %s — capture-self-dispatch trap triggered, returning false. Check setAutoCaptureOnUnhandledPress(false) + `cap != this` guard.",
                m_name.empty() ? typeid(*this).name() : m_name.c_str());
        }
        return false;
    }
    m_inDispatchUp = true;
    struct Guard { bool& flag; ~Guard(){ flag = false; } } g{m_inDispatchUp};

    // If there's no pending press, just forward the raw event.
    if (!m_gesture.pressed) return onMouseUp(e) || e.consumed;

    // End-of-interaction: determine click vs drag-end.
    if (m_gesture.dragging) {
        DragEvent de = makeDragEventEnd(m_gesture, e, UIContext::global());
        onDragEnd(de);
    } else {
        if (m_gesture.pressButton == MouseButton::Right) {
            onRightClick(makeClickEvent(e, 1));
        } else {
            const bool isDouble = shouldFireDoubleClick(m_gesture, e);
            onClick(makeClickEvent(e, 1));
            if (isDouble) {
                onDoubleClick(makeClickEvent(e, 2));
                m_gesture.lastClickEndMs = 0;   // prevent triple
            } else {
                m_gesture.lastClickEndMs = e.timestampMs;
                m_gesture.lastClickScreen = {e.x, e.y};
            }
        }
    }
    m_gesture.pressed  = false;
    m_gesture.dragging = false;
    if (hasMouseCapture()) releaseMouse();

    // Let subclasses observe the post-gesture raw event too.
    onMouseUp(e);
    return true;
}

bool Widget::dispatchMouseMove(MouseMoveEvent& e) {
    if (!m_visible) return false;

    // ── Re-entry guard ── (see comment in dispatchMouseUp above).
    if (m_inDispatchMove) {
        static thread_local std::set<const Widget*> warned;
        if (warned.insert(this).second) {
            LOG_WARN("fw2", "dispatchMouseMove re-entered for %s — capture-self-dispatch trap triggered, returning false. Check setAutoCaptureOnUnhandledPress(false) + `cap != this` guard.",
                m_name.empty() ? typeid(*this).name() : m_name.c_str());
        }
        return false;
    }
    m_inDispatchMove = true;
    struct Guard { bool& flag; ~Guard(){ flag = false; } } g{m_inDispatchMove};

    // Raw callback first.
    if (onMouseMove(e) || e.consumed) return true;

    // Gesture: if pressed, check for drag threshold crossing.
    // Click-only widgets (buttons, toggles) skip the drag transition
    // entirely — any press-release pair fires onClick regardless of
    // how much the pointer moved between them.
    if (m_gesture.pressed) {
        UIContext& ctx = UIContext::global();
        if (!m_gesture.dragging && !m_clickOnly) {
            float dx = (e.x - m_gesture.pressScreen.x) / ctx.dpiScale();
            float dy = (e.y - m_gesture.pressScreen.y) / ctx.dpiScale();
            float dist = std::sqrt(dx * dx + dy * dy);
            if (dist >= gesture::kClickDragThresholdPx) {
                m_gesture.dragging = true;
                DragEvent de = makeDragEventStart(m_gesture, e, ctx);
                onDragStart(de);
            }
        }
        if (m_gesture.dragging) {
            DragEvent de = makeDragEventContinue(m_gesture, e, ctx);
            onDrag(de);
            m_gesture.lastMoveScreen = {e.x, e.y};
        }
        return true;
    }
    return false;
}

bool Widget::dispatchScroll(ScrollEvent& e) {
    if (!m_visible || !m_enabled) return false;
    return onScroll(e);
}

bool Widget::dispatchKeyDown(KeyEvent& e) {
    if (!m_visible || !m_enabled) return false;
    return onKeyDown(e);
}

bool Widget::dispatchKeyUp(KeyEvent& e) {
    if (!m_visible || !m_enabled) return false;
    return onKeyUp(e);
}

} // namespace fw2
} // namespace ui
} // namespace yawn
