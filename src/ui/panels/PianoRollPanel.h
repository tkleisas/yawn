#pragma once
// PianoRollPanel — fw2 widget for the MIDI piano roll editor.
//
// fw2::Widget that renders the MIDI piano roll editor and handles mouse
// events internally. Replaces the standalone PianoRoll class.
// Only included from App.cpp — never compiled in test builds.
//
// Migrated from v1 fw::Widget to fw2::Widget: paint helpers now take
// fw2::TextMetrics instead of v1 Font; mouse events use fw2 types;
// capturedWidget() is the single source of truth for drag routing.

#include "ui/framework/v2/Widget.h"
#include "ui/framework/v2/Label.h"
#include "ui/framework/v2/Button.h"
#include "ui/framework/v2/ScrollBar.h"
#include "ui/framework/v2/Toggle.h"
#include "ui/framework/v2/UIContext.h"
#ifndef YAWN_TEST_BUILD
#include "ui/Renderer.h"
#endif
#include "ui/Theme.h"
#include "midi/MidiClip.h"
#include "audio/Transport.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#ifndef YAWN_TEST_BUILD
#include <SDL3/SDL_keyboard.h>
#endif

namespace yawn {
namespace ui {

// Forward-decl v1 Renderer2D so paint helpers can take it by reference
// without pulling the full Renderer header into every consumer.
class Renderer2D;

namespace fw2 {

class PianoRollPanel : public Widget {
public:
    // ─── Enums ──────────────────────────────────────────────────────────
    enum class Tool { Draw, Select, Erase };
    enum class Snap { Quarter, Eighth, Sixteenth, ThirtySecond,
                      QuarterTriplet, EighthTriplet, SixteenthTriplet };

    // ─── Constants ──────────────────────────────────────────────────────
    static constexpr float kHandleHeight = 8.0f;    // drag-resize handle
    static constexpr float kMinPanelH    = 100.0f;
    static constexpr float kMaxPanelH    = 600.0f;
    static constexpr float kDefaultHeight = 300.0f;
    static constexpr float kToolbarH    = 24.0f;
    static constexpr float kPianoW      = 52.0f;
    static constexpr float kMinRowH     = 4.0f;
    static constexpr float kMaxRowH     = 24.0f;
    static constexpr float kScrollbarH  = 12.0f;
    static constexpr float kMinPxBeat   = 15.0f;
    static constexpr float kMaxPxBeat   = 500.0f;
    static constexpr float kRulerH      = 16.0f;
    static constexpr float kClipOpsW    = 56.0f;
    static constexpr float kVelLaneH   = 60.0f;
    static constexpr int   kNPitch      = 128;

    // ─── Drum mode ──────────────────────────────────────────────────
    // When the panel hosts a clip on a DrumSynth, DrumRack, or DrumSlop
    // track, only the active drum/pad rows are visible with their sample
    // or pad names. Order is MIDI-ascending (slot 0 = bottom row).
    struct DrumRow {
        int pitch = 36;
        std::string label;
    };

    static constexpr int kNumDrumRows = 8;
    static constexpr int kDrumNotes[kNumDrumRows] = {
        36,  // Kick     (slot 0, bottom row)
        38,  // Snare    (slot 1)
        39,  // Clap     (slot 2)
        41,  // Tom1     (slot 3)
        42,  // ClosedHH (slot 4)
        46,  // OpenHH   (slot 5)
        50,  // Tom2     (slot 6)
        54,  // Tamb     (slot 7, top row)
    };
    static constexpr const char* kDrumLabels[kNumDrumRows] = {
        "Kick", "Snare", "Clap", "Tom1", "CHH", "OHH", "Tom2", "Tamb"
    };

    void setDrumRows(std::vector<DrumRow> rows) {
        if (rows.empty()) {
            setDrumMode(false);
            return;
        }
        m_drumRows = std::move(rows);
        m_drumMode = true;
        m_rowH = (m_drumRows.size() <= 10) ? 24.0f : 18.0f;
        m_scrollY = 0.0f;
        invalidate();
    }

    void setDrumMode(bool on) {
        if (on) {
            std::vector<DrumRow> defRows;
            defRows.reserve(kNumDrumRows);
            for (int i = 0; i < kNumDrumRows; ++i)
                defRows.push_back({kDrumNotes[i], kDrumLabels[i]});
            setDrumRows(std::move(defRows));
            return;
        }
        if (!m_drumMode) return;
        m_drumMode = false;
        m_drumRows.clear();
        m_rowH = 12.0f;
        m_scrollY = 0.0f;
        invalidate();
    }
    bool drumMode() const { return m_drumMode; }

    int drumRowCount() const {
        return m_drumRows.empty() ? kNumDrumRows : static_cast<int>(m_drumRows.size());
    }
    const char* drumRowLabel(int s) const {
        if (!m_drumRows.empty()) {
            return (s >= 0 && s < static_cast<int>(m_drumRows.size()))
                ? m_drumRows[static_cast<size_t>(s)].label.c_str() : "";
        }
        return (s >= 0 && s < kNumDrumRows) ? kDrumLabels[s] : "";
    }

    int pitchToDrumSlot(int p) const {
        if (!m_drumRows.empty()) {
            for (int i = 0; i < static_cast<int>(m_drumRows.size()); ++i)
                if (m_drumRows[static_cast<size_t>(i)].pitch == p) return i;
            return -1;
        }
        for (int i = 0; i < kNumDrumRows; ++i)
            if (kDrumNotes[i] == p) return i;
        return -1;
    }
    int drumSlotToPitch(int s) const {
        if (!m_drumRows.empty()) {
            return (s >= 0 && s < static_cast<int>(m_drumRows.size()))
                ? m_drumRows[static_cast<size_t>(s)].pitch : -1;
        }
        return (s >= 0 && s < kNumDrumRows) ? kDrumNotes[s] : -1;
    }

