#pragma once

#include "core/Constants.h"
#include "app/ArrangementClip.h"
#include "app/Macros.h"
#include "audio/Clip.h"
#include "audio/ClipEngine.h"
#include "audio/FollowAction.h"
#include "midi/MidiClip.h"
#include "visual/VisualClip.h"
#include "automation/AutomationLane.h"
#include <vector>
#include <memory>
#include <string>
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace yawn {

struct Track {
    enum class Type : uint8_t { Audio, Midi, Visual };
    enum class MonitorMode : uint8_t { Auto, In, Off };
    // Blend mode used when compositing this visual track over lower ones.
    // Ignored for non-Visual tracks.
    enum class VisualBlendMode : uint8_t { Normal, Add, Multiply, Screen };

    std::string name;
    // Stable identity for the live-coding reconciliation layer
    // (docs/live-coding.md §5.3): assigned at creation, persisted in
    // project.json, backfilled on load for legacy projects. Indices
    // remain the internal currency everywhere else.
    uint64_t uid = 0;
    Type type = Type::Audio;
    int colorIndex = 0;
    float volume = 1.0f;
    bool muted = false;
    bool soloed = false;
    int midiInputPort = -1;   // -1 = all ports
    int midiInputChannel = -1; // -1 = all channels
    int midiOutputPort = -1;   // -1 = none
    int midiOutputChannel = -1; // -1 = all channels
    int audioInputCh = 1;     // 1=In1, 2=In2, 3=In1+2, 4=In3, 5=In3+4, etc. (0=none)
    bool mono = false;
    int sidechainSource = -1;  // -1=none, -2=live audio input, else track index
    int resampleSource = -1;   // -1=none, track index for resampling audio input
    bool armed = false;
    // MIDI recording mode for THIS track when an existing MIDI clip
    // is in the target slot at record time:
    //   * false (default) → replace — the existing clip is wiped
    //     and a fresh one is recorded
    //   * true            → overdub — incoming notes/CCs are layered
    //     into the existing clip; the clip's lengthBeats is extended
    //     when the recording runs past the current end
    // Audio tracks ignore this flag (audio is always new-take per
    // the v0.61 design discussion).
    bool midiOverdub = false;
    MonitorMode monitorMode = MonitorMode::Auto;
    VisualBlendMode visualBlendMode = VisualBlendMode::Normal;
    audio::QuantizeMode recordQuantize = audio::QuantizeMode::NextBar;

    // Default clip: last-launched scene index per track (-1 = none)
    // When transport plays, clips at defaultScene are re-launched.
    int defaultScene = -1;

    // Per-track automation lanes (arrangement-level, absolute beat times)
    std::vector<automation::AutomationLane> automationLanes;
    automation::AutoMode autoMode = automation::AutoMode::Off;

    // Visual-track effect chain — ordered list of post-source shader
    // passes (each samples iPrev and writes the next stage). Lives on
    // the track, like an audio FX chain: applies to whichever clip is
    // currently playing on this track. Empty = source renders alone.
    // Only meaningful for type == Visual; ignored otherwise.
    std::vector<visual::ShaderPass> visualEffectChain;

    // Per-track macro device — always present, regardless of track
    // type. Owns the 8 always-on knob values, their LFO modulators,
    // and the list of mappings that route them to instrument / FX /
    // shader parameters. Phase 4.1: visual-track mappings only.
    MacroDevice macros;

    // Arrangement clips (sorted by startBeat)
    std::vector<ArrangementClip> arrangementClips;
    bool arrangementActive = false;  // true = arrangement mode, false = session mode

    // Get arrangement clip at a given beat position
    const ArrangementClip* arrangementClipAt(double beat) const {
        for (auto& c : arrangementClips)
            if (beat >= c.startBeat && beat < c.endBeat()) return &c;
        return nullptr;
    }

    void sortArrangementClips() {
        std::sort(arrangementClips.begin(), arrangementClips.end(),
                  [](const ArrangementClip& a, const ArrangementClip& b) {
                      return a.startBeat < b.startBeat;
                  });
    }
};

struct Scene {
    std::string name;
};

// A clip slot can hold either an audio clip or a MIDI clip (or be empty)

struct ClipSlot {
    enum class Type { Empty, Audio, Midi, Visual };

    Type type() const {
        if (audioClip)  return Type::Audio;
        if (midiClip)   return Type::Midi;
        if (visualClip) return Type::Visual;
        return Type::Empty;
    }

    bool empty() const { return !audioClip && !midiClip && !visualClip; }

    void clear() {
        audioClip.reset();
        midiClip.reset();
        visualClip.reset();
        clipAutomation = std::make_unique<automation::ClipAutomation>();
    }

    std::unique_ptr<audio::Clip> audioClip;
    std::unique_ptr<midi::MidiClip> midiClip;
    std::unique_ptr<visual::VisualClip> visualClip;
    audio::QuantizeMode launchQuantize = audio::QuantizeMode::NextBar;

    // Fixed-length recording settings — per-slot so each clip can have
    // its own loop duration. 0 = unlimited (free recording).
    int  recordLengthBars = 0;
    // When fixed-length recording completes, should the resulting clip
    // loop on playback? Default true matches the old behaviour; clear
    // it for one-shot sampling into a slot.
    bool recordLoop = true;

    // Follow action — triggers after clip plays for N bars
    FollowAction followAction;

    // Per-clip automation lanes (times relative to clip start, loop with
    // clip). Boxed so the pointer the audio thread caches at launch
    // (&clipAutomation->lanes) survives clip-slot vector reallocation
    // (scene insert/duplicate moves ClipSlots; the box doesn't move) —
    // see automation::ClipAutomation. NEVER mutate the lanes of a box
    // the engine might be reading; swap the whole box via
    // Project::replaceSlotAutomation instead.
    std::unique_ptr<automation::ClipAutomation> clipAutomation =
        std::make_unique<automation::ClipAutomation>();

    // Per-clip override for automation recording. The automation
    // engine writes into clipAutomation only when the global arm is
    // on, the track's auto-mode is Touch/Latch, AND this flag is
    // false. Default false → recording follows the global + track
    // arming. Set to true to lock a specific clip's automation while
    // still letting the user record into other clips on the same
    // track. Useful for "freeze this take" without disabling the
    // whole track's recording.
    bool autoRecordDisabled = false;
};

// Which top-level view is displayed (UI only; per-track mode is Track::arrangementActive)
enum class ViewMode : uint8_t { Session, Arrangement };

// Project model: holds tracks, scenes, and the 2D clip grid.
// Owned by the UI thread. Clip pointers are passed to the audio engine.
class Project {
public:
    // Live-code scripts attached to this project (docs/live-coding.md
    // §6.1). Populated on save from the project folder's livecode/ dir;
    // entries are authoritative for autorun behaviour on next load.
    struct LiveCodeScriptDef {
        std::string name;
        std::string path;        // project-relative ("livecode/main.lua")
        bool autorun = false;
    };
    const std::vector<LiveCodeScriptDef>& liveCodeScripts() const {
        return m_liveCodeScripts;
    }
    void setLiveCodeScripts(std::vector<LiveCodeScriptDef> defs) {
        m_liveCodeScripts = std::move(defs);
    }

    Project() = default;

    // Default record-start quantize for newly created tracks. Seeded
    // from Preferences → Defaults by App; persisted projects carry a
    // per-track value, so this only matters for the next track.
    audio::QuantizeMode defaultRecordQuantize() const {
        return m_defaultRecordQuantize;
    }
    void setDefaultRecordQuantize(audio::QuantizeMode q) {
        m_defaultRecordQuantize = q;
    }

    void init(int numTracks = kDefaultNumTracks, int numScenes = kDefaultNumScenes) {
        m_tracks.resize(numTracks);
        m_scenes.resize(numScenes);
        m_clipSlots.resize(numTracks);

        for (int t = 0; t < numTracks; ++t) {
            m_tracks[t].name = "Track " + std::to_string(t + 1);
            m_tracks[t].colorIndex = t;
            m_tracks[t].recordQuantize = m_defaultRecordQuantize;
            assignTrackUid(m_tracks[t]);
            m_clipSlots[t].resize(numScenes);
        }
        for (int s = 0; s < numScenes; ++s) {
            m_scenes[s].name = std::to_string(s + 1);
        }
    }

    int numTracks() const { return static_cast<int>(m_tracks.size()); }
    int numScenes() const { return static_cast<int>(m_scenes.size()); }

    // Global automation-record arm. Master gate above the per-track
    // AutoMode and per-clip autoRecordDisabled — when off, no
    // automation is recorded anywhere regardless of those finer
    // settings. Defaults to off so users explicitly opt in (matches
    // Live's "Automation Arm" workflow). Persists with the project.
    bool globalAutoRecord() const { return m_globalAutoRecord; }
    void setGlobalAutoRecord(bool on) { m_globalAutoRecord = on; }

    // Clear envelope automation at three scopes. Only the recorded
    // breakpoint envelopes are wiped — LFO links, macro mappings,
    // and MIDI Learn assignments are device routing, not "automation"
    // in the recorded-takes sense, so they're untouched. Each scope
    // is meant to be paired with an UndoManager push at the call
    // site so the operation is reversible.
    //
    // The slot lanes are swapped (old box retired to the graveyard),
    // never cleared in place — the audio thread may be iterating
    // them on a playing clip. Callers should follow with
    // App::publishClipAutomation so the engine re-points promptly.
    void clearClipAutomation(int trackIndex, int sceneIndex) {
        auto* slot = getSlot(trackIndex, sceneIndex);
        if (slot) replaceSlotAutomation(*slot, {});
    }
    void clearTrackAutomation(int trackIndex) {
        if (trackIndex < 0 || trackIndex >= numTracks()) return;
        m_tracks[trackIndex].automationLanes.clear();
        for (auto& slot : m_clipSlots[trackIndex])
            replaceSlotAutomation(slot, {});
    }
    void clearAllAutomation() {
        for (int t = 0; t < numTracks(); ++t)
            clearTrackAutomation(t);
    }

    Track& track(int index) { return m_tracks[index]; }
    const Track& track(int index) const { return m_tracks[index]; }
    Scene& scene(int index) { return m_scenes[index]; }
    const Scene& scene(int index) const { return m_scenes[index]; }

    // Access the full clip slot (audio + midi)
    ClipSlot* getSlot(int trackIndex, int sceneIndex) {
        if (trackIndex < 0 || trackIndex >= numTracks()) return nullptr;
        if (sceneIndex < 0 || sceneIndex >= numScenes()) return nullptr;
        return &m_clipSlots[trackIndex][sceneIndex];
    }
    const ClipSlot* getSlot(int trackIndex, int sceneIndex) const {
        if (trackIndex < 0 || trackIndex >= numTracks()) return nullptr;
        if (sceneIndex < 0 || sceneIndex >= numScenes()) return nullptr;
        return &m_clipSlots[trackIndex][sceneIndex];
    }

    // ── Content-driven track typing ──
    // Track.type is a capability hint (record/monitor gates, UI
    // affordances); playback runs both clip engines for any track. It
    // therefore follows the track's content: MIDI clips ⇒ Midi, audio
    // clips ⇒ Audio, visual clips ⇒ Visual. Mixed content (or none)
    // keeps the current type. `trackTypeChanged` fires on real flips so
    // the host can push SetTrackTypeMsg immediately.
    std::function<void(int trackIndex, int newType)> trackTypeChanged;

    void refreshTrackType(int t) {
        if (t < 0 || t >= numTracks()) return;
        bool hasMidi = false, hasAudio = false, hasVisual = false;
        for (const auto& slot : m_clipSlots[t]) {
            hasMidi   = hasMidi   || slot.midiClip != nullptr;
            hasAudio  = hasAudio  || slot.audioClip != nullptr;
            hasVisual = hasVisual || slot.visualClip != nullptr;
        }
        const int kinds = (hasMidi ? 1 : 0) + (hasAudio ? 2 : 0)
                        + (hasVisual ? 4 : 0);
        Track::Type want = m_tracks[t].type;
        if (kinds == 1)      want = Track::Type::Midi;
        else if (kinds == 2) want = Track::Type::Audio;
        else if (kinds == 4) want = Track::Type::Visual;
        if (want != m_tracks[t].type) {
            m_tracks[t].type = want;
            if (trackTypeChanged)
                trackTypeChanged(t, static_cast<int>(want));
        }
    }

    // Convenience: get audio clip (returns nullptr if slot is empty or MIDI)
    audio::Clip* getClip(int trackIndex, int sceneIndex) {
        auto* slot = getSlot(trackIndex, sceneIndex);
        return slot ? slot->audioClip.get() : nullptr;
    }
    const audio::Clip* getClip(int trackIndex, int sceneIndex) const {
        auto* slot = getSlot(trackIndex, sceneIndex);
        return slot ? slot->audioClip.get() : nullptr;
    }

    // Convenience: get MIDI clip
    midi::MidiClip* getMidiClip(int trackIndex, int sceneIndex) {
        auto* slot = getSlot(trackIndex, sceneIndex);
        return slot ? slot->midiClip.get() : nullptr;
    }
    const midi::MidiClip* getMidiClip(int trackIndex, int sceneIndex) const {
        auto* slot = getSlot(trackIndex, sceneIndex);
        return slot ? slot->midiClip.get() : nullptr;
    }

    // Set audio clip
    audio::Clip* setClip(int trackIndex, int sceneIndex, std::unique_ptr<audio::Clip> clip) {
        auto* slot = getSlot(trackIndex, sceneIndex);
        if (!slot) return nullptr;
        // Hop existing clips into the graveyard so the audio
        // thread's cached state.clip pointer doesn't dangle while
        // the next LaunchClipMsg is in flight. See
        // graveyardSlotClips() docs.
        graveyardSlotClips(*slot);
        slot->audioClip = std::move(clip);
        refreshTrackType(trackIndex);
        return slot->audioClip.get();
    }

    // Set MIDI clip
    midi::MidiClip* setMidiClip(int trackIndex, int sceneIndex, std::unique_ptr<midi::MidiClip> clip) {
        auto* slot = getSlot(trackIndex, sceneIndex);
        if (!slot) return nullptr;
        graveyardSlotClips(*slot);
        slot->midiClip = std::move(clip);
        refreshTrackType(trackIndex);
        return slot->midiClip.get();
    }

    // Set visual clip
    visual::VisualClip* setVisualClip(int trackIndex, int sceneIndex,
                                       std::unique_ptr<visual::VisualClip> clip) {
        auto* slot = getSlot(trackIndex, sceneIndex);
        if (!slot) return nullptr;
        graveyardSlotClips(*slot);
        slot->visualClip = std::move(clip);
        refreshTrackType(trackIndex);
        return slot->visualClip.get();
    }

    // Move a clip slot's contents (audio/MIDI/visual + follow action + automation)
    void moveSlot(int srcTrack, int srcScene, int dstTrack, int dstScene) {
        auto* src = getSlot(srcTrack, srcScene);
        auto* dst = getSlot(dstTrack, dstScene);
        if (!src || !dst || src == dst) return;
        // dst's existing clips are about to be overwritten — graveyard
        // them so the audio thread doesn't UAF on its cached pointer.
        graveyardSlotClips(*dst);
        retireSlotAutomation(*dst);
        dst->audioClip      = std::move(src->audioClip);
        dst->midiClip       = std::move(src->midiClip);
        dst->visualClip     = std::move(src->visualClip);
        dst->followAction   = src->followAction;
        // The box itself moves (address unchanged), so any cached
        // engine pointer to the lanes stays valid.
        dst->clipAutomation = std::move(src->clipAutomation);
        dst->launchQuantize = src->launchQuantize;
        src->followAction   = FollowAction{};
        src->clipAutomation = std::make_unique<automation::ClipAutomation>();
        src->launchQuantize = audio::QuantizeMode::NextBar;
        refreshTrackType(srcTrack);
        refreshTrackType(dstTrack);
    }

    // Copy a clip slot's contents (clones the clip)
    void copySlot(int srcTrack, int srcScene, int dstTrack, int dstScene) {
        auto* src = getSlot(srcTrack, srcScene);
        auto* dst = getSlot(dstTrack, dstScene);
        if (!src || !dst || src == dst) return;
        graveyardSlotClips(*dst);
        retireSlotAutomation(*dst);
        if (src->audioClip)   dst->audioClip  = src->audioClip->clone();
        if (src->midiClip)    dst->midiClip   = src->midiClip->clone();
        if (src->visualClip)  dst->visualClip = src->visualClip->clone();
        dst->followAction   = src->followAction;
        dst->clipAutomation = std::make_unique<automation::ClipAutomation>();
        dst->clipAutomation->lanes = src->clipAutomation->lanes;
        dst->launchQuantize = src->launchQuantize;
    }

    // Clear a slot via the graveyard. Use this in place of
    // slot->clear() when the slot might be currently referenced
    // by the audio thread.
    void clearSlot(int trackIndex, int sceneIndex) {
        auto* slot = getSlot(trackIndex, sceneIndex);
        if (!slot) return;
        graveyardSlotClips(*slot);
        replaceSlotAutomation(*slot, {});
        refreshTrackType(trackIndex);
    }

    // ── Clip-pointer graveyard ─────────────────────────────────────
    //
    // The audio thread (ClipEngine) caches a raw `const audio::Clip*`
    // per track in ClipPlayState::clip. When the UI thread frees a
    // slot's clip via unique_ptr destruction, the audio thread's
    // pointer dangles until the next LaunchClipMsg lands — a callback
    // firing in that window does `state.clip->buffer` and crashes.
    //
    // Anything that mutates a slot's clip pointers calls
    // graveyardSlotClips() FIRST, transferring the unique_ptrs into a
    // graveyard with a timestamp. purgeClipGraveyard() (called once
    // per UI frame) drops entries older than ~1 s — long enough for
    // the audio thread to definitely have processed any follow-up
    // command and re-pointed its cached state.clip.
    void graveyardSlotClips(ClipSlot& slot) {
        if (!slot.audioClip && !slot.midiClip && !slot.visualClip) return;
        GraveyardEntry e;
        e.timeMs     = nowMs();
        e.audioClip  = std::move(slot.audioClip);
        e.midiClip   = std::move(slot.midiClip);
        e.visualClip = std::move(slot.visualClip);
        m_clipGraveyard.push_back(std::move(e));
    }

    // Park a slot's automation box in the graveyard. The audio thread
    // may be iterating the lanes right now (ClipPlayState::
    // clipAutomation cached at launch); the box stays alive until
    // purgeClipGraveyard() drops it, same TTL as the clips.
    void retireSlotAutomation(ClipSlot& slot) {
        if (!slot.clipAutomation) return;
        GraveyardEntry e;
        e.timeMs     = nowMs();
        e.automation = std::move(slot.clipAutomation);
        m_clipGraveyard.push_back(std::move(e));
    }

    // Swap a slot's automation for a fresh box holding `lanes`,
    // retiring the old box. This is the ONLY way to change a slot's
    // automation once the project is live — never edit
    // slot->clipAutomation->lanes in place (the audio thread reads
    // them lock-free). Callers should follow with
    // App::publishClipAutomation(track, scene) so a currently-playing
    // clip re-points on the next audio block.
    void replaceSlotAutomation(ClipSlot& slot,
                               std::vector<automation::AutomationLane> lanes) {
        retireSlotAutomation(slot);
        slot.clipAutomation = std::make_unique<automation::ClipAutomation>();
        slot.clipAutomation->lanes = std::move(lanes);
    }

    void purgeClipGraveyard() {
        if (m_clipGraveyard.empty()) return;
        const uint64_t now = nowMs();
        // 5 seconds — generous enough to outlast a quantized stop
        // even at slow tempos (60 BPM = 4 sec/bar). Callers that
        // need a hard guarantee pair the unquantized StopClipMsg
        // with AudioEngine::quiesceCommands() — see
        // App::stopAllClipsForSceneEdit — which blocks until the
        // audio thread has consumed the stop before any freed
        // pointer's owner is touched.
        const uint64_t keepMs = 5000;
        m_clipGraveyard.erase(
            std::remove_if(m_clipGraveyard.begin(), m_clipGraveyard.end(),
                [now, keepMs](const GraveyardEntry& e) {
                    return (now - e.timeMs) > keepMs;
                }),
            m_clipGraveyard.end());
    }

    int graveyardSize() const {
        return static_cast<int>(m_clipGraveyard.size());
    }

    void addTrack() {
        Track t;
        t.name = "Track " + std::to_string(m_tracks.size() + 1);
        t.colorIndex = static_cast<int>(m_tracks.size());
        t.recordQuantize = m_defaultRecordQuantize;
        assignTrackUid(t);
        m_tracks.push_back(t);

        m_clipSlots.emplace_back();
        m_clipSlots.back().resize(numScenes());
    }

    void addTrack(const std::string& name, Track::Type type) {
        Track t;
        t.name = name;
        t.type = type;
        t.colorIndex = static_cast<int>(m_tracks.size());
        t.recordQuantize = m_defaultRecordQuantize;
        assignTrackUid(t);
        m_tracks.push_back(t);

        m_clipSlots.emplace_back();
        m_clipSlots.back().resize(numScenes());
    }

    // Stable-uid assignment (live-coding reconciliation). Monotonic,
    // never reused; 0 = "unset".
    void assignTrackUid(Track& t) {
        if (t.uid == 0) t.uid = m_nextTrackUid++;
        else if (t.uid >= m_nextTrackUid) m_nextTrackUid = t.uid + 1;
    }
    int findTrackByUid(uint64_t uid) const {
        if (uid == 0) return -1;
        for (int t = 0; t < numTracks(); ++t)
            if (m_tracks[t].uid == uid) return t;
        return -1;
    }
    int findTrackByName(const std::string& name) const {
        if (name.empty()) return -1;
        for (int t = 0; t < numTracks(); ++t)
            if (m_tracks[t].name == name) return t;
        return -1;
    }

    // Remove the last track (used by undo of Add Track)
    void removeLastTrack() {
        if (m_tracks.empty()) return;
        for (auto& slot : m_clipSlots.back()) {
            graveyardSlotClips(slot);
            retireSlotAutomation(slot);
        }
        m_tracks.pop_back();
        m_clipSlots.pop_back();
    }

    void addScene() {
        Scene s;
        s.name = std::to_string(m_scenes.size() + 1);
        m_scenes.push_back(s);

        for (auto& trackSlots : m_clipSlots) {
            trackSlots.emplace_back();
        }
    }

    void insertScene(int index) {
        if (index < 0 || index > static_cast<int>(m_scenes.size())) return;
        Scene s;
        s.name = std::to_string(index + 1);
        m_scenes.insert(m_scenes.begin() + index, s);
        for (auto& trackSlots : m_clipSlots) {
            trackSlots.insert(trackSlots.begin() + index, ClipSlot{});
        }
        for (auto& t : m_tracks) {
            if (t.defaultScene >= index) t.defaultScene++;
        }
        renumberScenes();
    }

    void deleteScene(int index) {
        if (index < 0 || index >= static_cast<int>(m_scenes.size())) return;
        if (m_scenes.size() <= 1) return; // keep at least 1 scene
        m_scenes.erase(m_scenes.begin() + index);
        for (auto& trackSlots : m_clipSlots) {
            // The erased slot's clips + automation box must outlive
            // any engine-cached pointers to them — retire, don't
            // let the vector destroy them.
            graveyardSlotClips(trackSlots[index]);
            retireSlotAutomation(trackSlots[index]);
            trackSlots.erase(trackSlots.begin() + index);
        }
        for (auto& t : m_tracks) {
            if (t.defaultScene == index) t.defaultScene = -1;
            else if (t.defaultScene > index) t.defaultScene--;
        }
        renumberScenes();
    }

    void duplicateScene(int index) {
        if (index < 0 || index >= static_cast<int>(m_scenes.size())) return;
        int dst = index + 1;
        Scene s;
        s.name = m_scenes[index].name + " copy";
        m_scenes.insert(m_scenes.begin() + dst, s);
        for (auto& trackSlots : m_clipSlots) {
            auto srcSlot = ClipSlot{};
            auto& orig = trackSlots[index];
            if (orig.audioClip)  srcSlot.audioClip  = orig.audioClip->clone();
            if (orig.midiClip)   srcSlot.midiClip   = orig.midiClip->clone();
            if (orig.visualClip) srcSlot.visualClip = orig.visualClip->clone();
            srcSlot.launchQuantize = orig.launchQuantize;
            srcSlot.followAction = orig.followAction;
            // Fresh local box, not yet published — in-place copy is safe.
            srcSlot.clipAutomation->lanes = orig.clipAutomation->lanes;
            trackSlots.insert(trackSlots.begin() + dst, std::move(srcSlot));
        }
        for (auto& t : m_tracks) {
            if (t.defaultScene >= dst) t.defaultScene++;
        }
    }

    // ── Sidechain graph helpers ─────────────────────────────────────
    //
    // Returns true if assigning track[dst].sidechainSource = src would
    // create a cycle in the existing sidechain graph (including the
    // proposed new edge). Negative `src` values (-1=none, -2=live
    // input) are always cycle-free — they aren't track edges. Self-
    // routing (src == dst) is a trivial cycle of length 1.
    //
    // Algorithm: walk forward from src following sidechainSource. If
    // we land on dst within kMaxTracks hops, the proposed edge dst→src
    // closes a cycle src→...→dst→src. Bounded to prevent runaway on a
    // pre-existing cycle (which loadFromJSON's fixup is meant to
    // prevent, but we don't trust it here).
    bool wouldCreateSidechainCycle(int dst, int src) const {
        if (src < 0) return false;            // -1 / -2: not a track edge
        if (src == dst) return true;          // self-loop
        const int n = static_cast<int>(m_tracks.size());
        if (src >= n) return false;
        int cur = src;
        for (int hops = 0; hops < n + 1; ++hops) {
            if (cur == dst) return true;
            if (cur < 0 || cur >= n) return false;
            int next = m_tracks[cur].sidechainSource;
            if (next < 0) return false;       // hit a leaf (-1 / -2)
            cur = next;
        }
        return true;   // pre-existing cycle in the graph; treat as unsafe
    }

    // Scan all tracks and break any cycles by clearing the
    // cycle-creating edge to -1. Used after loading a project file —
    // a corrupt or maliciously crafted project shouldn't leave the
    // engine in a state where the audio thread infinite-loops a
    // graph traversal. Returns the number of edges cleared.
    int repairSidechainCycles() {
        int cleared = 0;
        const int n = static_cast<int>(m_tracks.size());
        for (int i = 0; i < n; ++i) {
            int s = m_tracks[i].sidechainSource;
            if (s < 0 || s >= n) continue;
            // Probe by temporarily clearing the edge and re-checking
            // whether reinstating it would close a cycle in the rest
            // of the graph.
            m_tracks[i].sidechainSource = -1;
            if (wouldCreateSidechainCycle(i, s)) {
                ++cleared;
            } else {
                m_tracks[i].sidechainSource = s;
            }
        }
        return cleared;
    }

    void deleteTrack(int index) {
        if (index < 0 || index >= static_cast<int>(m_tracks.size())) return;
        if (m_tracks.size() <= 1) return; // keep at least 1 track
        for (auto& slot : m_clipSlots[index]) {
            // Retire the deleted track's clips + automation boxes —
            // the engine may hold pointers into them.
            graveyardSlotClips(slot);
            retireSlotAutomation(slot);
        }
        m_tracks.erase(m_tracks.begin() + index);
        m_clipSlots.erase(m_clipSlots.begin() + index);
        // Fix sidechain/resample references
        for (auto& t : m_tracks) {
            if (t.sidechainSource == index) t.sidechainSource = -1;
            else if (t.sidechainSource > index) t.sidechainSource--;
            if (t.resampleSource == index) t.resampleSource = -1;
            else if (t.resampleSource > index) t.resampleSource--;
        }
    }

    void insertTrack(int index, const Track& track, std::vector<ClipSlot> slots) {
        if (index < 0 || index > static_cast<int>(m_tracks.size())) return;
        m_tracks.insert(m_tracks.begin() + index, track);
        m_clipSlots.insert(m_clipSlots.begin() + index, std::move(slots));
    }

    // ─── Arrangement view ──────────────────────────────────────────────
    ViewMode viewMode() const { return m_viewMode; }
    void setViewMode(ViewMode m) { m_viewMode = m; }

    double arrangementLength() const { return m_arrangementLength; }

    // Last beat covered by any arrangement clip (no end padding). Video
    // export uses this instead of arrangementLength() so it doesn't
    // render minutes of empty tail after the last clip.
    double arrangementContentEnd() const {
        double end = 0.0;
        for (const auto& tr : m_tracks)
            for (const auto& c : tr.arrangementClips)
                end = std::max(end, c.endBeat());
        return end;
    }
    void setArrangementLength(double beats) { m_arrangementLength = beats; }

    // Recompute arrangement length from all track clips
    void updateArrangementLength() {
        double maxEnd = 16.0; // minimum 4 bars
        for (auto& t : m_tracks)
            for (auto& c : t.arrangementClips)
                maxEnd = std::max(maxEnd, c.endBeat());
        // Add 16 beats (4 bars) of padding beyond last clip
        m_arrangementLength = maxEnd + 16.0;
    }

private:
    void renumberScenes() {
        for (size_t i = 0; i < m_scenes.size(); ++i)
            m_scenes[i].name = std::to_string(i + 1);
    }

    // Monotonic time source used by the clip graveyard. Lives in
    // Project so the graveyard mechanism is self-contained — no
    // need to thread `now` through every setClip / moveSlot call.
    static uint64_t nowMs() {
        using namespace std::chrono;
        return static_cast<uint64_t>(
            duration_cast<milliseconds>(
                steady_clock::now().time_since_epoch()).count());
    }

    struct GraveyardEntry {
        uint64_t                            timeMs = 0;
        std::unique_ptr<audio::Clip>        audioClip;
        std::unique_ptr<midi::MidiClip>     midiClip;
        std::unique_ptr<visual::VisualClip> visualClip;
        std::unique_ptr<automation::ClipAutomation> automation;
    };

    std::vector<Track> m_tracks;
    // Monotonic uid counter for stable track identity (live-coding §5.3).
    uint64_t m_nextTrackUid = 1;
    // Live-code script definitions (§6.1); populated at save, consumed at load.
    std::vector<LiveCodeScriptDef> m_liveCodeScripts;
    std::vector<Scene> m_scenes;
    // m_clipSlots[trackIndex][sceneIndex]
    std::vector<std::vector<ClipSlot>> m_clipSlots;
    ViewMode m_viewMode = ViewMode::Session;
    double m_arrangementLength = 64.0; // default 16 bars
    // Default record-start quantize applied to new tracks (see
    // defaultRecordQuantize()). Loaded projects overwrite per-track
    // values from JSON; this is only the fallback for legacy files.
    audio::QuantizeMode m_defaultRecordQuantize = audio::QuantizeMode::NextBar;
    // Global automation-record arm (see globalAutoRecord()).
    bool m_globalAutoRecord = false;

    // Recently-evicted clips kept alive briefly so the audio thread
    // doesn't UAF its cached state.clip pointer. Drained by
    // purgeClipGraveyard() called once per UI frame from App.
    std::vector<GraveyardEntry> m_clipGraveyard;
};

} // namespace yawn
