#pragma once
// BrowserPanel — Tabbed panel (top-right) for Files, Presets, Clip, MIDI.
//
// The "Files" tab provides an in-app file browser for audio samples.
// The "Presets" tab browses device presets with search and metadata.
// The "Clip" tab shows follow action controls for the currently selected
// clip slot, giving them dedicated screen real-estate.
// The "MIDI" tab shows a real-time MIDI monitor for debugging.
//
// Migrated from v1 fw::Widget to fw2::Widget. All direct fw2 children
// (FwButton, FwKnob, FwDropDown, FwCrossfader) use the fw2 gesture SM
// directly — no V1EventBridge / m_v2Dragging tracking required. The
// Files / Presets sub-tabs and the AutomationEnvelopeWidget are still
// v1 widgets; events routed to them are converted at the boundary via
// toFw1Mouse / toFw1MouseMove. Integration into the v1 rootLayout goes
// through `fw::BrowserPanelWrapper` in PanelWrappers.h (owned by App).

#include "ui/framework/v2/Widget.h"
#include "ui/framework/v2/AutomationEnvelope.h"
#include "ui/framework/v2/Button.h"
#include "ui/framework/v2/Crossfader.h"
#include "ui/framework/v2/DropDown.h"
#include "ui/framework/v2/Knob.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/Renderer.h"
#include "ui/Font.h"
#include "ui/Theme.h"
#include "audio/FollowAction.h"
#include "automation/AutomationLane.h"
#include "midi/MidiMonitorBuffer.h"
#include "BrowserFilesTab.h"
#include "BrowserPresetsTab.h"
#include "BrowserMidiLoopsTab.h"
#include "BrowserModelsTab.h"
#include "MidiMonitorLayout.h"
#include <vector>
#include <string>
#include <cstdio>
#include <cstring>

namespace yawn {
namespace ui {
namespace fw2 {

class BrowserPanel : public Widget {
public:
    enum class Tab { Files = 0, Presets, Loops, Models, Clip, Midi, COUNT };

    BrowserPanel() {
        initFollowActionWidgets();
        initClipEnvelopeWidgets();
        setFocusable(false);
        setRelayoutBoundary(true);
        // Own-dispatch container — see fw2::Widget gotcha note.
        setAutoCaptureOnUnhandledPress(false);
    }

    // ── Follow action API ──
    // Set which visual clip's automation lanes the "Clip" tab edits.
    // lanes may be null (no active visual slot — editor grays out).
    // lengthBeats is the clip's loop length in beats, used for the
    // envelope time axis. shaderParamNames is the list of @range
    // uniforms declared by the clip's shader — they show up in the
    // dropdown alongside A..H so the user can automate any of them.
    void setVisualClipAutomation(std::vector<automation::AutomationLane>* lanes,
                                   int trackIndex,
                                   double lengthBeats,
                                   std::vector<std::string> shaderParamNames = {}) {
        m_clipAutoLanes       = lanes;
        m_clipAutoTrackIdx    = trackIndex;
        m_clipAutoLength      = lengthBeats > 0.25 ? lengthBeats : 4.0;
        m_clipShaderParamNames = std::move(shaderParamNames);
        rebuildClipTargetList();
        syncClipEnvelope();
    }

    void setFollowAction(FollowAction* fa) {
        m_followActionPtr = fa;
        if (fa) {
            syncFaEnableButton();
            m_faBarCountKnob.setValue(static_cast<float>(fa->barCount));
            m_faActionADropdown.setSelectedIndex(static_cast<int>(fa->actionA));
            m_faActionBDropdown.setSelectedIndex(static_cast<int>(fa->actionB));
            m_faCrossfader.setValue(static_cast<float>(fa->chanceA));
        }
    }

    FollowAction* followActionPtr() const { return m_followActionPtr; }

    // ── Files & Presets tabs ──
    BrowserFilesTab&     filesTab()   { return m_filesTab; }
    BrowserPresetsTab&   presetsTab() { return m_presetsTab; }
    BrowserMidiLoopsTab& loopsTab()   { return m_loopsTab; }
    BrowserModelsTab&    modelsTab()  { return m_modelsTab; }
    Tab                  activeTab() const { return m_activeTab; }
    void setLibraryDatabase(library::LibraryDatabase* db) {
        m_filesTab.setDatabase(db);
        m_presetsTab.setDatabase(db);
        m_loopsTab.setDatabase(db);
    }
    void setLibraryScanner(library::LibraryScanner* sc) {
        m_filesTab.setScanner(sc);
    }

    // ── MIDI monitor ──
    void setMidiMonitor(midi::MidiMonitorBuffer* buf) { m_midiMonitor = buf; }
    void setOnVirtualKeyboardMonitorToggle(std::function<void(bool)> cb) {
        m_onVkbdMonitorToggle = std::move(cb);
    }

    // MIDI monitor test & inspection helpers
    void setActiveTab(Tab t) { m_activeTab = t; }
    void setPanelFocused(bool f) { m_panelFocused = f; }
    bool isPanelFocused() const  { return m_panelFocused; }
    bool midiShowClock() const    { return m_midiShowClock; }
    bool midiShowSysEx() const    { return m_midiShowSysEx; }
    bool midiShowRealtime() const { return m_midiShowRealtime; }
    bool midiShowVkbd() const     { return m_midiShowVkbd; }
    Rect midiClockToggleRect() const { return m_midiLayout.clockToggle; }
    Rect midiSysExToggleRect() const { return m_midiLayout.sysexToggle; }
    Rect midiRtToggleRect() const    { return m_midiLayout.rtToggle; }
    Rect midiVkbdToggleRect() const  { return m_midiLayout.vkbdToggle; }
    Rect midiPauseBtnRect() const    { return m_midiLayout.pauseBtn; }
    Rect midiClearBtnRect() const    { return m_midiLayout.clearBtn; }
    Rect midiAutoBtnRect() const     { return m_midiLayout.autoBtn; }

    // Port name lookup callback (set by App to resolve port index → name)
    using PortNameFn = std::function<std::string(int)>;
    void setPortNameFn(PortNameFn fn) { m_portNameFn = std::move(fn); }

    // v2 dropdowns route keyboard + scroll events through LayerStack
    // when open, so the App doesn't need a panel-side "hasOpenDropdown"
    // query to gate shortcut routing. Kept for API compatibility but
    // always returns false now.
    bool hasOpenDropdown() const { return false; }

