#pragma once

#include "util/RingBuffer.h"
#include "audio/ClipEngine.h"
#include "audio/FollowAction.h"
#include "audio/ArrangementPlayback.h"
#include "automation/AutomationLane.h"
#include <cstdint>
#include <variant>
#include <vector>

namespace yawn {
namespace midi { class MidiClip; }
namespace audio {

// Messages sent from UI thread → audio thread (lock-free)
struct TransportPlayMsg {};
struct TransportStopMsg {};

struct TransportSetBPMMsg {
    double bpm;
};

struct TransportSetTimeSignatureMsg {
    int numerator;
    int denominator;
};

struct TransportSetPositionMsg {
    int64_t positionInSamples;
};

struct TestToneMsg {
    bool enabled;
    float frequency;
};

struct LaunchClipMsg {
    int trackIndex;
    int sceneIndex;
    const Clip* clip;
    QuantizeMode quantize = QuantizeMode::NextBar;
    const std::vector<automation::AutomationLane>* clipAutomation = nullptr;
    FollowAction followAction;  // copied from ClipSlot at launch
    bool autoRecordDisabled = false;   // mirrored from ClipSlot, drives
                                        // ClipPlayState::autoRecordDisabled
};

struct StopClipMsg {
    int trackIndex;
    // Quantization for the stop. NextBar/NextBeat = standard
    // musical stop (fades at the next boundary). None = immediate
    // fade-out within ~5ms — used by Delete and other destructive
    // paths so the audio thread releases the clip pointer fast,
    // before the UI thread's clip-graveyard TTL expires.
    QuantizeMode quantize = QuantizeMode::NextBar;
};

// Re-point a playing/pending clip at its slot's current automation
// box. Sent by the UI after every box swap (Project::
// replaceSlotAutomation) so automation edits take effect on the
// next block instead of the next launch. The retired old box stays
// alive in the project's graveyard until its TTL elapses.
struct UpdateClipAutomationMsg {
    int trackIndex;
    int sceneIndex;
    const std::vector<automation::AutomationLane>* clipAutomation = nullptr;
};

struct SetQuantizeMsg {
    QuantizeMode mode;
};

struct SetTrackVolumeMsg {
    int trackIndex;
    float volume;
};

struct SetTrackPanMsg {
    int trackIndex;
    float pan;
};

struct SetTrackMuteMsg {
    int trackIndex;
    bool muted;
};

struct SetTrackSoloMsg {
    int trackIndex;
    bool soloed;
};

struct SetMasterVolumeMsg {
    float volume;
};

struct SetSendLevelMsg {
    int trackIndex;
    int sendIndex;
    float level;
};

struct SetSendModeMsg {
    int trackIndex;
    int sendIndex;
    int mode;  // 0 = PreFader, 1 = PostFader
};

struct SetSendEnabledMsg {
    int trackIndex;
    int sendIndex;
    bool enabled;
};

struct SetReturnVolumeMsg {
    int busIndex;
    float volume;
};

struct SetReturnPanMsg {
    int busIndex;
    float pan;
};

struct SetReturnMuteMsg {
    int busIndex;
    bool muted;
};

struct MetronomeToggleMsg {
    bool enabled;
};

struct MetronomeSetVolumeMsg {
    float volume;
};

struct MetronomeSetBeatsPerBarMsg {
    int beatsPerBar;
};

struct MetronomeSetModeMsg {
    int mode; // 0=Always, 1=RecordOnly, 2=PlayOnly, 3=Off
};

// Send a MIDI message to a specific track's instrument.
// atBeat > 0 schedules the message at a transport beat: the audio thread
// parks it in a bounded pending queue until the block whose beat window
// contains atBeat, then inserts it into the track's MidiBuffer with the
// matching sub-block frameOffset (sample-accurate, docs/live-coding.md
// §3.2). atBeat <= 0 fires as soon as possible (next block, frame 0).
struct SendMidiToTrackMsg {
    int trackIndex;
    uint8_t type;       // MidiMessage::Type as uint8_t
    uint8_t channel;
    uint8_t note;
    uint16_t velocity;
    uint32_t value;     // for CC, pitch bend, etc.
    uint16_t ccNumber = 0;
    double atBeat = 0.0;
};

// Live-code scheduler late policy for notes whose scheduled beat was
// missed (UI hitch longer than the lookahead): false = play immediately
// (default), true = drop. See docs/live-coding.md §3.2.
struct SetSchedLatePolicyMsg {
    bool drop;
};

// Flush every scheduled-but-not-yet-fired note in the audio-side pending
// queue (transport seek/stop housekeeping).
struct FlushScheduledNotesMsg {};

// Launch a MIDI clip on a track
struct LaunchMidiClipMsg {
    int trackIndex;
    int sceneIndex;
    const midi::MidiClip* clip;
    QuantizeMode quantize = QuantizeMode::NextBar;
    const std::vector<automation::AutomationLane>* clipAutomation = nullptr;
    FollowAction followAction;  // copied from ClipSlot at launch
    bool autoRecordDisabled = false;   // mirrored from ClipSlot, drives
                                        // MidiClipPlayState::autoRecordDisabled
};

// Toggle autoRecordDisabled on the currently-playing clip mid-launch.
// Sent when the user flips the per-clip flag while it's already
// active so the change takes effect immediately rather than on next
// re-launch. Engine routes to whichever ClipPlayState matches the
// track + scene.
struct SetClipAutoRecordDisabledMsg {
    int  trackIndex;
    int  sceneIndex;
    bool disabled;
};

// Stop a MIDI clip on a track
struct StopMidiClipMsg {
    int trackIndex;
    // Quantization for the stop, mirroring StopClipMsg. NextBar (default)
    // = stop at the next bar. None = immediate stop within this block —
    // used before a structural scene edit so the audio thread drops its
    // cached clip-automation pointer before the UI thread reallocates the
    // clip-slot vectors.
    QuantizeMode quantize = QuantizeMode::NextBar;
};

// Re-point a playing (or quantized-pending) MIDI clip to a replacement
// clip object WITHOUT restarting playback. Sent when the UI replaces a
// slot's MIDI clip in place — piano-roll edits (which clone-and-swap so
// the audio thread never reads a clip whose note vector is being
// mutated) and dragging a new loop onto a playing slot. The old clip
// object is kept alive in the project clip graveyard long enough for
// the audio thread to process this and stop referencing it.
// See MidiClipEngine::swapClip.
struct SwapMidiClipMsg {
    int trackIndex;
    const midi::MidiClip* oldClip;   // pointer identity to match (not dereferenced)
    const midi::MidiClip* newClip;   // replacement, owned by the project slot
};

// Recording
struct TransportRecordMsg {
    bool arm;
    int sceneIndex = 0;  // target scene for armed-track recording
};

struct TransportSetCountInMsg {
    int bars;
};

// Per-track record-start quantize. Mirrors Track::recordQuantize in the
// engine so the bare TransportRecordMsg path (MIDI mapping / Lua
// set_recording) starts takes on the same grid as the UI paths, which
// pass the mode explicitly in Start*RecordMsg.
struct SetTrackRecordQuantizeMsg {
    int trackIndex;
    QuantizeMode quantize = QuantizeMode::None;
};

// Track arm state
struct SetTrackArmedMsg {
    int trackIndex;
    bool armed;
};

struct SetTrackMonitorMsg {
    int trackIndex;
    uint8_t mode; // 0=Auto, 1=In, 2=Off (matches Track::MonitorMode)
};

// MIDI recording
struct StartMidiRecordMsg {
    int trackIndex;
    int sceneIndex;
    bool overdub; // true = overdub into existing clip, false = replace
    int recordLengthBars = 0;  // 0 = unlimited
    // Start alignment. None = punch in immediately; NextBeat/NextBar
    // = wait for the next grid boundary before capturing. Applies from
    // stop too (a position already on the grid starts immediately;
    // count-in runs first when configured).
    QuantizeMode quantize = QuantizeMode::None;
};

struct StopMidiRecordMsg {
    int trackIndex;
    QuantizeMode quantize = QuantizeMode::NextBar;
};

struct StartAudioRecordMsg {
    int trackIndex;
    int sceneIndex;
    bool overdub = false; // true = mix into existing clip buffer
    int recordLengthBars = 0;  // 0 = unlimited
    // See StartMidiRecordMsg::quantize.
    QuantizeMode quantize = QuantizeMode::None;
};

struct StopAudioRecordMsg {
    int trackIndex;
    QuantizeMode quantize = QuantizeMode::NextBar;
};

struct SetTrackTypeMsg {
    int trackIndex;
    uint8_t type; // 0=Audio, 1=Midi
};

struct SetTrackAudioInputChMsg {
    int trackIndex;
    int channel; // 0=none, 1=In1, 2=In2, 3=In1+2, 4=In3, 5=In3+4...
};

struct SetTrackMonoMsg {
    int trackIndex;
    bool mono;
};

struct SetTrackMidiOutputMsg {
    int trackIndex;
    int portIndex;  // -1=none
    int channel;    // -1=all, 0-15
};

struct SetSidechainSourceMsg {
    int trackIndex;
    int sourceTrack; // -1=none, -2=live audio input, 0..kMaxTracks-1
};

struct SetResampleSourceMsg {
    int trackIndex;
    int sourceTrack; // -1=none, 0..kMaxTracks-1
};

struct MoveMidiEffectMsg {
    int trackIndex;
    int fromIndex;
    int toIndex;
};

struct MoveAudioEffectMsg {
    int trackIndex;
    int fromIndex;
    int toIndex;
};

// Sent after reordering MIDI effects to reset state on the audio thread
struct ResetMidiEffectChainMsg {
    int trackIndex;
};

struct SetAutoModeMsg {
    int trackIndex;
    uint8_t mode; // automation::AutoMode as uint8_t
};

// Master automation-record arm. Toggles the engine's global gate
// above the per-track AutoMode — when off, no breakpoints get
// written into any lane regardless of track mode. Touch values
// still apply live, just aren't persisted.
struct SetGlobalAutoRecordMsg {
    bool armed;
};

struct AutoParamTouchMsg {
    int trackIndex;
    uint8_t targetType;   // automation::TargetType as uint8_t
    int chainIndex;
    int paramIndex;
    float value;
    bool touching;        // true = begin, false = release
};

// Set an effect parameter directly (used by MIDI Learn CC mapping)
struct SetEffectParamMsg {
    int trackIndex;
    int chainIndex;       // slot in effect chain
    int paramIndex;       // parameter index within the effect
    float value;
    bool isAudioEffect;   // true = audio effect chain, false = MIDI effect chain
};

// Arrangement playback control
struct SetTrackArrActiveMsg {
    int trackIndex;
    bool active;
};

// Loop range control
struct TransportSetLoopEnabledMsg {
    bool enabled;
};

struct TransportSetLoopRangeMsg {
    double startBeats;
    double endBeats;
};

using AudioCommand = std::variant<
    TransportPlayMsg,
    TransportStopMsg,
    TransportSetBPMMsg,
    TransportSetTimeSignatureMsg,
    TransportSetPositionMsg,
    TestToneMsg,
    LaunchClipMsg,
    StopClipMsg,
    UpdateClipAutomationMsg,
    SetQuantizeMsg,
    SetTrackVolumeMsg,
    SetTrackPanMsg,
    SetTrackMuteMsg,
    SetTrackSoloMsg,
    SetMasterVolumeMsg,
    SetSendLevelMsg,
    SetSendModeMsg,
    SetSendEnabledMsg,
    SetReturnVolumeMsg,
    SetReturnPanMsg,
    SetReturnMuteMsg,
    MetronomeToggleMsg,
    MetronomeSetVolumeMsg,
    MetronomeSetBeatsPerBarMsg,
    MetronomeSetModeMsg,
    SendMidiToTrackMsg,
    LaunchMidiClipMsg,
    StopMidiClipMsg,
    SwapMidiClipMsg,
    SetClipAutoRecordDisabledMsg,
    TransportRecordMsg,
    TransportSetCountInMsg,
    SetTrackRecordQuantizeMsg,
    SetTrackArmedMsg,
    SetTrackMonitorMsg,
    StartMidiRecordMsg,
    StopMidiRecordMsg,
    StartAudioRecordMsg,
    StopAudioRecordMsg,
    SetTrackTypeMsg,
    SetTrackAudioInputChMsg,
    SetTrackMonoMsg,
    SetTrackMidiOutputMsg,
    MoveMidiEffectMsg,
    MoveAudioEffectMsg,
    ResetMidiEffectChainMsg,
    SetAutoModeMsg,
    SetGlobalAutoRecordMsg,
    AutoParamTouchMsg,
    SetEffectParamMsg,
    SetTrackArrActiveMsg,
    TransportSetLoopEnabledMsg,
    TransportSetLoopRangeMsg,
    SetSidechainSourceMsg,
    SetResampleSourceMsg,
    SetSchedLatePolicyMsg,
    FlushScheduledNotesMsg
>;

// Messages sent from audio thread → UI thread (lock-free)
struct TransportPositionUpdate {
    int64_t positionInSamples;
    double positionInBeats;
    bool isPlaying;
};

struct ClipStateUpdate {
    int trackIndex;
    bool playing;
    int64_t playPosition;
    int playingScene = -1;
    bool isMidi = false;
    double clipLengthBeats = 0.0;
    bool recording = false;
    int recordingScene = -1;
};

struct MeterUpdate {
    int trackIndex;     // -1 = master, -2..-5 = return buses 0..3
    float peakL;
    float peakR;
};

struct TransportRecordStateUpdate {
    bool recording;
    bool countingIn;
    double countInProgress;
    double countInBeats;  // elapsed beats during count-in (for visual metronome)
};

struct MidiRecordCompleteEvent {
    int trackIndex;
    int sceneIndex;
    int noteCount;
};

struct AudioRecordCompleteEvent {
    int trackIndex;
    int sceneIndex;
    int64_t frameCount;
    bool overdub = false;
};

struct RecordBufferFullEvent {
    int trackIndex;
    int sceneIndex;
    int64_t frameCount;
};

// Audio thread detected a follow action should fire — UI resolves the target
struct FollowActionTriggeredEvent {
    int trackIndex;
    int sceneIndex;         // scene of the clip that triggered the action
    FollowActionType resolvedAction; // A or B already chosen by probability
};

using AudioEvent = std::variant<
    TransportPositionUpdate,
    ClipStateUpdate,
    MeterUpdate,
    TransportRecordStateUpdate,
    MidiRecordCompleteEvent,
    AudioRecordCompleteEvent,
    RecordBufferFullEvent,
    FollowActionTriggeredEvent
>;

// Command queue: UI → Audio (1024 slots)
using CommandQueue = util::RingBuffer<AudioCommand, 1024>;

// Event queue: Audio → UI (1024 slots)
using EventQueue = util::RingBuffer<AudioEvent, 1024>;

} // namespace audio
} // namespace yawn
