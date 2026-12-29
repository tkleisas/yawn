// TransportPanel.cpp — UI v2 rendering + event implementations.

#include "TransportPanel.h"
#include "app/Project.h"
#include "util/Logger.h"
#include "../Renderer.h"
#include "../Font.h"
#include "ui/framework/v2/ContextMenu.h"
#include "ui/framework/v2/Theme.h"
#include "util/SystemInfo.h"
#include <SDL3/SDL.h>

namespace yawn {
namespace ui {
namespace fw2 {

namespace {
// Virtual-keyboard note-velocity presets for the transport-bar selector.
// vel7 is the 7-bit MIDI velocity handed to VirtualKeyboard::setVelocity.
struct VelPreset { const char* label; uint8_t vel7; };
constexpr VelPreset kVelPresets[4] = {
    {"Soft", 32}, {"Med", 64}, {"Norm", 96}, {"Hard", 127},
};
} // namespace

void TransportPanel::setTransportState(bool playing, double beats, double bpm,
                                       int numerator, int denominator) {
    m_transportPlaying     = playing;
    m_transportBeats       = beats;
    m_transportBPM         = bpm;
    m_transportNumerator   = numerator;
    m_transportDenominator = denominator;

    // Sync from engine — but ONLY when the engine value CHANGED since
    // the last frame. See TransportPanel's header comment + the
    // "last seen" state block for the rubber-banding rationale that
    // made this necessary.
    if (bpm != m_lastSeenEngineBpm || !m_bpmSynced) {
        m_bpmInput.setValue(static_cast<float>(bpm), ValueChangeSource::Automation);
        m_lastSeenEngineBpm = bpm;
        m_bpmSynced = true;
    }
    if (numerator != m_lastSeenEngineNumerator || !m_tsSynced) {
        m_tsNumInput.setValue(static_cast<float>(numerator), ValueChangeSource::Automation);
        m_lastSeenEngineNumerator = numerator;
    }
    if (denominator != m_lastSeenEngineDenominator || !m_tsSynced) {
        m_tsDenInput.setValue(static_cast<float>(denominator), ValueChangeSource::Automation);
        m_lastSeenEngineDenominator = denominator;
    }
    m_tsSynced = true;

    if (m_engine) {
        const bool engineMet = m_engine->metronome().enabled();
        if (engineMet != m_lastSeenEngineMetronome || !m_metSynced) {
            m_metronomeOn = engineMet;
            m_lastSeenEngineMetronome = engineMet;
            m_metSynced = true;
        }
    }

    int bpb  = std::max(1, numerator);
    int bar  = static_cast<int>(beats / bpb) + 1;
    double beatInBar = std::fmod(beats, static_cast<double>(bpb));
    int beat = static_cast<int>(beatInBar) + 1;
    int sub  = static_cast<int>((beatInBar - std::floor(beatInBar)) * 100.0) % 100;
    char posBuf[32];
    std::snprintf(posBuf, sizeof(posBuf), "%d . %d . %02d", bar, beat, sub);
    m_posText = posBuf;
}

bool TransportPanel::handleKeyDown(int keycode) {
    // SDL keycodes: 13 = Enter, 27 = Escape, 8 = Backspace, 9 = Tab.
    auto* editing = m_bpmInput.isEditing()   ? &m_bpmInput
                  : m_tsNumInput.isEditing() ? &m_tsNumInput
                  : m_tsDenInput.isEditing() ? &m_tsDenInput
                  : nullptr;
    if (!editing) return false;

    if (keycode == 9) {
        editing->endEdit(/*commit*/true);
        if (editing == &m_bpmInput)        m_tsNumInput.beginEdit();
        else if (editing == &m_tsNumInput) m_tsDenInput.beginEdit();
        return true;
    }

    KeyEvent ke{};
    switch (keycode) {
        case 27: ke.key = Key::Escape;    break;
        case 13: ke.key = Key::Enter;     break;
        case 8:  ke.key = Key::Backspace; break;
        default: return true;
    }
    editing->dispatchKeyDown(ke);
    return true;
}

// ─── Layout ───────────────────────────────────────────────────────

void TransportPanel::onLayout(Rect bounds, UIContext& ctx) {
    constexpr float btnSize = 36.0f;
    constexpr float btnGap  = 4.0f;
    const float y = bounds.y;
    const float h = ::yawn::ui::Theme::kTransportBarHeight;
    const float btnY = y + (h - btnSize) * 0.5f;
    const float boxH = btnSize;

    // Audio-engine toggle — far-left pill that suspends/resumes the
    // PortAudio stream without tearing it down. Red when the engine is
    // suspended (device lost or manually off), green when running.
    {
        constexpr float audioW = 54.0f;
        m_audioBtnX = bounds.x + 12.0f;
        m_audioBtnY = btnY;
        m_audioBtnW = audioW;
        m_audioBtnH = boxH;
    }

    // ── Left group: BPM + TimeSig + TAP ──
    float lx = bounds.x + 12.0f + m_audioBtnW + 12.0f;

    // BPM input
    const float bpmW = 80.0f;
    m_bpmBoxX = lx; m_bpmBoxY = btnY; m_bpmBoxW = bpmW; m_bpmBoxH = boxH;
    m_bpmInput.measure(Constraints::tight(bpmW, boxH), ctx);
    m_bpmInput.layout(Rect{lx, btnY, bpmW, boxH}, ctx);
    lx += bpmW + 4.0f;

    // BPM label ("BPM" static text — painted inline in render())
    lx += 32.0f + 8.0f;

    // Separator
    lx += 12.0f;

    // Time sig numerator
    const float tsBoxW = 28.0f;
    m_tsNumBoxX = lx; m_tsNumBoxY = btnY; m_tsNumBoxW = tsBoxW; m_tsNumBoxH = boxH;
    m_tsNumInput.measure(Constraints::tight(tsBoxW, boxH), ctx);
    m_tsNumInput.layout(Rect{lx, btnY, tsBoxW, boxH}, ctx);
    lx += tsBoxW + 2.0f;

    // "/" separator (painted inline)
    lx += 10.0f + 2.0f;

    // Denominator
    m_tsDenBoxX = lx; m_tsDenBoxY = btnY; m_tsDenBoxW = tsBoxW; m_tsDenBoxH = boxH;
    m_tsDenInput.measure(Constraints::tight(tsBoxW, boxH), ctx);
    m_tsDenInput.layout(Rect{lx, btnY, tsBoxW, boxH}, ctx);
    lx += tsBoxW + 8.0f;

    // Separator
    lx += 12.0f;

    // TAP button
    const float tapW = 42.0f;
    m_tapBtn.measure(Constraints::tight(tapW, boxH), ctx);
    m_tapBtn.layout(Rect{lx, btnY, tapW, boxH}, ctx);
    lx += tapW + 8.0f;

    // Metronome toggle
    const float metW = (m_countInBars > 0) ? 62.0f : 42.0f;
    m_metroBtn.measure(Constraints::tight(metW, boxH), ctx);
    m_metroBtn.layout(Rect{lx, btnY, metW, boxH}, ctx);
    m_metroDotX = lx + metW + 6.0f;
    m_metroDotY = btnY + boxH * 0.5f;

    // ── Center group: Home | Stop | Play | Record | AUTO | ▸ARR ──
    // AUTO is the master automation-record arm; ▸ARR arms session→arrangement
    // capture. Both are wider text-label buttons sitting right of Record so
    // the three arming controls (clip / automation / arrangement) are paired.
    const float autoBtnW  = 56.0f;
    const float arrBtnW   = 56.0f;
    const float capBtnW   = 52.0f;
    const float totalBtnW = 4 * btnSize + 3 * btnGap + btnGap + autoBtnW
                          + btnGap + arrBtnW + btnGap + capBtnW;
    const float centerX   = bounds.x + (bounds.w - totalBtnW) * 0.5f;

    m_homeBtnX = centerX;                          m_homeBtnY = btnY;
    m_homeBtnW = btnSize;                          m_homeBtnH = btnSize;
    m_stopBtnX = centerX + btnSize + btnGap;       m_stopBtnY = btnY;
    m_stopBtnW = btnSize;                          m_stopBtnH = btnSize;
    m_playBtnX = centerX + 2 * (btnSize + btnGap); m_playBtnY = btnY;
    m_playBtnW = btnSize;                          m_playBtnH = btnSize;
    m_recBtnX  = centerX + 3 * (btnSize + btnGap); m_recBtnY  = btnY;
    m_recBtnW  = btnSize;                          m_recBtnH  = btnSize;
    m_autoBtnX = centerX + 4 * (btnSize + btnGap); m_autoBtnY = btnY;
    m_autoBtnW = autoBtnW;                         m_autoBtnH = btnSize;
    m_arrBtnX  = m_autoBtnX + autoBtnW + btnGap;   m_arrBtnY  = btnY;
    m_arrBtnW  = arrBtnW;                          m_arrBtnH  = btnSize;
    m_capBtnX  = m_arrBtnX + arrBtnW + btnGap;     m_capBtnY  = btnY;
    m_capBtnW  = capBtnW;                          m_capBtnH  = btnSize;

    // ── Right side: Link toggle (rightmost), velocity selector left of it ──
    // Wide enough for the state label ("LINK off"/"LINK on") — a bare
    // "LINK" read as a status text, not a button.
    const float linkW = 68.0f;
    m_linkBtnX = bounds.x + bounds.w - 12.0f - linkW;
    m_linkBtnY = btnY;
    m_linkBtnW = linkW;
    m_linkBtnH = boxH;

    // Velocity selector — just left of LINK. The CPU/MEM meters and the
    // position display anchor to m_velBtnX (see render), so they reflow
    // left to make room automatically.
    const float velW = 78.0f;
    m_velBtnW = velW;
    m_velBtnH = boxH;
    m_velBtnY = btnY;
    m_velBtnX = m_linkBtnX - 8.0f - velW;
}

// ─── Render ────────────────────────────────────────────────────────

void TransportPanel::render(UIContext& ctx) {
    if (!m_visible) return;
    if (!ctx.renderer || !ctx.textMetrics) return;
    if (!m_engine) return;
    auto& r  = *ctx.renderer;
    auto& tm = *ctx.textMetrics;

    const float x = m_bounds.x, y = m_bounds.y;
    const float w = m_bounds.w;
    const float h = ::yawn::ui::Theme::kTransportBarHeight;

    // Background
    r.drawRect(x, y, w, h, ::yawn::ui::Theme::transportBg);
    r.drawRect(x, y + h - 1, w, 1, ::yawn::ui::Theme::clipSlotBorder);

    // Audio-engine toggle (far-left pill). Green when running, red when
    // suspended. Label "AUDIO". Click to flip — auto-suspends on
    // device-removed events from SDL; manual resume tells the engine
    // to start processing again (assumes the stream is still open).
    {
        const bool running = m_engine->isRunning();
        const bool hovered = (m_hoveredBtn == 4);
        const Color bg = running
            ? (hovered ? Color{50, 130, 60, 255} : Color{40, 110, 50, 255})
            : (hovered ? Color{180, 60, 60, 255} : Color{150, 50, 50, 255});
        r.drawRoundedRect(m_audioBtnX, m_audioBtnY, m_audioBtnW, m_audioBtnH,
                           4.0f, bg);
        const float fs = theme().metrics.fontSizeSmall;
        const char* lbl = "AUDIO";
        const float tw = tm.textWidth(lbl, fs);
        const float lh = tm.lineHeight(fs);
        tm.drawText(r, lbl,
                     m_audioBtnX + (m_audioBtnW - tw) * 0.5f,
                     m_audioBtnY + (m_audioBtnH - lh) * 0.5f - lh * 0.15f,
                     fs, Color{240, 240, 245, 255});
    }

    // Transport buttons (center)
    paintTransportButtons(r, &tm);

    // CC labels for mapped transport controls
    if (m_learnManager) {
        const float ccSize = 7.0f;
        const Color ccCol{100, 180, 255, 255};
        auto drawCCLabel = [&](float bx, float by, float bw, float bh,
                               const automation::AutomationTarget& target) {
            auto* mapping = m_learnManager->findByTarget(target);
            if (!mapping) return;
            auto lbl = mapping->label();
            const float tw = tm.textWidth(lbl, ccSize);
            const float lh = tm.lineHeight(ccSize);
            tm.drawText(r, lbl, bx + (bw - tw) * 0.5f, by - lh - 1, ccSize, ccCol);
        };
        using TP = automation::TransportParam;
        drawCCLabel(m_stopBtnX, m_stopBtnY, m_stopBtnW, m_stopBtnH,
                    automation::AutomationTarget::transport(TP::Stop));
        drawCCLabel(m_playBtnX, m_playBtnY, m_playBtnW, m_playBtnH,
                    automation::AutomationTarget::transport(TP::Play));
        drawCCLabel(m_recBtnX, m_recBtnY, m_recBtnW, m_recBtnH,
                    automation::AutomationTarget::transport(TP::Record));
        drawCCLabel(m_bpmBoxX, m_bpmBoxY, m_bpmBoxW, m_bpmBoxH,
                    automation::AutomationTarget::transport(TP::BPM));
    }

    // Inline text sizes pulled from the fw2 theme so they track the
    // UI font-scale setting (Preferences → Theme) like everything
    // else.
    const ThemeMetrics& tmet = theme().metrics;
    const float textScale = tmet.fontSizeSmall;
    const Color textCol = ::yawn::ui::Theme::textPrimary;
    const Color dimCol  = ::yawn::ui::Theme::clipSlotBorder;

    // Left-group widgets.
    m_bpmInput.render(ctx);

    // "BPM" static label next to the input.
    {
        const float lh = tm.lineHeight(textScale);
        tm.drawText(r, "BPM",
                    m_bpmBoxX + m_bpmBoxW + 4.0f,
                    m_bpmBoxY + (m_bpmBoxH - lh) * 0.5f,
                    textScale, textCol);
    }

    // Separator after BPM block.
    {
        const float sepX = m_bpmBoxX + m_bpmBoxW + 36.0f;
        r.drawRect(sepX, y + 8, 1, h - 16, dimCol);
    }

    // Time sig inputs + slash.
    m_tsNumInput.render(ctx);
    {
        const float slashSize = tmet.fontSize;
        const float lh = tm.lineHeight(slashSize);
        tm.drawText(r, "/",
                    m_tsNumBoxX + m_tsNumBoxW + 4.0f,
                    m_tsNumBoxY + (m_tsNumBoxH - lh) * 0.5f,
                    slashSize, textCol);
    }
    m_tsDenInput.render(ctx);

    // Separator after time sig.
    {
        const float sepX = m_tsDenBoxX + m_tsDenBoxW + 8.0f;
        r.drawRect(sepX, y + 8, 1, h - 16, dimCol);
    }

    // TAP button with flash effect.
    m_tapFlash = std::max(0.0f, m_tapFlash - 1.0f / 15.0f);
    if (m_tapFlash > 0.01f) {
        uint8_t fR = static_cast<uint8_t>(40 + m_tapFlash * 60);
        uint8_t fG = static_cast<uint8_t>(40 + m_tapFlash * 80);
        m_tapBtn.setAccentColor(Color{fR, fG, 50});
        m_tapBtn.setHighlighted(true);
    } else {
        m_tapBtn.setHighlighted(false);
    }
    m_tapBtn.render(ctx);

    // Metronome toggle (label + state).
    if (m_countInBars > 0) {
        char metLabel[16];
        std::snprintf(metLabel, sizeof(metLabel), "MET %d", m_countInBars);
        m_metroBtn.setLabel(metLabel);
    } else {
        m_metroBtn.setLabel("MET");
    }
    m_metroBtn.setAccentColor(Color{60, 90, 140, 255});
    m_metroBtn.setState(m_metronomeOn);
    m_metroBtn.render(ctx);

    // Visual metronome dots / number next to MET.
    if (m_metronomeOn && (m_transportPlaying || m_countingIn)) {
        const int bpb = std::max(1, m_transportNumerator);
        const double beats = m_countingIn ? m_countInBeats : m_transportBeats;
        const int currentBeat = static_cast<int>(std::fmod(beats, static_cast<double>(bpb)));
        const double beatFrac = std::fmod(beats, 1.0);
        const float flash = std::max(0.0f, 1.0f - static_cast<float>(beatFrac) * 4.0f);

        if (m_metroVisualStyle == 1) {
            char numBuf[16];
            std::snprintf(numBuf, sizeof(numBuf), "%d", currentBeat + 1);
            const float numSize = 22.0f;
            const float numW = tm.textWidth(numBuf, numSize);
            (void)numW;
            const float numH = tm.lineHeight(numSize);
            const float nx = m_metroDotX + 2;
            const float ny = m_metroDotY - numH * 0.5f;
            const uint8_t bright = static_cast<uint8_t>(140 + flash * 115);
            const Color numCol = (currentBeat == 0)
                ? Color{bright, static_cast<uint8_t>(bright / 2), 50, 255}
                : Color{80, static_cast<uint8_t>(bright), bright, 255};
            tm.drawText(r, numBuf, nx, ny, numSize, numCol);
        } else {
            const float dotR = 4.0f;
            const float dotGap = 12.0f;
            for (int i = 0; i < bpb && i < 16; ++i) {
                const float dx = m_metroDotX + i * dotGap;
                const float dy = m_metroDotY;
                if (i == currentBeat) {
                    uint8_t bright = static_cast<uint8_t>(120 + flash * 135);
                    Color col = (i == 0)
                        ? Color{bright, static_cast<uint8_t>(bright / 2), 50, 255}
                        : Color{80, static_cast<uint8_t>(bright), bright, 255};
                    r.drawFilledCircle(dx, dy, dotR + flash * 2.0f, col, 12);
                } else {
                    Color dim = (i == 0) ? Color{80, 50, 30, 255} : Color{50, 60, 65, 255};
                    r.drawFilledCircle(dx, dy, dotR, dim, 12);
                }
            }
        }
    }

    // (The session→arrangement armed state now lives in the ▸ARR transport
    // button, which lights red while armed — no separate badge needed.)

    // Right-aligned position display (left of CPU/MEM meter).
    if (!m_posText.empty()) {
        const float posSize = tmet.fontSizeLarge;
        const float tw = tm.textWidth(m_posText, posSize);
        const float lh = tm.lineHeight(posSize);
        const float posRight = m_velBtnX - 120.0f;
        const float posX = posRight - tw;
        tm.drawText(r, m_posText, posX, y + (h - lh) * 0.5f,
                    posSize, ::yawn::ui::Theme::transportAccent);
    }

    // Ableton Link indicator and toggle
    {
        m_linkEnabled = m_engine->linkManager().enabled();
        m_linkPeers = m_engine->linkManager().numPeers();

        // When Link is disabled in Preferences the button is
        // non-interactive — render flat-grey so the user can tell
        // it's a no-op without trial-clicking it.
        const bool hovered = m_linkAllowed && (m_hoveredBtn == 5);
        const bool active = m_linkAllowed && m_linkEnabled && m_linkPeers > 0;
        Color bg;
        if (!m_linkAllowed) {
            bg = Color{32, 32, 38, 255};   // disabled — darker than off
        } else {
            bg = active
                ? (hovered ? Color{50, 130, 170, 255} : Color{40, 110, 150, 255})
                : m_linkEnabled
                    ? (hovered ? Color{70, 70, 80, 255} : Color{55, 55, 65, 255})
                    : (hovered ? Color{55, 55, 65, 255} : Color{40, 40, 50, 255});
        }
        r.drawRoundedRect(m_linkBtnX, m_linkBtnY, m_linkBtnW, m_linkBtnH,
                           4.0f, bg);

        const float fs = tmet.fontSizeSmall;
        Color textCol;
        if (!m_linkAllowed) {
            textCol = Color{70, 70, 78, 255};
        } else {
            textCol = active ? Color{180, 220, 255, 255}
                              : m_linkEnabled ? Color{140, 150, 160, 255}
                                              : Color{100, 105, 110, 255};
        }
        // State in the label — a bare "LINK" left users guessing
        // whether it was a status readout or a clickable toggle.
        const char* lbl = m_linkEnabled
            ? (m_linkPeers > 0 ? "LINK" : "LINK on")
            : "LINK off";

        const float tw = tm.textWidth(lbl, fs);
        const float lh = tm.lineHeight(fs);

        // Show peer count when active
        if (m_linkEnabled && m_linkPeers > 0) {
            char peerBuf[16];
            std::snprintf(peerBuf, sizeof(peerBuf), "%d", m_linkPeers);
            const float peerW = tm.textWidth(peerBuf, fs * 0.75f);
            const float totalW = tw + peerW + 4.0f;
            const float startX = m_linkBtnX + (m_linkBtnW - totalW) * 0.5f;

            tm.drawText(r, lbl, startX,
                        m_linkBtnY + (m_linkBtnH - lh) * 0.5f - lh * 0.15f,
                        fs, textCol);
            tm.drawText(r, peerBuf, startX + tw + 4.0f,
                        m_linkBtnY + (m_linkBtnH - lh) * 0.5f - 2.0f,
                        fs * 0.75f,
                        Color{120, 200, 140, 255});
        } else {
            tm.drawText(r, lbl,
                        m_linkBtnX + (m_linkBtnW - tw) * 0.5f,
                        m_linkBtnY + (m_linkBtnH - lh) * 0.5f - lh * 0.15f,
                        fs, textCol);
        }
    }

    // Velocity selector — sets the virtual-keyboard note velocity.
    // Click opens a small menu (Soft / Med / Norm / Hard).
    {
        const bool hovered = (m_hoveredBtn == 6);
        const Color vbg = hovered ? Color{60, 64, 76, 255} : Color{48, 52, 62, 255};
        r.drawRoundedRect(m_velBtnX, m_velBtnY, m_velBtnW, m_velBtnH, 4.0f, vbg);
        r.drawRectOutline(m_velBtnX, m_velBtnY, m_velBtnW, m_velBtnH,
                          Color{90, 95, 110, 255}, 1.0f);
        const float fs = theme().metrics.fontSizeSmall;
        char buf[24];
        std::snprintf(buf, sizeof(buf), "Vel: %s \xe2\x96\xbe",
                      kVelPresets[m_velLevel].label);
        const float lh = tm.lineHeight(fs);
        tm.drawText(r, buf, m_velBtnX + 6.0f,
                    m_velBtnY + (m_velBtnH - lh) * 0.5f - lh * 0.15f,
                    fs, Color{200, 205, 215, 255});
    }

    // Performance meters (CPU / MEM).
    {
        if (++m_meterUpdateCounter >= 30) {
            m_meterUpdateCounter = 0;
            const float rawCpu = static_cast<float>(m_engine->cpuLoad());
            const float rawMem = util::processMemoryMB();
            m_cpuLoad  = m_cpuLoad  * 0.7f + rawCpu * 0.3f;
            m_memoryMB = m_memoryMB * 0.7f + rawMem * 0.3f;
        }

        const float meterSize = tmet.fontSizeSmall;
        const float lineH = tm.lineHeight(meterSize);
        const float rightEdge = m_velBtnX - 8.0f;

        char cpuBuf[16];
        const int cpuPct = static_cast<int>(m_cpuLoad * 100.0f + 0.5f);
        std::snprintf(cpuBuf, sizeof(cpuBuf), "CPU %d%%", cpuPct);
        const Color cpuCol = (cpuPct > 80) ? Color{255, 80, 60, 255}
                           : (cpuPct > 50) ? Color{255, 200, 60, 255}
                           :                 Color{120, 130, 140, 255};
        const float cpuW = tm.textWidth(cpuBuf, meterSize);
        const float meterX = rightEdge - cpuW - 16.0f;
        const float meterY = y + (h - lineH * 2 - 2) * 0.5f;
        tm.drawText(r, cpuBuf, meterX, meterY, meterSize, cpuCol);

        char memBuf[24];
        if (m_memoryMB >= 1024.0f)
            std::snprintf(memBuf, sizeof(memBuf), "MEM %.1fG", m_memoryMB / 1024.0f);
        else
            std::snprintf(memBuf, sizeof(memBuf), "MEM %.0fM", m_memoryMB);
        const float memW = tm.textWidth(memBuf, meterSize);
        const float memX = meterX + (cpuW - memW) * 0.5f;
        tm.drawText(r, memBuf, memX, meterY + lineH + 2, meterSize,
                    Color{120, 130, 140, 255});
    }
}

// ─── Transport Buttons (immediate-mode) ────────────────────────────

void TransportPanel::paintTransportButtons(Renderer2D& r, TextMetrics* tmPtr) {
    const auto& pal = theme().palette;
    const float cornerR = theme().metrics.cornerRadius;

    // Home — return playhead to 0.
    {
        const bool hovered = (m_hoveredBtn == 3);
        const Color bg  = hovered ? pal.controlHover : pal.panelBg;
        const Color brd = hovered ? pal.accent : pal.border;
        r.drawRoundedRectWithBorder(m_homeBtnX, m_homeBtnY, m_homeBtnW, m_homeBtnH, cornerR, bg, brd, 1.0f);
        const Color ic = hovered ? pal.textPrimary : pal.textSecondary;
        const float cx = m_homeBtnX + m_homeBtnW * 0.5f;
        const float cy = m_homeBtnY + m_homeBtnH * 0.5f;
        const float triH = 10.0f, triW = 8.0f;
        r.drawRect(cx - triW * 0.6f - 3.0f, cy - triH * 0.5f, 2.0f, triH, ic);
        r.drawTriangle(cx + triW * 0.4f, cy - triH * 0.5f,
                        cx + triW * 0.4f, cy + triH * 0.5f,
                        cx - triW * 0.6f, cy, ic);
    }

    // Stop
    {
        const bool hovered = (m_hoveredBtn == 0);
        const Color bg  = hovered ? pal.controlHover : pal.panelBg;
        const Color brd = (!m_transportPlaying) ? pal.accent : (hovered ? pal.border : pal.borderSubtle);
        r.drawRoundedRectWithBorder(m_stopBtnX, m_stopBtnY, m_stopBtnW, m_stopBtnH, cornerR, bg, brd, 1.0f);
        const Color ic = m_transportPlaying ? pal.textSecondary : pal.textPrimary;
        const float cx = m_stopBtnX + m_stopBtnW * 0.5f;
        const float cy = m_stopBtnY + m_stopBtnH * 0.5f;
        const float half = 4.5f;
        r.drawRoundedRectAA(cx - half, cy - half, half * 2.0f, half * 2.0f, 1.5f, ic);
    }

    // Play
    {
        const bool hovered = (m_hoveredBtn == 1);
        const Color playBg = Color::lerp(pal.panelBg, pal.playing, 0.25f);
        const Color bg  = m_transportPlaying
            ? (hovered ? Color::lerp(pal.panelBg, pal.playing, 0.38f) : playBg)
            : (hovered ? pal.controlHover : pal.panelBg);
        const Color brd = m_transportPlaying ? pal.playing : (hovered ? pal.border : pal.borderSubtle);
        r.drawRoundedRectWithBorder(m_playBtnX, m_playBtnY, m_playBtnW, m_playBtnH, cornerR, bg, brd, 1.0f);
        const Color ic = m_transportPlaying ? pal.playing : pal.textSecondary;
        const float cx = m_playBtnX + m_playBtnW * 0.5f;
        const float cy = m_playBtnY + m_playBtnH * 0.5f;
        const float triH = 11.0f, triW = 9.0f;
        r.drawTriangle(cx - triW * 0.4f, cy - triH * 0.5f,
                        cx - triW * 0.4f, cy + triH * 0.5f,
                        cx + triW * 0.6f, cy, ic);
    }

    // Record
    {
        const bool hovered = (m_hoveredBtn == 2);
        Color bg = hovered ? pal.controlHover : pal.panelBg;
        Color brd = hovered ? pal.recording : pal.borderSubtle;
        if (m_countingIn) {
            m_recPulse += 0.1f;
            const float pulse = (std::sin(m_recPulse * 6.0f) + 1.0f) * 0.5f;
            bg = Color::lerp(pal.panelBg, pal.recording, 0.25f + pulse * 0.45f);
            brd = pal.recording;
        } else if (m_recording) {
            bg = Color::lerp(pal.panelBg, pal.recording, hovered ? 0.55f : 0.42f);
            brd = pal.recording;
        }
        r.drawRoundedRectWithBorder(m_recBtnX, m_recBtnY, m_recBtnW, m_recBtnH, cornerR, bg, brd, 1.0f);
        const Color dc = m_recording ? pal.recording : pal.recording.withAlpha(190);
        const float cx = m_recBtnX + m_recBtnW * 0.5f;
        const float cy = m_recBtnY + m_recBtnH * 0.5f;
        r.drawCircleAA(cx, cy, 5.5f, dc);
        if (m_countingIn) {
            const float progW = m_recBtnW * static_cast<float>(m_countInProgress);
            r.drawRect(m_recBtnX + 2.0f, m_recBtnY + m_recBtnH - 3.0f,
                       std::max(0.0f, progW - 4.0f), 2.5f, pal.recording);
        }
    }

    // AUTO master automation-arm
    {
        const Color bg  = m_globalAutoArmed
            ? Color::lerp(pal.panelBg, pal.recording, 0.45f)
            : pal.panelBg;
        const Color brd = m_globalAutoArmed ? pal.recording : pal.borderSubtle;
        const Color tc  = m_globalAutoArmed ? pal.textPrimary : pal.textSecondary;
        r.drawRoundedRectWithBorder(m_autoBtnX, m_autoBtnY, m_autoBtnW, m_autoBtnH,
                                    cornerR, bg, brd, 1.0f);
        if (tmPtr) {
            const float fs = theme().metrics.fontSizeSmall;
            const float tw = tmPtr->textWidth("AUTO", fs);
            const float lh = tmPtr->lineHeight(fs);
            tmPtr->drawText(r, "AUTO",
                             m_autoBtnX + (m_autoBtnW - tw) * 0.5f,
                             m_autoBtnY + (m_autoBtnH - lh) * 0.5f - lh * 0.14f,
                             fs, tc);
        }
    }

    // ▸ARR — session→arrangement capture arm. Same arm-toggle visual language
    // as AUTO/Record: bright red when armed, dim grey when off.
    {
        const Color bg = m_arrRecArmed ? Color{200, 40, 40, 255}
                                       : Color{42, 42, 50, 255};
        const Color tc = m_arrRecArmed ? Color{255, 230, 230, 255}
                                       : Color{170, 170, 180, 255};
        r.drawRoundedRect(m_arrBtnX, m_arrBtnY, m_arrBtnW, m_arrBtnH,
                           cornerR, bg);
        if (tmPtr) {
            const char* lbl = "\xE2\x96\xB8" "ARR";   // ▸ARR
            const float fs  = theme().metrics.fontSizeSmall;
            const float tw  = tmPtr->textWidth(lbl, fs);
            const float lh  = tmPtr->lineHeight(fs);
            tmPtr->drawText(r, lbl,
                             m_arrBtnX + (m_arrBtnW - tw) * 0.5f,
                             m_arrBtnY + (m_arrBtnH - lh) * 0.5f,
                             fs, tc);
        }
    }

    // CAP — retrospective MIDI capture (Ableton Move style).
    {
        const bool hovered = (m_hoveredBtn == 7);
        const Color bg = m_hasCapturedMidi
            ? (hovered ? Color::lerp(pal.panelBg, pal.accent, 0.38f)
                       : Color::lerp(pal.panelBg, pal.accent, 0.22f))
            : (hovered ? pal.controlHover : pal.panelBg);
        const Color brd = m_hasCapturedMidi ? pal.accent
                        : (hovered ? pal.border : pal.borderSubtle);
        const Color tc  = m_hasCapturedMidi ? pal.textPrimary : pal.textSecondary;
        r.drawRoundedRectWithBorder(m_capBtnX, m_capBtnY, m_capBtnW, m_capBtnH,
                                    cornerR, bg, brd, 1.0f);
        if (m_hasCapturedMidi) {
            // Subtle glowing indicator dot in top-right corner
            r.drawCircleAA(m_capBtnX + m_capBtnW - 6.0f, m_capBtnY + 6.0f, 2.5f, pal.accent);
        }
        if (tmPtr) {
            const float fs = theme().metrics.fontSizeSmall;
            const float tw = tmPtr->textWidth("CAP", fs);
            const float lh = tmPtr->lineHeight(fs);
            tmPtr->drawText(r, "CAP",
                             m_capBtnX + (m_capBtnW - tw) * 0.5f,
                             m_capBtnY + (m_capBtnH - lh) * 0.5f - lh * 0.14f,
                             fs, tc);
        }
    }
}

// ─── Mouse events ──────────────────────────────────────────────────

bool TransportPanel::onMouseDown(MouseEvent& e) {
    if (!m_engine) return false;
    const float mx = e.x, my = e.y;
    const bool rightClick = (e.button == MouseButton::Right);

    // Right-click on transport buttons → MIDI Learn menu.
    if (rightClick && m_learnManager) {
        using namespace automation;
        if (hitBtn(m_stopBtnX, m_stopBtnY, m_stopBtnW, m_stopBtnH, mx, my)) {
            openTransportLearnMenu(mx, my, AutomationTarget::transport(TransportParam::Stop),
                0.0f, 1.0f, nullptr);
            return true;
        }
        if (hitBtn(m_playBtnX, m_playBtnY, m_playBtnW, m_playBtnH, mx, my)) {
            openTransportLearnMenu(mx, my, AutomationTarget::transport(TransportParam::Play),
                0.0f, 1.0f, nullptr);
            return true;
        }
        if (hitBtn(m_recBtnX, m_recBtnY, m_recBtnW, m_recBtnH, mx, my)) {
            openTransportLearnMenu(mx, my, AutomationTarget::transport(TransportParam::Record),
                0.0f, 1.0f, nullptr);
            return true;
        }
        if (mx >= m_bpmBoxX && mx < m_bpmBoxX + m_bpmBoxW &&
            my >= m_bpmBoxY && my < m_bpmBoxY + m_bpmBoxH) {
            openTransportLearnMenu(mx, my, AutomationTarget::transport(TransportParam::BPM),
                0.0f, 1.0f, nullptr);
            return true;
        }
    }

    if (rightClick) return false;

    // Audio-engine toggle.
    if (hitBtn(m_audioBtnX, m_audioBtnY, m_audioBtnW, m_audioBtnH, mx, my)) {
        if (m_engine->isRunning()) m_engine->suspend();
        else                        m_engine->resume();
        return true;
    }

    // Link toggle. Only clickable when the user has opted in via
    // Preferences → Link. Click is swallowed (return true) so it
    // doesn't fall through to other handlers, but no state changes
    // when disallowed.
    if (hitBtn(m_linkBtnX, m_linkBtnY, m_linkBtnW, m_linkBtnH, mx, my)) {
        if (!m_linkAllowed) return true;
        m_linkEnabled = !m_linkEnabled;
        m_engine->linkManager().enable(m_linkEnabled);
        return true;
    }

    // Velocity selector — open a menu of the four presets. Selecting one
    // updates the displayed level and pushes the 7-bit velocity to the
    // virtual keyboard via the callback App wired.
    if (hitBtn(m_velBtnX, m_velBtnY, m_velBtnW, m_velBtnH, mx, my)) {
        std::vector<MenuEntry> items;
        for (int i = 0; i < 4; ++i) {
            char lbl[24];
            std::snprintf(lbl, sizeof(lbl), "%s (%d)",
                          kVelPresets[i].label, kVelPresets[i].vel7);
            items.push_back(Menu::checkable(lbl, i == m_velLevel, [this, i]() {
                m_velLevel = i;
                if (m_onVelocityChanged) m_onVelocityChanged(kVelPresets[i].vel7);
            }));
        }
        ContextMenu::show(std::move(items),
                          Point{m_velBtnX, m_velBtnY + m_velBtnH + 2.0f});
        return true;
    }

    // Transport buttons.
    if (hitBtn(m_homeBtnX, m_homeBtnY, m_homeBtnW, m_homeBtnH, mx, my)) {
        // Return-to-zero — leaves play state untouched so a user can
        // "rewind to start while playing" and keep going.
        m_engine->sendCommand(audio::TransportSetPositionMsg{0});
        return true;
    }
    if (hitBtn(m_stopBtnX, m_stopBtnY, m_stopBtnW, m_stopBtnH, mx, my)) {
        m_engine->sendCommand(audio::TransportStopMsg{});
        m_engine->sendCommand(audio::TransportSetPositionMsg{0});
        return true;
    }
    if (hitBtn(m_playBtnX, m_playBtnY, m_playBtnW, m_playBtnH, mx, my)) {
        if (m_transportPlaying)
            m_engine->sendCommand(audio::TransportStopMsg{});
        else
            m_engine->sendCommand(audio::TransportPlayMsg{});
        LOG_INFO("User", "transport play/stop button → %s",
                 m_transportPlaying ? "stop" : "play");
        return true;
    }
    if (hitBtn(m_recBtnX, m_recBtnY, m_recBtnW, m_recBtnH, mx, my)) {
        const bool newState = !m_recording;
        LOG_INFO("User", "transport record button → %s (scene=%d)",
                 newState ? "arm" : "disarm", m_selectedScene);
        // App-side orchestration: per-track record-arm + non-armed-
        // track clip launch + transport arm. When the callback isn't
        // wired (Lua / MIDI controller test paths) fall back to the
        // bare TransportRecordMsg so the engine still arms recording.
        if (m_onRecordPressed) {
            m_onRecordPressed(newState);
        } else {
            m_engine->sendCommand(audio::TransportRecordMsg{newState, m_selectedScene});
        }
        return true;
    }
    // Master automation-arm toggle. App owns the project state +
    // engine sync; this panel just flips the visual state and tells
    // App, mirroring how Record above works.
    if (hitBtn(m_autoBtnX, m_autoBtnY, m_autoBtnW, m_autoBtnH, mx, my)) {
        const bool newState = !m_globalAutoArmed;
        LOG_INFO("User", "transport AUTO button → %s",
                 newState ? "arm" : "disarm");
        m_globalAutoArmed = newState;
        if (m_onAutoArmPressed) m_onAutoArmPressed(newState);
        return true;
    }
    // ▸ARR — session→arrangement capture arm. Pure toggle; App owns the
    // arm/disarm + confirm-and-bounce and reflects the lit state back via
    // setArrangementRecArmed.
    if (hitBtn(m_arrBtnX, m_arrBtnY, m_arrBtnW, m_arrBtnH, mx, my)) {
        LOG_INFO("User", "transport ▸ARR button → %s",
                 m_arrRecArmed ? "disarm" : "arm");
        if (m_onArrRecPressed) m_onArrRecPressed();
        return true;
    }
    if (hitBtn(m_capBtnX, m_capBtnY, m_capBtnW, m_capBtnH, mx, my)) {
        LOG_INFO("User", "transport CAP (Capture MIDI) button pressed");
        if (m_onCaptureMidi) m_onCaptureMidi();
        return true;
    }

    // Route clicks on v2 children directly to them — they own gesture
    // state (capture + drag), we just find the right one and hand off.
    auto tryChild = [&](Widget& w) -> bool {
        const auto& b = w.bounds();
        if (mx < b.x || mx >= b.x + b.w) return false;
        if (my < b.y || my >= b.y + b.h) return false;
        MouseEvent ev = e;
        ev.lx = mx - b.x;
        ev.ly = my - b.y;
        w.dispatchMouseDown(ev);
        return true;
    };
    if (tryChild(m_bpmInput))   return true;
    if (tryChild(m_tsNumInput)) return true;
    if (tryChild(m_tsDenInput)) return true;
    if (tryChild(m_tapBtn))     return true;
    if (tryChild(m_metroBtn))   return true;

    // Click anywhere else — commit any active edit.
    if (isEditing()) {
        if (m_bpmInput.isEditing())   m_bpmInput.endEdit(/*commit*/true);
        if (m_tsNumInput.isEditing()) m_tsNumInput.endEdit(/*commit*/true);
        if (m_tsDenInput.isEditing()) m_tsDenInput.endEdit(/*commit*/true);
    }
    return false;
}

bool TransportPanel::onMouseUp(MouseEvent& e) {
    // Symmetric to onMouseMove: TransportPanel's children (m_bpmInput,
    // m_tapBtn, m_metroBtn, m_tsNumInput, m_tsDenInput) are member
    // fields rather than addChild'd subwidgets, so the FlexBox above us
    // can't find them via isCapturedDescendant. Without this override,
    // mouseUp falls back to the hit-test path which dispatches to *us*
    // (no override → Widget::onMouseUp no-op) — and the captured
    // child's gesture SM never sees the release. Symptoms: TAP/MET
    // never fire onClick, BPM drag never disengages, drag-to-edit
    // "sticks" after release.
    if (Widget* cap = Widget::capturedWidget()) {
        const auto& b = cap->bounds();
        MouseEvent ev = e;
        ev.lx = e.x - b.x;
        ev.ly = e.y - b.y;
        cap->dispatchMouseUp(ev);
        return true;
    }
    return false;
}

bool TransportPanel::onMouseMove(MouseMoveEvent& e) {
    // If a v2 child has captured the mouse, route all moves there.
    if (Widget* cap = Widget::capturedWidget()) {
        const auto& b = cap->bounds();
        MouseMoveEvent ev = e;
        ev.lx = e.x - b.x;
        ev.ly = e.y - b.y;
        cap->dispatchMouseMove(ev);
        return true;
    }

    // Update hover state for transport buttons.
    const float mx = e.x, my = e.y;
    const int prev = m_hoveredBtn;
    m_hoveredBtn = -1;
    if      (hitBtn(m_stopBtnX, m_stopBtnY, m_stopBtnW, m_stopBtnH, mx, my)) m_hoveredBtn = 0;
    else if (hitBtn(m_playBtnX, m_playBtnY, m_playBtnW, m_playBtnH, mx, my)) m_hoveredBtn = 1;
    else if (hitBtn(m_recBtnX,  m_recBtnY,  m_recBtnW,  m_recBtnH,  mx, my)) m_hoveredBtn = 2;
    else if (hitBtn(m_homeBtnX, m_homeBtnY, m_homeBtnW, m_homeBtnH, mx, my)) m_hoveredBtn = 3;
    else if (hitBtn(m_audioBtnX, m_audioBtnY, m_audioBtnW, m_audioBtnH, mx, my)) m_hoveredBtn = 4;
    else if (hitBtn(m_linkBtnX, m_linkBtnY, m_linkBtnW, m_linkBtnH, mx, my)) m_hoveredBtn = 5;
    else if (hitBtn(m_velBtnX,  m_velBtnY,  m_velBtnW,  m_velBtnH,  mx, my)) m_hoveredBtn = 6;
    else if (hitBtn(m_capBtnX,  m_capBtnY,  m_capBtnW,  m_capBtnH,  mx, my)) m_hoveredBtn = 7;
    return (m_hoveredBtn != prev);
}

void TransportPanel::tapTempo() {
    const double now = static_cast<double>(SDL_GetTicksNS()) / 1e9;
    m_tapFlash = 1.0f;
    if (m_tapCount > 0) {
        const double last = m_tapTimes[(m_tapCount - 1) % kTapHistorySize];
        if (now - last > 2.0) m_tapCount = 0;
    }
    m_tapTimes[m_tapCount % kTapHistorySize] = now;
    m_tapCount++;
    if (m_tapCount >= 2) {
        const int n = std::min(m_tapCount - 1, kTapHistorySize - 1);
        const int si = m_tapCount - n - 1;
        const double total = m_tapTimes[(m_tapCount - 1) % kTapHistorySize]
                           - m_tapTimes[si % kTapHistorySize];
        const double avg = total / n;
        const double bpm = std::clamp(std::round(60.0 / avg * 100.0) / 100.0, 20.0, 999.0);
        const float oldBpm = m_bpmInput.value();
        const float newBpm = static_cast<float>(bpm);
        if (m_engine)
            m_engine->sendCommand(audio::TransportSetBPMMsg{bpm});
        m_bpmInput.setValue(newBpm);
        if (m_undoManager) {
            m_undoManager->push({"Tap Tempo",
                [this, oldBpm]{ m_bpmInput.setValue(oldBpm);
                    if (m_engine) m_engine->sendCommand(audio::TransportSetBPMMsg{static_cast<double>(oldBpm)}); },
                [this, newBpm]{ m_bpmInput.setValue(newBpm);
                    if (m_engine) m_engine->sendCommand(audio::TransportSetBPMMsg{static_cast<double>(newBpm)}); },
                "bpm"});
        }
    }
}

void TransportPanel::openTransportLearnMenu(float mx, float my,
                                             const automation::AutomationTarget& target,
                                             float paramMin, float paramMax,
                                             std::function<void()> resetAction) {
    std::vector<MenuEntry> items;

    const bool hasMapping = m_learnManager && m_learnManager->findByTarget(target) != nullptr;
    const bool isLearning = m_learnManager && m_learnManager->isLearning() &&
                             m_learnManager->learnTarget() == target;

    if (isLearning) {
        items.push_back(Menu::item("Cancel Learn", [this]() {
            if (m_learnManager) m_learnManager->cancelLearn();
        }));
    } else {
        items.push_back(Menu::item("MIDI Learn",
            [this, target, paramMin, paramMax]() {
                if (m_learnManager)
                    m_learnManager->startLearn(target, paramMin, paramMax);
            }));
    }

    if (hasMapping) {
        auto* mapping = m_learnManager->findByTarget(target);
        items.push_back(Menu::item("Remove " + mapping->label(),
            [this, target]() {
                if (m_learnManager) m_learnManager->removeByTarget(target);
            }));
    }

    if (resetAction) {
        items.push_back(Menu::separator());
        items.push_back(Menu::item("Reset to Default", std::move(resetAction)));
    }

    ContextMenu::show(std::move(items), Point{mx, my});
}

} // namespace fw2
} // namespace ui
} // namespace yawn
