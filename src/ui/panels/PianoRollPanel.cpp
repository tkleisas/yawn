// PianoRollPanel.cpp — rendering and event implementations (fw2).
// Split from PianoRollPanel.h to keep rendering code out of the header.
// This file is only compiled in the main exe build (not test builds).
//
// Migrated from v1 fw::Widget to fw2::Widget. Paint helpers take
// fw2::TextMetrics instead of v1 Font; mouse/scroll events use fw2
// types directly; capturedWidget() is the single source of truth for
// drag routing (no more m_v2Dragging shadow pointer).

#include "PianoRollPanel.h"
#include "../Renderer.h"
#include "ui/framework/v2/Theme.h"
#include "util/Logger.h"

namespace yawn {
namespace ui {
namespace fw2 {

void PianoRollPanel::render(UIContext& ctx) {
    if (!isVisible()) return;
    if (m_animatedHeight < 1.0f || !m_clip) return;
    if (!ctx.renderer || !ctx.textMetrics) return;
    auto& r  = *ctx.renderer;
    auto& tm = *ctx.textMetrics;

    syncGeometry();

    // Follow playhead
    if (m_followPlayhead && m_midiPlaying && m_clip) {
        double clipLen = m_clip->lengthBeats();
        if (clipLen > 0) {
            double beat = std::fmod(m_playBeat, clipLen);
            if (beat < 0) beat += clipLen;
            float beatPx = static_cast<float>(beat * m_pxBeat);
            // Keep playhead in the middle third of the view
            if (beatPx - m_scrollX > m_gw * 0.8f || beatPx - m_scrollX < m_gw * 0.1f) {
                m_scrollX = std::max(0.0f, beatPx - m_gw * 0.3f);
                clampScroll();
            }
        }
    }

    r.pushClip(m_px, m_py, m_pw, m_animatedHeight);

    r.drawRect(m_px, m_py, m_pw, m_bounds.h, theme().palette.background);

    // Resize handle strip — same hover/drag states as the ContentGrid
    // divider (brighten on hover, accent while dragging), plus a
    // full-width groove line so the whole strip reads as draggable,
    // not just the center dots.
    {
        const Color barCol = m_handleDragActive ? Color{255, 165, 0}
                           : m_handleHover      ? Color{80, 80, 90}
                                                 : Color{55, 55, 60};
        r.drawRect(m_px, m_py, m_pw, kHandleHeight, barCol);
        float cx = m_px + m_pw * 0.5f;
        float cy = m_py + kHandleHeight * 0.5f;
        const Color lineCol = m_handleDragActive ? Color{255, 210, 140}
                            : m_handleHover      ? Color{120, 120, 128}
                                                  : Color{75, 75, 82};
        r.drawRect(m_px + 6.0f, cy - 0.5f, m_pw - 12.0f, 1.0f, lineCol);
        const Color dotCol = m_handleDragActive ? Color{40, 30, 10}
                                                 : Color{120, 120, 128};
        float dotR = 1.0f;
        float spacing = 6.0f;
        r.drawRect(cx - spacing - dotR, cy - dotR, dotR * 2, dotR * 2, dotCol);
        r.drawRect(cx - dotR,            cy - dotR, dotR * 2, dotR * 2, dotCol);
        r.drawRect(cx + spacing - dotR, cy - dotR, dotR * 2, dotR * 2, dotCol);
    }

    renderToolbar(ctx);

    renderRuler(r, tm);

    r.pushClip(m_gx, m_gy, m_gw, m_gh);
    renderGrid(r);
    renderNotes(r);
    renderClipBound(r);
    renderRubberBand(r);
    renderPlayhead(r);
    r.popClip();

    r.pushClip(m_pianoX, m_gy, kPianoW, m_gh);
    renderPianoKeys(r, tm);
    r.popClip();
    renderPianoKeyLabels(r, tm);

    if (m_showVelocityLane)
        renderVelocityLane(r, tm);
    renderScrollbar(ctx);
    renderClipOps(r, tm);

    r.drawRect(m_px, m_py, m_pw, 1, Color{60, 60, 65});

    r.popClip();
}

bool PianoRollPanel::onMouseDown(MouseEvent& e) {
    if (!m_open || !m_clip) return false;
    syncGeometry();
    float mx = e.x, my = e.y;
    if (!inPanel(mx, my)) return false;

    if (my >= m_py && my < m_py + kHandleHeight) {
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - m_lastHandleClickTime).count();
        if (elapsed < 300) {
            setOpen(!m_open);
            m_lastHandleClickTime = {};
            return true;
        }
        m_lastHandleClickTime = now;
        m_handleDragActive = true;
        m_handleDragStartY = my;
        m_handleDragStartH = m_userHeight;
        captureMouse();
        return true;
    }

    if (my >= m_py + kHandleHeight && my < m_py + kHandleHeight + kToolbarH) {
        LOG_DEBUG("UI", "PianoRoll toolbar click at (%.0f, %.0f) py=%.0f toolbarH=%.0f",
                    mx, my, m_py, kToolbarH);
        return handleToolbarClick(e);
    }

    {
        float rulerY = m_py + kHandleHeight + kToolbarH;
        if (my >= rulerY && my < rulerY + kRulerH && mx >= m_gx && mx < m_gx + m_gw) {
            return handleRulerClick(mx);
        }
    }

    if (mx >= m_px && mx < m_px + kClipOpsW && my >= m_gy && my < m_gy + m_gh) {
        return handleClipOpsClick(mx, my);
    }

    // Piano-keys column:
    //   Ctrl+drag → vertical zoom (row height)
    //   plain drag → vertical scroll (for users without a scrollwheel)
    if (mx >= m_pianoX && mx < m_pianoX + kPianoW && my >= m_gy && my < m_gy + m_gh) {
        const bool ctrl = (e.modifiers & ModifierKey::Ctrl) != 0;
        if (ctrl) {
            m_pianoKeyDragging      = true;
            m_pianoKeyDragStartY    = my;
            m_pianoKeyDragStartRowH = m_rowH;
        } else {
            m_pianoKeyScrolling          = true;
            m_pianoKeyScrollStartY       = my;
            m_pianoKeyScrollStartScrollY = m_scrollY;
        }
        captureMouse();
        return true;
    }

    if (mx < m_gx) return true;

    if (m_showVelocityLane && my >= m_velY && my < m_velY + kVelLaneH && mx >= m_gx && mx < m_gx + m_gw) {
        return handleVelocityLaneClick(mx, my);
    }

    {
        float velH = m_showVelocityLane ? kVelLaneH : 0.0f;
        float sbY = m_gy + m_gh + velH;
        if (my >= sbY && my < sbY + kScrollbarH && mx >= m_gx && mx < m_gx + m_gw) {
            // fw2 scrollbar — dispatch through its own gesture SM, which
            // calls captureMouse() itself if the thumb is grabbed.
            const auto& sb = m_scrollbar.bounds();
            MouseEvent se = e;
            se.lx = e.x - sb.x;
            se.ly = e.y - sb.y;
            m_scrollbar.dispatchMouseDown(se);
            return true;
        }
    }