    // Text editing support — v1 search inputs + v2 FwKnob inline
    // edit mode (double-click opens a text buffer; Enter commits,
    // Escape cancels, digits/±/. feed the buffer).
    bool hasEditingWidget() const {
        return m_faBarCountKnob.isEditing() ||
               m_filesTab.isSearchEditing() ||
               m_presetsTab.isSearchEditing() ||
               m_loopsTab.isSearchEditing();
    }
    // Keep old name for backward compat with App.cpp
    bool hasEditingKnob() const { return hasEditingWidget(); }
    bool forwardKeyDown(int key) {
        // v2 knob grabs Enter / Escape / Backspace while editing.
        // Digits arrive via forwardTextInput (SDL TEXT_INPUT), so we
        // don't translate them here. The knob ignores other keys.
        if (m_faBarCountKnob.isEditing()) {
            KeyEvent ke;
            switch (key) {
                case 27 /*SDLK_ESCAPE*/:    ke.key = Key::Escape;    break;
                case 13 /*SDLK_RETURN*/:    ke.key = Key::Enter;     break;
                case 8  /*SDLK_BACKSPACE*/: ke.key = Key::Backspace; break;
                default:                    return false;
            }
            return m_faBarCountKnob.dispatchKeyDown(ke);
        }
        if (m_filesTab.isSearchEditing()) return m_filesTab.forwardKeyDown(key);
        if (m_presetsTab.isSearchEditing()) return m_presetsTab.forwardKeyDown(key);
        if (m_loopsTab.isSearchEditing()) return m_loopsTab.forwardKeyDown(key);
        return false;
    }
    bool forwardTextInput(const char* text) {
        if (m_faBarCountKnob.isEditing()) {
            m_faBarCountKnob.takeTextInput(text ? text : "");
            return true;
        }
        if (m_filesTab.isSearchEditing()) return m_filesTab.forwardTextInput(text);
        if (m_presetsTab.isSearchEditing()) return m_presetsTab.forwardTextInput(text);
        if (m_loopsTab.isSearchEditing()) return m_loopsTab.forwardTextInput(text);
        return false;
    }
    void cancelEditingKnobs() {
        if (m_faBarCountKnob.isEditing())
            m_faBarCountKnob.endEdit(/*commit*/false);
        m_filesTab.cancelEditing();
        m_presetsTab.cancelEditing();
        m_loopsTab.cancelEditing();
    }

protected:
    // ─── fw2 Widget overrides ───────────────────────────────────────
    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({c.maxW, c.maxH});
    }

    void onLayout(Rect b, UIContext& ctx) override {
        Widget::onLayout(b, ctx);
        m_midiLayout.compute(ctx.textMetrics, b.x, b.y + tabBarHeight(), b.w);
    }

    bool onMouseDown(MouseEvent& e) override {
        float mx = e.x, my = e.y;
        float x = m_bounds.x, y = m_bounds.y, w = m_bounds.w;

        // Tab bar click
        const float tabH = tabBarHeight();
        if (my >= y && my < y + tabH) {
            float tx = x + 2.0f;
            for (int i = 0; i < static_cast<int>(Tab::COUNT); ++i) {
                float tw = m_tabWidths[i];
                if (mx >= tx && mx < tx + tw) {
                    m_activeTab = static_cast<Tab>(i);
                    return true;
                }
                tx += tw;
            }
            return true;
        }

        // MIDI tab: toolbar buttons + filter pills (using exact shared layout rects)
        if (m_activeTab == Tab::Midi && m_midiMonitor) {
            if (!m_midiLayout.valid) {
                m_midiLayout.compute(nullptr, x, y + tabH, w);
            }
            if (MidiMonitorLayout::hit(m_midiLayout.autoBtn, mx, my)) {
                m_midiAutoScroll = !m_midiAutoScroll;
                return true;
            }
            if (MidiMonitorLayout::hit(m_midiLayout.clearBtn, mx, my)) {
                m_midiMonitor->clear();
                m_midiScrollOffset = 0;
                m_midiAutoScroll = true;
                return true;
            }
            if (MidiMonitorLayout::hit(m_midiLayout.pauseBtn, mx, my)) {
                m_midiMonitor->setEnabled(!m_midiMonitor->enabled());
                return true;
            }
            if (MidiMonitorLayout::hit(m_midiLayout.clockToggle, mx, my)) {
                m_midiShowClock = !m_midiShowClock;
                return true;
            }
            if (MidiMonitorLayout::hit(m_midiLayout.sysexToggle, mx, my)) {
                m_midiShowSysEx = !m_midiShowSysEx;
                return true;
            }
            if (MidiMonitorLayout::hit(m_midiLayout.rtToggle, mx, my)) {
                m_midiShowRealtime = !m_midiShowRealtime;
                return true;
            }
            if (MidiMonitorLayout::hit(m_midiLayout.vkbdToggle, mx, my)) {
                m_midiShowVkbd = !m_midiShowVkbd;
                if (m_onVkbdMonitorToggle)
                    m_onVkbdMonitorToggle(m_midiShowVkbd);
                return true;
            }
        }

        // Files tab — fw2 sub-widget, dispatch natively.
        if (m_activeTab == Tab::Files) {
            return m_filesTab.dispatchMouseDown(e);
        }

        // Presets tab — fw2 sub-widget, dispatch natively.
        if (m_activeTab == Tab::Presets) {
            return m_presetsTab.dispatchMouseDown(e);
        }

        // Loops tab — fw2 sub-widget, dispatch natively.
        if (m_activeTab == Tab::Loops) {
            return m_loopsTab.dispatchMouseDown(e);
        }
        if (m_activeTab == Tab::Models) {
            return m_modelsTab.dispatchMouseDown(e);
        }

        // Clip tab: follow action widgets.
        // v2 dropdowns handle their open-state via LayerStack; when a
        // popup is open the panel doesn't see the click at all.
        // All direct fw2 children route through their own gesture SM;
        // just translate to widget-local and dispatch.
        auto hitChild = [&](Widget& wgt) -> bool {
            const auto& b = wgt.bounds();
            if (mx < b.x || mx >= b.x + b.w) return false;
            if (my < b.y || my >= b.y + b.h) return false;
            MouseEvent ev = e;
            ev.lx = mx - b.x;
            ev.ly = my - b.y;
            wgt.dispatchMouseDown(ev);
            return true;
        };

        if (m_activeTab == Tab::Clip && m_followActionPtr) {
            if (hitChild(m_faEnableBtn))     return true;
            if (hitChild(m_faBarCountKnob))  return true;
            {
                const auto& b = m_faActionADropdown.bounds();
                if (mx >= b.x && mx < b.x + b.w && my >= b.y && my < b.y + b.h) {
                    if (e.button == MouseButton::Left) m_faActionADropdown.toggle();
                    return true;
                }
            }
            {
                const auto& b = m_faActionBDropdown.bounds();
                if (mx >= b.x && mx < b.x + b.w && my >= b.y && my < b.y + b.h) {
                    if (e.button == MouseButton::Left) m_faActionBDropdown.toggle();
                    return true;
                }
            }
            if (hitChild(m_faCrossfader)) return true;
        }
        // Clip envelope editor (visual clips only — presence of
        // m_clipAutoLanes gates it). The envelope is still a v1 widget,
        // so events cross the v1 boundary via toFw1Mouse.
        if (m_activeTab == Tab::Clip && m_clipAutoLanes) {
            {
                const auto& b = m_clipTargetDropdown.bounds();
                if (mx >= b.x && mx < b.x + b.w && my >= b.y && my < b.y + b.h) {
                    if (e.button == MouseButton::Left) m_clipTargetDropdown.toggle();
                    return true;
                }
            }
            {
                const auto& eb = m_clipEnvelope.bounds();
                if (mx >= eb.x && mx < eb.x + eb.w &&
                    my >= eb.y && my < eb.y + eb.h) {
                    return m_clipEnvelope.dispatchMouseDown(e);
                }
            }
        }
        return false;
    }

