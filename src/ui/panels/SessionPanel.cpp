// SessionPanel.cpp — UI v2 rendering + event implementations.
// Split from SessionPanel.h to keep rendering code out of the header.
// This file is only compiled in the main exe build (not test builds).

#include "SessionPanel.h"
#include "audio/AudioEngine.h"
#include "audio/Clip.h"
#include "util/Logger.h"
#include "../Renderer.h"
#include "../Font.h"
#include "ui/framework/v2/Theme.h"

#include "stb_image.h"
#include <glad/gl.h>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace yawn {
namespace ui {
namespace fw2 {

void SessionPanel::render(UIContext& ctx) {
    if (!m_project || !m_engine) return;
    if (!ctx.renderer || !ctx.textMetrics) return;
    auto& r  = *ctx.renderer;
    auto& tm = *ctx.textMetrics;

    float x = m_bounds.x, y = m_bounds.y;
    float w = m_bounds.w,  h = m_bounds.h;

    r.drawRect(x, y, w, h, ::yawn::ui::Theme::background);

    float headerY = y;
    float gridY   = headerY + ::yawn::ui::Theme::kTrackHeaderHeight;
    float gridH   = h - ::yawn::ui::Theme::kTrackHeaderHeight - kScrollbarH;
    float gridX   = x + ::yawn::ui::Theme::kSceneLabelWidth;
    float gridW   = w - ::yawn::ui::Theme::kSceneLabelWidth;

    paintTrackHeaders(r, tm, gridX, headerY, gridW);
    paintSceneLabels(r, tm, x, gridY, gridH);
    paintClipGrid(r, tm, gridX, gridY, gridW, gridH);
    paintHScrollbar(r, gridX, gridY + gridH, gridW);

    // Stop-all-clips button — the empty corner cell where the scene-label
    // column meets the track-header row. A red stop square + "Stop" text;
    // stops every clip and clears launch memory on click. (The bare red
    // square alone read as cryptic.)
    {
        float bx, by, bw, bh;
        stopAllButtonRect(bx, by, bw, bh);
        ::yawn::ui::Color bg = m_stopAllHovered
            ? ::yawn::ui::Color{70, 70, 78, 255}
            : ::yawn::ui::Color{40, 40, 45, 255};
        r.drawRect(bx, by, bw, bh, bg);
        ::yawn::ui::Color sq = m_stopAllHovered
            ? ::yawn::ui::Color{240, 95, 95, 255}
            : ::yawn::ui::Color{205, 75, 75, 255};
        const float sqHalf = 4.5f;
        const float cy = by + bh * 0.5f;
        r.drawRect(bx + 5.0f, cy - sqHalf, sqHalf * 2.0f, sqHalf * 2.0f, sq);
        const float fs = theme().metrics.fontSizeSmall;
        const float lh = tm.lineHeight(fs);
        tm.drawText(r, "Stop", bx + 17.0f, cy - lh * 0.5f - lh * 0.15f,
                    fs, ::yawn::ui::Theme::textSecondary);
    }
}

bool SessionPanel::onMouseDownWithClicks(MouseEvent& e, int clickCount) {
    if (!m_project || !m_engine) return false;

    float mx = e.x, my = e.y;
    bool rightClick = (e.button == MouseButton::Right);
    const bool shift = (e.modifiers & ::yawn::ui::fw2::ModifierKey::Shift) != 0;
    float x = m_bounds.x, y = m_bounds.y;
    float gridX   = x + ::yawn::ui::Theme::kSceneLabelWidth;
    float headerY = y;
    float gridY   = headerY + ::yawn::ui::Theme::kTrackHeaderHeight;

    // Horizontal scrollbar
    float gridW = m_bounds.w - ::yawn::ui::Theme::kSceneLabelWidth;
    float sbY = gridY + (m_bounds.h - ::yawn::ui::Theme::kTrackHeaderHeight - kScrollbarH);
    if (my >= sbY && my < sbY + kScrollbarH && mx >= gridX && mx < gridX + gridW) {
        float contentW = m_project->numTracks() * ::yawn::ui::Theme::kTrackWidth;
        float maxScroll = std::max(0.0f, contentW - gridW);
        if (maxScroll <= 0) return true;
        float thumbW = std::max(20.0f, gridW * (gridW / std::max(1.0f, contentW)));
        float scrollFrac = m_scrollX / std::max(1.0f, maxScroll);
        float thumbX = gridX + scrollFrac * (gridW - thumbW);
        if (mx >= thumbX && mx < thumbX + thumbW) {
            m_hsbDragging = true;
            m_hsbDragStartX = mx;
            m_hsbDragStartScroll = m_scrollX;
            captureMouse();
        } else {
            float clickFrac = (mx - gridX) / gridW;
            m_scrollX = std::clamp(clickFrac * maxScroll, 0.0f, maxScroll);
            if (m_onScrollChanged) m_onScrollChanged(m_scrollX);
        }
        return true;
    }

    // Track header click — select track (or double-click to rename).
    if (my >= headerY && my < gridY && mx >= gridX) {
        float cmx = mx + m_scrollX;
        int ti = static_cast<int>((cmx - gridX) / ::yawn::ui::Theme::kTrackWidth);
        if (ti >= 0 && ti < m_project->numTracks()) {
            LOG_INFO("User", "selectTrack %d (via session header)", ti);
            m_selectedTrack = ti;
            m_lastClickTrack = ti;
            if (clickCount >= 2) {
                startTrackRename(ti);
            }
            return true;
        }
    }

    // Stop-all-clips button — the corner cell at the scene-label column ×
    // track-header row. Checked before the my<gridY guard since it sits
    // in the header band. Stops every clip and resets launch memory.
    {
        float bx, by, bw, bh;
        stopAllButtonRect(bx, by, bw, bh);
        if (!rightClick && mx >= bx && mx < bx + bw &&
            my >= by && my < by + bh) {
            LOG_INFO("User", "Stop all clips");
            if (m_onStopAllClips) m_onStopAllClips();
            return true;
        }
    }

    if (my < gridY) return false;

    float cmx = mx + m_scrollX;
    float cmy = my + m_scrollY;

    // Scene label click — launch scene (left) or context menu (right)
    if (mx >= x && mx < gridX) {
        int si = static_cast<int>((cmy - gridY) / ::yawn::ui::Theme::kClipSlotHeight);
        if (si >= 0 && si < m_project->numScenes()) {
            if (rightClick) {
                m_rightClickSceneLabel = si;
                return true;
            }
            // Defer to App-side orchestration when wired — App also
            // does the armed-track recording branch, transport-record
            // arming, and the record-target indicator. Falls through
            // to the inline launch-only logic for the standalone /
            // test-build case where the callback isn't set.
            if (m_onSceneLaunch) {
                m_onSceneLaunch(si);
                m_activeScene = si;
                return true;
            }
            for (int t = 0; t < m_project->numTracks(); ++t) {
                auto* slot = m_project->getSlot(t, si);
                if (slot && slot->audioClip) {
                    m_engine->sendCommand(audio::LaunchClipMsg{t, si, slot->audioClip.get(), slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
                    m_project->track(t).defaultScene = si;
                } else if (slot && slot->midiClip) {
                    m_engine->sendCommand(audio::LaunchMidiClipMsg{t, si, slot->midiClip.get(), slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
                    m_project->track(t).defaultScene = si;
                } else if (slot && slot->visualClip) {
                    if (m_onLaunchVisualClip)
                        m_onLaunchVisualClip(t, si, slot->visualClip->firstShaderPath());
                    m_project->track(t).defaultScene = si;
                    // Reflect play state so the grid shows a stop
                    // square (not a play triangle) on the active slot.
                    m_trackStates[t].playing      = true;
                    m_trackStates[t].playingScene = si;
                } else if (m_project->track(t).type != Track::Type::Visual) {
                    m_engine->sendCommand(audio::StopClipMsg{t});
                    m_engine->sendCommand(audio::StopMidiClipMsg{t});
                    m_project->track(t).defaultScene = -1;
                } else {
                    // Visual track with empty slot on this scene →
                    // clear the layer so the running visual goes dark.
                    if (m_onStopVisualClip) m_onStopVisualClip(t);
                    m_trackStates[t].playing      = false;
                    m_trackStates[t].playingScene = -1;
                    m_project->track(t).defaultScene = -1;
                }
            }
            m_activeScene = si;
            return true;
        }
    }

    // Clip grid click
    if (mx >= gridX) {
        int ti = static_cast<int>((cmx - gridX) / ::yawn::ui::Theme::kTrackWidth);
        int si = static_cast<int>((cmy - gridY) / ::yawn::ui::Theme::kClipSlotHeight);
        if (ti >= 0 && ti < m_project->numTracks() &&
            si >= 0 && si < m_project->numScenes()) {
            // Scene selection USED to be set unconditionally here on
            // mouse-down. That meant every click on a clip cell
            // — even one that turned into a global drag — flipped
            // the detail panel to the clip view (because App treats
            // a scene change as "refresh detail panel"). Defer to
            // mouseUp instead, so a drag never causes a flip. The
            // empty-cell + non-clip branches below set the scene
            // selection explicitly when they fire.
            auto* slot = m_project->getSlot(ti, si);
            bool hasClip = slot && !slot->empty();
            bool isPlaying = m_trackStates[ti].playing && m_trackStates[ti].playingScene == si;
            bool trackArmed = m_project->track(ti).armed;

            // Compute slot-local position
            float slotLocalX = cmx - gridX - ti * ::yawn::ui::Theme::kTrackWidth;

            bool isSlotRecording = m_trackStates[ti].recording
                               && m_trackStates[ti].recordingScene == si;

            const auto trackType = m_project->track(ti).type;

            // Record-setting pills — empty slots only. Length pill
            // cycles ∞ / 1 / 2 / 4 / 8 / 16; loop pill toggles. Both
            // hit-tested before the record-trigger click so clicking a
            // pill doesn't also start recording.
            if (!hasClip && slot && !rightClick && !isSlotRecording) {
                const float pad = ::yawn::ui::Theme::kSlotPadding;
                const float cellIX = cmx - gridX - ti * ::yawn::ui::Theme::kTrackWidth;
                const float cellIY = cmy - gridY - si * ::yawn::ui::Theme::kClipSlotHeight;
                const float iwLocal = ::yawn::ui::Theme::kTrackWidth - pad * 2;
                const float ihLocal = ::yawn::ui::Theme::kClipSlotHeight - pad * 2;
                const float pillH = 12.0f, lenW = 24.0f, loopW = 16.0f, gap = 3.0f;
                const float py  = pad + ihLocal - pillH - 4.0f;
                const float lenPx  = pad + iwLocal - lenW - 4.0f;
                const float loopPx = lenPx - loopW - gap;

                if (cellIY >= py && cellIY < py + pillH) {
                    if (cellIX >= lenPx && cellIX < lenPx + lenW) {
                        static constexpr int kCycle[] = {0, 1, 2, 4, 8, 16};
                        const int cur = slot->recordLengthBars;
                        int idx = 0;
                        for (int k = 0; k < 6; ++k) if (kCycle[k] == cur) { idx = k; break; }
                        const int next = kCycle[(idx + 1) % 6];
                        if (m_undoManager) {
                            m_undoManager->push({"Set Record Length",
                                [this, ti, si, cur]{
                                    auto* s = m_project->getSlot(ti, si);
                                    if (s) s->recordLengthBars = cur;
                                },
                                [this, ti, si, next]{
                                    auto* s = m_project->getSlot(ti, si);
                                    if (s) s->recordLengthBars = next;
                                }, ""});
                        }
                        slot->recordLengthBars = next;
                        return true;
                    }
                    if (cellIX >= loopPx && cellIX < loopPx + loopW) {
                        const bool was = slot->recordLoop;
                        if (m_undoManager) {
                            m_undoManager->push({"Toggle Record Loop",
                                [this, ti, si, was]{
                                    auto* s = m_project->getSlot(ti, si);
                                    if (s) s->recordLoop = was;
                                },
                                [this, ti, si, was]{
                                    auto* s = m_project->getSlot(ti, si);
                                    if (s) s->recordLoop = !was;
                                }, ""});
                        }
                        slot->recordLoop = !was;
                        return true;
                    }
                }
            }

            if (isSlotRecording) {
                // Any click on a recording slot stops recording (takes priority over context menu)
                auto recQ = m_project->track(ti).recordQuantize;
                LOG_INFO("User", "click recording slot → stop record (track=%d scene=%d type=%s)",
                         ti, si, trackType == Track::Type::Midi ? "midi" : "audio");
                if (trackType == Track::Type::Midi)
                    m_engine->sendCommand(audio::StopMidiRecordMsg{ti, recQ});
                else if (trackType == Track::Type::Audio)
                    m_engine->sendCommand(audio::StopAudioRecordMsg{ti, recQ});
                // No selection change for recording-stop interactions.
            } else if (rightClick) {
                m_lastRightClickTrack = ti;
                m_lastRightClickScene = si;
                m_selectedTrack  = ti;
                m_lastClickTrack = ti;
                m_selectedScene  = si;
                m_lastClickScene = si;
            } else if (slotLocalX < kIconZoneW + ::yawn::ui::Theme::kSlotPadding) {
                // Play-icon click — explicit launch/stop. Apply
                // selection immediately because there's no drag
                // gesture from this zone.
                m_selectedTrack  = ti;
                m_lastClickTrack = ti;
                m_selectedScene  = si;
                m_lastClickScene = si;
                if (isPlaying) {
                    LOG_INFO("User", "click play-icon → stop clip (track=%d scene=%d)", ti, si);
                    if (slot->audioClip)
                        m_engine->sendCommand(audio::StopClipMsg{ti});
                    else if (slot->midiClip)
                        m_engine->sendCommand(audio::StopMidiClipMsg{ti});
                    else if (slot->visualClip) {
                        // Visual stop — clear the engine layer + reset its
                        // launch state via the callback, and drop the grid
                        // play indicator (visuals have no engine feedback
                        // to clear it for us, unlike audio/MIDI).
                        if (m_onStopVisualClip) m_onStopVisualClip(ti);
                        m_trackStates[ti].playing      = false;
                        m_trackStates[ti].playingScene = -1;
                    }
                    m_project->track(ti).defaultScene = -1;
                } else if (hasClip) {
                    auto lq = slot->launchQuantize;
                    LOG_INFO("User", "click play-icon → launch clip (track=%d scene=%d type=%s)",
                             ti, si,
                             slot->audioClip ? "audio" :
                             slot->midiClip  ? "midi"  :
                             slot->visualClip ? "visual" : "?");
                    if (slot->audioClip)
                        m_engine->sendCommand(audio::LaunchClipMsg{ti, si, slot->audioClip.get(), lq, &slot->clipAutomation->lanes, slot->followAction});
                    else if (slot->midiClip)
                        m_engine->sendCommand(audio::LaunchMidiClipMsg{ti, si, slot->midiClip.get(), lq, &slot->clipAutomation->lanes, slot->followAction});
                    else if (slot->visualClip) {
                        if (m_onLaunchVisualClip)
                            m_onLaunchVisualClip(ti, si, slot->visualClip->firstShaderPath());
                        // Reflect play state so the grid shows the stop
                        // square on this slot and clears it from the
                        // previously-active row in this column. Audio/MIDI
                        // get this from engine feedback; visuals don't.
                        m_trackStates[ti].playing      = true;
                        m_trackStates[ti].playingScene = si;
                    }
                    m_project->track(ti).defaultScene = si;
                } else if (trackArmed) {
                    int rlb = slot ? slot->recordLengthBars : 0;
                    LOG_INFO("User", "click empty armed slot → start record (track=%d scene=%d type=%s rlb=%d)",
                             ti, si, trackType == Track::Type::Midi ? "midi" : "audio", rlb);
                    const auto recQ = m_project->track(ti).recordQuantize;
                    if (trackType == Track::Type::Midi)
                        m_engine->sendCommand(audio::StartMidiRecordMsg{ti, si, true, rlb, recQ});
                    else if (trackType == Track::Type::Audio)
                        m_engine->sendCommand(audio::StartAudioRecordMsg{ti, si, true, rlb, recQ});
                    // Visual tracks can't record.
                }
            } else {
                // SELECTION IS DEFERRED TO MOUSE-UP for clip cells.
                // Reason: clicking instantly selects → App immediately
                // switches the detail panel to show the clicked
                // track. If the click later turns out to be the
                // start of an Alt+drag (or long-press drag) into a
                // sample-receiving instrument on a DIFFERENT track,
                // the drop target disappears before the user
                // finishes the gesture. By deferring, the detail
                // panel only switches when we know it was a plain
                // click (mouse-up with no drag).
                const bool altHeld = (e.modifiers &
                    ::yawn::ui::fw2::ModifierKey::Alt) != 0;
                if (slot && !slot->empty()) {
                    // Start potential clip drag (launch + selection
                    // both deferred to mouseUp).
                    m_clipDragPending = true;
                    m_clipDragging    = false;
                    m_dragSourceTrack = ti;
                    m_dragSourceScene = si;
                    m_dragStartX      = e.x;
                    m_dragStartY      = e.y;
                    m_dragTargetTrack = -1;
                    m_dragTargetScene = -1;
                    m_clipDragCompleted = false;
                    m_dragStartAltHeld  = altHeld;
                    m_dragStartTimeMs   = e.timestampMs;
                    m_globalDragActive  = false;
                    captureMouse();  // ensure we receive mouse move events
                } else {
                    // Empty cell — no drag possible, so selection
                    // applies immediately like before.
                    m_selectedTrack  = ti;
                    m_lastClickTrack = ti;
                    m_selectedScene  = si;
                    m_lastClickScene = si;
                    if (trackArmed) {
                        int rlb = slot ? slot->recordLengthBars : 0;
                        LOG_INFO("User", "click body of empty armed slot → start record (track=%d scene=%d type=%s overdub=%d rlb=%d)",
                                 ti, si, trackType == Track::Type::Midi ? "midi" : "audio",
                                 !shift ? 1 : 0, rlb);
                        const auto recQ = m_project->track(ti).recordQuantize;
                        if (trackType == Track::Type::Midi)
                            m_engine->sendCommand(audio::StartMidiRecordMsg{ti, si, !shift, rlb, recQ});
                        else if (trackType == Track::Type::Audio)
                            m_engine->sendCommand(audio::StartAudioRecordMsg{ti, si, !shift, rlb, recQ});
                    }
                }
            }
            return true;
        }
    }
    return false;
}

bool SessionPanel::launchOrStopSlot(int ti, int si) {
    if (!m_project || !m_engine) return false;
    if (ti < 0 || ti >= m_project->numTracks()) return false;
    if (si < 0 || si >= m_project->numScenes()) return false;

    auto* slot = m_project->getSlot(ti, si);
    bool isPlaying = m_trackStates[ti].playing && m_trackStates[ti].playingScene == si;
    bool isRecording = m_trackStates[ti].recording && m_trackStates[ti].recordingScene == si;
    bool trackArmed = m_project->track(ti).armed;
    const auto trackType = m_project->track(ti).type;

    if (isRecording) {
        auto recQ = m_project->track(ti).recordQuantize;
        LOG_INFO("User", "launchOrStopSlot → stop record (track=%d scene=%d)", ti, si);
        if (trackType == Track::Type::Midi)
            m_engine->sendCommand(audio::StopMidiRecordMsg{ti, recQ});
        else if (trackType == Track::Type::Audio)
            m_engine->sendCommand(audio::StopAudioRecordMsg{ti, recQ});
    } else if (isPlaying) {
        LOG_INFO("User", "launchOrStopSlot → stop clip (track=%d scene=%d)", ti, si);
        if (slot && slot->audioClip)
            m_engine->sendCommand(audio::StopClipMsg{ti});
        else if (slot && slot->midiClip)
            m_engine->sendCommand(audio::StopMidiClipMsg{ti});
        else if (slot && slot->visualClip) {
            // Visual stop path — App clears the engine layer + resets
            // its launch-state trackers via the callback.
            if (m_onStopVisualClip) m_onStopVisualClip(ti);
            m_trackStates[ti].playing      = false;
            m_trackStates[ti].playingScene = -1;
        }
        m_project->track(ti).defaultScene = -1;
    } else if (slot && slot->audioClip) {
        m_engine->sendCommand(audio::LaunchClipMsg{ti, si, slot->audioClip.get(),
            slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
        m_project->track(ti).defaultScene = si;
    } else if (slot && slot->midiClip) {
        m_engine->sendCommand(audio::LaunchMidiClipMsg{ti, si, slot->midiClip.get(),
            slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
        m_project->track(ti).defaultScene = si;
    } else if (slot && slot->visualClip) {
        if (m_onLaunchVisualClip)
            m_onLaunchVisualClip(ti, si, slot->visualClip->firstShaderPath());
        m_project->track(ti).defaultScene = si;
        // Reflect play state so the grid shows a stop square on this
        // slot. Click again to stop via the isPlaying branch above.
        m_trackStates[ti].playing      = true;
        m_trackStates[ti].playingScene = si;
    } else if (trackArmed) {
        const int rlb = slot ? slot->recordLengthBars : 0;
        const auto recQ = m_project->track(ti).recordQuantize;
        if (trackType == Track::Type::Midi)
            m_engine->sendCommand(audio::StartMidiRecordMsg{ti, si, true, rlb, recQ});
        else if (trackType == Track::Type::Audio)
            m_engine->sendCommand(audio::StartAudioRecordMsg{ti, si, true, rlb, recQ});
        // Visual tracks can't record.
    } else {
        return false;
    }
    return true;
}

void SessionPanel::launchSlotAt(int ti, int si) {
    if (!m_project || !m_engine) return;
    if (ti < 0 || ti >= m_project->numTracks()) return;
    if (si < 0 || si >= m_project->numScenes()) return;
    auto* slot = m_project->getSlot(ti, si);
    if (slot && slot->audioClip) {
        m_engine->sendCommand(audio::LaunchClipMsg{ti, si, slot->audioClip.get(),
            slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
        m_project->track(ti).defaultScene = si;
    } else if (slot && slot->midiClip) {
        m_engine->sendCommand(audio::LaunchMidiClipMsg{ti, si, slot->midiClip.get(),
            slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
        m_project->track(ti).defaultScene = si;
    } else if (slot && slot->visualClip) {
        if (m_onLaunchVisualClip)
            m_onLaunchVisualClip(ti, si, slot->visualClip->firstShaderPath());
        m_project->track(ti).defaultScene = si;
        m_trackStates[ti].playing      = true;
        m_trackStates[ti].playingScene = si;
    }
}

void SessionPanel::launchScene(int scene) {
    if (!m_project || !m_engine) return;
    if (scene < 0 || scene >= m_project->numScenes()) return;
    for (int t = 0; t < m_project->numTracks(); ++t) {
        auto* slot = m_project->getSlot(t, scene);
        if (slot && slot->audioClip) {
            m_engine->sendCommand(audio::LaunchClipMsg{t, scene, slot->audioClip.get(),
                slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
            m_project->track(t).defaultScene = scene;
        } else if (slot && slot->midiClip) {
            m_engine->sendCommand(audio::LaunchMidiClipMsg{t, scene, slot->midiClip.get(),
                slot->launchQuantize, &slot->clipAutomation->lanes, slot->followAction});
            m_project->track(t).defaultScene = scene;
        } else if (slot && slot->visualClip) {
            if (m_onLaunchVisualClip)
                m_onLaunchVisualClip(t, scene, slot->visualClip->firstShaderPath());
            m_project->track(t).defaultScene = scene;
            m_trackStates[t].playing      = true;
            m_trackStates[t].playingScene = scene;
        } else if (m_project->track(t).type != Track::Type::Visual) {
            // Audio/MIDI tracks with empty slot → stop whatever's playing.
            // Visual tracks have no "stop" — leave the last shader loaded.
            m_engine->sendCommand(audio::StopClipMsg{t});
            m_engine->sendCommand(audio::StopMidiClipMsg{t});
            m_project->track(t).defaultScene = -1;
        }
    }
    m_activeScene = scene;
}

void SessionPanel::paintTrackHeaders(Renderer2D& r, TextMetrics& tm, float x, float y, float w) {
    if (!m_project) return;
    float h = ::yawn::ui::Theme::kTrackHeaderHeight;
    r.drawRect(x, y, w, h, ::yawn::ui::Theme::trackHeaderBg);
    r.drawRect(x, y + h - 1, w, 1, ::yawn::ui::Theme::clipSlotBorder);

    r.pushClip(x, y, w, h);
    const float labelSize = theme().metrics.fontSizeSmall;

    // ── Live-code ghost strip (improv visualization) ──
    // A 12px band at the bottom of each track header: this bar's
    // improv fires as beat-positioned ticks. Outlines = upcoming,
    // filled-fading = just fired (5 s window; alpha by age).
    if (m_ghostProvider) {
        const auto ghosts = m_ghostProvider();
        if (!ghosts.empty()) {
            const double pos = m_engine->transport().positionInBeats();
            const int bpb = std::max(1, m_engine->transport().beatsPerBar());
            const double barStart = std::floor(pos / bpb) * bpb;
            const double nowSec =
                std::chrono::duration<double>(
                    m_ghostClock.now().time_since_epoch()).count();
            const float stripH = 12.0f;
            for (const auto& g : ghosts) {
                if (g.track < 0 || g.track >= m_project->numTracks()) continue;
                // Only ghosts within the current bar window render.
                if (g.beat < barStart || g.beat >= barStart + bpb) {
                    if (g.fired && g.beat < barStart && nowSec - g.firedAtSec < 4.0) {
                        // fired just before the wrap — keep on view
                    } else {
                        continue;
                    }
                }
                float tx = x + g.track * ::yawn::ui::Theme::kTrackWidth - m_scrollX;
                float tw = ::yawn::ui::Theme::kTrackWidth;
                if (tx + tw < x || tx > x + w) continue;
                const float frac = static_cast<float>(
                    (g.beat - barStart) / static_cast<double>(bpb));
                const float gx = tx + 4.0f + frac * (tw - 8.0f) - 2.5f;
                const float gy = y + h - stripH - 1.0f + (stripH - 5.0f) * 0.5f;
                ::yawn::ui::Color col = ::yawn::ui::Theme::trackColors[
                    m_project->track(g.track).colorIndex %
                    ::yawn::ui::Theme::kNumTrackColors];
                // Velocity → tick height (quiet ghosts are shorter);
                // fired ghosts fade over ~3 s.
                const float hh = 5.0f + 4.0f * (g.vel7 / 127.0f);
                if (g.fired) {
                    const double age = nowSec - g.firedAtSec;
                    const uint8_t alpha = static_cast<uint8_t>(
                        std::max(0.0, 1.0 - age / 3.0) * 255.0);
                    col.a = alpha;
                    r.drawRect(gx, gy, 5.0f, hh, col);
                } else {
                    col.a = 150;
                    r.drawRectOutline(gx, gy, 5.0f, hh, col);
                }
            }
        }
    }

    for (int t = 0; t < m_project->numTracks(); ++t) {
        float tx = x + t * ::yawn::ui::Theme::kTrackWidth - m_scrollX;
        float tw = ::yawn::ui::Theme::kTrackWidth;
        if (tx + tw < x || tx > x + w) continue;

        if (t == m_selectedTrack)
            r.drawRect(tx + 1, y + 1, tw - 2, h - 2, ::yawn::ui::Color{50, 55, 65, 255});

        ::yawn::ui::Color col = ::yawn::ui::Theme::trackColors[
            m_project->track(t).colorIndex % ::yawn::ui::Theme::kNumTrackColors];
        r.drawRect(tx + 2, y + 2, tw - 4, 3, col);

        if (t == m_renameTrack) {
            // Inline rename text box — wraps around text at (tx+18, y+8)
            float textX = tx + 18, textY = y + 8;
            float boxX = tx + 14, boxY = y + 6;
            float boxW = tw - 18, boxH = 24;
            r.drawRect(boxX, boxY, boxW, boxH, ::yawn::ui::Color{20, 22, 28, 255});
            r.drawRectOutline(boxX, boxY, boxW, boxH, ::yawn::ui::Theme::transportAccent);

            // Compute the substring that fits in the box and cursor x.
            const std::string& text = m_renameText;
            const int bytes = static_cast<int>(text.size());
            int fitEnd = bytes;
            const float maxW = boxW - 4 - (textX - boxX);
            while (fitEnd > 0 &&
                   tm.textWidth(text.substr(0, fitEnd), labelSize) > maxW) {
                // Step back one UTF-8 code point.
                int step = 1;
                while (step < fitEnd &&
                       (static_cast<unsigned char>(text[fitEnd - step]) & 0xC0) == 0x80)
                    ++step;
                fitEnd -= step;
            }
            std::string visible = text.substr(0, fitEnd);
            if (!visible.empty()) {
                tm.drawText(r, visible, textX, textY, labelSize,
                             ::yawn::ui::Theme::textPrimary);
            }

            int cursorClamped = std::min(m_renameCursor, fitEnd);
            float cursorX = textX +
                tm.textWidth(text.substr(0, cursorClamped), labelSize);
            r.drawRect(cursorX, boxY + 2, 1, boxH - 4,
                        ::yawn::ui::Theme::transportAccent);
        } else {
            float textX = tx + 18, textY = y + 8;
            // Clip the name to the visible width so it doesn't spill over
            // the track-type icon on the next strip.
            const std::string& name = m_project->track(t).name;
            const float maxW = (tx + tw - 42) - textX;
            int fitEnd = static_cast<int>(name.size());
            while (fitEnd > 0 &&
                   tm.textWidth(name.substr(0, fitEnd), labelSize) > maxW) {
                int step = 1;
                while (step < fitEnd &&
                       (static_cast<unsigned char>(name[fitEnd - step]) & 0xC0) == 0x80)
                    ++step;
                fitEnd -= step;
            }
            if (fitEnd > 0) {
                tm.drawText(r, name.substr(0, fitEnd), textX, textY, labelSize,
                             ::yawn::ui::Theme::textPrimary);
            }
        }

        // Track type icon (left side) — waveform / MIDI port / visual frame.
        {
            const auto trackType = m_project->track(t).type;
            float iconSize = 10.0f;
            float ix = tx + 6;
            float iy = y + 7;  // above the track name
            if (trackType == Track::Type::Midi) {
                ::yawn::ui::Color iconCol{180,130,255,200};
                // MIDI DIN connector: circle with 3 dots inside
                float cr = iconSize * 0.5f;
                float ccx = ix + cr, ccy = iy + cr;
                r.drawFilledCircle(ccx, ccy, cr, iconCol, 16);
                ::yawn::ui::Color dot{30, 30, 35, 255};
                float dotR = 1.0f;
                r.drawFilledCircle(ccx - 2.5f, ccy, dotR, dot, 8);
                r.drawFilledCircle(ccx,        ccy, dotR, dot, 8);
                r.drawFilledCircle(ccx + 2.5f, ccy, dotR, dot, 8);
            } else if (trackType == Track::Type::Visual) {
                // Little monitor/frame glyph for visual tracks.
                ::yawn::ui::Color iconCol{110,200,230,220};
                r.drawRect(ix,              iy,              iconSize, 1.5f, iconCol);
                r.drawRect(ix,              iy + iconSize-1.5f, iconSize, 1.5f, iconCol);
                r.drawRect(ix,              iy,              1.5f, iconSize, iconCol);
                r.drawRect(ix + iconSize-1.5f, iy,           1.5f, iconSize, iconCol);
                r.drawFilledCircle(ix + iconSize*0.5f, iy + iconSize*0.5f,
                                    1.8f, iconCol, 10);
            } else {
                ::yawn::ui::Color iconCol{130,200,130,200};
                // Audio waveform icon: 5 vertical bars of varying height
                float barW = 1.5f, gap = 1.0f;
                float heights[] = {3, 7, 10, 6, 4};
                for (int b = 0; b < 5; ++b) {
                    float bh = heights[b];
                    r.drawRect(ix + b * (barW + gap), iy + (iconSize - bh) * 0.5f,
                               barW, bh, iconCol);
                }
            }
        }

        r.drawRect(tx + tw - 1, y, 1, h, ::yawn::ui::Theme::clipSlotBorder);
    }
    r.popClip();
}

void SessionPanel::paintSceneLabels(Renderer2D& r, TextMetrics& tm, float x, float y, float h) {
    if (!m_project) return;
    float w = ::yawn::ui::Theme::kSceneLabelWidth;
    r.drawRect(x, y, w, h, ::yawn::ui::Theme::sceneLabelBg);

    r.pushClip(x, y, w, h);
    const float labelSize = theme().metrics.fontSizeSmall;
    const float lh = tm.lineHeight(labelSize);

    // Arming is per-track (a column property), so if any track is
    // armed every scene-launch will record on it — drive the red/green
    // launch affordance off this single flag.
    bool anyArmed = false;
    for (int t = 0; t < m_project->numTracks(); ++t)
        if (m_project->track(t).armed) { anyArmed = true; break; }

    for (int s = 0; s < m_project->numScenes(); ++s) {
        float sy = y + s * ::yawn::ui::Theme::kClipSlotHeight - m_scrollY;
        float sh = ::yawn::ui::Theme::kClipSlotHeight;
        if (sy + sh < y || sy > y + h) continue;

        r.drawRect(x + 2, sy + 2, w - 4, sh - 4, ::yawn::ui::Theme::clipSlotEmpty);

        const std::string& name = m_project->scene(s).name;
        if (!name.empty()) {
            float textX = x + 8;
            float textY = sy + sh * 0.5f - lh * 0.5f;
            tm.drawText(r, name, textX, textY, labelSize,
                         ::yawn::ui::Theme::textSecondary);
        }

        // Record-target indicator — small filled red dot in the
        // top-left corner of the scene-label cell that's armed as
        // the next session-record target. The previous version drew
        // a full red ring + corner dot which read like a stop
        // button; users tried to click it expecting playback to
        // stop. Smaller dot is enough to communicate "this row
        // gets the take" without the affordance confusion.
        if (s == m_recordTargetScene) {
            const ::yawn::ui::Color recCol{255, 60, 60, 240};
            const float dotR = std::min(4.0f, sh * 0.14f);
            r.drawRect(x + 4, sy + 4, dotR * 2, dotR * 2, recCol);
        }

        // Scene-launch affordance — a play triangle on the right of the
        // scene square. Red when any track is armed (launching this row
        // records on the armed track[s] while the rest play back);
        // green when nothing is armed but the row has at least one clip
        // to launch. Empty, unarmed rows get no triangle.
        bool rowHasClip = false;
        for (int t = 0; t < m_project->numTracks(); ++t) {
            auto* sl = m_project->getSlot(t, s);
            if (sl && !sl->empty()) { rowHasClip = true; break; }
        }
        if (anyArmed || rowHasClip) {
            const ::yawn::ui::Color triCol = anyArmed
                ? ::yawn::ui::Color{225, 60, 60, 230}
                : ::yawn::ui::Color{80, 215, 110, 230};
            const float triCX = x + w - 13.0f;
            const float triCY = sy + sh * 0.5f;
            r.drawTriangle(triCX - 3.0f, triCY - 5.0f,
                           triCX - 3.0f, triCY + 5.0f,
                           triCX + 5.0f, triCY, triCol);
        }

        r.drawRect(x, sy + sh - 1, w, 1, ::yawn::ui::Theme::clipSlotBorder);
    }
    r.popClip();
}

void SessionPanel::paintClipGrid(Renderer2D& r, TextMetrics& tm, float x, float y, float w, float h) {
    if (!m_project) return;
    r.pushClip(x, y, w, h);
    for (int t = 0; t < m_project->numTracks(); ++t) {
        for (int s = 0; s < m_project->numScenes(); ++s) {
            float sx = x + t * ::yawn::ui::Theme::kTrackWidth - m_scrollX;
            float sy = y + s * ::yawn::ui::Theme::kClipSlotHeight - m_scrollY;
            float sw = ::yawn::ui::Theme::kTrackWidth;
            float sh = ::yawn::ui::Theme::kClipSlotHeight;
            if (sx + sw < x || sx > x + w) continue;
            if (sy + sh < y || sy > y + h) continue;
            paintClipSlot(r, tm, t, s, sx, sy, sw, sh);
        }
    }

    // Controller grid region overlay
    if (m_showGridRegion) {
        float rx = x + m_gridOriginTrack * ::yawn::ui::Theme::kTrackWidth - m_scrollX;
        float ry = y + m_gridOriginScene * ::yawn::ui::Theme::kClipSlotHeight - m_scrollY;
        float rw = m_gridCols * ::yawn::ui::Theme::kTrackWidth;
        float rh = m_gridRows * ::yawn::ui::Theme::kClipSlotHeight;
        r.drawRect(rx, ry, rw, rh, ::yawn::ui::Color{255, 80, 80, 25});
        r.drawRectOutline(rx, ry, rw, rh, ::yawn::ui::Color{255, 80, 80, 160}, 2.0f);
    }

    // Clip drag visual feedback
    if (m_clipDragging && m_dragSourceTrack >= 0) {
        // Dim the source slot
        float srcX = x + m_dragSourceTrack * ::yawn::ui::Theme::kTrackWidth - m_scrollX;
        float srcY = y + m_dragSourceScene * ::yawn::ui::Theme::kClipSlotHeight - m_scrollY;
        r.drawRect(srcX, srcY, ::yawn::ui::Theme::kTrackWidth, ::yawn::ui::Theme::kClipSlotHeight,
                   ::yawn::ui::Color{0, 0, 0, m_clipDragIsCopy ? (uint8_t)60 : (uint8_t)120});

        // Highlight the target slot
        if (m_dragTargetTrack >= 0 && m_dragTargetScene >= 0 &&
            !(m_dragTargetTrack == m_dragSourceTrack &&
              m_dragTargetScene == m_dragSourceScene)) {
            float dstX = x + m_dragTargetTrack * ::yawn::ui::Theme::kTrackWidth - m_scrollX;
            float dstY = y + m_dragTargetScene * ::yawn::ui::Theme::kClipSlotHeight - m_scrollY;
            ::yawn::ui::Color highlight = m_clipDragIsCopy
                ? ::yawn::ui::Color{80, 180, 255, 60}
                : ::yawn::ui::Color{80, 255, 80, 60};
            r.drawRect(dstX, dstY, ::yawn::ui::Theme::kTrackWidth, ::yawn::ui::Theme::kClipSlotHeight, highlight);
            ::yawn::ui::Color border = m_clipDragIsCopy
                ? ::yawn::ui::Color{80, 180, 255, 200}
                : ::yawn::ui::Color{80, 255, 80, 200};
            r.drawRectOutline(dstX, dstY, ::yawn::ui::Theme::kTrackWidth, ::yawn::ui::Theme::kClipSlotHeight, border, 2.0f);

            // "+" indicator for copy mode
            if (m_clipDragIsCopy) {
                float cx = dstX + ::yawn::ui::Theme::kTrackWidth - 14.0f;
                float cy = dstY + 4.0f;
                r.drawRect(cx, cy, 10, 10, ::yawn::ui::Color{80, 180, 255, 220});
                r.drawRect(cx + 4, cy + 2, 2, 6, ::yawn::ui::Color{255, 255, 255, 255});
                r.drawRect(cx + 2, cy + 4, 6, 2, ::yawn::ui::Color{255, 255, 255, 255});
            }
        }
    }

    // MIDI-loop drag-to-slot drop feedback: highlight the cell under
    // the cursor. Blue/green when it's a valid MIDI-track cell, red
    // when the track underneath can't accept a MIDI loop.
    {
        auto& dm = ::yawn::ui::fw2::DragManager::instance();
        if (dm.isDraggingMidiLoop() && m_project) {
            int dt = -1, ds = -1;
            if (cellAtScreen(dm.currentX(), dm.currentY(), dt, ds)) {
                float dstX = x + dt * ::yawn::ui::Theme::kTrackWidth - m_scrollX;
                float dstY = y + ds * ::yawn::ui::Theme::kClipSlotHeight - m_scrollY;
                const bool ok = m_project->track(dt).type == Track::Type::Midi;
                ::yawn::ui::Color fill   = ok ? ::yawn::ui::Color{90, 200, 255, 70}
                                              : ::yawn::ui::Color{255, 90, 90, 50};
                ::yawn::ui::Color border = ok ? ::yawn::ui::Color{90, 200, 255, 220}
                                              : ::yawn::ui::Color{255, 90, 90, 180};
                r.drawRect(dstX, dstY, ::yawn::ui::Theme::kTrackWidth,
                           ::yawn::ui::Theme::kClipSlotHeight, fill);
                r.drawRectOutline(dstX, dstY, ::yawn::ui::Theme::kTrackWidth,
                                  ::yawn::ui::Theme::kClipSlotHeight, border, 2.0f);
            }
        }
    }

    r.popClip();
    (void)tm;
}

void SessionPanel::paintHScrollbar(Renderer2D& r, float x, float y, float w) {
    r.drawRect(m_bounds.x, y, m_bounds.w, kScrollbarH, ::yawn::ui::Color{40, 40, 45});
    if (!m_project) return;
    float contentW = m_project->numTracks() * ::yawn::ui::Theme::kTrackWidth;
    if (contentW <= w) return;
    float thumbW = std::max(20.0f, w * (w / std::max(1.0f, contentW)));
    float maxScroll = contentW - w;
    float scrollFrac = m_scrollX / std::max(1.0f, maxScroll);
    float thumbX = x + scrollFrac * (w - thumbW);
    ::yawn::ui::Color thumbCol = (m_hsbDragging || m_hsbHovered)
        ? ::yawn::ui::Color{120, 120, 130}
        : ::yawn::ui::Color{90, 90, 100};
    r.drawRect(thumbX, y, thumbW, kScrollbarH, thumbCol);
}

unsigned SessionPanel::getThumbnailTexture(const std::string& path) const {
    if (path.empty()) return 0;
    auto it = m_thumbnailCache.find(path);
    if (it != m_thumbnailCache.end()) return it->second;

    int w = 0, h = 0, n = 0;
    unsigned char* pix = stbi_load(path.c_str(), &w, &h, &n, 4);
    if (!pix) {
        // Cache the negative result (0) so we don't retry every frame.
        m_thumbnailCache.emplace(path, 0);
        return 0;
    }
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, pix);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    stbi_image_free(pix);

    m_thumbnailCache.emplace(path, tex);
    return tex;
}

void SessionPanel::paintClipSlot(Renderer2D& r, TextMetrics& tm, int ti, int si,
                   float x, float y, float w, float h) {
    float pad = ::yawn::ui::Theme::kSlotPadding;
    float ix = x + pad, iy = y + pad;
    float iw = w - pad * 2, ih = h - pad * 2;

    const auto* slot = m_project->getSlot(ti, si);
    bool hasClip = slot && !slot->empty();
    const audio::Clip* aClip = slot ? slot->audioClip.get() : nullptr;
    const midi::MidiClip* mClip = slot ? slot->midiClip.get() : nullptr;
    const visual::VisualClip* vClip = slot ? slot->visualClip.get() : nullptr;

    // Reserved bottom band where the per-slot record-setting pills
    // (length + loop) sit. ALL clip-content rendering (audio
    // waveform, MIDI note preview, live recording waveform) leaves
    // this band clear so the pills stay readable in every clip
    // state — the pills themselves describe how the slot will
    // behave on its next recording, which is meaningful regardless
    // of whether a clip currently occupies the slot.
    constexpr float kPillRowReserve = 18.0f;
    bool isPlaying = m_trackStates[ti].playing && m_trackStates[ti].playingScene == si;
    bool trackArmed = m_project->track(ti).armed;
    bool recReady = !hasClip && trackArmed;
    bool recFullyArmed = recReady && m_globalRecordArmed;
    bool isRecording = m_trackStates[ti].recording
                    && m_trackStates[ti].recordingScene == si;
    bool isHovered = (m_hoveredTrack == ti && m_hoveredScene == si);
    bool iconHovered = isHovered && m_hoveredIcon;

    ::yawn::ui::Color bgCol = hasClip
        ? ::yawn::ui::Theme::panelBg
        : ::yawn::ui::Theme::clipSlotEmpty;
    r.drawRect(ix, iy, iw, ih, bgCol);

    // Video thumbnail behind the clip content, dimmed so the clip name
    // and play icon stay readable.
    if (vClip && !vClip->thumbnailPath.empty()) {
        GLuint tex = getThumbnailTexture(vClip->thumbnailPath);
        if (tex) {
            float contentX = ix + kIconZoneW;
            float contentW = iw - kIconZoneW;
            r.drawTexturedQuad(contentX, iy, contentW, ih,
                                0.0f, 0.0f, 1.0f, 1.0f,
                                ::yawn::ui::Color{255, 255, 255, 160}, tex);
        }
    }

    const float smallSize = theme().metrics.fontSizeSmall;

    // "Importing…" overlay — shown while a background video transcode is
    // in progress for this slot.
    if (isSlotImporting(ti, si)) {
        r.drawRect(ix, iy, iw, ih, ::yawn::ui::Color{30, 50, 80, 220});
        float pct   = std::clamp(slotImportProgress(ti, si), 0.0f, 1.0f);
        char label[48];
        if (pct > 0.0f) std::snprintf(label, sizeof(label), "importing… %d%%",
                                        static_cast<int>(pct * 100.0f));
        else            std::snprintf(label, sizeof(label), "importing…");
        tm.drawText(r, label, ix + 6, iy + ih * 0.5f, smallSize,
                     ::yawn::ui::Color{200, 220, 255, 255});
        // Thin progress bar hugging the bottom of the slot.
        float barH = 3.0f;
        r.drawRect(ix, iy + ih - barH, iw, barH, ::yawn::ui::Color{20, 30, 50, 255});
        r.drawRect(ix, iy + ih - barH, iw * pct, barH, ::yawn::ui::Color{120, 200, 255, 255});
        return;
    }

    // Icon zone (left side)
    float iconCX = ix + kIconZoneW * 0.5f;
    float iconCY = iy + ih * 0.5f;
    ::yawn::ui::Color iconBg = iconHovered
        ? ::yawn::ui::Color{45, 45, 50, 255}
        : ::yawn::ui::Color{30, 30, 33, 255};
    r.drawRect(ix, iy, kIconZoneW, ih, iconBg);

    if (isRecording) {
        // Pulsing record circle
        float pulse = (std::sin(m_animTimer * 4.0f) + 1.0f) * 0.5f;
        uint8_t a = static_cast<uint8_t>(150 + static_cast<int>(pulse * 105));
        ::yawn::ui::Color recCol = ::yawn::ui::Color{220, 40, 40, a};
        r.drawFilledCircle(iconCX, iconCY, 5.0f, recCol, 16);
    } else if (isPlaying) {
        // Stop square (green)
        ::yawn::ui::Color stopCol = iconHovered
            ? ::yawn::ui::Color{100, 255, 100}
            : ::yawn::ui::Theme::playing;
        float half = 4.5f;
        r.drawRect(iconCX - half, iconCY - half, half * 2, half * 2, stopCol);
    } else if (hasClip) {
        // Play triangle
        ::yawn::ui::Color trkCol = ::yawn::ui::Theme::trackColors[
            m_project->track(ti).colorIndex % ::yawn::ui::Theme::kNumTrackColors];
        ::yawn::ui::Color triCol = iconHovered ? trkCol : trkCol.withAlpha(180);
        r.drawTriangle(iconCX - 3.0f, iconCY - 5.5f,
                        iconCX - 3.0f, iconCY + 5.5f,
                        iconCX + 5.0f, iconCY, triCol);
    } else if (recReady) {
        // Record-ready circle
        ::yawn::ui::Color recCol = recFullyArmed
            ? (iconHovered ? ::yawn::ui::Color{230, 50, 50} : ::yawn::ui::Color{200, 40, 40})
            : (iconHovered ? ::yawn::ui::Color{170, 60, 60} : ::yawn::ui::Color{140, 50, 50});
        r.drawFilledCircle(iconCX, iconCY, 4.5f, recCol, 16);
    }

    // Clip content (right of icon zone)
    float contentX = ix + kIconZoneW;
    float contentW = iw - kIconZoneW;

    if (hasClip) {
        ::yawn::ui::Color trkCol = ::yawn::ui::Theme::trackColors[
            m_project->track(ti).colorIndex % ::yawn::ui::Theme::kNumTrackColors];
        r.drawRect(contentX, iy, 2, ih, trkCol);

        // Clip name
        const std::string& name = aClip ? aClip->name
            : (mClip ? mClip->name()
            : (vClip ? vClip->name : std::string()));
        if (!name.empty()) {
            // Strip leading path components (everything up to + including
            // the last '/' or '\\') so only the file/clip stem shows.
            size_t cut = name.find_last_of("/\\");
            std::string display = (cut == std::string::npos)
                ? name : name.substr(cut + 1);

            const float maxW = (ix + iw - 4) - (contentX + 5);
            int fitEnd = static_cast<int>(display.size());
            while (fitEnd > 0 &&
                   tm.textWidth(display.substr(0, fitEnd), smallSize) > maxW) {
                int step = 1;
                while (step < fitEnd &&
                       (static_cast<unsigned char>(display[fitEnd - step]) & 0xC0) == 0x80)
                    ++step;
                fitEnd -= step;
            }
            if (fitEnd > 0) {
                tm.drawText(r, display.substr(0, fitEnd),
                             contentX + 5, iy + 2, smallSize,
                             ::yawn::ui::Theme::textPrimary);
            }
        }

        // Audio waveform
        if (aClip && aClip->buffer && aClip->buffer->numFrames() > 0) {
            float wfY = iy + 18, wfH = ih - 22 - kPillRowReserve;
            ::yawn::ui::Color wfCol = trkCol.withAlpha(160);
            int nch = aClip->buffer->numChannels();
            if (nch >= 2) {
                r.drawWaveformStereo(aClip->buffer->channelData(0),
                                     aClip->buffer->channelData(1),
                                     aClip->buffer->numFrames(),
                                     contentX + 4, wfY, contentW - 8, wfH, wfCol);
            } else {
                r.drawWaveform(aClip->buffer->channelData(0),
                               aClip->buffer->numFrames(),
                               contentX + 4, wfY, contentW - 8, wfH, wfCol);
            }
            if (isPlaying) {
                int64_t pos = m_trackStates[ti].playPosition;
                float frac = std::fmod(
                    static_cast<float>(pos) / aClip->buffer->numFrames(), 1.0f);
                r.drawRect(contentX + 4 + frac * (contentW - 8), wfY, 2, wfH,
                            ::yawn::ui::Theme::playing);
            }
        }

        // MIDI notes
        if (mClip && mClip->noteCount() > 0) {
            float nY = iy + 18, nH = ih - 22 - kPillRowReserve;

            // Drum-grid glyph: a clip whose notes are all on the GM drum
            // channel (9 — what yawn.drums{} and the factory loops emit)
            // reads better as a step grid than as pitch bars.
            bool isDrum = true;
            for (int i = 0; i < mClip->noteCount(); ++i) {
                if (mClip->note(i).channel != 9) { isDrum = false; break; }
            }
            if (isDrum) {
                double len = mClip->lengthBeats();
                // Rows: distinct pitches, most-active first (cap 4 — a
                // row per voice; the rare extras share the last row).
                std::vector<std::pair<int, int>> voices;   // pitch, hits
                for (int i = 0; i < mClip->noteCount(); ++i) {
                    const int p = mClip->note(i).pitch;
                    bool found = false;
                    for (auto& v : voices)
                        if (v.first == p) { ++v.second; found = true; break; }
                    if (!found) voices.push_back({p, 1});
                }
                std::sort(voices.begin(), voices.end(),
                          [](const auto& a, const auto& b) {
                              return a.second > b.second;
                          });
                if (voices.size() > 4) voices.resize(4);
                std::sort(voices.begin(), voices.end());   // draw low→high
                const float rowH = nH / static_cast<float>(voices.size());
                const float dotW = std::max(2.0f, (contentW - 8.0f) *
                                                  (1.0f / 16.0f) * 0.6f);
                for (const auto& v : voices) {
                    const float rowY = nY + nH -
                        (static_cast<float>(voices.rend() - std::find(
                             voices.rbegin(), voices.rend(), v)) /
                         static_cast<float>(voices.size())) * nH;
                    for (int i = 0; i < mClip->noteCount(); ++i) {
                        const auto& n = mClip->note(i);
                        if (n.pitch != v.first) continue;
                        const float nx = contentX + 4 +
                            static_cast<float>(n.startBeat / len) *
                            (contentW - 8);
                        const uint8_t a = static_cast<uint8_t>(
                            90 + static_cast<float>(n.velocity) / 65535.0f * 150.0f);
                        r.drawRect(nx, rowY + (rowH - dotW) * 0.5f,
                                   dotW, dotW, trkCol.withAlpha(a));
                    }
                }
            } else {
            ::yawn::ui::Color noteCol = trkCol.withAlpha(180);
            int minP = 127, maxP = 0;
            for (int i = 0; i < mClip->noteCount(); ++i) {
                int p = mClip->note(i).pitch;
                if (p < minP) minP = p;
                if (p > maxP) maxP = p;
            }
            int pRange = std::max(1, maxP - minP + 1);
            double len = mClip->lengthBeats();
            // Visual note-bar height is capped — single-pitch clips
            // (drum patterns on one pad, basslines on a single root,
            // glitch loops with one MIDI note) used to render as
            // full-cell-height bars, which combined with narrow widths
            // turned the preview into vertical lines. Cap at kMaxNoteH
            // so the preview always reads as horizontal blocks; centre
            // each note inside its pitch band so multi-pitch clips
            // still distribute vertically.
            constexpr float kMaxNoteH = 8.0f;
            const float bandH = nH / static_cast<float>(pRange);
            const float drawH = std::max(1.0f, std::min(bandH, kMaxNoteH));
            for (int i = 0; i < mClip->noteCount(); ++i) {
                const auto& n = mClip->note(i);
                float nx = contentX + 4 + static_cast<float>(n.startBeat / len) * (contentW - 8);
                float nw = std::max(1.0f,
                    static_cast<float>(n.duration / len) * (contentW - 8));
                // bandTop = top edge of this pitch's slot inside the
                // preview area. Higher pitches sit higher; same Y math
                // as before, just before the height cap.
                float bandTop = nY + nH -
                    (static_cast<float>(n.pitch - minP + 1) / pRange) * nH;
                float ny = bandTop + (bandH - drawH) * 0.5f;
                // Velocity shading: louder notes are more opaque, so a
                // groove's accents read at a glance.
                const uint8_t a = static_cast<uint8_t>(
                    70 + static_cast<float>(n.velocity) / 65535.0f * 150.0f);
                r.drawRect(nx, ny, nw, drawH, trkCol.withAlpha(a));
            }
            }

            // MIDI playhead
            if (isPlaying && m_trackStates[ti].isMidiPlaying) {
                float frac = m_trackStates[ti].midiPlayFrac;
                float phX = contentX + 4 + frac * (contentW - 8);
                r.drawRect(phX, nY, 2, nH, ::yawn::ui::Theme::playing);
            }
        }

        // Playing border pulse
        if (isPlaying) {
            float pulse = (std::sin(m_animTimer * 6.0f) + 1.0f) * 0.5f;
            ::yawn::ui::Color bc = ::yawn::ui::Theme::playing.withAlpha(
                static_cast<uint8_t>(150 + pulse * 105));
            r.drawRectOutline(ix, iy, iw, ih, bc, 2.0f);
        }
    }

    // Recording border pulse (outside hasClip block for armed empty slots too)
    if (isRecording) {
        // ── Live waveform of the in-progress recording ──
        // Only draws on audio tracks (MIDI clips don't have a
        // sample buffer to visualise). The engine accessor is racy-
        // by-design but safe — see liveAudioRecording() docs.
        // Audio thread keeps the buffer allocated for the duration
        // of recording (no clear/shrink_to_fit on the audio thread),
        // so the data() pointer stays valid as long as `active==true`.
        if (m_engine && m_project &&
            m_project->track(ti).type == Track::Type::Audio) {
            auto live = m_engine->liveAudioRecording(ti);
            if (live.active && live.data && live.frames > 0 &&
                live.sceneIndex == si && live.maxFrames > 0) {
                // Reserve the bottom band for the record-setting
                // pills (length + loop) — same kPillRowReserve used
                // by the loaded-clip waveform / MIDI preview paths
                // above so the pill row is always clear regardless
                // of clip state.
                float wfY = iy + 18.0f;
                float wfH = ih - 22.0f - kPillRowReserve;
                if (wfH > 4.0f) {
                    // Show the entire recording so far across the
                    // full cell width — gives a "tape filling up"
                    // visual as samples arrive. drawWaveform takes a
                    // sample count so we just hand it the live frame
                    // count; the renderer downsamples to fit the
                    // pixel width.
                    const ::yawn::ui::Color recWaveCol{220, 60, 60, 200};
                    if (live.channels >= 2) {
                        r.drawWaveformStereo(
                            live.data,                                // ch0
                            live.data + live.maxFrames,               // ch1
                            static_cast<int>(live.frames),
                            contentX + 4, wfY,
                            contentW - 8, wfH, recWaveCol);
                    } else {
                        r.drawWaveform(
                            live.data,
                            static_cast<int>(live.frames),
                            contentX + 4, wfY,
                            contentW - 8, wfH, recWaveCol);
                    }
                }
            }
        }

        // ── Live MIDI notes of the in-progress recording ──
        // MIDI tracks have no sample buffer; instead we draw the notes
        // captured so far, the same way the loaded-clip preview above
        // draws note bars. Same lock-free snapshot model as the audio
        // waveform (see liveMidiRecording() docs). Held notes
        // (endBeat < 0) are drawn extended to the current playhead so
        // sustained notes grow in real time rather than popping in only
        // when released.
        else if (m_engine && m_project &&
                 m_project->track(ti).type == Track::Type::Midi) {
            auto live = m_engine->liveMidiRecording(ti);
            if (live.active && live.notes && live.noteCount > 0 &&
                live.sceneIndex == si && !live.pendingStart &&
                live.lengthBeats > 0.0) {
                float nY = iy + 18.0f;
                float nH = ih - 22.0f - kPillRowReserve;
                if (nH > 4.0f) {
                    const double len = live.lengthBeats;
                    // Pitch range across the notes captured so far.
                    int minP = 127, maxP = 0;
                    for (int i = 0; i < live.noteCount; ++i) {
                        int p = live.notes[i].pitch;
                        if (p < minP) minP = p;
                        if (p > maxP) maxP = p;
                    }
                    int pRange = std::max(1, maxP - minP + 1);
                    constexpr float kMaxNoteH = 8.0f;
                    const float bandH = nH / static_cast<float>(pRange);
                    const float drawH = std::max(1.0f, std::min(bandH, kMaxNoteH));
                    const ::yawn::ui::Color recNoteCol{235, 90, 90, 220};
                    for (int i = 0; i < live.noteCount; ++i) {
                        const auto& n = live.notes[i];
                        double sB = n.startBeat;
                        if (sB > len) continue;  // beyond the view yet
                        double eB = (n.endBeat < 0.0f)
                                  ? live.currentBeatRel        // still held
                                  : static_cast<double>(n.endBeat);
                        if (eB < sB) eB = sB;
                        if (eB > len) eB = len;
                        float nx = contentX + 4 +
                            static_cast<float>(sB / len) * (contentW - 8);
                        float nw = std::max(1.0f,
                            static_cast<float>((eB - sB) / len) * (contentW - 8));
                        float bandTop = nY + nH -
                            (static_cast<float>(n.pitch - minP + 1) / pRange) * nH;
                        float ny = bandTop + (bandH - drawH) * 0.5f;
                        r.drawRect(nx, ny, nw, drawH, recNoteCol);
                    }
                    // Record playhead line.
                    float frac = static_cast<float>(
                        std::min(1.0, live.currentBeatRel / len));
                    float phX = contentX + 4 + frac * (contentW - 8);
                    r.drawRect(phX, nY, 2, nH,
                               ::yawn::ui::Color{235, 120, 120, 230});
                }
            }
        }

        float pulse = (std::sin(m_animTimer * 4.0f) + 1.0f) * 0.5f;
        ::yawn::ui::Color recCol = ::yawn::ui::Color{220, 40, 40}.withAlpha(
            static_cast<uint8_t>(150 + static_cast<int>(pulse * 105)));
        r.drawRectOutline(ix, iy, iw, ih, recCol, 2.0f);
    }

    // ── Recorded-bar readout + playback-position pie ──
    // Applies to audio and MIDI content clips (and to a slot that is
    // actively recording into an empty cell). The bar readout sits in
    // the bottom-left band, clear of the record-setting pills on the
    // right; the pie is a small clock in the top-right that fills
    // clockwise from 12 o'clock as the clip plays through its loop.
    if (m_engine && (aClip || mClip || isRecording)) {
        const bool isAudioTrk = m_project->track(ti).type == Track::Type::Audio;
        const bool isMidiTrk  = m_project->track(ti).type == Track::Type::Midi;
        if (isAudioTrk || isMidiTrk) {
            const int    beatsPerBar = std::max(1, m_engine->transport().beatsPerBar());
            const double bpm         = std::max(1.0, m_engine->transport().bpm());
            const double srate       = std::max(1.0, m_engine->sampleRate());

            // Length in beats: live recorded length while recording,
            // else the clip's own length (MIDI: beats; audio: derived
            // from frame count at the project tempo).
            double clipBeats = 0.0;
            if (isRecording) {
                if (isAudioTrk) {
                    auto la = m_engine->liveAudioRecording(ti);
                    if (la.active && la.sceneIndex == si) clipBeats = la.currentBeatRel;
                } else {
                    auto lm = m_engine->liveMidiRecording(ti);
                    if (lm.active && lm.sceneIndex == si) clipBeats = lm.currentBeatRel;
                }
            } else if (mClip) {
                clipBeats = mClip->lengthBeats();
            } else if (aClip && aClip->buffer && aClip->buffer->numFrames() > 0) {
                clipBeats = (static_cast<double>(aClip->buffer->numFrames()) / srate)
                          * (bpm / 60.0);
            }

            if (clipBeats > 0.0) {
                double bars = clipBeats / static_cast<double>(beatsPerBar);
                char bbuf[24];
                if (std::fabs(bars - std::round(bars)) < 0.05)
                    std::snprintf(bbuf, sizeof(bbuf), "%d bars",
                                  static_cast<int>(std::lround(bars)));
                else
                    std::snprintf(bbuf, sizeof(bbuf), "%.1f bars", bars);
                const ::yawn::ui::Color barCol = isRecording
                    ? ::yawn::ui::Color{255, 150, 150, 235}
                    : ::yawn::ui::Color{175, 175, 185, 210};
                tm.drawText(r, bbuf, contentX + 5, iy + ih - 20.0f,
                             smallSize, barCol);
            }

            // Playback-position pie clock (top-right corner).
            if (isPlaying) {
                double frac = -1.0;
                if (mClip && m_trackStates[ti].isMidiPlaying) {
                    frac = m_trackStates[ti].midiPlayFrac;
                } else if (aClip && aClip->buffer && aClip->buffer->numFrames() > 0) {
                    frac = std::fmod(
                        static_cast<double>(m_trackStates[ti].playPosition) /
                        static_cast<double>(aClip->buffer->numFrames()), 1.0);
                }
                if (frac >= 0.0) {
                    frac = std::clamp(frac, 0.0, 1.0);
                    const float pcx = ix + iw - 11.0f;
                    const float pcy = iy + 11.0f;
                    const float pr  = 7.0f;
                    r.drawFilledCircle(pcx, pcy, pr + 1.0f,
                                       ::yawn::ui::Color{0, 0, 0, 170}, 20);
                    r.drawFilledCircle(pcx, pcy, pr,
                                       ::yawn::ui::Color{40, 40, 46, 220}, 20);
                    constexpr float kHalfPi = 1.5707963f;
                    constexpr float kTwoPi  = 6.2831853f;
                    r.drawPie(pcx, pcy, pr, -kHalfPi,
                              static_cast<float>(frac) * kTwoPi,
                              ::yawn::ui::Theme::playing, 28);
                }
            }
        }
    }

    // ── Visual clip: musical-length readout (parity with audio/MIDI) ──
    // Shows the clip's length as "N bars" in the bottom-left band, like
    // audio/MIDI content clips. Tempo-synced clips (which follow the BPM)
    // are drawn in an accent colour; free-running clips are dimmed since
    // their length is then only informational (drives follow-actions).
    if (m_engine && vClip &&
        m_project->track(ti).type == Track::Type::Visual) {
        const int beatsPerBar = std::max(1, m_engine->transport().beatsPerBar());
        const double clipBeats = vClip->lengthBeats;
        if (clipBeats > 0.0) {
            double bars = clipBeats / static_cast<double>(beatsPerBar);
            char bbuf[24];
            if (std::fabs(bars - std::round(bars)) < 0.05)
                std::snprintf(bbuf, sizeof(bbuf), "%d bars",
                              static_cast<int>(std::lround(bars)));
            else
                std::snprintf(bbuf, sizeof(bbuf), "%.1f bars", bars);
            const ::yawn::ui::Color barCol = vClip->tempoSync
                ? ::yawn::ui::Color{130, 200, 235, 225}
                : ::yawn::ui::Color{150, 150, 160, 150};
            tm.drawText(r, bbuf, contentX + 5, iy + ih - 20.0f,
                         smallSize, barCol);
        }
    }

    // Selection highlight (shown when not playing/recording to avoid visual clash)
    bool isSelected = (ti == m_selectedTrack && si == m_selectedScene);
    if (isSelected && !isPlaying && !isRecording) {
        r.drawRectOutline(ix, iy, iw, ih, ::yawn::ui::Color{255, 255, 255, 200}, 2.0f);
    } else if (isSelected) {
        // Subtle inner highlight when playing/recording already draws an outline
        r.drawRectOutline(ix + 2, iy + 2, iw - 4, ih - 4,
                           ::yawn::ui::Color{255, 255, 255, 80}, 1.0f);
    }

    // Live-input status pip — top-right of the content area. Shown only
    // when the clip is configured as a live source; colour reflects the
    // engine's LiveVideoSource::State for the launched layer, or grey
    // when the clip isn't the currently-launched one on its track.
    if (vClip && vClip->liveInput && !vClip->liveUrl.empty()) {
        int state = -1;
        if (m_onQueryLiveState) state = m_onQueryLiveState(ti, si);
        ::yawn::ui::Color pipCol;
        switch (state) {
            case 1: {  // Connecting — pulse
                float pulse = (std::sin(m_animTimer * 6.0f) + 1.0f) * 0.5f;
                uint8_t a = static_cast<uint8_t>(140 + pulse * 115);
                pipCol = ::yawn::ui::Color{230, 190, 50, a};
                break;
            }
            case 2: pipCol = ::yawn::ui::Color{80, 220, 100, 255}; break;  // Connected
            case 3: pipCol = ::yawn::ui::Color{220, 60, 60, 255};  break;  // Failed
            case 0: // Stopped
            default: pipCol = ::yawn::ui::Color{130, 130, 130, 220}; break;
        }
        float pipCX = ix + iw - 9.0f;
        float pipCY = iy + 9.0f;
        r.drawFilledCircle(pipCX, pipCY, 5.0f, ::yawn::ui::Color{0, 0, 0, 180}, 16);
        r.drawFilledCircle(pipCX, pipCY, 4.0f, pipCol, 16);
    }

    // Record-setting pills (always shown when a slot exists —
    // describe how the slot will behave on its next recording, so
    // they're meaningful for empty AND populated slots). Bottom-
    // right has the bar count (∞ / 1 / 2 / 4 / 8 / 16); immediately
    // to its left is the "L" loop toggle. The clip-content
    // rendering above reserves kPillRowReserve px at the bottom of
    // the cell for these pills, so the waveform / MIDI preview /
    // live recording waveform never shred them.
    if (slot) {
        const float pillH = 12.0f;
        const float lenPillW = 24.0f;
        const float loopPillW = 16.0f;
        const float gap = 3.0f;
        const float py = iy + ih - pillH - 4.0f;

        // Length pill
        const int bars = slot->recordLengthBars;
        const float lenPx = ix + iw - lenPillW - 4.0f;
        const ::yawn::ui::Color lenBg = bars > 0
            ? ::yawn::ui::Color{200, 60, 60, 220}
            : ::yawn::ui::Color{55, 55, 60, 200};
        r.drawRoundedRect(lenPx, py, lenPillW, pillH, pillH * 0.5f, lenBg);
        char buf[4];
        if (bars == 0) std::snprintf(buf, sizeof(buf), "%s", "\xe2\x88\x9e"); // ∞
        else           std::snprintf(buf, sizeof(buf), "%d", bars);
        const float fs = theme().metrics.fontSizeSmall;
        const float lh = tm.lineHeight(fs);
        const float tw2 = tm.textWidth(buf, fs);
        tm.drawText(r, buf, lenPx + (lenPillW - tw2) * 0.5f,
                     py + (pillH - lh) * 0.5f - lh * 0.15f, fs,
                     ::yawn::ui::Color{240, 240, 245, 255});

        // Loop pill — dim "L" when off, bright green "L" when on.
        const bool loop = slot->recordLoop;
        const float loopPx = lenPx - loopPillW - gap;
        const ::yawn::ui::Color loopBg = loop
            ? ::yawn::ui::Color{60, 130, 80, 220}
            : ::yawn::ui::Color{55, 55, 60, 200};
        r.drawRoundedRect(loopPx, py, loopPillW, pillH, pillH * 0.5f, loopBg);
        const float ltw = tm.textWidth("L", fs);
        tm.drawText(r, "L", loopPx + (loopPillW - ltw) * 0.5f,
                     py + (pillH - lh) * 0.5f - lh * 0.15f, fs,
                     ::yawn::ui::Color{240, 240, 245, 255});
    }

    r.drawRect(x + w - 1, y, 1, h, ::yawn::ui::Theme::clipSlotBorder);
    r.drawRect(x, y + h - 1, w, 1, ::yawn::ui::Theme::clipSlotBorder);

    (void)isHovered;
}

} // namespace fw2
} // namespace ui
} // namespace yawn