    if (!inGrid(mx, my)) return false;

    // Click-to-place: floor the cursor's beat to the start of its
    // cell so a click anywhere inside cell N draws a note in cell N
    // (was rounding to nearest, which sent clicks past the cell
    // midpoint into the next cell). Drag-snap below still uses
    // snapBeat (round-to-nearest) for the gestures that read better.
    double beat = snapBeatFloor(xToBeat(mx));
    int pitch = yToPitch(my);
    if (pitch < 0 || pitch > 127 || beat < 0) return true;

    m_dragStartX = mx;
    m_dragStartY = my;

    const bool ctrl  = (e.modifiers & ModifierKey::Ctrl) != 0;
    const bool shift = (e.modifiers & ModifierKey::Shift) != 0 || isShiftHeld();

    // Right-click on a note deletes it immediately (FL Studio workflow).
    if (e.button == MouseButton::Right) {
        int hit = noteAt(mx, my);
        if (hit >= 0) deleteNote(hit);
        return true;
    }

    if (m_tool == Tool::Draw) {
        int hit = noteAt(mx, my);
        if (hit >= 0) {
            if (e.clickCount >= 2 && !ctrl && !shift) {
                deleteNote(hit);
                return true;
            }
            if (shift) {
                if (m_selectedNotes.count(hit)) m_selectedNotes.erase(hit);
                else                            m_selectedNotes.insert(hit);
            } else if (!m_selectedNotes.count(hit)) {
                m_selectedNotes = {hit};
            }
            if (nearRightEdge(mx, hit) && m_selectedNotes.size() == 1 && !ctrl) {
                startResize(hit);
                captureMouse();
            } else if (!m_selectedNotes.empty()) {
                beginDragUndo(ctrl ? "Duplicate Notes" : "Move Notes");
                m_dragDidClone = ctrl;
                if (ctrl) hit = cloneSelectionInPlace(hit);
                startMove(hit);
                captureMouse();
            }
        } else {
            beginDragUndo("Draw Note");
            createNote(beat, pitch);
            m_dragMode = Drag::DrawLen;
            captureMouse();
        }
    } else if (m_tool == Tool::Select) {
        int hit = noteAt(mx, my);
        if (hit >= 0) {
            if (shift) {
                if (m_selectedNotes.count(hit))
                    m_selectedNotes.erase(hit);
                else
                    m_selectedNotes.insert(hit);
            } else {
                if (!m_selectedNotes.count(hit))
                    m_selectedNotes = {hit};
            }
            if (nearRightEdge(mx, hit) && m_selectedNotes.size() == 1 && !ctrl) {
                startResize(hit);
                captureMouse();
            } else if (!m_selectedNotes.empty()) {
                beginDragUndo(ctrl ? "Duplicate Notes" : "Move Notes");
                m_dragDidClone = ctrl;
                if (ctrl) hit = cloneSelectionInPlace(hit);
                startMove(hit);
                captureMouse();
            }
        } else if (e.clickCount >= 2) {
            // Double-click empty cell in Select mode creates a note (Ableton style).
            beginDragUndo("Draw Note");
            createNote(beat, pitch);
            m_dragMode = Drag::DrawLen;
            captureMouse();
        } else {
            if (!shift)
                m_selectedNotes.clear();
            m_rubberBanding = true;
            m_rubberShiftHeld = shift;
            m_rubberStartX = mx; m_rubberStartY = my;
            m_rubberEndX = mx;   m_rubberEndY = my;
            m_dragMode = Drag::RubberBand;
            captureMouse();
        }
    } else if (m_tool == Tool::Erase) {
        int hit = noteAt(mx, my);
        if (hit >= 0) deleteNote(hit);
    }