    PianoRollPanel() {
        // Tool picker — radio-style: exactly one of the three toggles
        // stays lit, corresponding to m_tool. onChange enforces that
        // clicking a lit button doesn't un-select (the set of tools
        // is mutually exclusive; you always have one active).
        static const char* toolNames[] = {"Draw", "Select", "Erase"};
        for (int i = 0; i < 3; ++i) {
            m_toolBtns[i].setLabel(toolNames[i]);
            m_toolBtns[i].setAccentColor(Color{100, 180, 255});
            m_toolBtns[i].setOnChange([this, i](bool on) {
                if (on) {
                    m_tool = static_cast<Tool>(i);
                } else {
                    // FwToggle flips state on every click; for radio
                    // behaviour we pin it back to on so the active
                    // tool can't be un-selected by clicking itself.
                    m_toolBtns[i].setState(true);
                }
            });
        }

        static const char* snapNames[] = {"1/4","1/8","1/16","1/32","4T","8T","16T"};
        for (int i = 0; i < 7; ++i) {
            m_snapBtns[i].setLabel(snapNames[i]);
            m_snapBtns[i].setAccentColor(Color{100, 180, 255});
            m_snapBtns[i].setOnChange([this, i](bool on) {
                if (on) {
                    m_snap = static_cast<Snap>(i);
                } else {
                    m_snapBtns[i].setState(true);
                }
            });
        }

        // Seed the radio states so the first paint shows the default
        // selection lit even before the panel syncs from m_tool / m_snap.
        m_toolBtns[static_cast<int>(m_tool)].setState(true);
        m_snapBtns[static_cast<int>(m_snap)].setState(true);

        m_snapLabel.setText("Snap:");
        m_snapLabel.setColor(::yawn::ui::Theme::textSecondary);

        // Loop — v2 FwToggle. Green accent carries the loop-on state.
        m_loopBtn.setLabel("Loop");
        m_loopBtn.setAccentColor(Color{80, 220, 100});
        m_loopBtn.setOnChange([this](bool on) {
            if (!m_clip || m_clip->loop() == on) return;
            auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
            m_clip->setLoop(on);
            commitSingleUndo("Toggle Clip Loop", std::move(before));
        });

        // Vel — v2 FwToggle. Soft-blue accent for the show-lane state.
        m_velBtn.setLabel("Vel");
        m_velBtn.setAccentColor(Color{100, 180, 255});
        m_velBtn.setOnChange([this](bool on) {
            m_showVelocityLane = on;
        });

        // Follow — v2 FwToggle. Same blue accent as m_velBtn.
        m_followBtn.setLabel("Follow");
        m_followBtn.setAccentColor(Color{100, 180, 255});
        m_followBtn.setOnChange([this](bool on) {
            m_followPlayhead = on;
        });

        // Zoom in/out — v2 FwButton, plain one-shot.
        m_zoomInBtn.setLabel("+");
        m_zoomInBtn.setOnClick([this]() {
            m_pxBeat = std::min(kMaxPxBeat, m_pxBeat * 1.3f);
        });

        m_zoomOutBtn.setLabel("-");
        m_zoomOutBtn.setOnClick([this]() {
            m_pxBeat = std::max(kMinPxBeat, m_pxBeat / 1.3f);
        });

        m_clipNameLabel.setColor(::yawn::ui::Theme::textPrimary);

        m_scrollbar.setOnScroll([this](float pos) {
            m_scrollX = pos;
        });
        // Own-dispatch container — onMouseDown forwards to children
        // via cap->dispatchMouseMove. Opt out of the framework's
        // auto-capture-on-press fall-through to avoid the silent
        // self-recursion trap (see fw2::Widget gotcha note).
        setAutoCaptureOnUnhandledPress(false);
    }

    // ─── Public API ─────────────────────────────────────────────────────

    // Identifies where the currently-edited clip lives, so the piano
    // roll header can show an unambiguous badge — arrangement clips and
    // session clips can share names but are distinct data.
    enum class Source { Session, Arrangement };

    void setClip(midi::MidiClip* clip, int trackIdx, Source source = Source::Session) {
        m_clip = clip;
        m_trackIdx = trackIdx;
        m_source = source;
        m_selectedNotes.clear();
        m_dragMode = Drag::None;
        m_dragBeforeClip.reset();
        m_dragUndoDesc.clear();
        m_dragDidClone = false;
        if (clip) centerOnContent();
    }

    // Re-point m_clip after an external swap (e.g. Undo/Redo) without
    // resetting scroll/zoom or recentering the view.
    void refreshClipPointer(midi::MidiClip* liveClip) {
        m_clip = liveClip;
        m_selectedNotes.clear();
        m_dragMode = Drag::None;
        m_velDragging = false;
        m_velDragNoteIdx = -1;
        m_dragBeforeClip.reset();
        m_dragUndoDesc.clear();
        m_dragDidClone = false;
        if (m_clip) m_loopBtn.setState(m_clip->loop(), ValueChangeSource::Automation);
        invalidate();
    }

    Source source() const { return m_source; }

    // Fires whenever the edited clip's lengthBeats changes (x2, /2, Clr,
    // manual loop-drag, autoExtend on note-draw). Arrangement clips use
    // this to keep their timeline duration in sync with the underlying
    // MIDI clip length.
    using LengthChangedCallback = std::function<void()>;
    void setOnLengthChanged(LengthChangedCallback cb) { m_onLengthChanged = std::move(cb); }

    // Host hook for structural edits. Given the clip currently being
    // edited (by pointer identity) and a mutated clone, the host swaps
    // the clone in as the new live clip and returns its pointer (or
    // nullptr if it couldn't be located). See editClip().
    using ReplaceClipCallback =
        std::function<midi::MidiClip*(const midi::MidiClip*,
                                      std::unique_ptr<midi::MidiClip>)>;
    void setOnReplaceClip(ReplaceClipCallback cb) { m_onReplaceClip = std::move(cb); }

    // Host hook for per-gesture Undo/Redo. Called once at the end of each
    // piano-roll edit (note draw, delete, move, resize, velocity, loop,
    // clip ops, arrow nudge) with a human description, the current live
    // clip pointer, and a snapshot of the clip taken before the edit.
    using CommitUndoCallback =
        std::function<void(const std::string&,
                           const midi::MidiClip*,
                           std::unique_ptr<midi::MidiClip>)>;
    void setOnCommitUndo(CommitUndoCallback cb) { m_onCommitUndo = std::move(cb); }