    bool onMouseMove(MouseMoveEvent& e) override {
        if (m_activeTab == Tab::Files) {
            return m_filesTab.dispatchMouseMove(e);
        }
        if (m_activeTab == Tab::Presets) {
            return m_presetsTab.dispatchMouseMove(e);
        }
        if (m_activeTab == Tab::Loops) {
            return m_loopsTab.dispatchMouseMove(e);
        }
        if (m_activeTab == Tab::Models) {
            return m_modelsTab.dispatchMouseMove(e);
        }
        // fw2 drag in progress — forward translated events to the
        // captured widget via its local coordinates.
        // `cap != this` guards against the "panel self-captured →
        // forwards to itself → infinite recursion → silent process
        // exit" trap. Layer 1 (setAutoCaptureOnUnhandledPress(false)
        // in the constructor) prevents the panel from ever being
        // captured in the first place; this guard is the second
        // line of defence in case that flag ever gets reverted.
        if (Widget* cap = Widget::capturedWidget(); cap && cap != this) {
            const auto& b = cap->bounds();
            MouseMoveEvent ev = e;
            ev.lx = e.x - b.x;
            ev.ly = e.y - b.y;
            cap->dispatchMouseMove(ev);
            return true;
        }
        // v2 dropdowns handle open-state mouseMove via LayerStack;
        // v2 crossfader and clip envelope point drags both route via
        // capturedWidget above now that the envelope is fw2.
        return false;
    }

    bool onMouseUp(MouseEvent& e) override {
        if (m_activeTab == Tab::Files) {
            return m_filesTab.dispatchMouseUp(e);
        }
        if (m_activeTab == Tab::Presets) {
            return m_presetsTab.dispatchMouseUp(e);
        }
        if (m_activeTab == Tab::Loops) {
            return m_loopsTab.dispatchMouseUp(e);
        }
        if (m_activeTab == Tab::Models) {
            return m_modelsTab.dispatchMouseUp(e);
        }
        // fw2 drag release — dispatch to captured widget; its own
        // gesture SM releases capture internally. Same `cap != this`
        // guard as the move handler above.
        if (Widget* cap = Widget::capturedWidget(); cap && cap != this) {
            const auto& b = cap->bounds();
            MouseEvent ev = e;
            ev.lx = e.x - b.x;
            ev.ly = e.y - b.y;
            cap->dispatchMouseUp(ev);
            return true;
        }
        return false;
    }

    bool onKeyDown(KeyEvent& e) override {
        // v2 dropdowns consume keys via LayerStack before the panel.
        if (m_activeTab == Tab::Models) {
            return m_modelsTab.dispatchKeyDown(e);
        }
        return false;
    }

