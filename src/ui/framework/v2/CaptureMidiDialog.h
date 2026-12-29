#pragma once

// UI v2 — FwCaptureMidiDialog.
//
// Modal dialog for Ableton Move-style retrospective MIDI capture:
//   - Displays a live mini piano-roll grid preview of the captured notes
//     aligned to the currently selected BPM candidate and quantize setting.
//   - Offers 3 alternative detected BPM + bar-length choices (keys 1-3).
//   - Includes a live ▶ Audition / ■ Stop button (Space) that plays the
//     preview loop directly through the target MIDI track's instrument.
//   - Provides "Set Project BPM" toggle and Quantize (Off / 1/8 / 1/16).

#include "midi/MidiCapture.h"
#include "ui/framework/v2/LayerStack.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/framework/v2/Widget.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace yawn {
namespace ui {
namespace fw2 {

class FwCaptureMidiDialog {
public:
    struct CommitResult {
        midi::BpmCandidate candidate;
        bool setProjectBpm = true;
        int  quantizeDiv   = 0;   // 0 = Off, 2 = 1/8, 4 = 1/16
    };

    using CommitCallback   = std::function<void(const CommitResult&)>;
    using AuditionNoteFn   = std::function<void(int trackIdx, uint8_t pitch, uint8_t vel7, bool noteOn)>;

    FwCaptureMidiDialog();
    ~FwCaptureMidiDialog();

    FwCaptureMidiDialog(const FwCaptureMidiDialog&)            = delete;
    FwCaptureMidiDialog& operator=(const FwCaptureMidiDialog&) = delete;

    void open(midi::MidiCapturePhrase phrase,
              std::array<midi::BpmCandidate, 3> candidates,
              int targetTrackIdx,
              int targetSlotIdx,
              std::string targetLabel,
              int beatsPerBar,
              bool defaultSetProjectBpm,
              CommitCallback onCommit,
              AuditionNoteFn onAuditionNote);

    void dismiss();
    bool isOpen() const { return m_handle.active(); }

    // Advance audition playhead once per UI frame when open.
    void tickAudition();

    // Select one of the 3 BPM candidates (0..2), updating preview & audition.
    void selectCandidate(int idx);

    void paintBody(UIContext& ctx);

private:
    static constexpr float kWidth  = 500.0f;
    static constexpr float kHeight = 368.0f;

    Rect bodyRect(const UIContext& ctx) const;
    Rect previewRect(const Rect& body) const;
    Rect auditionBtnRect(const Rect& preview) const;
    Rect cardRect(const Rect& body, int idx) const;
    Rect setBpmCheckRect(const Rect& body) const;
    Rect quantPillRect(const Rect& body, int idx) const;
    Rect captureBtnRect(const Rect& body) const;
    Rect cancelBtnRect(const Rect& body) const;

    bool onMouseDown(MouseEvent& e);
    bool onMouseUp(MouseEvent& e);
    bool onMouseMove(MouseMoveEvent& e);
    bool onKey(KeyEvent& e);
    void onDismiss();

    void close(bool commit);
    void rebuildPreviewClip();
    void toggleAudition();
    void stopAudition();

    midi::MidiCapturePhrase           m_phrase;
    std::array<midi::BpmCandidate, 3> m_candidates{};
    std::unique_ptr<midi::MidiClip>   m_previewClip;

    int         m_targetTrackIdx = 0;
    int         m_targetSlotIdx  = 0;
    std::string m_targetLabel;
    int         m_beatsPerBar    = 4;

    int  m_selectedIdx    = 0;
    bool m_setProjectBpm  = true;
    int  m_quantizeIdx    = 0;    // 0 = Off, 1 = 1/8, 2 = 1/16

    // Hover tracking
    int  m_hoverCard      = -1;
    bool m_hoverAudition  = false;
    bool m_hoverCapture   = false;
    bool m_hoverCancel    = false;

    // Live audition playback state (UI thread -> AudioEngine MidiNoteMsg)
    bool   m_auditionPlaying = false;
    double m_auditionBeat    = 0.0;
    std::chrono::steady_clock::time_point m_lastTickTime{};
    std::vector<uint8_t> m_activeAuditionPitches;

    CommitCallback m_onCommit;
    AuditionNoteFn m_onAuditionNote;
    bool           m_commitOnClose = false;

    Rect          m_body{};
    OverlayHandle m_handle;
    bool          m_dismissingInternally = false;
};

} // namespace fw2
} // namespace ui
} // namespace yawn