    void setTransport(const audio::Transport* t) { m_transport = t; }

    // Default velocity for notes drawn on the grid (1..127). Settable via
    // the toolbar Vel control and persisted by App; also "follows" the
    // last note velocity the user drags in the velocity lane.
    void setDrawVelocity(int vel7) {
        int v = std::clamp(vel7, 1, 127);
        m_drawVelocity = static_cast<uint16_t>(v) << 9;
    }
    int  drawVelocity() const {
        return std::clamp(static_cast<int>(m_drawVelocity >> 9), 1, 127);
    }
    void setOnDrawVelocityChanged(std::function<void(int)> cb) {
        m_onDrawVelocityChanged = std::move(cb);
    }

    void setPlayBeat(double beat, bool playing) {
        m_playBeat = beat;
        m_midiPlaying = playing;
    }

    bool  isOpen()     const { return m_open; }
    bool  hasClip()    const { return m_clip != nullptr; }
    midi::MidiClip* clip() const { return m_clip; }
    int   trackIndex() const { return m_trackIdx; }
    float height()     const { return m_animatedHeight; }

    // ─── Resize-handle affordance ───────────────────────────────────────
    // Hover is driven centrally from the app's mouse-move handler (which
    // also picks the NS-resize cursor) rather than in onMouseMove: fw2
    // move dispatch only reaches the child under the pointer, so
    // panel-local tracking would go stale the moment the pointer leaves
    // the strip. Matches the ContentGrid divider contract.
    bool isOverResizeHandle(float mx, float my) const {
        return m_open && m_clip &&
               mx >= m_px && mx < m_px + m_pw &&
               my >= m_py && my < m_py + kHandleHeight;
    }
    void setHandleHover(bool h) {
        if (h != m_handleHover) { m_handleHover = h; invalidate(); }
    }
    bool isHandleDragging() const { return m_handleDragActive; }

    void setOpen(bool o) {
        m_open = o;
        m_targetHeight = o ? m_userHeight : 0.0f;
    }
    void close() { setOpen(false); m_clip = nullptr; m_selectedNotes.clear(); }

    // ─── Measure / Layout ───────────────────────────────────────────────

    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({c.maxW, m_animatedHeight});
    }

    void syncGeometry() {
        m_px = m_bounds.x;
        m_py = m_bounds.y;
        m_pw = m_bounds.w;
        m_pianoX = m_px + kClipOpsW;
        m_gx = m_px + kClipOpsW + kPianoW;
        m_gy = m_py + kHandleHeight + kToolbarH + kRulerH;
        m_gw = std::max(0.0f, m_pw - kClipOpsW - kPianoW);
        const float velH = m_showVelocityLane ? kVelLaneH : 0.0f;
        m_gh = std::max(0.0f, m_bounds.h - kHandleHeight - kToolbarH - kRulerH - velH - kScrollbarH);
        m_velY = m_gy + m_gh;
    }

    void onLayout(Rect bounds, UIContext&) override {
        m_bounds = bounds;
        syncGeometry();
    }

    // Per-frame animation step — advances open/close height toward
    // m_targetHeight and invalidates the measure cache so the next
    // layout pass picks up the new height.
    //
    // Must be called once per frame (App::update does this). Without
    // this, fw2's measure cache (keyed on epoch + localVersion +
    // constraints) would short-circuit subsequent measure() calls and
    // freeze m_animatedHeight at its first sampled value — symptom:
    // panel opens to a tiny stub showing only the toolbar, and the
    // resize-handle drag has no visible effect because the cached
    // measure stays stale even as m_userHeight grows.
    //
    // Mirrors DetailPanelWidget::tick(), which solved the same bug.
    void tick() {
        const float prev = m_animatedHeight;
        updateAnimation();
        if (m_animatedHeight != prev) invalidate();
    }

    // ─── Rendering ──────────────────────────────────────────────────────

#ifdef YAWN_TEST_BUILD
    void render(UIContext&) override {}
#else
    void render(UIContext& ctx) override;
#endif

    // ─── Mouse events ───────────────────────────────────────────────────

#ifdef YAWN_TEST_BUILD
    bool onMouseDown(MouseEvent&) override { return false; }
#else
    bool onMouseDown(MouseEvent& e) override;
#endif

    bool handleRightClick(float mx, float my) {
        if (!m_open || !m_clip || !inGrid(mx, my)) return false;
        int hit = noteAt(mx, my);
        if (hit >= 0) deleteNote(hit);
        return true;
    }

#ifdef YAWN_TEST_BUILD
    bool onMouseMove(MouseMoveEvent&) override { return false; }
#else
    bool onMouseMove(MouseMoveEvent& e) override;
#endif

#ifdef YAWN_TEST_BUILD
    bool onMouseUp(MouseEvent&) override { return false; }
#else
    bool onMouseUp(MouseEvent& e) override;
#endif

    // ─── Scroll / Zoom ─────────────────────────────────────────────────

#ifdef YAWN_TEST_BUILD
    void handleScroll(float, float, bool = false, bool = false, float = -1.0f, float = -1.0f) {}
#else
    void handleScroll(float dx, float dy, bool ctrl = false, bool shift = false,
                      float mouseX = -1.0f, float mouseY = -1.0f);
#endif

    // ─── Keyboard ───────────────────────────────────────────────────────

#ifdef YAWN_TEST_BUILD
    bool handleKeyDown(int, bool = false) { return false; }
#else
    bool handleKeyDown(int key, bool ctrl = false);
#endif

private:
    // ─── Drag state ─────────────────────────────────────────────────────
    enum class Drag { None, Move, Resize, DrawLen, RubberBand, LoopStart, LoopEnd };

    void startMove(int /*idx*/) {
        m_dragMode = Drag::Move;
        // Save original positions for all selected notes
        m_origPositions.clear();
        for (int i : m_selectedNotes) {
            m_origPositions.push_back({m_clip->note(i).startBeat, m_clip->note(i).pitch});
        }
    }