    bool onScroll(ScrollEvent& e) override {
        if (m_activeTab == Tab::Files) {
            return m_filesTab.dispatchScroll(e);
        }
        if (m_activeTab == Tab::Presets) {
            return m_presetsTab.dispatchScroll(e);
        }
        if (m_activeTab == Tab::Loops) {
            return m_loopsTab.dispatchScroll(e);
        }
        if (m_activeTab == Tab::Models) {
            return m_modelsTab.dispatchScroll(e);
        }
        // v2 dropdowns route wheel events to their popup automatically
        // when open (LayerStack dispatch). No per-panel glue needed.
        if (m_activeTab == Tab::Midi && m_midiMonitor) {
            m_midiScrollOffset += static_cast<int>(e.dy * 3);
            if (m_midiScrollOffset < 0) m_midiScrollOffset = 0;
            m_midiAutoScroll = false; // user scrolled manually
            return true;
        }
        return false;
    }

public:
    void render(UIContext& ctx) override {
        if (!m_visible) return;
        if (!ctx.renderer || !ctx.textMetrics) return;
        auto& r  = *ctx.renderer;
        auto& tm = *ctx.textMetrics;

        float x = m_bounds.x, y = m_bounds.y;
        float w = m_bounds.w, h = m_bounds.h;

        const auto& pal = theme().palette;
        const auto& met = theme().metrics;
        const float tabH = tabBarHeight();

        r.drawRect(x, y, w, h, pal.panelBg);

        // ── Tab bar (Bokontep pill tabs) ──
        r.drawRect(x, y, w, tabH, pal.background);
        r.drawRect(x, y + tabH - 1, w, 1, pal.borderSubtle);

        // Tab font — use fontSizeSmall so all 6 tabs fit cleanly with
        // comfortable vertical padding inside the pill.
        const float tabFontSize = met.fontSizeSmall;
        const float tabLh = tm.lineHeight(tabFontSize);
        static const char* tabNames[] = {"Files", "Presets", "Loops", "Models", "Clip", "MIDI"};
        // Compute tab widths from text
        for (int i = 0; i < static_cast<int>(Tab::COUNT); ++i)
            m_tabWidths[i] = tm.textWidth(tabNames[i], tabFontSize) + kTabPad;
        float tx = x + 3.0f;
        const float pillY = y + 3.0f;
        const float pillH = tabH - 6.0f;
        const float textY = pillY + (pillH - tabLh) * 0.5f - tabLh * 0.14f;
        for (int i = 0; i < static_cast<int>(Tab::COUNT); ++i) {
            float tw = m_tabWidths[i];
            bool active = (static_cast<Tab>(i) == m_activeTab);
            if (active) {
                r.drawRoundedRectWithBorder(
                    tx + 1.0f, pillY, tw - 2.0f, pillH,
                    4.0f, pal.accentActive, pal.accent, 1.0f);
            }
            const float labelW = tm.textWidth(tabNames[i], tabFontSize);
            tm.drawText(r, tabNames[i], tx + (tw - labelW) * 0.5f, textY, tabFontSize,
                       active ? pal.textPrimary : pal.textSecondary);
            tx += tw;
        }

        // ── Tab content ──
        float bodyY = y + tabH;
        float bodyH = h - tabH;
        r.pushClip(x, bodyY, w, bodyH);

        switch (m_activeTab) {
        case Tab::Files:
            m_filesTab.measure(Constraints::tight(w, bodyH), ctx);
            m_filesTab.layout(Rect{x, bodyY, w, bodyH}, ctx);
            m_filesTab.render(ctx);
            break;
        case Tab::Presets:
            m_presetsTab.measure(Constraints::tight(w, bodyH), ctx);
            m_presetsTab.layout(Rect{x, bodyY, w, bodyH}, ctx);
            m_presetsTab.render(ctx);
            break;
        case Tab::Models:
            m_modelsTab.measure(Constraints::tight(w, bodyH), ctx);
            m_modelsTab.layout(Rect{x, bodyY, w, bodyH}, ctx);
            m_modelsTab.render(ctx);
            break;
        case Tab::Loops:
            m_loopsTab.measure(Constraints::tight(w, bodyH), ctx);
            m_loopsTab.layout(Rect{x, bodyY, w, bodyH}, ctx);
            m_loopsTab.render(ctx);
            break;
        case Tab::Clip:
            paintClipTab(ctx, x, bodyY, w, bodyH);
            break;
        case Tab::Midi:
            paintMidiTab(r, tm, x, bodyY, w, bodyH);
            break;
        default:
            break;
        }

        r.popClip();

        // Dropdown overlays (outside clip region)
        // v2 dropdown popups paint via LayerStack::paintLayers in App;
        // no per-panel paintOverlay call needed.
    }

private:
    static float tabBarHeight() {
        return std::max(28.0f, theme().metrics.fontSizeSmall + 12.0f);
    }
    static constexpr float kTabH = 28.0f;
    static constexpr float kTabPad = 16.0f; // horizontal padding per tab

    Tab m_activeTab = Tab::Files;
    bool m_panelFocused = false;
    // Sized to the tab count so adding a Tab can't overflow it (the
    // previous fixed [5] overflowed when the Models tab was added,
    // corrupting the next member). Values are computed in render().
    float m_tabWidths[static_cast<int>(Tab::COUNT)] = {};

    // Files, Presets and Loops tabs — fw2 widgets; bounds driven by our render().
    BrowserFilesTab     m_filesTab;
    BrowserPresetsTab   m_presetsTab;
    BrowserMidiLoopsTab m_loopsTab;
    BrowserModelsTab    m_modelsTab;

    // MIDI monitor state
    midi::MidiMonitorBuffer* m_midiMonitor = nullptr;
    PortNameFn m_portNameFn;
    std::function<void(bool)> m_onVkbdMonitorToggle;
    int  m_midiScrollOffset = 0;
    bool m_midiAutoScroll = true;
    bool m_midiShowClock = false;
    bool m_midiShowSysEx = true;
    bool m_midiShowRealtime = true;  // Start/Stop/Continue
    bool m_midiShowVkbd = true;      // Virtual Keyboard capture & display
    MidiMonitorLayout m_midiLayout{};

    // Follow action state — all fw2 children; gestures go through
    // their own dispatchMouse* + Widget::capturedWidget() in this
    // panel's onMouseMove/Up overrides.
    FollowAction* m_followActionPtr = nullptr;
    FwButton m_faEnableBtn;
    FwKnob   m_faBarCountKnob;

    // Clip-envelope editor state (visual clips only for now).
    std::vector<automation::AutomationLane>* m_clipAutoLanes = nullptr;
    int     m_clipAutoTrackIdx = -1;
    double  m_clipAutoLength   = 4.0;
    // Unified target entry: either one of the 8 A..H knobs OR a shader
    // @range uniform. The dropdown lists all of these.
    struct ClipTargetEntry {
        bool        isShaderParam = false;  // false = A..H knob
        int         knobIndex     = -1;     // 0..7 when isShaderParam=false
        std::string paramName;              // non-empty when isShaderParam=true
    };
    std::vector<ClipTargetEntry> m_clipTargets;
    std::vector<std::string>     m_clipShaderParamNames;
    int      m_clipSelectedTarget = 0;
    FwDropDown                 m_clipTargetDropdown;
    AutomationEnvelopeWidget   m_clipEnvelope;
    FwDropDown                 m_faActionADropdown;
    FwDropDown                 m_faActionBDropdown;
    FwCrossfader               m_faCrossfader;

    // Build the dropdown list: A..H followed by every shader @range
    // uniform the current clip exposes. Called whenever the set of
    // available params changes (clip selection, shader reload).
    void rebuildClipTargetList() {
        m_clipTargets.clear();
        std::vector<std::string> labels;
        labels.reserve(8 + m_clipShaderParamNames.size());
        for (int i = 0; i < 8; ++i) {
            ClipTargetEntry e;
            e.isShaderParam = false;
            e.knobIndex     = i;
            m_clipTargets.push_back(e);
            char buf[16];
            std::snprintf(buf, sizeof(buf), "Knob %c",
                           static_cast<char>('A' + i));
            labels.emplace_back(buf);
        }
        for (const auto& name : m_clipShaderParamNames) {
            ClipTargetEntry e;
            e.isShaderParam = true;
            e.paramName     = name;
            m_clipTargets.push_back(e);
            labels.push_back(name);
        }
        m_clipTargetDropdown.setItems(labels);
        if (m_clipSelectedTarget < 0 ||
            m_clipSelectedTarget >= static_cast<int>(m_clipTargets.size())) {
            m_clipSelectedTarget = 0;
        }
        m_clipTargetDropdown.setSelectedIndex(m_clipSelectedTarget);
    }