    return true;
}

bool PianoRollPanel::onMouseMove(MouseMoveEvent& e) {
    if (!m_open || !m_clip) return false;
    float mx = e.x, my = e.y;

    // Some fw2 child (toolbar button/toggle, scrollbar thumb) captured
    // the mouse — forward the move to it with child-local coords so its
    // gesture SM can continue the drag across our bounds.
    if (Widget* cap = capturedWidget(); cap && cap != this) {
        const Rect& cb = cap->bounds();
        bool inside = cb.x >= m_bounds.x && cb.x + cb.w <= m_bounds.x + m_bounds.w
                   && cb.y >= m_bounds.y && cb.y + cb.h <= m_bounds.y + m_bounds.h;
        if (inside) {
            MouseMoveEvent ce = e;
            ce.lx = e.x - cb.x;
            ce.ly = e.y - cb.y;
            cap->dispatchMouseMove(ce);
            return true;
        }
    }

    if (m_handleDragActive) {
        float delta = m_handleDragStartY - my;
        m_userHeight = std::clamp(
            m_handleDragStartH + delta, kMinPanelH, kMaxPanelH);
        m_targetHeight = m_userHeight;
        // 1:1 user-driven resize should snap, not animate — the
        // 20%/frame lerp in updateAnimation would feel like the
        // handle is sliding through molasses on a pointer drag.
        m_animatedHeight = m_userHeight;
        invalidate();
        return true;
    }

    if (m_pianoKeyDragging) {
        float delta = m_pianoKeyDragStartY - my;  // drag up = increase
        m_rowH = std::clamp(m_pianoKeyDragStartRowH + delta * 0.05f, kMinRowH, kMaxRowH);
        return true;
    }

    if (m_pianoKeyScrolling) {
        // Pointer moves down → content should follow the hand, revealing
        // higher pitches (i.e. m_scrollY decreases). 1:1 drag-to-scroll
        // feels natural for panning.
        float delta = my - m_pianoKeyScrollStartY;
        m_scrollY = m_pianoKeyScrollStartScrollY - delta;
        clampScroll();
        return true;
    }

    if (m_dragMode == Drag::LoopStart || m_dragMode == Drag::LoopEnd) {
        if (m_clip) {
            // Auto-scroll when dragging near edges
            float edgeZone = 30.0f;
            float scrollSpeed = 4.0f;
            if (mx > m_gx + m_gw - edgeZone) {
                m_scrollX += scrollSpeed;
                clampScroll();
            } else if (mx < m_gx + edgeZone && m_scrollX > 0) {
                m_scrollX = std::max(0.0f, m_scrollX - scrollSpeed);
            }
            double beat = snapBeat(std::max(0.0, xToBeat(mx)));
            if (m_dragMode == Drag::LoopStart) {
                if (beat < m_clip->lengthBeats())
                    m_clip->setLoopStartBeat(beat);
            } else {
                double minEnd = m_clip->loopStartBeat() + snapVal();
                m_clip->setLengthBeats(std::max(minEnd, beat));
                if (m_onLengthChanged) m_onLengthChanged();
            }
        }
        return true;
    }

    // Velocity-lane drag lives outside the m_dragMode enum (it has its
    // own m_velDragging flag) so check it BEFORE the early-out below
    // — otherwise dragging a velocity bar after initial click does
    // nothing.
    if (m_velDragging && m_clip) {
        float velFrac = 1.0f - std::clamp((my - m_velY - 2.0f) / (kVelLaneH - 4.0f), 0.0f, 1.0f);
        uint16_t newVel = static_cast<uint16_t>(std::clamp(velFrac * 65535.0f, 1.0f, 65535.0f));
        if (m_velDragNoteIdx >= 0 && m_velDragNoteIdx < m_clip->noteCount()) {
            float oldFrac = m_velDragStartVel;
            if (m_selectedNotes.count(m_velDragNoteIdx) && m_selectedNotes.size() > 1 && oldFrac > 0.0f) {
                float ratio = velFrac / oldFrac;
                for (int idx : m_selectedNotes) {
                    if (idx >= 0 && idx < m_clip->noteCount()) {
                        auto& n = m_clip->note(idx);
                        float nf = (n.velocity / 65535.0f) * ratio;
                        n.velocity = static_cast<uint16_t>(std::clamp(nf * 65535.0f, 1.0f, 65535.0f));
                    }
                }
                m_velDragStartVel = velFrac;
            } else {
                m_clip->note(m_velDragNoteIdx).velocity = newVel;
            }
        }
        noteVelocityEdited(newVel);   // last-dragged velocity → new default
        return true;
    }

    // Toolbar default-velocity control drag (vertical): up = louder.
    if (m_velCtrlDragging) {
        float dy = m_velCtrlStartY - my;
        int v16 = m_velCtrlStartVel16 + static_cast<int>(dy * 512.0f);
        m_drawVelocity = static_cast<uint16_t>(std::clamp(v16, 512, 65535));
        if (m_onDrawVelocityChanged) m_onDrawVelocityChanged(drawVelocity());
        return true;
    }

    if (m_dragMode == Drag::None) return false;

    if (m_dragMode == Drag::DrawLen && !m_selectedNotes.empty()) {
        int idx = *m_selectedNotes.begin();
        double curBeat = snapBeat(xToBeat(mx));
        auto& n = m_clip->note(idx);
        double newDur = curBeat - n.startBeat;
        n.duration = std::max(snapVal(), newDur);
        autoExtend(n);
    } else if (m_dragMode == Drag::Move && !m_selectedNotes.empty()) {
        double beatDelta = xToBeat(mx) - xToBeat(m_dragStartX);
        // In drum mode, pitches are non-contiguous (36/38/39/41/...),
        // so a raw pitchDelta scalar would skip rows. We compute a
        // *slot* delta (rows in the drum strip) instead and remap
        // each note's slot when applying. In normal mode this falls
        // back to the original pitch arithmetic.
        int slotDelta = 0;
        int pitchDelta = 0;
        if (m_drumMode) {
            const int rows = drumRowCount();
            int curSlot = (rows - 1) -
                static_cast<int>(std::floor((my - m_gy + m_scrollY) / m_rowH));
            int origSlot = (rows - 1) -
                static_cast<int>(std::floor((m_dragStartY - m_gy + m_scrollY) / m_rowH));
            slotDelta = curSlot - origSlot;
        } else {
            pitchDelta = yToPitch(my) - yToPitch(m_dragStartY);
        }
        int i = 0;
        for (int idx : m_selectedNotes) {
            if (i < static_cast<int>(m_origPositions.size())) {
                auto& n = m_clip->note(idx);
                n.startBeat = snapBeat(std::max(0.0, m_origPositions[i].beat + beatDelta));
                if (m_drumMode) {
                    int origSlot = pitchToDrumSlot(m_origPositions[i].pitch);
                    if (origSlot >= 0) {
                        int newSlot = std::clamp(origSlot + slotDelta,
                                                  0, drumRowCount() - 1);
                        n.pitch = static_cast<uint8_t>(drumSlotToPitch(newSlot));
                    }
                } else {
                    int np = static_cast<int>(m_origPositions[i].pitch) + pitchDelta;
                    n.pitch = static_cast<uint8_t>(std::clamp(np, 0, 127));
                }
            }
            ++i;
        }
    } else if (m_dragMode == Drag::Resize && !m_selectedNotes.empty()) {
        int idx = *m_selectedNotes.begin();
        double beatDelta = xToBeat(mx) - xToBeat(m_dragStartX);
        auto& n = m_clip->note(idx);
        double newEnd = snapBeat(n.startBeat + m_origDur + beatDelta);
        n.duration = std::max(snapVal(), newEnd - n.startBeat);
        autoExtend(n);
    } else if (m_dragMode == Drag::RubberBand) {
        m_rubberEndX = mx;
        m_rubberEndY = my;
    }

    return true;
}

bool PianoRollPanel::onMouseUp(MouseEvent& e) {
    // fw2 child capture — forward the release with child-local coords
    // so the captured gesture SM can end its drag and release capture.
    if (Widget* cap = capturedWidget(); cap && cap != this) {
        const Rect& cb = cap->bounds();
        bool inside = cb.x >= m_bounds.x && cb.x + cb.w <= m_bounds.x + m_bounds.w
                   && cb.y >= m_bounds.y && cb.y + cb.h <= m_bounds.y + m_bounds.h;
        if (inside) {
            MouseEvent ce = e;
            ce.lx = e.x - cb.x;
            ce.ly = e.y - cb.y;
            cap->dispatchMouseUp(ce);
            return true;
        }
    }

    if (m_handleDragActive) {
        m_handleDragActive = false;
        releaseMouse();
        return true;
    }
    if (m_velDragging) {
        m_velDragging = false;
        m_velDragNoteIdx = -1;
        commitDragUndo(true);
        releaseMouse();
        return true;
    }
    if (m_velCtrlDragging) {
        m_velCtrlDragging = false;
        releaseMouse();
        return true;
    }
    if (m_pianoKeyDragging) {
        m_pianoKeyDragging = false;
        releaseMouse();
        return true;
    }
    if (m_pianoKeyScrolling) {
        m_pianoKeyScrolling = false;
        releaseMouse();
        return true;
    }
    if (m_dragMode == Drag::LoopStart || m_dragMode == Drag::LoopEnd) {
        bool changed = m_clip && m_dragBeforeClip &&
            (std::abs(m_clip->loopStartBeat() - m_dragBeforeClip->loopStartBeat()) > 1e-9 ||
             std::abs(m_clip->lengthBeats() - m_dragBeforeClip->lengthBeats()) > 1e-9);
        commitDragUndo(changed);
        m_dragMode = Drag::None;
        releaseMouse();
        return true;
    }
    if (m_dragMode == Drag::DrawLen) {
        commitDragUndo(true);
    } else if (m_dragMode == Drag::Resize && !m_selectedNotes.empty() && m_clip) {
        int idx = *m_selectedNotes.begin();
        bool changed = (idx >= 0 && idx < m_clip->noteCount()) &&
            std::abs(m_clip->note(idx).duration - m_origDur) > 1e-9;
        commitDragUndo(changed);
    } else if (m_dragMode == Drag::Move && !m_selectedNotes.empty() && m_clip) {
        // Check if any selected note actually moved (or was cloned on Ctrl+drag);
        // a plain click-to-select shouldn't push a no-op undo entry or swap the clip.
        bool moved = m_dragDidClone;
        if (!moved) {
            size_t k = 0;
            for (int n_idx : m_selectedNotes) {
                if (k < m_origPositions.size() && n_idx >= 0 && n_idx < m_clip->noteCount()) {
                    const auto& n = m_clip->note(n_idx);
                    if (std::abs(n.startBeat - m_origPositions[k].beat) > 1e-9 ||
                        n.pitch != m_origPositions[k].pitch) {
                        moved = true;
                        break;
                    }
                }
                ++k;
            }
        }
        if (moved) {
            // The per-frame Move drag rewrote the selected notes' fields in
            // place (safe — no realloc). On release we re-sort by removing
            // and re-inserting them, which is structural, so it goes through
            // editClip's clone-swap. Read the moved notes off the live clip
            // first, then rebuild the selection against the new clip.
            std::vector<midi::MidiNote> notes;
            notes.reserve(m_selectedNotes.size());
            std::vector<int> indices(m_selectedNotes.begin(), m_selectedNotes.end());
            for (auto& n_idx : indices)
                notes.push_back(m_clip->note(n_idx));
            bool extended = false;
            editClip([&](midi::MidiClip& c) {
                for (int i = static_cast<int>(indices.size()) - 1; i >= 0; --i)
                    c.removeNote(indices[i]);
                for (auto& n : notes) {
                    c.addNote(n);
                    double end = n.startBeat + n.duration;
                    if (end > c.lengthBeats()) { c.setLengthBeats(end); extended = true; }
                }
            });
            m_selectedNotes.clear();
            for (auto& n : notes) {
                int found = findNote(n.startBeat, n.pitch);
                if (found >= 0) m_selectedNotes.insert(found);
            }
            commitDragUndo(true);
            if (extended && m_onLengthChanged) m_onLengthChanged();
        } else {
            commitDragUndo(false);
        }
    } else if (m_dragMode == Drag::RubberBand && m_clip) {
        finalizeRubberBand();
    }
    m_dragMode = Drag::None;
    m_rubberBanding = false;
    releaseMouse();
    return true;
}

void PianoRollPanel::handleScroll(float dx, float dy, bool ctrl, bool shift,
                    float mouseX, float mouseY) {
    if (!m_open) return;

    if (ctrl && shift) {
        float oldRowH = m_rowH;
        m_rowH = std::clamp(m_rowH + dy * 1.0f, kMinRowH, kMaxRowH);
        if (mouseY >= m_gy && mouseY < m_gy + m_gh && oldRowH > 0 && m_rowH != oldRowH) {
            float contentY = mouseY - m_gy + m_scrollY;
            float newContentY = contentY * (m_rowH / oldRowH);
            m_scrollY = newContentY - (mouseY - m_gy);
        }
    } else if (ctrl) {
        float oldPxBeat = m_pxBeat;
        m_pxBeat = std::clamp(m_pxBeat * (1.0f + dy * 0.08f), kMinPxBeat, kMaxPxBeat);
        if (mouseX >= m_gx && mouseX < m_gx + m_gw && oldPxBeat > 0 && m_pxBeat != oldPxBeat) {
            float contentX = mouseX - m_gx + m_scrollX;
            float newContentX = contentX * (m_pxBeat / oldPxBeat);
            m_scrollX = newContentX - (mouseX - m_gx);
        }
    } else if (shift) {
        m_scrollX -= dy * 30.0f;
    } else {
        m_scrollY -= dy * 30.0f;
    }
    clampScroll();
}

bool PianoRollPanel::handleKeyDown(int key, bool ctrl) {
    if (!m_open) return false;

    constexpr int kEscape    = 0x1B;
    constexpr int kDelete    = 0x7F;
    constexpr int kBackspace = 0x08;
    constexpr int kLeft      = 0x40000050;
    constexpr int kRight     = 0x4000004F;
    constexpr int kUp        = 0x40000052;
    constexpr int kDown      = 0x40000051;

    if (key == kEscape) {
        if (!m_selectedNotes.empty()) { m_selectedNotes.clear(); return true; }
        close();
        return true;
    }
    if (key == kDelete || key == kBackspace) {
        // Only consume when we actually have notes to delete. Returning
        // true unconditionally here would swallow Delete for the whole
        // app while the piano roll is open — e.g. blocking deletion of
        // the selected arrangement clip behind it.
        if (!m_selectedNotes.empty() && m_clip) {
            auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
            std::vector<int> indices(m_selectedNotes.rbegin(), m_selectedNotes.rend());
            m_selectedNotes.clear();
            editClip([&](midi::MidiClip& c) {
                for (int idx : indices) {
                    if (idx >= 0 && idx < c.noteCount())
                        c.removeNote(idx);
                }
            });
            commitSingleUndo("Delete Notes", std::move(before));
            return true;
        }
        return false;
    }

    if (key == kLeft && !m_selectedNotes.empty() && m_clip) {
        auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
        bool changed = false;
        for (int idx : m_selectedNotes) {
            auto& n = m_clip->note(idx);
            double next = std::max(0.0, n.startBeat - snapVal());
            if (next != n.startBeat) { n.startBeat = next; changed = true; }
        }
        if (changed) commitSingleUndo("Nudge Notes", std::move(before));
        return true;
    }
    if (key == kRight && !m_selectedNotes.empty() && m_clip) {
        auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
        for (int idx : m_selectedNotes) {
            auto& n = m_clip->note(idx);
            n.startBeat += snapVal();
            autoExtend(n);
        }
        commitSingleUndo("Nudge Notes", std::move(before));
        return true;
    }
    if (key == kUp && !m_selectedNotes.empty() && m_clip) {
        auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
        bool changed = false;
        for (int idx : m_selectedNotes) {
            auto& n = m_clip->note(idx);
            if (n.pitch < 127) { n.pitch += 1; changed = true; }
        }
        if (changed) commitSingleUndo("Transpose Notes", std::move(before));
        return true;
    }
    if (key == kDown && !m_selectedNotes.empty() && m_clip) {
        auto before = m_onCommitUndo ? m_clip->clone() : nullptr;
        bool changed = false;
        for (int idx : m_selectedNotes) {
            auto& n = m_clip->note(idx);
            if (n.pitch > 0) { n.pitch -= 1; changed = true; }
        }
        if (changed) commitSingleUndo("Transpose Notes", std::move(before));
        return true;
    }

    // Snap shortcuts (Ctrl+number)
    if (ctrl && key == '1') { m_snap = Snap::Quarter;          return true; }
    if (ctrl && key == '2') { m_snap = Snap::Eighth;            return true; }
    if (ctrl && key == '3') { m_snap = Snap::Sixteenth;         return true; }
    if (ctrl && key == '4') { m_snap = Snap::ThirtySecond;      return true; }
    if (ctrl && key == '5') { m_snap = Snap::QuarterTriplet;    return true; }
    if (ctrl && key == '6') { m_snap = Snap::EighthTriplet;     return true; }
    if (ctrl && key == '7') { m_snap = Snap::SixteenthTriplet;  return true; }

    if (key == 'v' || key == 'V') { m_showVelocityLane = !m_showVelocityLane; return true; }

    return false;
}

void PianoRollPanel::finalizeRubberBand() {
    if (!m_clip) return;
    float rx0 = std::min(m_rubberStartX, m_rubberEndX);
    float rx1 = std::max(m_rubberStartX, m_rubberEndX);
    float ry0 = std::min(m_rubberStartY, m_rubberEndY);
    float ry1 = std::max(m_rubberStartY, m_rubberEndY);

    double beatMin = xToBeat(rx0);
    double beatMax = xToBeat(rx1);
    int pitchMin = yToPitch(ry1);
    int pitchMax = yToPitch(ry0);

    if (!m_rubberShiftHeld)
        m_selectedNotes.clear();

    for (int i = 0; i < m_clip->noteCount(); ++i) {
        const auto& n = m_clip->note(i);
        double noteEnd = n.startBeat + n.duration;
        int p = static_cast<int>(n.pitch);
        if (noteEnd > beatMin && n.startBeat < beatMax &&
            p >= pitchMin && p <= pitchMax) {
            m_selectedNotes.insert(i);
        }
    }
}

void PianoRollPanel::renderToolbar(UIContext& ctx) {
    auto& r = *ctx.renderer;
    auto& tm = *ctx.textMetrics;
    float tbY = m_py + kHandleHeight;
    r.drawRect(m_px, tbY, m_pw, kToolbarH, Color{35, 35, 38});
    float x = m_px + 4;
    float btnH = kToolbarH - 4;
    float gap = 4.0f;
    float sectionGap = 12.0f;

    // Tool radio group — exactly one toggle lit, corresponding to m_tool.
    // Use Automation source so the sync setState doesn't fire onChange
    // (which would otherwise feed back through the radio-clamp callback
    // and make the group behave like independent toggles).
    for (int i = 0; i < 3; ++i) {
        m_toolBtns[i].setState(static_cast<int>(m_tool) == i,
                               ValueChangeSource::Automation);
        m_toolBtns[i].layout(Rect{x, tbY + 2, kToolBtnW, btnH}, ctx);
        m_toolBtns[i].render(ctx);
        x += kToolBtnW + gap;
    }

    x += sectionGap;
    m_snapLabel.layout(Rect{x, tbY + 2, 40, btnH}, ctx);
    m_snapLabel.render(ctx);
    x += 44;

    // Snap radio group. Triplet buttons (indices 4..6) get an orange
    // accent to visually group them apart from the power-of-two snaps.
    static constexpr float snapW[] = {kSnapBtnW, kSnapBtnW, kSnapBtnW, kSnapBtnW,
                                       kTripletBtnW, kTripletBtnW, kTripletBtnW};
    for (int i = 0; i < 7; ++i) {
        m_snapBtns[i].setAccentColor(i >= 4 ? Color{255, 160, 60}
                                            : Color{100, 180, 255});
        m_snapBtns[i].setState(static_cast<int>(m_snap) == i,
                               ValueChangeSource::Automation);
        m_snapBtns[i].layout(Rect{x, tbY + 2, snapW[i], btnH}, ctx);
        m_snapBtns[i].render(ctx);
        x += snapW[i] + gap;
    }

    x += sectionGap;
    bool loopOn = m_clip && m_clip->loop();
    m_loopBtn.setState(loopOn, ValueChangeSource::Automation);
    m_loopBtn.layout(Rect{x, tbY + 2, kLoopBtnW, btnH}, ctx);
    m_loopBtn.render(ctx);
    x += kLoopBtnW + gap;

    m_velBtn.setState(m_showVelocityLane, ValueChangeSource::Automation);
    m_velBtn.layout(Rect{x, tbY + 2, kVelBtnW, btnH}, ctx);
    m_velBtn.render(ctx);
    x += kVelBtnW + gap;

    // Default new-note velocity — drag up/down to set (custom-drawn; the
    // panel's mouse SM handles it via handleToolbarClick/onMouseMove).
    {
        const float vcW = 56.0f;
        m_velCtrlRect = Rect{x, tbY + 2, vcW, btnH};
        r.drawRect(x, tbY + 2, vcW, btnH, Color{40, 44, 52, 255});
        const int vel7 = drawVelocity();
        const float frac = vel7 / 127.0f;
        r.drawRect(x, tbY + 2 + btnH * (1.0f - frac), vcW, btnH * frac,
                   Color{60, 90, 140, 200});
        r.drawRectOutline(x, tbY + 2, vcW, btnH, Color{85, 95, 115, 255}, 1.0f);
        char vbuf[16];
        std::snprintf(vbuf, sizeof(vbuf), "Vel %d", vel7);
        const float vfs = theme().metrics.fontSizeSmall;
        const float vtw = tm.textWidth(vbuf, vfs);
        tm.drawText(r, vbuf, x + (vcW - vtw) * 0.5f,
                    tbY + 2 + (btnH - tm.lineHeight(vfs)) * 0.5f, vfs,
                    ::yawn::ui::Theme::textPrimary);
        x += vcW + gap;
    }

    m_followBtn.setState(m_followPlayhead, ValueChangeSource::Automation);
    m_followBtn.layout(Rect{x, tbY + 2, kFollowBtnW, btnH}, ctx);
    m_followBtn.render(ctx);
    x += kFollowBtnW + sectionGap;

    // Zoom buttons — plain v2 FwButton, default look.
    m_zoomOutBtn.layout(Rect{x, tbY + 2, kZoomBtnW, btnH}, ctx);
    m_zoomOutBtn.render(ctx);
    x += kZoomBtnW + 2;

    m_zoomInBtn.layout(Rect{x, tbY + 2, kZoomBtnW, btnH}, ctx);
    m_zoomInBtn.render(ctx);

    // Clip name (right-aligned). fw2::Label renders at theme.metrics
    // .fontSize * fontScale — measure at that same size so the label
    // box is wide enough and doesn't clip mid-glyph at the right edge.
    //
    // Only call setText when the name actually changed. Label::setText
    // takes its argument by value, so the previous unconditional call
    // copied the string into a temporary every render frame — ~60 Hz
    // × hours of idle time fragments the heap badly enough that
    // routine `new` calls (here in particular) will eventually throw
    // std::bad_alloc on a long-running session.
    float clipNameLeft = m_px + m_pw;
    if (m_clip && !m_clip->name().empty()) {
        const std::string& clipName = m_clip->name();
        if (clipName != m_clipNameLabel.text())
            m_clipNameLabel.setText(clipName);
        const float fs = theme().metrics.fontSize * m_clipNameLabel.fontScale();
        float nameW = tm.textWidth(clipName, fs);
        if (nameW <= 0) nameW = 100.0f;
        nameW += 4.0f;   // small trailing slack so the last glyph isn't clipped
        clipNameLeft = m_px + m_pw - nameW - 8;
        m_clipNameLabel.layout(Rect{clipNameLeft, tbY + 2, nameW, btnH}, ctx);
        m_clipNameLabel.render(ctx);
    }

    // Source badge — pill to the left of the clip name, colored so
    // "Session" and "Arrangement" clips are unmistakable even when
    // they share a name.
    if (m_clip) {
        const char* sText = (m_source == Source::Arrangement)
                            ? "Arrangement" : "Session";
        const Color sBg   = (m_source == Source::Arrangement)
                            ? Color{60, 120, 200, 220}   // blue-ish
                            : Color{220, 130, 50, 220};  // orange-ish
        const float sfs   = theme().metrics.fontSizeSmall;
        const float textW = tm.textWidth(sText, sfs);
        const float padX  = 6.0f;
        const float pillW = textW + padX * 2;
        const float pillH = btnH - 4;
        const float pillX = clipNameLeft - pillW - 6;
        const float pillY = tbY + 2 + (btnH - pillH) * 0.5f;
        r.drawRoundedRect(pillX, pillY, pillW, pillH, pillH * 0.5f, sBg);
        const float lh = tm.lineHeight(sfs);
        const float ty = pillY + (pillH - lh) * 0.5f - lh * 0.15f;
        tm.drawText(r, sText, pillX + padX, ty, sfs, Color{255, 255, 255, 255});
    }
}

void PianoRollPanel::renderPianoKeys(::yawn::ui::Renderer2D& r, TextMetrics& /*tm*/) {
    const auto& pal = theme().palette;
    if (m_drumMode) {
        const int rows = drumRowCount();
        for (int s = 0; s < rows; ++s) {
            float y = pitchToY(drumSlotToPitch(s));
            if (y + m_rowH < m_gy || y > m_gy + m_gh) continue;
            Color bg = (s & 1) ? pal.panelBg : pal.surface;
            r.drawRect(m_pianoX, y, kPianoW, m_rowH, bg);
            r.drawRect(m_pianoX, y + m_rowH - 1, kPianoW, 1, pal.borderSubtle);
        }
        r.drawRect(m_pianoX + kPianoW - 1, m_gy, 1, m_gh, pal.border);
        return;
    }
    for (int p = 127; p >= 0; --p) {
        float y = pitchToY(p);
        if (y + m_rowH < m_gy || y > m_gy + m_gh) continue;

        bool black = isBlack(p);
        Color bg = black ? Color{40, 40, 45} : Color{180, 180, 185};

        r.drawRect(m_pianoX, y, kPianoW, m_rowH, bg);
        r.drawRect(m_pianoX, y + m_rowH - 1, kPianoW, 1, Color{60, 60, 65});
    }
    r.drawRect(m_pianoX + kPianoW - 1, m_gy, 1, m_gh, Color{70, 70, 75});
}

void PianoRollPanel::renderPianoKeyLabels(::yawn::ui::Renderer2D& r, TextMetrics& tm) {
    const float fs = theme().metrics.fontSizeSmall;
    const float textH = fs;
    if (m_drumMode) {
        const int rows = drumRowCount();
        const float lh = tm.lineHeight(fs);
        for (int s = 0; s < rows; ++s) {
            float y = pitchToY(drumSlotToPitch(s));
            if (y + m_rowH < m_gy || y > m_gy + m_gh) continue;
            const char* lbl = drumRowLabel(s);
            float textY = std::clamp(y + (m_rowH - lh) * 0.5f - lh * 0.14f,
                                      m_gy, m_gy + m_gh - textH);
            r.pushClip(m_pianoX + 2, m_gy, kPianoW - 4, m_gh);
            tm.drawText(r, lbl, m_pianoX + 4, textY, fs,
                         theme().palette.textPrimary);
            r.popClip();
        }
        return;
    }
    for (int p = 127; p >= 0; --p) {
        float y = pitchToY(p);
        if (y + m_rowH < m_gy || y > m_gy + m_gh) continue;
        if (p % 12 == 0 && m_rowH >= 8.0f) {
            int oct = (p / 12) - 1;
            char buf[8];
            std::snprintf(buf, sizeof(buf), "C%d", oct);
            bool black = isBlack(p);
            Color fg = black ? Color{180, 180, 180} : Color{30, 30, 30};
            float textY = std::clamp(y + 1.0f, m_gy, m_gy + m_gh - textH);
            tm.drawText(r, buf, m_pianoX + 2, textY, fs, fg);
        }
    }
}

void PianoRollPanel::renderGrid(::yawn::ui::Renderer2D& r) {
    const auto& pal = theme().palette;
    if (m_drumMode) {
        const int rows = drumRowCount();
        for (int s = 0; s < rows; ++s) {
            float y = pitchToY(drumSlotToPitch(s));
            if (y + m_rowH < m_gy || y > m_gy + m_gh) continue;
            Color bg = (s & 1) ? pal.background : pal.controlBg;
            r.drawRect(m_gx, y, m_gw, m_rowH, bg);
            r.drawRect(m_gx, y + m_rowH - 1, m_gw, 1, pal.borderSubtle);
        }
    } else {
    for (int p = 127; p >= 0; --p) {
        float y = pitchToY(p);
        if (y + m_rowH < m_gy || y > m_gy + m_gh) continue;

        Color bg;
        if (p % 12 == 0) bg = pal.surface;
        else if (isBlack(p)) bg = pal.background;
        else bg = pal.controlBg;

        r.drawRect(m_gx, y, m_gw, m_rowH, bg);
        Color lineC = (p % 12 == 0) ? pal.border : pal.borderSubtle;
        r.drawRect(m_gx, y + m_rowH - 1, m_gw, 1, lineC);
    }
    }

    double bpb = beatsPerBar();
    double sv = snapVal();
    double maxB = maxBeats();
    double visStart = std::max(0.0, xToBeat(m_gx));
    double visEnd   = xToBeat(m_gx + m_gw);
    double first    = std::floor(visStart / sv) * sv;

    for (double b = first; b <= std::min(maxB, visEnd); b += sv) {
        if (b < 0) continue;
        float x = beatToX(b);
        if (x < m_gx || x > m_gx + m_gw) continue;

        bool isBar  = std::fmod(b + 0.001, bpb) < 0.01;
        bool isBeat = std::fmod(b + 0.001, 1.0) < 0.01;

        Color c; float w;
        if (isBar)       { c = Color{80, 80, 88}; w = 1.5f; }
        else if (isBeat) { c = Color{58, 58, 65}; w = 1.0f; }
        else             { c = Color{44, 44, 50}; w = 1.0f; }

        r.drawRect(x, m_gy, w, m_gh, c);
    }
}

void PianoRollPanel::renderNotes(::yawn::ui::Renderer2D& r) {
    if (!m_clip) return;
    Color trackCol = ::yawn::ui::Theme::trackColors[m_trackIdx % ::yawn::ui::Theme::kNumTrackColors];

    double visStart = xToBeat(m_gx);
    double visEnd   = xToBeat(m_gx + m_gw);

    for (int i = 0; i < m_clip->noteCount(); ++i) {
        const auto& n = m_clip->note(i);
        double noteEnd = n.startBeat + n.duration;
        if (noteEnd < visStart) continue;
        if (n.startBeat > visEnd) break;

        float x = beatToX(n.startBeat);
        float y = pitchToY(n.pitch);
        float w = static_cast<float>(n.duration * m_pxBeat);
        float h = m_rowH;

        if (y + h < m_gy || y > m_gy + m_gh) continue;

        float velFrac = n.velocity / 65535.0f;
        uint8_t alpha = static_cast<uint8_t>(140 + velFrac * 115);
        Color noteCol = trackCol.withAlpha(alpha);

        const bool sel = m_selectedNotes.count(i) > 0;
        const float nw = std::max(3.0f, w);
        const float nh = std::max(3.0f, h - 2.0f);
        const Color brdCol = sel ? Color{255, 255, 255, 255}
                                 : Color::lerp(noteCol, theme().palette.background, 0.45f);
        r.drawRoundedRectWithBorder(x, y + 1.0f, nw, nh, 3.0f, noteCol, brdCol, sel ? 1.5f : 1.0f);
    }
}

void PianoRollPanel::renderClipBound(::yawn::ui::Renderer2D& r) {
    if (!m_clip) return;

    bool loopOn = m_clip->loop();
    float loopStartX = beatToX(m_clip->loopStartBeat());
    float loopEndX   = beatToX(m_clip->lengthBeats());

    if (loopOn && loopStartX > m_gx) {
        float preW = std::min(loopStartX, m_gx + m_gw) - m_gx;
        if (preW > 0)
            r.drawRect(m_gx, m_gy, preW, m_gh, Color{15, 15, 18, 140});
    }

    if (loopEndX >= m_gx && loopEndX <= m_gx + m_gw) {
        Color boundCol = loopOn ? Color{80, 220, 100, 180}
                                : Color{255, 100, 50, 120};
        r.drawRect(loopEndX, m_gy, 2, m_gh, boundCol);

        float pastW = m_gx + m_gw - loopEndX - 2;
        if (pastW > 0)
            r.drawRect(loopEndX + 2, m_gy, pastW, m_gh, Color{15, 15, 18, 140});
    }

    if (loopStartX >= m_gx && loopStartX <= m_gx + m_gw) {
        Color markerCol = loopOn ? Color{80, 220, 100, 180}
                                 : Color{255, 160, 50, 120};
        r.drawRect(loopStartX, m_gy, 2, m_gh, markerCol);
    }

    if (loopOn) {
        float barH = 4.0f;
        float x0 = std::max(m_gx, loopStartX);
        float x1 = std::min(m_gx + m_gw, loopEndX);
        if (x1 > x0) {
            r.drawRect(x0, m_gy, x1 - x0, barH, Color{80, 220, 100, 120});
        }
    }
}

void PianoRollPanel::renderRubberBand(::yawn::ui::Renderer2D& r) {
    if (m_dragMode != Drag::RubberBand) return;
    float rx = std::min(m_rubberStartX, m_rubberEndX);
    float ry = std::min(m_rubberStartY, m_rubberEndY);
    float rw = std::abs(m_rubberEndX - m_rubberStartX);
    float rh = std::abs(m_rubberEndY - m_rubberStartY);
    r.drawRect(rx, ry, rw, rh, Color{100, 180, 255, 30});
    r.drawRectOutline(rx, ry, rw, rh, Color{100, 180, 255, 180}, 1.0f);
}

void PianoRollPanel::renderPlayhead(::yawn::ui::Renderer2D& r) {
    if (!m_midiPlaying || !m_clip) return;
    double clipLen = m_clip->lengthBeats();
    if (clipLen <= 0) return;
    double beat = std::fmod(m_playBeat, clipLen);
    if (beat < 0) beat += clipLen;
    float px = beatToX(beat);
    if (px < m_gx || px > m_gx + m_gw) return;
    r.drawRect(px, m_gy, 2.0f, m_gh, Color{255, 255, 255, 220});
}

void PianoRollPanel::renderRuler(::yawn::ui::Renderer2D& r, TextMetrics& tm) {
    float rulerY = m_py + kHandleHeight + kToolbarH;

    r.drawRect(m_gx, rulerY, m_gw, kRulerH, Color{38, 38, 42});
    r.drawRect(m_px, rulerY, kClipOpsW + kPianoW, kRulerH, Color{38, 38, 42});

    double bpb = beatsPerBar();
    double visStart = std::max(0.0, xToBeat(m_gx));
    double visEnd   = xToBeat(m_gx + m_gw);
    double firstBar = std::floor(visStart / bpb) * bpb;
    for (double b = firstBar; b <= visEnd; b += bpb) {
        float x = beatToX(b);
        if (x < m_gx || x > m_gx + m_gw) continue;
        int barNum = static_cast<int>(b / bpb) + 1;
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", barNum);
        // The ruler is only 16 px tall with a 1-px separator on its
        // bottom edge. stbtt's em-box top anchor sits above the
        // rasterised ascender, so shifting the Y anchor 4 px above the
        // ruler top lets a fontSizeSmall (13 px) glyph fit cleanly
        // inside the ruler strip without clipping the separator.
        const float fs = theme().metrics.fontSizeSmall;
        tm.drawText(r, buf, x + 2, rulerY - 4.0f, fs, Color{140, 140, 145});
        r.drawRect(x, rulerY, 1, kRulerH, Color{60, 60, 65});
    }

    if (!m_clip) return;

    bool loopOn = m_clip->loop();
    double loopStart = m_clip->loopStartBeat();
    double loopEnd   = m_clip->lengthBeats();
    float lsx = std::max(m_gx, beatToX(loopStart));
    float lex = std::min(m_gx + m_gw, beatToX(loopEnd));
    if (lex > lsx) {
        Color regionCol = loopOn ? Color{80, 220, 100, 50} : Color{255, 140, 60, 40};
        r.drawRect(lsx, rulerY, lex - lsx, kRulerH, regionCol);
    }

    {
        float hx = beatToX(loopStart);
        if (hx >= m_gx - 6 && hx <= m_gx + m_gw + 6) {
            Color hc = loopOn ? Color{0, 255, 120} : Color{255, 160, 50};
            r.drawRect(hx - 1, rulerY, 3, kRulerH, hc);
            r.drawRect(hx, rulerY, 6, 6, hc);
        }
    }
    {
        float hx = beatToX(loopEnd);
        if (hx >= m_gx - 6 && hx <= m_gx + m_gw + 6) {
            Color hc = loopOn ? Color{0, 255, 120} : Color{255, 160, 50};
            r.drawRect(hx - 1, rulerY, 3, kRulerH, hc);
            r.drawRect(hx - 5, rulerY, 6, 6, hc);
        }
    }

    r.drawRect(m_gx, rulerY + kRulerH - 1, m_gw, 1, Color{55, 55, 60});

    // Playhead on ruler
    if (m_midiPlaying && m_clip) {
        double clipLen = m_clip->lengthBeats();
        if (clipLen > 0) {
            double beat = std::fmod(m_playBeat, clipLen);
            if (beat < 0) beat += clipLen;
            float px = beatToX(beat);
            if (px >= m_gx && px <= m_gx + m_gw) {
                r.drawRect(px - 1, rulerY, 2, kRulerH, Color{255, 255, 255, 220});
                // Small triangle marker
                r.drawTriangle(px - 4, rulerY, px + 4, rulerY,
                               px, rulerY + 5, Color{255, 255, 255, 220});
            }
        }
    }
}

void PianoRollPanel::renderClipOps(::yawn::ui::Renderer2D& r, TextMetrics& tm) {
    float x = m_px;
    float y = m_gy;
    float w = kClipOpsW;

    r.drawRect(x, y, w, m_gh, Color{32, 32, 36});

    // Clip-ops buttons. Labels: Dup = duplicate selection, x2 and /2 =
    // double/halve clip length, Rev = reverse notes, Clear = delete
    // all notes, 1.1.1 = crop clip to loop start (Ableton's "1.1.1
    // here" convention). "Clear" spelled out — "Clr" read as noise.
    static const char* labels[] = {"Dup", "x2", "/2", "Rev", "Clear", "1.1.1"};
    static const Color btnColors[] = {
        Color{80, 180, 255},
        Color{120, 230, 100},
        Color{255, 180, 60},
        Color{200, 130, 255},
        Color{255, 90, 90},
        Color{0, 220, 160}
    };
    float btnH = 20.0f;
    float gap = 4.0f;
    float startY = y + 6.0f;

    for (int i = 0; i < 6; ++i) {
        float by = startY + i * (btnH + gap);
        if (by + btnH > y + m_gh) break;
        m_clipOpsBtnY[i] = by;
        r.drawRect(x + 3, by, w - 6, btnH, Color{50, 50, 55});
        r.drawRect(x + 3, by, 3, btnH, btnColors[i]);
        tm.drawText(r, labels[i], x + 10, by + 3, theme().metrics.fontSizeSmall,
                    ::yawn::ui::Theme::textPrimary);
    }

    r.drawRect(x + w - 1, y, 1, m_gh, Color{55, 55, 60});
}

void PianoRollPanel::renderVelocityLane(::yawn::ui::Renderer2D& r, TextMetrics& tm) {
    if (!m_clip) return;
    Color trackCol = ::yawn::ui::Theme::trackColors[m_trackIdx % ::yawn::ui::Theme::kNumTrackColors];

    r.drawRect(m_gx, m_velY, m_gw, kVelLaneH, Color{28, 28, 32});
    r.drawRect(m_px, m_velY, kClipOpsW + kPianoW, kVelLaneH, Color{32, 32, 36});
    tm.drawText(r, "Vel", m_px + 6, m_velY + kVelLaneH * 0.5f - 6,
                theme().metrics.fontSizeSmall, ::yawn::ui::Theme::textSecondary);
    r.drawRect(m_px + kClipOpsW + kPianoW - 1, m_velY, 1, kVelLaneH, Color{55, 55, 60});
    r.drawRect(m_gx, m_velY, m_gw, 1, Color{50, 50, 55});

    r.pushClip(m_gx, m_velY, m_gw, kVelLaneH);

    float ref100Y = m_velY + 2;
    float ref50Y  = m_velY + 2 + (kVelLaneH - 4) * 0.5f;
    r.drawRect(m_gx, ref100Y, m_gw, 1, Color{50, 50, 55});
    r.drawRect(m_gx, ref50Y, m_gw, 1, Color{40, 40, 45});

    double visStart = xToBeat(m_gx);
    double visEnd   = xToBeat(m_gx + m_gw);
    for (int i = 0; i < m_clip->noteCount(); ++i) {
        const auto& n = m_clip->note(i);
        double noteEnd = n.startBeat + n.duration;
        if (noteEnd < visStart) continue;
        if (n.startBeat > visEnd) break;

        float nx = beatToX(n.startBeat);
        float nw = std::max(3.0f, static_cast<float>(n.duration * m_pxBeat));
        if (nx + nw < m_gx || nx > m_gx + m_gw) continue;

        float velFrac = n.velocity / 65535.0f;
        float barH = velFrac * (kVelLaneH - 4);
        float barY = m_velY + kVelLaneH - 2 - barH;

        uint8_t br = static_cast<uint8_t>(60 + velFrac * 195);
        Color barCol{
            static_cast<uint8_t>(std::min(255, trackCol.r * br / 180)),
            static_cast<uint8_t>(std::min(255, trackCol.g * br / 180)),
            static_cast<uint8_t>(std::min(255, trackCol.b * br / 180))
        };
        r.drawRect(nx, barY, nw, barH, barCol);

        if (m_selectedNotes.count(i)) {
            r.drawRectOutline(nx, barY, nw, barH, Color{255, 255, 255}, 1.0f);
        }
    }

    r.popClip();
}

void PianoRollPanel::renderScrollbar(UIContext& ctx) {
    auto& r = *ctx.renderer;
    float velH = m_showVelocityLane ? kVelLaneH : 0.0f;
    float sbY = m_gy + m_gh + velH;
    r.drawRect(m_px, sbY, kClipOpsW + kPianoW, kScrollbarH, Color{40, 40, 45});

    float contentW = maxBeats() * m_pxBeat;
    m_scrollbar.setContentSize(contentW);
    m_scrollbar.setScrollPos(m_scrollX);
    m_scrollbar.layout(Rect{m_gx, sbY, m_gw, kScrollbarH}, ctx);
    m_scrollbar.render(ctx);
}

} // namespace fw2
} // namespace ui
} // namespace yawn