    void startResize(int idx) {
        beginDragUndo("Resize Note");
        m_dragMode = Drag::Resize;
        m_origDur = m_clip->note(idx).duration;
    }

    void beginDragUndo(const char* desc) {
        if (m_clip && m_onCommitUndo) {
            m_dragBeforeClip = m_clip->clone();
            m_dragUndoDesc = desc ? desc : "Edit MIDI Clip";
        } else {
            m_dragBeforeClip.reset();
            m_dragUndoDesc.clear();
        }
    }

    void commitDragUndo(bool changed = true) {
        if (changed && m_dragBeforeClip && m_clip && m_onCommitUndo) {
            m_onCommitUndo(m_dragUndoDesc, m_clip, std::move(m_dragBeforeClip));
        }
        m_dragBeforeClip.reset();
        m_dragUndoDesc.clear();
        m_dragDidClone = false;
    }

    void commitSingleUndo(const char* desc, std::unique_ptr<midi::MidiClip> before) {
        if (before && m_clip && m_onCommitUndo) {
            m_onCommitUndo(desc ? desc : "Edit MIDI Clip", m_clip, std::move(before));
        }
    }

#ifdef YAWN_TEST_BUILD
    void finalizeRubberBand() {}
#else
    void finalizeRubberBand();
#endif