    // Find-or-create the lane for the currently-selected dropdown entry.
    automation::AutomationLane* ensureSelectedLane() {
        if (!m_clipAutoLanes) return nullptr;
        if (m_clipSelectedTarget < 0 ||
            m_clipSelectedTarget >= static_cast<int>(m_clipTargets.size()))
            return nullptr;
        const auto& entry = m_clipTargets[m_clipSelectedTarget];
        for (auto& lane : *m_clipAutoLanes) {
            if (entry.isShaderParam) {
                if (lane.target.type == automation::TargetType::VisualParam &&
                    lane.target.paramName == entry.paramName) {
                    return &lane;
                }
            } else {
                if (lane.target.type == automation::TargetType::VisualKnob &&
                    lane.target.paramIndex == entry.knobIndex) {
                    return &lane;
                }
            }
        }
        automation::AutomationLane fresh;
        fresh.target = entry.isShaderParam
            ? automation::AutomationTarget::visualParam(
                  m_clipAutoTrackIdx, entry.paramName)
            : automation::AutomationTarget::visualKnob(
                  m_clipAutoTrackIdx, entry.knobIndex);
        m_clipAutoLanes->push_back(std::move(fresh));
        return &m_clipAutoLanes->back();
    }

    // Read the envelope points for the current selection and push
    // them into the widget so users see what's saved.
    void syncClipEnvelope() {
        std::vector<std::pair<double, float>> pts;
        if (m_clipAutoLanes && m_clipSelectedTarget >= 0 &&
            m_clipSelectedTarget < static_cast<int>(m_clipTargets.size())) {
            const auto& entry = m_clipTargets[m_clipSelectedTarget];
            for (auto& lane : *m_clipAutoLanes) {
                bool match = false;
                if (entry.isShaderParam) {
                    match = lane.target.type == automation::TargetType::VisualParam &&
                            lane.target.paramName == entry.paramName;
                } else {
                    match = lane.target.type == automation::TargetType::VisualKnob &&
                            lane.target.paramIndex == entry.knobIndex;
                }
                if (!match) continue;
                for (auto& p : lane.envelope.points()) {
                    pts.push_back({p.time, p.value});
                }
                break;
            }
        }
        m_clipEnvelope.setPoints(pts);
        m_clipEnvelope.setTimeRange(0.0, m_clipAutoLength);
        m_clipEnvelope.setValueRange(0.0f, 1.0f);
    }

    void initClipEnvelopeWidgets() {
        // Keep the default 8-item popup cap so the overlay doesn't
        // run past the bottom of the browser panel. Wheel-scroll
        // inside the popup reveals the rest of the entries.
        rebuildClipTargetList();
        m_clipTargetDropdown.setOnChange([this](int idx, const std::string&) {
            m_clipSelectedTarget = idx;
            syncClipEnvelope();
        });

        m_clipEnvelope.setOnPointAdd([this](double time, float value) {
            auto* lane = ensureSelectedLane();
            if (!lane) return;
            lane->envelope.addPoint(time, value);
            syncClipEnvelope();
        });
        m_clipEnvelope.setOnPointMove([this](int idx, double time, float value) {
            auto* lane = ensureSelectedLane();
            if (!lane) return;
            lane->envelope.movePoint(idx, time, value);
            syncClipEnvelope();
        });
        m_clipEnvelope.setOnPointRemove([this](int idx) {
            auto* lane = ensureSelectedLane();
            if (!lane) return;
            lane->envelope.removePoint(idx);
            syncClipEnvelope();
        });
    }

    // Sync the Enable button's visible state from the backing data.
    // Text reads "On"/"Off"; the v2 Button's setHighlighted flag
    // fills the disc with accent so the state is readable at a
    // glance without parsing the label.
    void syncFaEnableButton() {
        const bool on = m_followActionPtr && m_followActionPtr->enabled;
        m_faEnableBtn.setLabel(on ? "On" : "Off");
        m_faEnableBtn.setHighlighted(on);
    }

    void initFollowActionWidgets() {
        m_faEnableBtn.setLabel("Off");
        m_faEnableBtn.setOnClick([this]() {
            if (m_followActionPtr) {
                m_followActionPtr->enabled = !m_followActionPtr->enabled;
                syncFaEnableButton();
            }
        });

        // v2 FwKnob — integer 1..64 bars. No label, value shown as int.
        m_faBarCountKnob.setRange(1.0f, 64.0f);
        m_faBarCountKnob.setDefaultValue(1.0f);
        m_faBarCountKnob.setValue(1.0f);
        m_faBarCountKnob.setStep(1.0f);
        m_faBarCountKnob.setShowLabel(false);
        m_faBarCountKnob.setValueFormatter([](float v) -> std::string {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(v));
            return buf;
        });
        m_faBarCountKnob.setOnChange([this](float v) {
            if (m_followActionPtr)
                m_followActionPtr->barCount = static_cast<int>(v);
        });

        static const std::vector<std::string> kNames = {
            "None", "Stop", "Play Again", "Next", "Previous",
            "First", "Last", "Random", "Any"
        };
        m_faActionADropdown.setItems(kNames);
        m_faActionADropdown.setSelectedIndex(0);
        m_faActionADropdown.setOnChange([this](int idx, const std::string&) {
            if (m_followActionPtr)
                m_followActionPtr->actionA = static_cast<FollowActionType>(idx);
        });

        m_faActionBDropdown.setItems(kNames);
        m_faActionBDropdown.setSelectedIndex(0);
        m_faActionBDropdown.setOnChange([this](int idx, const std::string&) {
            if (m_followActionPtr)
                m_followActionPtr->actionB = static_cast<FollowActionType>(idx);
        });

        m_faCrossfader.setLabels("A", "B");
        m_faCrossfader.setDefaultValue(100.0f);
        m_faCrossfader.setValue(100.0f);
        m_faCrossfader.setOnChange([this](float v) {
            if (m_followActionPtr)
                m_followActionPtr->chanceA = static_cast<int>(v);
        });
    }

