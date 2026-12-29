// CaptureMidiDialog.cpp — UI v2 modal dialog for retrospective MIDI capture.

#include "CaptureMidiDialog.h"

#include "ui/framework/v2/Theme.h"
#include "ui/Renderer.h"
#include "ui/Theme.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace yawn {
namespace ui {
namespace fw2 {

namespace {
constexpr int kQuantDivs[3]       = {0, 2, 4};
constexpr const char* kQuantLabels[3] = {"Off", "1/8", "1/16"};
} // namespace

FwCaptureMidiDialog::FwCaptureMidiDialog() = default;

FwCaptureMidiDialog::~FwCaptureMidiDialog() {
    stopAudition();
    if (m_handle.active()) {
        m_dismissingInternally = true;
        m_handle.remove();
    }
}

void FwCaptureMidiDialog::open(midi::MidiCapturePhrase phrase,
                               std::array<midi::BpmCandidate, 3> candidates,
                               int targetTrackIdx,
                               int targetSlotIdx,
                               std::string targetLabel,
                               int beatsPerBar,
                               bool defaultSetProjectBpm,
                               CommitCallback onCommit,
                               AuditionNoteFn onAuditionNote) {
    stopAudition();
    if (m_handle.active()) {
        m_dismissingInternally = true;
        m_handle.remove();
        m_dismissingInternally = false;
    }

    m_phrase         = std::move(phrase);
    m_candidates     = std::move(candidates);
    m_targetTrackIdx = targetTrackIdx;
    m_targetSlotIdx  = targetSlotIdx;
    m_targetLabel    = std::move(targetLabel);
    m_beatsPerBar    = std::max(1, beatsPerBar);
    m_selectedIdx    = 0;
    m_setProjectBpm  = defaultSetProjectBpm;
    m_quantizeIdx    = 0;
    m_onCommit       = std::move(onCommit);
    m_onAuditionNote = std::move(onAuditionNote);
    m_commitOnClose  = false;
    m_hoverCard      = -1;
    m_hoverAudition  = false;
    m_hoverCapture   = false;
    m_hoverCancel    = false;

    rebuildPreviewClip();

    UIContext& ctx = UIContext::global();
    if (!ctx.layerStack) return;

    OverlayEntry entry;
    entry.debugName             = "CaptureMidiDialog";
    entry.bounds                = ctx.viewport;
    entry.modal                 = true;
    entry.dismissOnOutsideClick = false;
    entry.paint       = [this](UIContext& c)      { this->paintBody(c); };
    entry.onMouseDown = [this](MouseEvent& e)     { return this->onMouseDown(e); };
    entry.onMouseUp   = [this](MouseEvent& e)     { return this->onMouseUp(e);   };
    entry.onMouseMove = [this](MouseMoveEvent& e) { return this->onMouseMove(e); };
    entry.onKey       = [this](KeyEvent& e)       { return this->onKey(e); };
    entry.onDismiss   = [this]()                  { this->onDismiss(); };

    m_handle = ctx.layerStack->push(OverlayLayer::Modal, std::move(entry));
}

void FwCaptureMidiDialog::dismiss() {
    stopAudition();
    if (!m_handle.active()) return;
    m_commitOnClose = false;
    m_handle.remove();
}

void FwCaptureMidiDialog::close(bool commit) {
    stopAudition();
    if (!m_handle.active()) return;
    m_commitOnClose = commit;
    m_handle.remove();
}

void FwCaptureMidiDialog::onDismiss() {
    stopAudition();
    m_handle.detach_noRemove();
    if (m_dismissingInternally) { m_dismissingInternally = false; return; }
    if (m_commitOnClose && m_onCommit) {
        CommitResult res;
        res.candidate     = m_candidates[static_cast<size_t>(std::clamp(m_selectedIdx, 0, 2))];
        res.setProjectBpm = m_setProjectBpm;
        res.quantizeDiv   = kQuantDivs[std::clamp(m_quantizeIdx, 0, 2)];
        m_onCommit(res);
    }
    m_commitOnClose = false;
}

void FwCaptureMidiDialog::rebuildPreviewClip() {
    const auto& cand = m_candidates[static_cast<size_t>(std::clamp(m_selectedIdx, 0, 2))];
    const int qDiv = kQuantDivs[std::clamp(m_quantizeIdx, 0, 2)];
    m_previewClip = midi::MidiCapture::buildClip(m_phrase, cand, m_beatsPerBar, qDiv);
}

void FwCaptureMidiDialog::selectCandidate(int idx) {
    idx = std::clamp(idx, 0, 2);
    if (m_selectedIdx == idx) return;
    const bool wasPlaying = m_auditionPlaying;
    stopAudition();
    m_selectedIdx = idx;
    rebuildPreviewClip();
    if (wasPlaying) toggleAudition();
}

void FwCaptureMidiDialog::toggleAudition() {
    if (m_auditionPlaying) {
        stopAudition();
    } else {
        m_auditionPlaying = true;
        m_auditionBeat    = 0.0;
        m_lastTickTime    = std::chrono::steady_clock::now();
        m_activeAuditionPitches.clear();
        // Immediately trigger any notes starting at beat 0
        if (m_previewClip && m_onAuditionNote) {
            for (int i = 0; i < m_previewClip->noteCount(); ++i) {
                const auto& n = m_previewClip->note(i);
                if (n.startBeat <= 0.001) {
                    const uint8_t v7 = std::max<uint8_t>(1, midi::Convert::vel16to7(n.velocity));
                    m_onAuditionNote(m_targetTrackIdx, n.pitch, v7, true);
                    m_activeAuditionPitches.push_back(n.pitch);
                }
            }
        }
    }
}

void FwCaptureMidiDialog::stopAudition() {
    if (!m_auditionPlaying && m_activeAuditionPitches.empty()) return;
    if (m_onAuditionNote) {
        for (uint8_t p : m_activeAuditionPitches) {
            m_onAuditionNote(m_targetTrackIdx, p, 0, false);
        }
    }
    m_activeAuditionPitches.clear();
    m_auditionPlaying = false;
    m_auditionBeat    = 0.0;
}

void FwCaptureMidiDialog::tickAudition() {
    if (!isOpen() || !m_auditionPlaying || !m_previewClip || !m_onAuditionNote) return;

    const auto now = std::chrono::steady_clock::now();
    double dt = std::chrono::duration<double>(now - m_lastTickTime).count();
    m_lastTickTime = now;
    dt = std::clamp(dt, 0.0, 0.1);

    const auto& cand = m_candidates[static_cast<size_t>(std::clamp(m_selectedIdx, 0, 2))];
    const double len = std::max(0.25, m_previewClip->lengthBeats());
    const double prevBeat = m_auditionBeat;
    double nextBeat = prevBeat + dt * (cand.bpm / 60.0);
    const bool wrapped = (nextBeat >= len);
    if (wrapped) nextBeat = std::fmod(nextBeat, len);

    auto fireWindow = [&](double a, double b) {
        for (int i = 0; i < m_previewClip->noteCount(); ++i) {
            const auto& n = m_previewClip->note(i);
            const double endB = n.startBeat + n.duration;
            // NoteOff crossed
            if (endB > a && endB <= b) {
                m_onAuditionNote(m_targetTrackIdx, n.pitch, 0, false);
                auto it = std::find(m_activeAuditionPitches.begin(),
                                    m_activeAuditionPitches.end(), n.pitch);
                if (it != m_activeAuditionPitches.end()) m_activeAuditionPitches.erase(it);
            }
            // NoteOn crossed
            if (n.startBeat > a && n.startBeat <= b) {
                const uint8_t v7 = std::max<uint8_t>(1, midi::Convert::vel16to7(n.velocity));
                m_onAuditionNote(m_targetTrackIdx, n.pitch, v7, true);
                m_activeAuditionPitches.push_back(n.pitch);
            }
        }
    };

    if (wrapped) {
        fireWindow(prevBeat, len);
        // Release any still-held notes at loop wrap cleanly
        for (uint8_t p : m_activeAuditionPitches) {
            m_onAuditionNote(m_targetTrackIdx, p, 0, false);
        }
        m_activeAuditionPitches.clear();
        // Trigger beat-0 notes on loop restart
        for (int i = 0; i < m_previewClip->noteCount(); ++i) {
            const auto& n = m_previewClip->note(i);
            if (n.startBeat <= nextBeat) {
                const uint8_t v7 = std::max<uint8_t>(1, midi::Convert::vel16to7(n.velocity));
                m_onAuditionNote(m_targetTrackIdx, n.pitch, v7, true);
                m_activeAuditionPitches.push_back(n.pitch);
            }
        }
    } else {
        fireWindow(prevBeat, nextBeat);
    }
    m_auditionBeat = nextBeat;
}

// ───────────────────────────────────────────────────────────────────
// Layout geometry
// ───────────────────────────────────────────────────────────────────

Rect FwCaptureMidiDialog::bodyRect(const UIContext& ctx) const {
    const Rect& v = ctx.viewport;
    const float dx = v.x + (v.w - kWidth) * 0.5f;
    const float dy = v.y + (v.h - kHeight) * 0.5f;
    return {dx, dy, kWidth, kHeight};
}

Rect FwCaptureMidiDialog::previewRect(const Rect& body) const {
    return {body.x + 14.0f, body.y + 42.0f, body.w - 28.0f, 118.0f};
}

Rect FwCaptureMidiDialog::auditionBtnRect(const Rect& preview) const {
    const float bw = 76.0f, bh = 22.0f;
    return {preview.x + preview.w - bw - 6.0f, preview.y + 6.0f, bw, bh};
}

Rect FwCaptureMidiDialog::cardRect(const Rect& body, int idx) const {
    const float pad = 14.0f;
    const float gap = 10.0f;
    const float cw  = (body.w - pad * 2.0f - gap * 2.0f) / 3.0f;
    return {body.x + pad + idx * (cw + gap), body.y + 174.0f, cw, 74.0f};
}

Rect FwCaptureMidiDialog::setBpmCheckRect(const Rect& body) const {
    return {body.x + 14.0f, body.y + 264.0f, 165.0f, 24.0f};
}

Rect FwCaptureMidiDialog::quantPillRect(const Rect& body, int idx) const {
    const float pw = 42.0f, ph = 24.0f, gap = 4.0f;
    const float totalW = 3 * pw + 2 * gap;
    const float startX = body.x + body.w - 14.0f - totalW;
    return {startX + idx * (pw + gap), body.y + 264.0f, pw, ph};
}

Rect FwCaptureMidiDialog::captureBtnRect(const Rect& body) const {
    const float bw = 88.0f, bh = 28.0f;
    return {body.x + body.w - 14.0f - bw, body.y + body.h - 38.0f, bw, bh};
}

Rect FwCaptureMidiDialog::cancelBtnRect(const Rect& body) const {
    const float bw = 74.0f, bh = 28.0f;
    const Rect cap = captureBtnRect(body);
    return {cap.x - 8.0f - bw, cap.y, bw, bh};
}

// ───────────────────────────────────────────────────────────────────
// Painting
// ───────────────────────────────────────────────────────────────────

void FwCaptureMidiDialog::paintBody(UIContext& ctx) {
    if (!ctx.renderer || !ctx.textMetrics) return;
    auto& r  = *ctx.renderer;
    auto& tm = *ctx.textMetrics;
    const auto& pal = theme().palette;
    const float fsS = theme().metrics.fontSizeSmall;
    const float fsB = theme().metrics.fontSize;
    const float lhS = tm.lineHeight(fsS);
    const float lhB = tm.lineHeight(fsB);

    // Dimmed modal backdrop
    r.drawRect(ctx.viewport.x, ctx.viewport.y, ctx.viewport.w, ctx.viewport.h,
               Color{0, 0, 0, 140});

    m_body = bodyRect(ctx);
    const Rect& b = m_body;

    // Dialog card + subtle drop border
    r.drawRoundedRectWithBorder(b.x, b.y, b.w, b.h, 8.0f, pal.panelBg, pal.border, 1.0f);
    // Title bar
    r.drawRect(b.x + 1.0f, b.y + 32.0f, b.w - 2.0f, 1.0f, pal.borderSubtle);
    tm.drawText(r, "Capture MIDI", b.x + 14.0f, b.y + (32.0f - lhB) * 0.5f - lhB * 0.14f,
                fsB, pal.textPrimary);

    char subBuf[96];
    std::snprintf(subBuf, sizeof(subBuf), "%zu notes (%.1fs)  \xe2\x86\x92  %s",
                  m_phrase.notes.size(), m_phrase.durationSec, m_targetLabel.c_str());
    const float subW = tm.textWidth(subBuf, fsS);
    tm.drawText(r, subBuf, b.x + b.w - 14.0f - subW,
                b.y + (32.0f - lhS) * 0.5f - lhS * 0.14f, fsS, pal.textSecondary);

    // ── Mini Piano-Roll Grid Preview ──
    const Rect pr = previewRect(b);
    r.drawRoundedRectWithBorder(pr.x, pr.y, pr.w, pr.h, 5.0f, pal.background, pal.borderSubtle, 1.0f);
    if (m_previewClip) {
        const double lenBeats = std::max(1.0, m_previewClip->lengthBeats());
        const int totalBeats = std::max(1, static_cast<int>(std::round(lenBeats)));
        const float gx = pr.x + 6.0f;
        const float gy = pr.y + 6.0f;
        const float gw = pr.w - 12.0f;
        const float gh = pr.h - 12.0f;

        // Beat & bar vertical grid lines
        for (int bt = 0; bt <= totalBeats; ++bt) {
            const float xPos = gx + static_cast<float>(bt / lenBeats) * gw;
            const bool isBar = (bt % m_beatsPerBar == 0);
            const Color lc = isBar ? Color(pal.accent.r, pal.accent.g, pal.accent.b, 85)
                                   : Color(pal.borderSubtle.r, pal.borderSubtle.g, pal.borderSubtle.b, 70);
            r.drawRect(xPos, gy, isBar ? 1.5f : 1.0f, gh, lc);
        }

        // Pitch range
        int minP = 127, maxP = 0;
        for (int i = 0; i < m_previewClip->noteCount(); ++i) {
            int p = m_previewClip->note(i).pitch;
            minP = std::min(minP, p);
            maxP = std::max(maxP, p);
        }
        if (minP > maxP) { minP = 48; maxP = 72; }
        minP = std::max(0, minP - 2);
        maxP = std::min(127, maxP + 2);
        const int span = std::max(8, maxP - minP + 1);
        const float noteH = std::clamp(gh / static_cast<float>(span), 3.0f, 9.0f);

        r.pushClip(gx, gy, gw, gh);
        for (int i = 0; i < m_previewClip->noteCount(); ++i) {
            const auto& n = m_previewClip->note(i);
            const float nx = gx + static_cast<float>(n.startBeat / lenBeats) * gw;
            const float nw = std::max(3.0f, static_cast<float>(n.duration / lenBeats) * gw);
            const float normP = static_cast<float>(n.pitch - minP) / static_cast<float>(span);
            const float ny = gy + gh - (normP * (gh - noteH)) - noteH;
            const float velFrac = std::clamp(static_cast<float>(n.velocity) / 65535.0f, 0.35f, 1.0f);
            Color nc = Color::lerp(pal.textSecondary, pal.accent, velFrac);
            r.drawRoundedRectAA(nx, ny, nw, noteH, 2.0f, nc);
        }

        // Live audition playhead
        if (m_auditionPlaying) {
            const float px = gx + static_cast<float>(m_auditionBeat / lenBeats) * gw;
            r.drawRect(px, gy, 2.0f, gh, pal.playing);
        }
        r.popClip();
    }

    // ▶ Audition / ■ Stop button inside top-right of preview well
    {
        const Rect ab = auditionBtnRect(pr);
        const Color bg = m_auditionPlaying
            ? Color::lerp(pal.panelBg, pal.playing, 0.35f)
            : (m_hoverAudition ? pal.controlHover : Color(pal.panelBg.r, pal.panelBg.g, pal.panelBg.b, 225));
        const Color brd = m_auditionPlaying ? pal.playing : (m_hoverAudition ? pal.accent : pal.border);
        const Color tc  = m_auditionPlaying ? pal.playing : pal.textPrimary;
        r.drawRoundedRectWithBorder(ab.x, ab.y, ab.w, ab.h, 4.0f, bg, brd, 1.0f);
        const char* lbl = m_auditionPlaying ? "\xe2\x96\xa0 Stop" : "\xe2\x96\xb6 Play";
        const float tw = tm.textWidth(lbl, fsS * 0.92f);
        const float lh = tm.lineHeight(fsS * 0.92f);
        tm.drawText(r, lbl, ab.x + (ab.w - tw) * 0.5f,
                    ab.y + (ab.h - lh) * 0.5f - lh * 0.14f, fsS * 0.92f, tc);
    }

    // ── 3 Alternative BPM Cards ──
    for (int i = 0; i < 3; ++i) {
        const Rect cr = cardRect(b, i);
        const auto& c = m_candidates[static_cast<size_t>(i)];
        const bool sel = (i == m_selectedIdx);
        const bool hov = (i == m_hoverCard);
        const Color bg = sel ? Color::lerp(pal.controlBg, pal.accent, 0.22f)
                       : (hov ? pal.controlHover : pal.controlBg);
        const Color brd = sel ? pal.accent : (hov ? pal.border : pal.borderSubtle);
        r.drawRoundedRectWithBorder(cr.x, cr.y, cr.w, cr.h, 6.0f, bg, brd, sel ? 1.5f : 1.0f);

        // Shortcut badge [1]/[2]/[3]
        char keyBuf[4];
        std::snprintf(keyBuf, sizeof(keyBuf), "%d", i + 1);
        tm.drawText(r, keyBuf, cr.x + 8.0f, cr.y + 6.0f, fsS * 0.85f,
                    sel ? pal.accent : pal.textDim);

        // Tag (top-right)
        const float tagW = tm.textWidth(c.tag, fsS * 0.85f);
        tm.drawText(r, c.tag, cr.x + cr.w - 8.0f - tagW, cr.y + 6.0f, fsS * 0.85f,
                    sel ? pal.accent : pal.textSecondary);

        // Large BPM value
        char bpmBuf[24];
        if (std::fabs(c.bpm - std::round(c.bpm)) < 0.05)
            std::snprintf(bpmBuf, sizeof(bpmBuf), "%.0f BPM", c.bpm);
        else
            std::snprintf(bpmBuf, sizeof(bpmBuf), "%.1f BPM", c.bpm);
        const float bpmFs = fsB * 1.15f;
        const float bpmW  = tm.textWidth(bpmBuf, bpmFs);
        tm.drawText(r, bpmBuf, cr.x + (cr.w - bpmW) * 0.5f, cr.y + 24.0f, bpmFs,
                    sel ? pal.textPrimary : pal.textSecondary);

        // Bar count subtitle
        char barBuf[24];
        std::snprintf(barBuf, sizeof(barBuf), "%d %s", c.bars, c.bars == 1 ? "bar" : "bars");
        const float barW = tm.textWidth(barBuf, fsS * 0.9f);
        tm.drawText(r, barBuf, cr.x + (cr.w - barW) * 0.5f, cr.y + 50.0f, fsS * 0.9f, pal.textDim);
    }

    // ── Options Row: [✓] Set Project BPM   |   Quantize: [Off][1/8][1/16] ──
    {
        const Rect ck = setBpmCheckRect(b);
        const float boxSz = 14.0f;
        const float bx = ck.x;
        const float by = ck.y + (ck.h - boxSz) * 0.5f;
        r.drawRoundedRectWithBorder(bx, by, boxSz, boxSz, 3.0f,
                                    m_setProjectBpm ? pal.accent : pal.controlBg,
                                    m_setProjectBpm ? pal.accent : pal.border, 1.0f);
        if (m_setProjectBpm) {
            r.drawRoundedRectAA(bx + 3.5f, by + 3.5f, boxSz - 7.0f, boxSz - 7.0f,
                                1.5f, pal.background);
        }
        tm.drawText(r, "Set Project BPM", bx + boxSz + 8.0f,
                    ck.y + (ck.h - lhS) * 0.5f - lhS * 0.14f, fsS, pal.textPrimary);

        const Rect q0 = quantPillRect(b, 0);
        const char* ql = "Quantize:";
        const float qlW = tm.textWidth(ql, fsS);
        tm.drawText(r, ql, q0.x - 8.0f - qlW,
                    q0.y + (q0.h - lhS) * 0.5f - lhS * 0.14f, fsS, pal.textSecondary);
        for (int i = 0; i < 3; ++i) {
            const Rect qr = quantPillRect(b, i);
            const bool active = (i == m_quantizeIdx);
            r.drawRoundedRectWithBorder(qr.x, qr.y, qr.w, qr.h, 4.0f,
                                        active ? Color::lerp(pal.controlBg, pal.accent, 0.28f) : pal.controlBg,
                                        active ? pal.accent : pal.borderSubtle, 1.0f);
            const float tw = tm.textWidth(kQuantLabels[i], fsS * 0.9f);
            const float lh = tm.lineHeight(fsS * 0.9f);
            tm.drawText(r, kQuantLabels[i], qr.x + (qr.w - tw) * 0.5f,
                        qr.y + (qr.h - lh) * 0.5f - lh * 0.14f, fsS * 0.9f,
                        active ? pal.textPrimary : pal.textSecondary);
        }
    }

    // ── Footer separator + Hint + Cancel / Capture buttons ──
    r.drawRect(b.x + 1.0f, b.y + b.h - 48.0f, b.w - 2.0f, 1.0f, pal.borderSubtle);
    tm.drawText(r, "1-3: BPM   Space: Play   Enter: Capture",
                b.x + 14.0f, b.y + b.h - 28.0f - lhS * 0.14f, fsS * 0.88f, pal.textDim);

    {
        const Rect cb = cancelBtnRect(b);
        r.drawRoundedRectWithBorder(cb.x, cb.y, cb.w, cb.h, 4.0f,
                                    m_hoverCancel ? pal.controlHover : pal.controlBg,
                                    m_hoverCancel ? pal.border : pal.borderSubtle, 1.0f);
        const float tw = tm.textWidth("Cancel", fsS);
        tm.drawText(r, "Cancel", cb.x + (cb.w - tw) * 0.5f,
                    cb.y + (cb.h - lhS) * 0.5f - lhS * 0.14f, fsS, pal.textSecondary);
    }
    {
        const Rect ab = captureBtnRect(b);
        const Color bg = m_hoverCapture
            ? Color::lerp(pal.accent, Color{255, 255, 255, 255}, 0.12f)
            : pal.accent;
        r.drawRoundedRect(ab.x, ab.y, ab.w, ab.h, 4.0f, bg);
        const float tw = tm.textWidth("Capture", fsS);
        tm.drawText(r, "Capture", ab.x + (ab.w - tw) * 0.5f,
                    ab.y + (ab.h - lhS) * 0.5f - lhS * 0.14f, fsS, pal.background);
    }
}

// ───────────────────────────────────────────────────────────────────
// Input handling
// ───────────────────────────────────────────────────────────────────

bool FwCaptureMidiDialog::onMouseDown(MouseEvent& e) {
    if (e.button != MouseButton::Left) return true;
    const float mx = e.x, my = e.y;

    if (!m_body.contains(mx, my)) {
        close(false);
        return true;
    }

    const Rect pr = previewRect(m_body);
    if (auditionBtnRect(pr).contains(mx, my)) {
        toggleAudition();
        return true;
    }

    for (int i = 0; i < 3; ++i) {
        if (cardRect(m_body, i).contains(mx, my)) {
            if (m_selectedIdx != i) {
                const bool wasPlaying = m_auditionPlaying;
                stopAudition();
                m_selectedIdx = i;
                rebuildPreviewClip();
                if (wasPlaying) toggleAudition();
            } else if (e.clickCount >= 2) {
                close(true);
            }
            return true;
        }
    }

    if (setBpmCheckRect(m_body).contains(mx, my)) {
        m_setProjectBpm = !m_setProjectBpm;
        return true;
    }

    for (int i = 0; i < 3; ++i) {
        if (quantPillRect(m_body, i).contains(mx, my)) {
            if (m_quantizeIdx != i) {
                const bool wasPlaying = m_auditionPlaying;
                stopAudition();
                m_quantizeIdx = i;
                rebuildPreviewClip();
                if (wasPlaying) toggleAudition();
            }
            return true;
        }
    }

    if (captureBtnRect(m_body).contains(mx, my)) {
        close(true);
        return true;
    }
    if (cancelBtnRect(m_body).contains(mx, my)) {
        close(false);
        return true;
    }
    return true;
}

bool FwCaptureMidiDialog::onMouseUp(MouseEvent&) { return true; }

bool FwCaptureMidiDialog::onMouseMove(MouseMoveEvent& e) {
    const float mx = e.x, my = e.y;
    m_hoverCard = -1;
    for (int i = 0; i < 3; ++i) {
        if (cardRect(m_body, i).contains(mx, my)) { m_hoverCard = i; break; }
    }
    m_hoverAudition = auditionBtnRect(previewRect(m_body)).contains(mx, my);
    m_hoverCapture  = captureBtnRect(m_body).contains(mx, my);
    m_hoverCancel   = cancelBtnRect(m_body).contains(mx, my);
    return true;
}

bool FwCaptureMidiDialog::onKey(KeyEvent& e) {
    auto selectCard = [&](int idx) {
        if (m_selectedIdx != idx) {
            const bool wasPlaying = m_auditionPlaying;
            stopAudition();
            m_selectedIdx = idx;
            rebuildPreviewClip();
            if (wasPlaying) toggleAudition();
        }
    };

    switch (e.key) {
        case Key::Escape:
            close(false);
            return true;
        case Key::Enter:
            close(true);
            return true;
        case Key::Space:
            toggleAudition();
            return true;
        case Key::Left:
            selectCard(std::max(0, m_selectedIdx - 1));
            return true;
        case Key::Right:
            selectCard(std::min(2, m_selectedIdx + 1));
            return true;
        default:
            break;
    }
    return true;
}

} // namespace fw2
} // namespace ui
} // namespace yawn