    // Shift key detection — use SDL in real builds, stub in test builds
#ifndef YAWN_TEST_BUILD
    bool isShiftHeld() const {
        return (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
    }
#else
    bool isShiftHeld() const { return false; }
#endif

    // ─── Rendering helpers ──────────────────────────────────────────────

#ifdef YAWN_TEST_BUILD
    void renderToolbar(UIContext&) {}
#else
    void renderToolbar(UIContext& ctx);
#endif

#ifdef YAWN_TEST_BUILD
    void renderPianoKeys(::yawn::ui::Renderer2D&, TextMetrics&) {}
#else
    void renderPianoKeys(::yawn::ui::Renderer2D& r, TextMetrics& tm);
#endif

#ifdef YAWN_TEST_BUILD
    void renderPianoKeyLabels(::yawn::ui::Renderer2D&, TextMetrics&) {}
#else
    void renderPianoKeyLabels(::yawn::ui::Renderer2D& r, TextMetrics& tm);
#endif

#ifdef YAWN_TEST_BUILD
    void renderGrid(::yawn::ui::Renderer2D&) {}
#else
    void renderGrid(::yawn::ui::Renderer2D& r);
#endif

#ifdef YAWN_TEST_BUILD
    void renderNotes(::yawn::ui::Renderer2D&) {}
#else
    void renderNotes(::yawn::ui::Renderer2D& r);
#endif

#ifdef YAWN_TEST_BUILD
    void renderClipBound(::yawn::ui::Renderer2D&) {}
#else
    void renderClipBound(::yawn::ui::Renderer2D& r);
#endif

#ifdef YAWN_TEST_BUILD
    void renderRubberBand(::yawn::ui::Renderer2D&) {}
#else
    void renderRubberBand(::yawn::ui::Renderer2D& r);
#endif

#ifdef YAWN_TEST_BUILD
    void renderPlayhead(::yawn::ui::Renderer2D&) {}
#else
    void renderPlayhead(::yawn::ui::Renderer2D& r);
#endif

#ifdef YAWN_TEST_BUILD
    void renderRuler(::yawn::ui::Renderer2D&, TextMetrics&) {}
#else
    void renderRuler(::yawn::ui::Renderer2D& r, TextMetrics& tm);
#endif

#ifdef YAWN_TEST_BUILD
    void renderClipOps(::yawn::ui::Renderer2D&, TextMetrics&) {}
#else
    void renderClipOps(::yawn::ui::Renderer2D& r, TextMetrics& tm);
#endif

#ifdef YAWN_TEST_BUILD
    void renderVelocityLane(::yawn::ui::Renderer2D&, TextMetrics&) {}
#else
    void renderVelocityLane(::yawn::ui::Renderer2D& r, TextMetrics& tm);
#endif

    bool handleVelocityLaneClick(float mx, float my) {
        if (!m_clip) return true;
        double beat = xToBeat(mx);
        int hitIdx = -1;
        for (int i = 0; i < m_clip->noteCount(); ++i) {
            const auto& n = m_clip->note(i);
            if (beat >= n.startBeat && beat < n.startBeat + n.duration) {
                hitIdx = i;
                break;
            }
        }
        if (hitIdx < 0) return true;

        beginDragUndo("Edit Velocity");

        float velFrac = 1.0f - std::clamp((my - m_velY - 2.0f) / (kVelLaneH - 4.0f), 0.0f, 1.0f);
        uint16_t newVel = static_cast<uint16_t>(std::clamp(velFrac * 65535.0f, 1.0f, 65535.0f));

        auto& hitNote = m_clip->note(hitIdx);
        float oldFrac = hitNote.velocity / 65535.0f;

        if (m_selectedNotes.count(hitIdx) && m_selectedNotes.size() > 1 && oldFrac > 0.0f) {
            float ratio = velFrac / oldFrac;
            for (int idx : m_selectedNotes) {
                if (idx >= 0 && idx < m_clip->noteCount()) {
                    auto& n = m_clip->note(idx);
                    float nf = (n.velocity / 65535.0f) * ratio;
                    n.velocity = static_cast<uint16_t>(std::clamp(nf * 65535.0f, 1.0f, 65535.0f));
                }
            }
        } else {
            hitNote.velocity = newVel;
        }
        noteVelocityEdited(newVel);   // last-set becomes the new default

        m_velDragging = true;
        m_velDragNoteIdx = hitIdx;
        m_velDragStartVel = velFrac;
        captureMouse();
        return true;
    }

#ifdef YAWN_TEST_BUILD
    void renderScrollbar(UIContext&) {}
#else
    void renderScrollbar(UIContext& ctx);
#endif

    // ─── Toolbar click ──────────────────────────────────────────────────

    bool handleToolbarClick(MouseEvent& e) {
        // Default-velocity control — drag up/down to set new-note velocity
        // (custom-drawn; the panel's mouse SM handles the drag, an fw2 knob
        // can't capture-drag through this panel).
        if (e.x >= m_velCtrlRect.x && e.x < m_velCtrlRect.x + m_velCtrlRect.w &&
            e.y >= m_velCtrlRect.y && e.y < m_velCtrlRect.y + m_velCtrlRect.h) {
            m_velCtrlDragging   = true;
            m_velCtrlStartY     = e.y;
            m_velCtrlStartVel16 = m_drawVelocity;
            captureMouse();
            return true;
        }

        // All toolbar buttons are fw2 widgets. Dispatch the fw2 event
        // directly with child-local lx/ly; the widget's gesture SM
        // handles capture via fw2::Widget::captureMouse().
        auto routeV2Btn = [&](Widget& w) -> bool {
            const auto& b = w.bounds();
            if (e.x < b.x || e.x >= b.x + b.w) return false;
            if (e.y < b.y || e.y >= b.y + b.h) return false;
            MouseEvent ce = e;
            ce.lx = e.x - b.x;
            ce.ly = e.y - b.y;
            w.dispatchMouseDown(ce);
            return true;
        };

        for (int i = 0; i < 3; ++i)
            if (routeV2Btn(m_toolBtns[i])) return true;
        for (int i = 0; i < 7; ++i)
            if (routeV2Btn(m_snapBtns[i])) return true;
        if (routeV2Btn(m_loopBtn))    return true;
        if (routeV2Btn(m_velBtn))     return true;
        if (routeV2Btn(m_followBtn))  return true;
        if (routeV2Btn(m_zoomInBtn))  return true;
        if (routeV2Btn(m_zoomOutBtn)) return true;
        return true;
    }

    bool handleRulerClick(float mx) {
        if (!m_clip) return true;
        double loopStart = m_clip->loopStartBeat();
        double loopEnd   = m_clip->lengthBeats();
        float startX = beatToX(loopStart);
        float endX   = beatToX(loopEnd);

        // Near loop start handle? (within 8px)
        if (std::abs(mx - startX) < 8.0f) {
            beginDragUndo("Edit Clip Loop");
            m_dragMode = Drag::LoopStart;
            captureMouse();
            return true;
        }
        // Near loop end handle?
        if (std::abs(mx - endX) < 8.0f) {
            beginDragUndo("Edit Clip Loop");
            m_dragMode = Drag::LoopEnd;
            captureMouse();
            return true;
        }
        return true;
    }

    bool handleClipOpsClick(float /*mx*/, float my) {
        if (!m_clip) return true;
        float btnH = 20.0f;
        float gap = 4.0f;
        float startY = m_gy + 6.0f;

        for (int i = 0; i < 6; ++i) {
            float by = startY + i * (btnH + gap);
            if (my >= by && my < by + btnH) {
                executeClipOp(i);
                return true;
            }
        }
        return true;
    }

    void executeClipOp(int op) {
        if (!m_clip) return;
        double loopStart = m_clip->loopStartBeat();
        double len = m_clip->lengthBeats();
        auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
        const char* undoDesc = nullptr;

        // All clip ops are structural (insert/erase/length), so they
        // run inside editClip on a clone that is then swapped in as the
        // new live clip. Selection is rebuilt afterwards against the
        // new m_clip via findNote (Dup is the only op that re-selects).
        switch (op) {
        case 0: { // Dup — duplicate selected notes
            if (m_selectedNotes.empty()) break;
            undoDesc = "Duplicate Notes";
            std::vector<midi::MidiNote> copies;
            double minBeat = 1e9, maxEndBeat = 0;
            for (int idx : m_selectedNotes) {
                auto n = m_clip->note(idx);
                minBeat = std::min(minBeat, n.startBeat);
                maxEndBeat = std::max(maxEndBeat, n.startBeat + n.duration);
                copies.push_back(n);
            }
            double shift = maxEndBeat - minBeat;
            if (shift <= 0) shift = snapVal();
            for (auto& n : copies) n.startBeat += shift;  // place duplicates
            editClip([&](midi::MidiClip& c) {
                for (auto& n : copies) {
                    c.addNote(n);
                    double end = n.startBeat + n.duration;
                    if (end > c.lengthBeats()) c.setLengthBeats(end);
                }
            });
            m_selectedNotes.clear();
            for (auto& n : copies) {
                int found = findNote(n.startBeat, n.pitch);
                if (found >= 0) m_selectedNotes.insert(found);
            }
            break;
        }
        case 1: { // x2 — double clip by repeating content
            undoDesc = "Double Clip";
            int count = m_clip->noteCount();
            double regionLen = len - loopStart;
            std::vector<midi::MidiNote> copies;
            for (int i = 0; i < count; ++i) {
                auto n = m_clip->note(i);
                if (n.startBeat >= loopStart && n.startBeat < len) {
                    n.startBeat += regionLen;
                    copies.push_back(n);
                }
            }
            editClip([&](midi::MidiClip& c) {
                for (auto& n : copies) c.addNote(n);
                c.setLengthBeats(len + regionLen);
            });
            m_selectedNotes.clear();
            break;
        }
        case 2: { // /2 — halve clip
            undoDesc = "Halve Clip";
            double newLen = loopStart + (len - loopStart) * 0.5;
            editClip([&](midi::MidiClip& c) {
                for (int i = c.noteCount() - 1; i >= 0; --i) {
                    if (c.note(i).startBeat >= newLen)
                        c.removeNote(i);
                }
                c.setLengthBeats(newLen);
            });
            m_selectedNotes.clear();
            break;
        }
        case 3: { // Rev — reverse note positions
            undoDesc = "Reverse Notes";
            int count = m_clip->noteCount();
            std::vector<midi::MidiNote> notes;
            for (int i = 0; i < count; ++i)
                notes.push_back(m_clip->note(i));
            editClip([&](midi::MidiClip& c) {
                while (c.noteCount() > 0)
                    c.removeNote(c.noteCount() - 1);
                for (auto& n : notes) {
                    n.startBeat = len - (n.startBeat + n.duration);
                    if (n.startBeat < 0) n.startBeat = 0;
                    c.addNote(n);
                }
            });
            m_selectedNotes.clear();
            break;
        }
        case 4: // Clr — clear all notes
            if (m_clip->noteCount() == 0) break;
            undoDesc = "Clear Notes";
            editClip([&](midi::MidiClip& c) {
                while (c.noteCount() > 0)
                    c.removeNote(c.noteCount() - 1);
            });
            m_selectedNotes.clear();
            break;
        case 5: { // Set 1.1.1 here — crop clip to loop start
            if (loopStart <= 0) break;
            undoDesc = "Crop Clip";
            editClip([&](midi::MidiClip& c) {
                // Remove notes that end before loop start
                for (int i = c.noteCount() - 1; i >= 0; --i) {
                    const auto& n = c.note(i);
                    if (n.startBeat + n.duration <= loopStart)
                        c.removeNote(i);
                }
                // Shift all remaining notes back by loopStart
                for (int i = 0; i < c.noteCount(); ++i) {
                    auto& n = c.note(i);
                    n.startBeat = std::max(0.0, n.startBeat - loopStart);
                }
                // Shift CC events: collect, remove, re-add shifted
                std::vector<midi::MidiCCEvent> keptCCs;
                for (int i = 0; i < c.ccCount(); ++i) {
                    auto cc = c.ccEvent(i);
                    if (cc.beat >= loopStart) {
                        cc.beat -= loopStart;
                        keptCCs.push_back(cc);
                    }
                }
                while (c.ccCount() > 0)
                    c.removeCC(c.ccCount() - 1);
                for (auto& cc : keptCCs)
                    c.addCC(cc);
                // Adjust clip length and reset loop start
                c.setLengthBeats(std::max(0.25, len - loopStart));
                c.setLoopStartBeat(0);
            });
            m_selectedNotes.clear();
            break;
        }
        }
        if (undoDesc)
            commitSingleUndo(undoDesc, std::move(before));
        if (m_onLengthChanged) m_onLengthChanged();
    }

    // ─── Coordinate conversion ──────────────────────────────────────────

    float  beatToX(double b)  const { return m_gx + static_cast<float>(b * m_pxBeat) - m_scrollX; }
    double xToBeat(float x)   const { return (x - m_gx + m_scrollX) / m_pxBeat; }
    // pitchToY: drum mode uses the slot index (0=bottom = Kick, 7=top
    // = Tamb) so the 8 drum notes occupy a contiguous visual block
    // regardless of the actual MIDI gaps between them. Pitches that
    // aren't part of the drum kit return a far-off-screen Y so any
    // stray notes (e.g. clip authored externally with extra pitches)
    // simply don't render in drum mode rather than causing havoc.
    float  pitchToY(int p)    const {
        if (m_drumMode) {
            const int s = pitchToDrumSlot(p);
            if (s < 0) return -1e6f;
            return m_gy + (drumRowCount() - 1 - s) * m_rowH - m_scrollY;
        }
        return m_gy + (127 - p) * m_rowH - m_scrollY;
    }
    // yToPitch: uses std::floor so fractional/negative offsets never
    // truncate toward zero and shift rows vertically.
    int    yToPitch(float y)  const {
        if (m_drumMode) {
            const int rows = drumRowCount();
            int s = (rows - 1) -
                static_cast<int>(std::floor((y - m_gy + m_scrollY) / m_rowH));
            if (s < 0 || s >= rows) return -1;
            return drumSlotToPitch(s);
        }
        return 127 - static_cast<int>(std::floor((y - m_gy + m_scrollY) / m_rowH));
    }

    bool inPanel(float x, float y) const {
        return x >= m_px && x < m_px + m_pw && y >= m_py && y < m_py + m_bounds.h;
    }
    bool inGrid(float x, float y) const {
        return x >= m_gx && x < m_gx + m_gw && y >= m_gy && y < m_gy + m_gh;
    }

    // ─── Music helpers ──────────────────────────────────────────────────

    static bool isBlack(int p) {
        int n = p % 12;
        return n == 1 || n == 3 || n == 6 || n == 8 || n == 10;
    }

    double beatsPerBar() const {
        if (!m_transport) return 4.0;
        return m_transport->numerator() * (4.0 / m_transport->denominator());
    }

    double snapVal() const {
        switch (m_snap) {
            case Snap::Quarter:          return 1.0;
            case Snap::Eighth:           return 0.5;
            case Snap::Sixteenth:        return 0.25;
            case Snap::ThirtySecond:     return 0.125;
            case Snap::QuarterTriplet:   return 2.0 / 3.0;
            case Snap::EighthTriplet:    return 1.0 / 3.0;
            case Snap::SixteenthTriplet: return 1.0 / 6.0;
        }
        return 0.25;
    }

    double snapBeat(double b) const {
        double s = snapVal();
        return std::round(b / s) * s;
    }
    // Floor variant — places a value at the START of the cell that
    // contains b, regardless of where in the cell. Use for click-to-
    // place gestures (drawing a new note); the round-to-nearest
    // snapBeat above is for drag-snap behaviour where landing on the
    // closest gridline reads more naturally.
    double snapBeatFloor(double b) const {
        double s = snapVal();
        return std::floor(b / s) * s;
    }

    float maxBeats() const {
        double len = m_clip ? m_clip->lengthBeats() : 4.0;
        return static_cast<float>(std::max(len + 4.0, 8.0));
    }

    // ─── Note operations ────────────────────────────────────────────────

    int noteAt(float mx, float my) const {
        if (!m_clip) return -1;
        double beat = xToBeat(mx);
        int pitch = yToPitch(my);
        for (int i = 0; i < m_clip->noteCount(); ++i) {
            const auto& n = m_clip->note(i);
            if (n.pitch == pitch &&
                beat >= n.startBeat && beat < n.startBeat + n.duration)
                return i;
        }
        return -1;
    }

    bool nearRightEdge(float mx, int idx) const {
        if (idx < 0 || !m_clip) return false;
        const auto& n = m_clip->note(idx);
        float rx = beatToX(n.startBeat + n.duration);
        return std::abs(mx - rx) < 6.0f;
    }

    // Apply a STRUCTURAL mutation (note/CC insert or erase, length
    // change) to the edited clip without racing the audio thread. The
    // audio thread reads the live clip's note vector every buffer; an
    // in-place insert/erase reallocates or shifts it under the reader →
    // use-after-free (the crash in MidiClipEngine::scanAndEmit). So we
    // mutate a private clone and hand it to the host, which swaps it in
    // as the new live clip (old one retired via the clip graveyard) and
    // re-points the audio engine. m_clip is updated to the new live
    // clip, preserving the pointer-identity coupling App relies on
    // (stale-clip sweep, playhead forwarding).
    //
    // In a host-less build (unit tests, no callback wired) we fall back
    // to mutating in place — there is no audio thread to race there.
    //
    // NOTE: continuous drag handlers that only rewrite fields of
    // existing notes (move/resize/velocity) do NOT go through here —
    // field writes can't reallocate the vector, so they can't fault.
    template <class Fn>
    void editClip(Fn&& fn) {
        if (!m_clip) return;
        if (m_onReplaceClip) {
            std::unique_ptr<midi::MidiClip> nc = m_clip->clone();
            fn(*nc);
            if (midi::MidiClip* live = m_onReplaceClip(m_clip, std::move(nc)))
                m_clip = live;
        } else {
            fn(*m_clip);
        }
    }

    void createNote(double beat, int pitch) {
        if (!m_clip || pitch < 0 || pitch > 127) return;
        midi::MidiNote n{};
        n.startBeat = beat;
        n.duration  = snapVal();
        n.pitch     = static_cast<uint8_t>(pitch);
        n.velocity  = m_drawVelocity;
        bool extended = false;
        editClip([&](midi::MidiClip& c) {
            c.addNote(n);
            double end = n.startBeat + n.duration;
            if (end > c.lengthBeats()) { c.setLengthBeats(end); extended = true; }
        });
        int found = findNote(beat, pitch);
        m_selectedNotes.clear();
        if (found >= 0) m_selectedNotes.insert(found);
        if (extended && m_onLengthChanged) m_onLengthChanged();
    }

    void deleteNote(int idx) {
        if (!m_clip || idx < 0 || idx >= m_clip->noteCount()) return;
        auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
        editClip([&](midi::MidiClip& c) { c.removeNote(idx); });
        commitSingleUndo("Delete Note", std::move(before));
        // Renumber selection: remove idx, shift down indices > idx
        std::set<int> updated;
        for (int s : m_selectedNotes) {
            if (s == idx) continue;
            updated.insert(s > idx ? s - 1 : s);
        }
        m_selectedNotes = std::move(updated);
    }

    int findNote(double beat, int pitch) const {
        if (!m_clip) return -1;
        for (int i = 0; i < m_clip->noteCount(); ++i) {
            const auto& n = m_clip->note(i);
            if (n.pitch == pitch && std::abs(n.startBeat - beat) < 0.001)
                return i;
        }
        return -1;
    }

    void autoExtend(const midi::MidiNote& n) {
        if (!m_clip) return;
        double end = n.startBeat + n.duration;
        if (end > m_clip->lengthBeats()) {
            m_clip->setLengthBeats(end);
            if (m_onLengthChanged) m_onLengthChanged();
        }
    }

    // ─── Scroll clamping ────────────────────────────────────────────────

    void clampScroll() {
        float gh = m_gh > 0 ? m_gh : 276.0f;
        float gw = m_gw > 0 ? m_gw : 800.0f;
        // Drum mode: total visible "pitch" range is just the 8 drums,
        // which usually fits the grid height entirely — clamp to 0
        // so vertical scroll is a no-op (no scroll bar / scroll bias).
        const int pitchRows = m_drumMode ? drumRowCount() : kNPitch;
        float totalH = pitchRows * m_rowH;
        m_scrollY = std::clamp(m_scrollY, 0.0f, std::max(0.0f, totalH - gh));
        float totalW = maxBeats() * m_pxBeat;
        m_scrollX = std::clamp(m_scrollX, 0.0f, std::max(0.0f, totalW - gw));
    }

    void centerOnContent() {
        if (m_drumMode) {
            // Drum mode: 8 rows fit the grid; just pin scroll to 0.
            m_scrollY = 0;
            m_scrollX = 0;
            clampScroll();
            return;
        }
        if (!m_clip || m_clip->noteCount() == 0) {
            // Center on C4–C5 area
            float gh = m_gh > 0 ? m_gh : 276.0f;
            m_scrollY = (127 - 72) * m_rowH - gh / 2.0f;
            m_scrollX = 0;
            clampScroll();
            return;
        }
        int minP = 127, maxP = 0;
        for (int i = 0; i < m_clip->noteCount(); ++i) {
            int p = m_clip->note(i).pitch;
            minP = std::min(minP, p);
            maxP = std::max(maxP, p);
        }
        int midP = (minP + maxP) / 2;
        float gh = m_gh > 0 ? m_gh : 276.0f;
        m_scrollY = (127 - midP) * m_rowH - gh / 2.0f;
        m_scrollX = 0;
        clampScroll();
    }

    // ─── Members ────────────────────────────────────────────────────────

    midi::MidiClip*          m_clip      = nullptr;
    const audio::Transport*  m_transport = nullptr;
    int   m_trackIdx  = 0;
    Source m_source   = Source::Session;
    LengthChangedCallback m_onLengthChanged;
    ReplaceClipCallback   m_onReplaceClip;
    CommitUndoCallback    m_onCommitUndo;
    std::unique_ptr<midi::MidiClip> m_dragBeforeClip;
    std::string                     m_dragUndoDesc;
    bool                            m_dragDidClone = false;
    bool  m_open      = false;
    double m_playBeat  = 0.0;
    bool  m_midiPlaying = false;

    // Resizable panel height (user-adjustable via handle drag)
    float m_userHeight = kDefaultHeight;

    // Handle drag state
    bool  m_handleDragActive = false;
    bool  m_handleHover      = false;   // set by App's central cursor logic
    float m_handleDragStartY = 0;
    float m_handleDragStartH = 0;
    std::chrono::steady_clock::time_point m_lastHandleClickTime{};

    // Animation state for smooth height transitions
    mutable float m_animatedHeight = 0.0f;
    float         m_targetHeight   = 0.0f;

    void updateAnimation() const {
        constexpr float kSpeed = 0.2f;
        m_animatedHeight += (m_targetHeight - m_animatedHeight) * kSpeed;
        if (std::abs(m_animatedHeight - m_targetHeight) < 0.5f)
            m_animatedHeight = m_targetHeight;
    }

    Tool  m_tool      = Tool::Draw;
    Snap  m_snap      = Snap::Sixteenth;

    float m_scrollX   = 0.0f;
    float m_scrollY   = 0.0f;
    float m_pxBeat    = 80.0f;
    float m_rowH      = 10.0f;

    std::set<int> m_selectedNotes;
    Drag  m_dragMode  = Drag::None;
    float m_dragStartX = 0, m_dragStartY = 0;
    double m_origDur = 0;

    // Multi-note move: original positions for all selected notes
    struct OrigNote { double beat; uint8_t pitch; };
    std::vector<OrigNote> m_origPositions;

    // Rubber-band selection state
    bool  m_rubberBanding = false;
    bool  m_rubberShiftHeld = false;
    float m_rubberStartX = 0, m_rubberStartY = 0;
    float m_rubberEndX = 0,   m_rubberEndY = 0;

    // Cached layout
    float m_px = 0, m_py = 0, m_pw = 0;
    float m_gx = 0, m_gy = 0, m_gw = 0, m_gh = 0;
    float m_pianoX = 0;

    // Toolbar widgets
    static constexpr float kToolBtnW    = 60.0f;
    static constexpr float kSnapBtnW    = 44.0f;
    static constexpr float kFollowBtnW  = 52.0f;
    static constexpr float kTripletBtnW = 32.0f;
    static constexpr float kLoopBtnW    = 50.0f;
    static constexpr float kVelBtnW     = 40.0f;
    static constexpr float kZoomBtnW    = 28.0f;

    FwToggle m_toolBtns[3];
    FwToggle m_snapBtns[7];
    Label    m_snapLabel;
    FwToggle m_loopBtn;
    FwToggle m_velBtn;
    FwToggle m_followBtn;
    FwButton m_zoomInBtn;
    FwButton m_zoomOutBtn;

    Label        m_clipNameLabel;
    FwScrollBar  m_scrollbar;

    // Clip ops button Y positions
    float m_clipOpsBtnY[6] = {};

    // Follow playhead
    bool  m_followPlayhead = false;

    // Piano-keys column drag gestures:
    //   Ctrl+drag   → vertical zoom (row height)
    //   Plain drag  → vertical scroll (pan the note grid up / down)
    bool  m_pianoKeyDragging = false;
    float m_pianoKeyDragStartY = 0;
    float m_pianoKeyDragStartRowH = 0;
    bool  m_pianoKeyScrolling = false;
    float m_pianoKeyScrollStartY = 0;
    float m_pianoKeyScrollStartScrollY = 0;

    // Velocity lane
    bool  m_showVelocityLane = true;
    float m_velY = 0;
    bool  m_velDragging = false;
    int   m_velDragNoteIdx = -1;
    float m_velDragStartVel = 0;

    // Default new-note velocity (16-bit; ~100/127 by default) + the
    // toolbar control that drags it.
    uint16_t m_drawVelocity      = static_cast<uint16_t>(100) << 9;
    Rect     m_velCtrlRect{};
    bool     m_velCtrlDragging   = false;
    float    m_velCtrlStartY     = 0.0f;
    int      m_velCtrlStartVel16 = 0;
    std::function<void(int)> m_onDrawVelocityChanged;

    // "Follow last set": a velocity-lane edit becomes the new default.
    void noteVelocityEdited(uint16_t vel16) {
        m_drawVelocity = vel16;
        if (m_onDrawVelocityChanged) m_onDrawVelocityChanged(drawVelocity());
    }

    // Clone currently selected notes in place (for Ctrl+drag cloning)
    // and switch selection to the fresh clones so the subsequent Move
    // drag moves the clones while leaving the originals untouched.
    int cloneSelectionInPlace(int primaryHit) {
        if (!m_clip || m_selectedNotes.empty()) return primaryHit;
        std::vector<midi::MidiNote> clones;
        clones.reserve(m_selectedNotes.size());
        midi::MidiNote primaryNote = m_clip->note(primaryHit);
        for (int idx : m_selectedNotes) {
            if (idx >= 0 && idx < m_clip->noteCount())
                clones.push_back(m_clip->note(idx));
        }
        editClip([&](midi::MidiClip& c) {
            for (const auto& n : clones) c.addNote(n);
        });
        m_selectedNotes.clear();
        int newPrimary = primaryHit;
        for (const auto& cn : clones) {
            int found = -1;
            for (int i = m_clip->noteCount() - 1; i >= 0; --i) {
                if (m_selectedNotes.count(i)) continue;
                const auto& n = m_clip->note(i);
                if (n.pitch == cn.pitch &&
                    std::abs(n.startBeat - cn.startBeat) < 1e-6 &&
                    std::abs(n.duration - cn.duration) < 1e-6) {
                    found = i;
                    break;
                }
            }
            if (found >= 0) {
                m_selectedNotes.insert(found);
                if (cn.pitch == primaryNote.pitch &&
                    std::abs(cn.startBeat - primaryNote.startBeat) < 1e-6) {
                    newPrimary = found;
                }
            }
        }
        return newPrimary;
    }

    // Drum mode flag + custom rows (DrumSynth, DrumRack, DrumSlop).
    bool  m_drumMode = false;
    std::vector<DrumRow> m_drumRows;
};

} // namespace fw2
} // namespace ui
} // namespace yawn