    void paintClipTab(UIContext& ctx, float x, float y, float w, float /*h*/) {
        auto& r  = *ctx.renderer;
        auto& tm = *ctx.textMetrics;

        float pad = 10.0f;
        float sx = x + pad;
        float sw = w - pad * 2;
        // Theme-driven label size so the Clip-tab section labels
        // track the font-scale preference.
        const float labelSize = theme().metrics.fontSizeSmall;

        // Section header
        r.drawRect(sx, y + 4, sw, 1.0f, Color{50, 50, 55, 255});
        float headerY = y + 8.0f;
        tm.drawText(r, "Follow Actions", sx, headerY, labelSize,
                     ::yawn::ui::Theme::textPrimary);

        if (!m_followActionPtr) {
            tm.drawText(r, "Select a clip slot", sx, headerY + 20.0f,
                         labelSize, ::yawn::ui::Theme::textDim);
            return;
        }

        // Sync values from data. Skip the knob sync while the user is
        // mid-drag or editing — the backing int barCount is a lossy
        // round-trip of the float knob value (5.2f → int 5 → back to
        // 5.0f), so unconditional setValue would rubber-band the knob
        // to a snapped integer and the drag would look jumpy. Use
        // ValueChangeSource::Automation so the sync write doesn't
        // re-fire our onChange (which pushes back to m_followActionPtr).
        syncFaEnableButton();
        if (!m_faBarCountKnob.isDragging() && !m_faBarCountKnob.isEditing()) {
            m_faBarCountKnob.setValue(static_cast<float>(m_followActionPtr->barCount),
                                       ValueChangeSource::Automation);
        }
        m_faActionADropdown.setSelectedIndex(static_cast<int>(m_followActionPtr->actionA));
        m_faActionBDropdown.setSelectedIndex(static_cast<int>(m_followActionPtr->actionB));
        if (!m_faCrossfader.isDragging()) {
            m_faCrossfader.setValue(static_cast<float>(m_followActionPtr->chanceA),
                                     ValueChangeSource::Automation);
        }

        // Layout widgets — vertical stack for narrow panel
        float rowY = headerY + 18.0f;
        float inputH = 20.0f;
        float labelCol = 60.0f;
        float inputX = sx + labelCol;

        // Enable — v2 FwButton.
        tm.drawText(r, "Enable", sx, rowY + 3.0f, labelSize,
                     ::yawn::ui::Theme::textDim);
        {
            m_faEnableBtn.layout(Rect{inputX, rowY, 40.0f, inputH}, ctx);
            m_faEnableBtn.render(ctx);
        }
        rowY += inputH + 12.0f;

        // Bars — v2 knob.
        tm.drawText(r, "Bars", sx, rowY + 16.0f, labelSize,
                     ::yawn::ui::Theme::textDim);
        {
            m_faBarCountKnob.layout(Rect{inputX, rowY, 44.0f, 44.0f}, ctx);
            m_faBarCountKnob.render(ctx);
        }
        rowY += 50.0f;

        // Action A / Action B — labels then dropdowns side by side
        float gap = 8.0f;
        float halfW = (sw - gap) * 0.5f;
        float rightX = sx + halfW + gap;

        tm.drawText(r, "Action A", sx, rowY, labelSize,
                     ::yawn::ui::Theme::textSecondary);
        tm.drawText(r, "Action B", rightX, rowY, labelSize,
                     ::yawn::ui::Theme::textSecondary);
        rowY += 20.0f;
        {
            m_faActionADropdown.layout(Rect{sx, rowY, halfW, inputH}, ctx);
            m_faActionADropdown.render(ctx);
            m_faActionBDropdown.layout(Rect{rightX, rowY, halfW, inputH}, ctx);
            m_faActionBDropdown.render(ctx);
        }
        rowY += inputH + 10.0f;

        // Crossfader (A/B chance) — v2 widget. Shows A / B percent
        // readouts underneath so the user can see the exact split
        // without reading the thumb position.
        {
            m_faCrossfader.layout(Rect{sx, rowY, sw, 28.0f}, ctx);
            m_faCrossfader.render(ctx);
        }
        rowY += 28.0f + 4.0f;
        {
            const float chanceA =
                std::clamp(static_cast<float>(m_followActionPtr->chanceA),
                            0.0f, 100.0f);
            char bufA[16], bufB[16];
            std::snprintf(bufA, sizeof(bufA), "A %.0f%%", chanceA);
            std::snprintf(bufB, sizeof(bufB), "B %.0f%%", 100.0f - chanceA);
            const float twA = tm.textWidth(bufA, labelSize);
            const float twB = tm.textWidth(bufB, labelSize);
            tm.drawText(r, bufA, sx, rowY, labelSize,
                         ::yawn::ui::Theme::textSecondary);
            tm.drawText(r, bufB, sx + sw - twB, rowY, labelSize,
                         ::yawn::ui::Theme::textSecondary);
            (void)twA;   // left-aligned; width unused but kept for symmetry
        }
        rowY += tm.lineHeight(labelSize) + 10.0f;

        // ── Clip envelope editor ──────────────────────────────────
        // Only meaningful when the slot has a visual clip (lanes
        // pointer is set for visual slots only). For audio/MIDI we
        // leave the section hidden to avoid UX confusion.
        if (!m_clipAutoLanes) return;

        r.drawRect(sx, rowY, sw, 1.0f, Color{50, 50, 55, 255});
        tm.drawText(r, "Clip Envelope", sx, rowY + 8.0f, labelSize,
                     ::yawn::ui::Theme::textPrimary);
        // Larger gap between the section header and the button row
        // so the label text isn't cropped by the button outlines.
        rowY += 28.0f;

        // Target dropdown — A..H plus shader @range uniforms.
        // v2 widget; popup paints via LayerStack.
        {
            m_clipTargetDropdown.layout(Rect{sx, rowY, sw, 20.0f}, ctx);
            m_clipTargetDropdown.render(ctx);
        }
        rowY += 24.0f;

        // Envelope drawing area — fw2 widget, dispatches directly.
        {
            m_clipEnvelope.setTimeRange(0.0, m_clipAutoLength);
            m_clipEnvelope.setValueRange(0.0f, 1.0f);
            m_clipEnvelope.measure(Constraints::tight(sw, 80.0f), ctx);
            m_clipEnvelope.layout(Rect{sx, rowY, sw, 80.0f}, ctx);
            m_clipEnvelope.render(ctx);
        }
    }

    void paintMidiTab(Renderer2D& r, TextMetrics& tm, float x, float y,
                      float w, float bodyH) {
        if (!m_midiMonitor) return;

        m_midiLayout.compute(&tm, x, y, w);

        const auto& pal   = theme().palette;
        const float scale = theme().metrics.fontSizeSmall;
        const float fScale = scale * 0.92f;
        const float textH = tm.lineHeight(scale);
        const float fTextH = tm.lineHeight(fScale);
        const float rowH  = textH + 4.0f;

        auto drawToolbarPill = [&](const Rect& rc, const char* label, bool active,
                                   Color activeBg, Color activeBorder) {
            const Color bg = active ? activeBg : pal.controlBg;
            const Color bd = active ? activeBorder : pal.borderSubtle;
            r.drawRoundedRectWithBorder(rc.x, rc.y, rc.w, rc.h, 4.0f, bg, bd, 1.0f);
            const float tw = tm.textWidth(label, scale);
            const float ty = rc.y + (rc.h - textH) * 0.5f - textH * 0.14f;
            tm.drawText(r, label, rc.x + (rc.w - tw) * 0.5f, ty, scale,
                        active ? pal.textPrimary : pal.textSecondary);
        };

        const bool capturing = m_midiMonitor->enabled();
        drawToolbarPill(m_midiLayout.pauseBtn,
                        capturing ? "Rec" : "Paused",
                        !capturing,
                        Color(pal.warn.r, pal.warn.g, pal.warn.b, 55),
                        pal.warn);
        drawToolbarPill(m_midiLayout.clearBtn, "Clear", false, pal.controlBg, pal.borderSubtle);
        drawToolbarPill(m_midiLayout.autoBtn, "Auto", m_midiAutoScroll,
                        Color(pal.success.r, pal.success.g, pal.success.b, 55),
                        pal.success);

        // Live MIDI activity LED + message count
        {
            const size_t head = m_midiMonitor->headIndex();
            bool recentActivity = false;
            if (capturing && head > 0 && head > m_midiMonitor->oldestValid()) {
                const uint32_t lastTs = m_midiMonitor->at(head - 1).timestamp;
                const uint32_t nowTs  = m_midiMonitor->elapsedMs();
                recentActivity = (nowTs >= lastTs && (nowTs - lastTs) <= 180u);
            }
            const float ledR = 3.5f;
            const float ledX = x + 10.0f;
            const float ledY = m_midiLayout.toolY + m_midiLayout.toolH * 0.5f;
            const Color ledCol = !capturing
                ? pal.warn
                : (recentActivity ? pal.success : pal.border);
            r.drawCircleAA(ledX, ledY, ledR, ledCol);

            char countBuf[32];
            std::snprintf(countBuf, sizeof(countBuf), "%zu msgs",
                          m_midiMonitor->count());
            const float ty = m_midiLayout.toolY + (m_midiLayout.toolH - textH) * 0.5f - textH * 0.14f;
            tm.drawText(r, countBuf, ledX + ledR + 6.0f, ty, scale, pal.textSecondary);
        }

        // ── Filter toggle pills (exact bounds match onMouseDown) ──
        auto drawFilterPill = [&](const Rect& rc, const char* label, bool checked, Color dotCol) {
            const Color bg = checked
                ? Color(dotCol.r, dotCol.g, dotCol.b, 38)
                : pal.controlBg;
            const Color bd = checked
                ? Color(dotCol.r, dotCol.g, dotCol.b, 150)
                : pal.borderSubtle;
            r.drawRoundedRectWithBorder(rc.x, rc.y, rc.w, rc.h, 4.0f, bg, bd, 1.0f);

            const float dotR = 3.2f;
            const float dotCx = rc.x + 8.5f;
            const float dotCy = rc.y + rc.h * 0.5f;
            if (checked) {
                r.drawCircleAA(dotCx, dotCy, dotR, dotCol);
            } else {
                r.drawCircleOutlineAA(dotCx, dotCy, dotR, pal.textDim, 1.0f);
            }

            const float ty = rc.y + (rc.h - fTextH) * 0.5f - fTextH * 0.14f;
            tm.drawText(r, label, rc.x + 15.5f, ty, fScale,
                        checked ? pal.textPrimary : pal.textDim);
        };

        drawFilterPill(m_midiLayout.clockToggle, "Clock",   m_midiShowClock,    pal.modulation);
        drawFilterPill(m_midiLayout.sysexToggle, "SysEx",   m_midiShowSysEx,    Color{220, 115, 115});
        drawFilterPill(m_midiLayout.rtToggle,    "RT Msgs", m_midiShowRealtime, pal.success);
        drawFilterPill(m_midiLayout.vkbdToggle,  "V-Kbd",   m_midiShowVkbd,     pal.accent);

        float listY = m_midiLayout.listY;
        float listH = bodyH - (listY - y);
        if (listH <= 0) return;

        // ── Column header ──
        float headerH = textH + 4.0f;
        r.drawRect(x, listY, w, headerH, pal.controlBg);
        r.drawRect(x, listY + headerH - 1.0f, w, 1.0f, pal.borderSubtle);
        float hScale = scale * 0.9f;
        float hTextH = tm.lineHeight(hScale);
        float cx = x + 4;
        float hTextY = listY + (headerH - hTextH) * 0.5f - hTextH * 0.14f;
        tm.drawText(r, "Time",  cx, hTextY, hScale, pal.textSecondary);  cx += 76;
        tm.drawText(r, "Port",  cx, hTextY, hScale, pal.textSecondary);  cx += 40;
        tm.drawText(r, "Ch",    cx, hTextY, hScale, pal.textSecondary);  cx += 24;
        tm.drawText(r, "Type",  cx, hTextY, hScale, pal.textSecondary);  cx += 52;
        tm.drawText(r, "Data",  cx, hTextY, hScale, pal.textSecondary);

        listY += headerH;
        listH -= headerH;
        if (listH <= 0) return;

        r.pushClip(x, listY, w, listH);

        // Build filtered index mapping for visible entries
        size_t oldest = m_midiMonitor->oldestValid();
        size_t head   = m_midiMonitor->headIndex();

        // Count visible (filtered) entries
        using ET = midi::MidiMonitorEntry::Type;
        auto isVisible = [&](const midi::MidiMonitorEntry& e) -> bool {
            if (e.portIndex == midi::kVirtualKeyboardPort && !m_midiShowVkbd)
                return false;
            switch (e.type) {
            case ET::Clock:    return m_midiShowClock;
            case ET::SysEx:    return m_midiShowSysEx;
            case ET::Start:
            case ET::Stop:
            case ET::Continue: return m_midiShowRealtime;
            default:           return true;
            }
        };

        size_t filteredTotal = 0;
        for (size_t i = oldest; i < head; ++i) {
            if (isVisible(m_midiMonitor->at(i))) ++filteredTotal;
        }

        int visibleRows = static_cast<int>(listH / rowH);
        if (visibleRows < 1) visibleRows = 1;

        int maxScroll = static_cast<int>(filteredTotal) - visibleRows;
        if (maxScroll < 0) maxScroll = 0;

        if (m_midiAutoScroll) {
            m_midiScrollOffset = maxScroll;
        } else {
            if (m_midiScrollOffset > maxScroll)
                m_midiScrollOffset = maxScroll;
        }

        // Render only visible rows with filtering
        int skipCount = m_midiScrollOffset;
        int rowsDrawn = 0;
        for (size_t i = oldest; i < head && rowsDrawn < visibleRows; ++i) {
            const auto& e = m_midiMonitor->at(i);
            if (!isVisible(e)) continue;
            if (skipCount > 0) { --skipCount; continue; }

            float ry = listY + rowsDrawn * rowH;

            // Alternating row bg
            if (rowsDrawn & 1)
                r.drawRect(x, ry, w, rowH, Color{36, 36, 40});

            // Type-based color coding
            Color typeCol = ::yawn::ui::Theme::textPrimary;
            switch (e.type) {
            case ET::NoteOn:          typeCol = Color{100, 200, 120}; break;
            case ET::NoteOff:         typeCol = Color{80, 150, 100};  break;
            case ET::CC:              typeCol = Color{120, 160, 220}; break;
            case ET::PitchBend:       typeCol = Color{200, 180, 100}; break;
            case ET::ProgramChange:   typeCol = Color{180, 130, 200}; break;
            case ET::ChannelPressure:
            case ET::PolyPressure:    typeCol = Color{200, 150, 130}; break;
            case ET::Clock:
            case ET::Start:
            case ET::Stop:
            case ET::Continue:        typeCol = Color{140, 140, 160}; break;
            case ET::SysEx:           typeCol = Color{200, 100, 100}; break;
            default:                  typeCol = ::yawn::ui::Theme::textDim; break;
            }

            char buf[64];
            cx = x + 4;
            float textY = ry + (rowH - textH) * 0.5f;

            // Time (mm:ss.ms)
            uint32_t ms = e.timestamp;
            uint32_t sec = ms / 1000;
            uint32_t min = sec / 60;
            std::snprintf(buf, sizeof(buf), "%02u:%02u.%03u", min, sec % 60, ms % 1000);
            tm.drawText(r, buf, cx, textY, scale, ::yawn::ui::Theme::textDim);
            cx += 76;

            // Port
            Color portCol = pal.textSecondary;
            if (e.portIndex == midi::kVirtualKeyboardPort) {
                std::snprintf(buf, sizeof(buf), "VKbd");
                portCol = pal.accent;
            } else if (e.portIndex >= midi::kControllerPortBase) {
                std::snprintf(buf, sizeof(buf), "C%d",
                              static_cast<int>(e.portIndex - midi::kControllerPortBase) + 1);
                portCol = pal.modulation;
            } else {
                std::snprintf(buf, sizeof(buf), "P%d", static_cast<int>(e.portIndex) + 1);
            }
            tm.drawText(r, buf, cx, textY, scale, portCol);
            cx += 40;

            // Channel (1-based)
            std::snprintf(buf, sizeof(buf), "%2d", e.channel + 1);
            tm.drawText(r, buf, cx, textY, scale, ::yawn::ui::Theme::textPrimary);
            cx += 24;

            // Type + Data
            const char* typeName = "";
            char dataBuf[48] = "";

            switch (e.type) {
            case ET::NoteOn:
                typeName = "NoteOn";
                std::snprintf(dataBuf, sizeof(dataBuf), "%s%d  vel %d",
                              noteNameStr(e.data1), noteOctave(e.data1), e.data2);
                break;
            case ET::NoteOff:
                typeName = "NoteOf";
                std::snprintf(dataBuf, sizeof(dataBuf), "%s%d",
                              noteNameStr(e.data1), noteOctave(e.data1));
                break;
            case ET::CC:
                typeName = "CC";
                std::snprintf(dataBuf, sizeof(dataBuf), "#%-3d  val %d",
                              e.data1, e.data2);
                break;
            case ET::ProgramChange:
                typeName = "PrgCh";
                std::snprintf(dataBuf, sizeof(dataBuf), "%d", e.data1);
                break;
            case ET::PitchBend:
                typeName = "PBend";
                std::snprintf(dataBuf, sizeof(dataBuf), "%d",
                              static_cast<int>(e.pitchBend) - 8192);
                break;
            case ET::ChannelPressure:
                typeName = "ChanP";
                std::snprintf(dataBuf, sizeof(dataBuf), "%d", e.data1);
                break;
            case ET::PolyPressure:
                typeName = "PolyP";
                std::snprintf(dataBuf, sizeof(dataBuf), "%s%d  %d",
                              noteNameStr(e.data1), noteOctave(e.data1), e.data2);
                break;
            case ET::Clock:   typeName = "Clock"; break;
            case ET::Start:   typeName = "Start"; break;
            case ET::Stop:    typeName = "Stop";  break;
            case ET::Continue: typeName = "Cont"; break;
            case ET::SysEx:
                typeName = "SysEx";
                if (e.sysexLen > 0) {
                    char* p = dataBuf;
                    int n = (e.sysexLen < 8) ? e.sysexLen : 8;
                    for (int i = 0; i < n; ++i) {
                        p += std::snprintf(p, 4, "%02X ", e.sysexHead[i]);
                    }
                }
                break;
            default: typeName = "???"; break;
            }

            tm.drawText(r, typeName, cx, textY, scale, typeCol);
            cx += 52;
            if (dataBuf[0])
                tm.drawText(r, dataBuf, cx, textY, scale,
                             ::yawn::ui::Theme::textPrimary);

            ++rowsDrawn;
        }

        r.popClip();

        // Scrollbar indicator
        if (filteredTotal > static_cast<size_t>(visibleRows)) {
            float sbX = x + w - 4;
            float sbH = listH;
            float thumbFrac = static_cast<float>(visibleRows) / static_cast<float>(filteredTotal);
            float thumbH = std::max(8.0f, sbH * thumbFrac);
            float scrollFrac = (maxScroll > 0) ?
                static_cast<float>(m_midiScrollOffset) / static_cast<float>(maxScroll) : 0.0f;
            float thumbY = listY + scrollFrac * (sbH - thumbH);
            r.drawRect(sbX, thumbY, 3, thumbH, Color{80, 80, 90});
        }
    }

    static const char* noteNameStr(uint8_t note) {
        static const char* names[] = {
            "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
        };
        return names[note % 12];
    }

    static int noteOctave(uint8_t note) {
        return static_cast<int>(note / 12) - 1;
    }

};

} // namespace fw2
} // namespace ui
} // namespace yawn
