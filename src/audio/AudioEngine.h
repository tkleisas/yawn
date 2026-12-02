#pragma once

#include "core/Constants.h"
#include "audio/Transport.h"
#include "audio/ClipEngine.h"
#include "audio/MidiClipEngine.h"
#include "audio/ArrangementPlayback.h"
#include "audio/Mixer.h"
#include "audio/Metronome.h"
#include "link/LinkManager.h"
#include "instruments/Instrument.h"
#include "midi/MidiEffectChain.h"
#include "midi/MidiTypes.h"
#include "midi/MidiClip.h"
#include "midi/MidiEngine.h"
#include "automation/AutomationEngine.h"
#include "util/MessageQueue.h"
#include "util/RtRetireList.h"
#include <portaudio.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include <chrono>

namespace yawn {
namespace audio {

// Unified per-track transport state. The single source of truth for
// "what is this track doing right now" — replaces having UI ad-hoc
// poll a half-dozen separate flags (m_audioRecordStates[t].recording,
// m_trackRecordStates[t].recording, ClipEngine::trackState(t).active,
// MidiClipEngine likewise) and getting them out of sync.
//
// Stuck-state guarantee: every transition between these values fires
// a ClipStateUpdate (see AudioEngine::emitClipStateUpdates) — even
// the Recording → Idle case on a track with no playing clip, which
// previously emitted nothing and left the UI cell red.
enum class TrackTransportState : uint8_t {
    Idle      = 0,   // not playing, not recording
    Playing   = 1,   // a clip (audio or MIDI) is rendering on this track
    Recording = 2,   // capturing input into a target slot
};

struct AudioDevice {
    int id = -1;
    std::string name;
    // Host API the device belongs to ("ASIO", "Windows WASAPI",
    // "ALSA", …). On Windows the same physical interface appears once
    // per host API with near-identical names — the UI appends this so
    // the user can deliberately pick the ASIO entry for low latency.
    std::string hostApi;
    int maxInputChannels = 0;
    int maxOutputChannels = 0;
    double defaultSampleRate = kDefaultSampleRate;
    // True for synthetic WASAPI loopback capture devices (Windows-only).
    // PortAudio's WASAPI host enumerates one loopback entry per render
    // endpoint with maxInputChannels > 0; UI uses this flag to label
    // them distinctly ("(loopback)") so the user knows they're picking
    // system-playback capture rather than a microphone input.
    bool isLoopback = false;
};

struct AudioEngineConfig {
    double sampleRate = kDefaultSampleRate;
    int framesPerBuffer = 256;
    int outputChannels = 2;
    int inputChannels = 2;
    int inputDevice = -1;
    int outputDevice = -1;
};

// ⚠️  SIZE / STACK-ALLOCATION WARNING ⚠️
// AudioEngine is a VERY large object — it holds dozens of per-track
// arrays sized to kMaxTracks (instruments, mixer state, record states,
// MIDI/automation buffers, …). Its sizeof is on the order of hundreds
// of KB and climbs as features are added.
//
// PREFER HEAP ALLOCATION: in the app it lives behind std::unique_ptr;
// do the same anywhere else (`auto engine = std::make_unique<AudioEngine>();`).
// Unit tests historically declare `AudioEngine engine;` on the stack —
// that already sits close to the 1 MB default Windows stack limit, so:
//
//   *** Never add a large INLINE per-track member to AudioEngine (or to
//       any struct it embeds by value, e.g. TrackRecordState /
//       AudioRecordState). Heap-back it instead (std::vector /
//       unique_ptr), like AudioRecordState::buffer and
//       TrackRecordState::liveNotes already do. ***
//
// A single inline LiveMidiNote[1024] per track (~768 KB across
// kMaxTracks) once overflowed the stack and SEGFAULT'd the whole test
// suite (v0.65.0/v0.66.0 red CI, fixed in v0.66.1). If you grow this
// object, prefer heap-backed storage and consider moving the stack
// `AudioEngine engine;` test fixtures to make_unique as well.
class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    bool init(const AudioEngineConfig& config = {});
    bool start();
    void stop();
    void shutdown();

    // Hot-unplug / device-lost handler: closes the PA stream so the
    // next init() can open fresh with a new device config, without
    // leaving the old (dead) stream leaking a thread. Leaves PA itself
    // initialized so re-init is cheap. Safe to call from the UI thread.
    void handleDeviceLost();

    // Suspend / resume — cheaper than stop/shutdown because the
    // PortAudio stream stays open. Used by the "Audio Engine" toggle in
    // the transport bar and by device-removal auto-suspend: the callback
    // keeps getting called (so PA doesn't error out) but returns
    // silence and skips all processing. isRunning() is declared below.
    void suspend() { m_running.store(false, std::memory_order_release); }
    void resume()  { m_running.store(true,  std::memory_order_release); }

    // Status flags collected by the PA callback — xruns, output
    // underflow, priming. UI polls this to surface device trouble.
    uint32_t consumeCallbackStatusFlags() {
        return m_callbackStatusFlags.exchange(0, std::memory_order_relaxed);
    }

    static std::vector<AudioDevice> enumerateDevices();
    static int defaultOutputDevice();
    static int defaultInputDevice();

    void sendCommand(const AudioCommand& cmd);
    bool pollEvent(AudioEvent& event);

    // Structural-edit handshake (UI thread only). Blocks until every
    // command enqueued so far has been CONSUMED by the audio thread's
    // processCommands() — i.e. the engine has applied them and dropped
    // any cached pointers the commands clear — or until `timeout`
    // elapses. Used before structural scene edits that reallocate the
    // clip-slot vectors, so the engine can no longer dereference the
    // old slots' clip/automation pointers when they move.
    //
    // Guarantees, by case:
    //  - Stream stopped: no audio thread exists → returns immediately.
    //  - Suspended: callbacks skip processCommands, so the queue can't
    //    drain; the pending commands are consumed by the first callback
    //    after resume BEFORE any rendering. Waits out any in-flight
    //    pre-suspend callback, then returns.
    //  - Running: spins until the queue drain that consumed the last
    //    enqueued command completes (typically one callback period,
    //    ~10 ms).
    // On timeout it logs a warning and returns anyway — the project
    // clip graveyard's TTL remains as the memory-safety backstop.
    void quiesceCommands(std::chrono::milliseconds timeout);

    // CPU load as reported by PortAudio (0.0 – 1.0)
    double cpuLoad() const { return m_stream ? Pa_GetStreamCpuLoad(m_stream) : 0.0; }

    // True when the open stream uses different physical devices for input
    // and output — independent clocks that drift, so live-monitoring
    // latency can grow over time. The UI surfaces this as a warning.
    bool inputOutputDevicesDiffer() const { return m_inOutDevicesDiffer; }

    // Measured input→output latency (ms) from the PA callback's time
    // info — the actual ADC→DAC delay for the live-monitoring path. With
    // input and output on independent device clocks this drifts upward
    // over time; watching it in the log confirms clock-domain drift.
    double measuredRoundTripMs() const {
        return m_measuredRoundTripSec.load(std::memory_order_relaxed) * 1000.0;
    }

    // Call once per main-loop frame. Self-throttled: writes a periodic
    // "AudioLatency" log line (cpu load, measured round-trip / output
    // latency, xrun flags) every ~2 s so latency drift is visible in the
    // log file. Cheap and a no-op between intervals.
    void pollLatencyLog();

    // Audio-callback heartbeat — incremented once per callback (and
    // once per suspended callback), relaxed. The UI reads it to drive
    // the retire list's grace period (see util/RtRetireList.h).
    uint64_t rtSeq() const { return m_rtSeq.load(std::memory_order_acquire); }

    // Retire list holding objects the UI swapped out from under the
    // audio thread (instruments, effects, sample buffers). UI thread
    // only. Exposed so device-delete code paths can park removed
    // effects instead of destroying them synchronously.
    util::RtRetireList& retireList() { return m_retireList; }

    // Call once per UI frame (next to Project::purgeClipGraveyard):
    // frees retired objects whose grace period elapsed. When the
    // stream is stopped there is no audio thread, so everything
    // retires immediately.
    void pollRetirements();

    // True when the PA stream is live. False after handleDeviceLost()
    // or shutdown() — callers should treat this as "needs re-init".
    bool hasStream() const { return m_stream != nullptr; }

    Transport& transport() { return m_transport; }
    const Transport& transport() const { return m_transport; }
    ClipEngine& clipEngine() { return m_clipEngine; }
    MidiClipEngine& midiClipEngine() { return m_midiClipEngine; }
    // Re-arm the engines' quantize-boundary detection (e.g. when the
    // transport starts fresh at beat 0 — stale bookkeeping from the
    // previous playback would hold a quantized launch one bar).
    void resetClipQuantizeChecks() {
        m_clipEngine.resetQuantizeCheck();
        m_midiClipEngine.resetQuantizeCheck();
    }
    ArrangementPlayback& arrangementPlayback() { return m_arrPlayback; }
    Mixer& mixer() { return m_mixer; }
    const Mixer& mixer() const { return m_mixer; }
    Metronome& metronome() { return m_metronome; }
    LinkManager& linkManager() { return m_linkManager; }
    midi::MidiEffectChain& midiEffectChain(int track) {
        // Bounds-clamped: a malformed project file used to index this
        // array with an unclamped file-supplied track number → OOB.
        // Loads are clamped to kMaxTracks now; this is defense-in-depth.
        return m_midiEffectChains[
            std::clamp(track, 0, kMaxMidiTracks - 1)];
    }
    automation::AutomationEngine& automationEngine() { return m_automationEngine; }
    std::vector<automation::AutomationLane>& trackAutoLanes(int track) {
        return m_trackAutoLanes[std::clamp(track, 0, kMaxTracks - 1)];
    }
    const std::vector<automation::AutomationLane>& trackAutoLanes(int track) const {
        return m_trackAutoLanes[std::clamp(track, 0, kMaxTracks - 1)];
    }

    // Instrument management. UI thread only. The swap is safe against
    // the running audio thread: the new instrument is fully built and
    // init'd, then published to the atomic slot the audio thread reads;
    // the old one goes to the retire list and is destroyed only after
    // the audio heartbeat has passed it (see util/RtRetireList.h).
    void setInstrument(int track, std::unique_ptr<instruments::Instrument> inst) {
        if (track < 0 || track >= kMaxTracks) return;
        if (inst) {
            inst->setRetireList(&m_retireList);
            inst->init(m_config.sampleRate, m_config.framesPerBuffer);
        }
        // Publish before retiring: the audio thread always sees either
        // the old or the new valid pointer, never a dangling one.
        m_instrumentsPub[track].store(inst.get(), std::memory_order_release);
        m_retireList.retire(std::move(m_instruments[track]));
        m_instruments[track] = std::move(inst);
    }
    instruments::Instrument* instrument(int track) {
        return (track >= 0 && track < kMaxTracks) ? m_instruments[track].get() : nullptr;
    }

    // Remove a track slot, shifting all higher tracks down by one.
    // Must be called with transport stopped and no clips playing.
    void removeTrackSlot(int index, int numActive) {
        int last = numActive - 1;
        if (index < 0 || index > last || last >= kMaxTracks) return;

        // Sub-engines
        m_clipEngine.removeTrackSlot(index, last);
        m_midiClipEngine.removeTrackSlot(index, last);
        m_arrPlayback.removeTrackSlot(index, last);
        m_mixer.removeTrackSlot(index, last);
        m_automationEngine.removeTrackSlot(index, last);

        // AudioEngine's own per-track arrays
        for (int i = index; i < last; ++i) {
            m_instruments[i]      = std::move(m_instruments[i + 1]);
            m_midiEffectChains[i] = std::move(m_midiEffectChains[i + 1]);
            m_trackAutoLanes[i]   = std::move(m_trackAutoLanes[i + 1]);
            m_trackArmed[i]       = m_trackArmed[i + 1];
            m_trackMonitorMode[i] = m_trackMonitorMode[i + 1];
            m_trackType[i]        = m_trackType[i + 1];
            m_trackRecordQuantize[i] = m_trackRecordQuantize[i + 1];
            m_trackAudioInputCh[i]= m_trackAudioInputCh[i + 1];
            m_trackMono[i]        = m_trackMono[i + 1];
            m_trackMidiOutPort[i] = m_trackMidiOutPort[i + 1];
            m_trackMidiOutCh[i]   = m_trackMidiOutCh[i + 1];
            m_trackSidechainSource[i] = m_trackSidechainSource[i + 1];
            m_trackResampleSource[i]  = m_trackResampleSource[i + 1];
            // TrackRecordState holds a std::atomic (liveNoteCount) so
            // it can't be move-assigned wholesale — transfer members
            // manually. Safe: this runs with transport stopped and
            // nothing recording, so the live-note array is inert.
            {
                auto& dst = m_trackRecordStates[i];
                auto& src = m_trackRecordStates[i + 1];
                dst.recording           = src.recording;
                dst.pendingStart        = src.pendingStart;
                dst.usedCountIn         = src.usedCountIn;
                dst.startAfterCountIn   = src.startAfterCountIn;
                dst.targetScene         = src.targetScene;
                dst.overdub             = src.overdub;
                dst.recordStartBeat     = src.recordStartBeat;
                dst.startTargetBeat     = src.startTargetBeat;
                dst.pendingStopQuantize = src.pendingStopQuantize;
                dst.targetLengthBars    = src.targetLengthBars;
                dst.pendingNotes        = std::move(src.pendingNotes);
                dst.recordedNotes       = std::move(src.recordedNotes);
                dst.recordedCCs         = std::move(src.recordedCCs);
                dst.liveNotes           = std::move(src.liveNotes);
                dst.liveNoteCount.store(
                    src.liveNoteCount.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
            m_audioRecordStates[i]= std::move(m_audioRecordStates[i + 1]);
            // RecordedMidiData/RecordedAudioData contain atomics — transfer manually
            m_recordedMidi[i].notes       = std::move(m_recordedMidi[i + 1].notes);
            m_recordedMidi[i].ccs         = std::move(m_recordedMidi[i + 1].ccs);
            m_recordedMidi[i].trackIndex  = m_recordedMidi[i + 1].trackIndex;
            m_recordedMidi[i].sceneIndex  = m_recordedMidi[i + 1].sceneIndex;
            m_recordedMidi[i].overdub     = m_recordedMidi[i + 1].overdub;
            m_recordedMidi[i].lengthBeats = m_recordedMidi[i + 1].lengthBeats;
            m_recordedMidi[i].ready.store(m_recordedMidi[i + 1].ready.load());
            m_recordedAudio[i].buffer     = std::move(m_recordedAudio[i + 1].buffer);
            m_recordedAudio[i].channels   = m_recordedAudio[i + 1].channels;
            m_recordedAudio[i].frameCount = m_recordedAudio[i + 1].frameCount;
            m_recordedAudio[i].strideFrames = m_recordedAudio[i + 1].strideFrames;
            m_recordedAudio[i].trackIndex = m_recordedAudio[i + 1].trackIndex;
            m_recordedAudio[i].sceneIndex = m_recordedAudio[i + 1].sceneIndex;
            m_recordedAudio[i].overdub    = m_recordedAudio[i + 1].overdub;
            m_recordedAudio[i].ready.store(m_recordedAudio[i + 1].ready.load());
        }
        // Repoint the audio-thread view at the shifted owners. No
        // object is created or destroyed by the shuffle itself, so a
        // plain pointer resync keeps both arrays consistent.
        for (int i = index; i < last; ++i)
            m_instrumentsPub[i].store(m_instruments[i].get(),
                                      std::memory_order_release);
        // Clear the freed last slot
        m_retireList.retire(std::move(m_instruments[last]));
        m_instrumentsPub[last].store(nullptr, std::memory_order_release);
        m_midiEffectChains[last].clear();
        m_trackAutoLanes[last].clear();
        m_trackArmed[last] = false;
        m_trackMonitorMode[last] = 0;
        m_trackType[last] = 0;
        m_trackRecordQuantize[last] = QuantizeMode::None;
        m_trackAudioInputCh[last] = 0;
        m_trackMono[last] = false;
        m_trackMidiOutPort[last] = 0;
        m_trackMidiOutCh[last] = 0;
        m_trackSidechainSource[last] = -1;
        m_trackResampleSource[last] = -1;

        // Fix sidechain/resample references to removed or shifted tracks
        for (int i = 0; i <= last; ++i) {
            if (m_trackSidechainSource[i] == index) m_trackSidechainSource[i] = -1;
            else if (m_trackSidechainSource[i] > index) m_trackSidechainSource[i]--;
            if (m_trackResampleSource[i] == index) m_trackResampleSource[i] = -1;
            else if (m_trackResampleSource[i] > index) m_trackResampleSource[i]--;
        }
        m_trackRecordStates[last].reset();
        m_audioRecordStates[last].reset();
        m_recordedMidi[last].notes.clear();
        m_recordedMidi[last].ccs.clear();
        m_recordedMidi[last].trackIndex = -1;
        m_recordedMidi[last].sceneIndex = -1;
        m_recordedMidi[last].autoStopped = false;
        m_recordedMidi[last].ready.store(false);
        m_recordedAudio[last].buffer.clear();
        m_recordedAudio[last].frameCount = 0;
        m_recordedAudio[last].strideFrames = 0;
        m_recordedAudio[last].trackIndex = -1;
        m_recordedAudio[last].sceneIndex = -1;
        m_recordedAudio[last].autoStopped = false;
        m_recordedAudio[last].ready.store(false);

        // Vectors (heap): erase and push default to keep size = kMaxTracks
        if (index < static_cast<int>(m_trackMidiBuffers.size())) {
            m_trackMidiBuffers.erase(m_trackMidiBuffers.begin() + index);
            m_trackMidiBuffers.emplace_back();
        }
        if (index < static_cast<int>(m_liveInputMidi.size())) {
            m_liveInputMidi.erase(m_liveInputMidi.begin() + index);
            m_liveInputMidi.emplace_back();
        }
        // m_trackBufferPtrs are scratch buffers — no shift needed
    }

    double sampleRate() const { return m_config.sampleRate; }
    const AudioEngineConfig& config() const { return m_config; }
    bool isRunning() const { return m_running.load(std::memory_order_acquire); }

    // ─── Input level metering ───────────────────────────────────────
    // Per-channel peak |sample| seen by the audio callback since the
    // last consumeInputPeak(ch) call. Designed for UI meter polling at
    // ~60 Hz: the audio thread CAS-updates with each block's peak, the
    // UI thread atomically swaps to zero so each polling interval
    // observes the maximum since the previous poll. Safe and lock-free.
    //
    // Returns 0 for out-of-range channels (so callers don't have to
    // check inputChannels themselves).
    static constexpr int kMaxInputPeakChannels = 8;
    float consumeInputPeak(int ch) {
        if (ch < 0 || ch >= kMaxInputPeakChannels) return 0.0f;
        return m_inputPeak[ch].exchange(0.0f, std::memory_order_acq_rel);
    }

    // Render a single buffer offline (for export). Must be called with stream stopped.
    void renderBuffer(float* output, unsigned long numFrames) {
        processAudio(nullptr, output, numFrames);
    }

    // Test helper: drive processAudio with a caller-supplied input
    // buffer. Used by unit tests to exercise input-side code paths
    // (e.g. private capture) without spinning up PortAudio. Output
    // is written to a temp buffer that the caller doesn't see.
    void pumpInputForTest(const float* input, unsigned long numFrames) {
        initHeadlessForTest();
        std::vector<float> scratch(numFrames * m_config.outputChannels, 0.0f);
        processAudio(input, scratch.data(), numFrames);
    }

    // Test helper: the non-PortAudio half of init(). processAudio
    // dereferences the per-track buffers and sub-engine pointers that
    // init() sets up; tests that can't open a real stream (headless
    // CI) still need those in place. Idempotent. Keep in sync with
    // init()'s buffer/sub-engine setup if that changes.
    void initHeadlessForTest() {
        if (!m_trackMidiBuffers.empty()) return;   // already done
        m_transport.setSampleRate(m_config.sampleRate);
        m_transport.reset();
        m_clipEngine.setTransport(&m_transport);
        m_clipEngine.setSampleRate(m_config.sampleRate);
        m_midiClipEngine.setTransport(&m_transport);
        m_midiClipEngine.setSampleRate(m_config.sampleRate);
        m_arrPlayback.setTransport(&m_transport);
        m_arrPlayback.setSampleRate(m_config.sampleRate);
        m_metronome.init(m_config.sampleRate, m_config.framesPerBuffer);
        m_trackMidiBuffers.resize(kMaxTracks);
        m_liveInputMidi.resize(kMaxTracks);
        for (int t = 0; t < kMaxMidiTracks; ++t)
            m_midiEffectChains[t].init(m_config.sampleRate);
        const int bufferStride = kMaxFramesPerBuffer * m_config.outputChannels;
        m_trackBufferHeap.resize(kMaxTracks * bufferStride, 0.0f);
        for (int t = 0; t < kMaxTracks; ++t) {
            m_trackBufferPtrs[t] = m_trackBufferHeap.data() + t * bufferStride;
            m_trackSidechainSource[t] = -1;
            m_trackResampleSource[t] = -1;
        }
        m_inputBufferHeap.resize(m_config.inputChannels * kMaxFramesPerBuffer, 0.0f);
        m_inputAsSidechainBuf.resize(m_config.outputChannels * kMaxFramesPerBuffer, 0.0f);
    }

    // Test helper: pretend an input device is present so the
    // record-capture gate (input && m_hasInputDevice) opens under
    // pumpInputForTest. Pair with pumpInputForTest to test the
    // record/finalize path without PortAudio.
    void setHasInputDeviceForTest(bool v) { m_hasInputDevice = v; }

    // Test helpers: command-counter snapshots, for verifying the
    // quiesceCommands() handshake without a live stream (pump
    // processAudio via pumpInputForTest, then assert the counters).
    uint64_t cmdsProducedForTest() const {
        return m_cmdsProduced.load(std::memory_order_acquire);
    }
    uint64_t cmdsConsumedForTest() const {
        return m_cmdsConsumed.load(std::memory_order_acquire);
    }
    // Scheduled-note queue introspection (paired with pumpInputForTest).
    int scheduledPendingForTest() const { return m_schedCount; }
    int schedOverflowForTest()   const { return m_schedOverflowCount.load(std::memory_order_acquire); }
    int schedLateDroppedForTest() const { return m_schedLateDropped.load(std::memory_order_acquire); }
    int schedFlushedForTest()    const { return m_schedFlushedTotal.load(std::memory_order_acquire); }

    // ─── Private audio capture (auto-sampler, sample tools) ──────────
    //
    // A side channel for capturing input frames into a caller-owned
    // buffer WITHOUT going through the per-track recording path
    // (which is tied to clip slots + track arming). The audio thread
    // copies input frames into the request's interleaved buffer until
    // `frames` is reached, then signals `done`.
    //
    // Lock-free single-slot model: only one capture can be in flight
    // at a time. The UI thread keeps the request alive until done==true
    // (or abortPrivateCapture is called); the audio thread reads
    // `framesWritten` / writes the buffer + atomics; no mutex.
    //
    // Typical use:
    //   auto req = std::make_unique<PrivateCaptureRequest>();
    //   req->inputChannel = 0;
    //   req->channels     = 2;
    //   req->frames       = sampleRate * 3;     // 3 seconds
    //   req->buffer.resize(req->frames * req->channels);
    //   if (engine.startPrivateCapture(req.get())) {
    //       while (!req->done.load()) std::this_thread::sleep_for(...);
    //       // req->buffer is now populated; ownership returns to caller
    //   }
    struct PrivateCaptureRequest {
        int inputChannel = 0;       // 0-based hardware input channel
        int channels     = 1;        // 1 (mono) or 2 (stereo); >2 caps to inputChannels
        int64_t frames   = 0;        // total frames to capture
        std::vector<float> buffer;   // interleaved [f0c0,f0c1,...,f1c0,f1c1,...]
        std::atomic<int64_t> framesWritten{0};
        std::atomic<bool>    done{false};
        std::atomic<bool>    aborted{false};
    };
    // Submit a capture request. Returns false if a capture is already
    // in flight. The caller MUST keep the request alive until done or
    // aborted.
    bool startPrivateCapture(PrivateCaptureRequest* req);

    // Abort the currently active capture. No-op if none. Sets
    // aborted=true and done=true on the request, then releases the
    // capture slot. Safe to call from any thread.
    void abortPrivateCapture();

    // True if a capture is currently in flight.
    bool isPrivateCaptureActive() const {
        return m_privateCapture.load(std::memory_order_acquire) != nullptr;
    }

    // MidiEngine integration — called from App after init
    void setMidiEngine(midi::MidiEngine* me) { m_midiEngine = me; }

    // ── Recording pool management (UI thread) ───────────────────────
    // Pre-allocate the per-track recording buffers on the UI thread so
    // the audio-thread record-start handler never has to (a ~115 MB
    // resize + first-take MIDI vector growth at record start was a
    // guaranteed multi-ms glitch). Idempotent and cheap after the first
    // call for a given sample rate; call when arming a track for
    // recording and before triggering a record start.
    void prepareRecording(int track);

    // Return the finalized audio-take buffer to the recording pool
    // after the UI has consumed it. Only valid after
    // AudioRecordCompleteEvent; a no-op if a new recording already
    // started on the track. Keeps the ~115 MB pool round-tripping
    // between takes with zero audio-thread allocation.
    void releaseRecordedAudioBuffer(int track);

    // Thread-safe transfer of recorded MIDI data to UI (per-track)
    struct RecordedMidiData {
        std::vector<midi::MidiNote> notes;
        std::vector<midi::MidiCCEvent> ccs;
        int trackIndex = -1;
        int sceneIndex = -1;
        bool overdub = true;
        double lengthBeats = 4.0;
        bool autoStopped = false;   // true when fixed-duration auto-stop triggered
        std::atomic<bool> ready{false};
    };
    RecordedMidiData& recordedMidiData(int track) { return m_recordedMidi[track]; }

    // Thread-safe transfer of recorded audio data to UI (per-track)
    struct RecordedAudioData {
        std::vector<float> buffer;  // non-interleaved: [ch0_frames...][ch1_frames...]
        int channels = 2;
        int64_t frameCount = 0;
        // Stride of each channel block inside `buffer`. 0 = tightly
        // packed (stride == frameCount). >0 when the take was handed
        // over zero-copy from the recording pool (stride == pool's
        // maxFrames) — consumers must index ch * strideFrames.
        int64_t strideFrames = 0;
        int trackIndex = -1;
        int sceneIndex = -1;
        bool overdub = false;
        bool autoStopped = false;   // true when fixed-duration auto-stop triggered
        std::atomic<bool> ready{false};
    };
    RecordedAudioData& recordedAudioData(int track) { return m_recordedAudio[track]; }

    // ── Live recording snapshot (UI thread, polling) ──
    // Read-only view of the in-progress audio record buffer for the
    // session-grid live waveform. Returned pointer is the same
    // deinterleaved layout as the finalized buffer:
    //     ch0_frames... | ch1_frames... | ...  (each block of length maxFrames)
    // `frames` is the number of frames so far written; the UI should
    // only render the first `frames` of each channel. `data` and
    // `maxFrames` stay stable for the duration of `active==true` —
    // the audio thread allocates the buffer BEFORE setting recording
    // true and never deallocates it (clear/shrink_to_fit on the audio
    // thread is gone). When `active==false`, treat the snapshot as
    // empty regardless of the other fields.
    struct LiveAudioRecording {
        bool         active         = false;
        const float* data           = nullptr;
        int64_t      frames         = 0;
        int64_t      maxFrames      = 0;
        int          channels       = 0;
        int          sceneIndex     = -1;
        double       currentBeatRel = 0.0;  // recorded length in beats
    };
    LiveAudioRecording liveAudioRecording(int track) const {
        if (track < 0 || track >= kMaxTracks) return {};
        const auto& ars = m_audioRecordStates[track];
        // Racy reads of the bool/int fields are fine — torn reads
        // produce stale-by-one-block values, not crashes. The buffer
        // pointer stays valid as long as `active` is true.
        if (!ars.recording) return {};
        // Beats captured so far (0 while the take is pending on the
        // count-in / record grid) — drives the live recorded-bar readout.
        double rel = ars.pendingStart
                   ? 0.0
                   : std::max(0.0, m_transport.positionInBeats() -
                                   ars.recordStartBeat);
        return {true, ars.buffer.data(), ars.recordedFrames,
                ars.maxFrames, ars.channels, ars.targetScene, rel};
    }

    // Snapshot of an in-progress MIDI recording, for live note
    // visualisation on the session clip slot. Same lock-free safety
    // model as LiveAudioRecording: the backing note array lives inside
    // the per-track record state (a member array with a stable
    // address) and the audio thread only ever appends — it sets
    // recording=true before writing any note and never shrinks the
    // array. The UI reads noteCount with acquire then iterates
    // [0, noteCount); torn reads of a note's fields are cosmetic
    // (stale by one block), never a crash. endBeat < 0 means the note
    // is still held — draw it extended to currentBeatRel.
    struct LiveMidiNote {
        float   startBeat = 0.0f;   // beats from the recording start
        float   endBeat   = -1.0f;  // beats from start; < 0 = still held
        uint8_t pitch     = 0;      // MIDI note number
    };
    struct LiveMidiRecording {
        bool                active         = false;
        int                 sceneIndex     = -1;
        const LiveMidiNote* notes          = nullptr;
        int                 noteCount      = 0;
        double              currentBeatRel = 0.0;  // playhead, beats from start
        double              lengthBeats    = 0.0;  // x-axis length (>0 while active)
        bool                pendingStart   = false; // count-in / record grid wait
    };
    LiveMidiRecording liveMidiRecording(int track) const;

    // Unified per-track transport state. Polling-side accessor —
    // useful as a fallback when the UI's event-driven mirror has
    // missed a message (e.g. event queue was full, or the UI panel
    // was destroyed and recreated mid-recording). Steady-state UI
    // should still consume the per-frame ClipStateUpdate stream.
    //
    // Recording wins over Playing when both flags happen to be set
    // (shouldn't ever happen on the same track — the engine
    // explicitly stops the playing clip when recording starts —
    // but the precedence is documented here so if it does happen
    // the UI shows the more important state).
    TrackTransportState trackTransportState(int track) const {
        if (track < 0 || track >= kMaxTracks) return TrackTransportState::Idle;
        if (m_trackRecordStates[track].recording ||
            m_audioRecordStates[track].recording)
            return TrackTransportState::Recording;
        if (m_clipEngine.trackState(track).active ||
            m_midiClipEngine.trackState(track).active)
            return TrackTransportState::Playing;
        return TrackTransportState::Idle;
    }

private:
    static int paCallback(
        const void* inputBuffer,
        void* outputBuffer,
        unsigned long framesPerBuffer,
        const PaStreamCallbackTimeInfo* timeInfo,
        PaStreamCallbackFlags statusFlags,
        void* userData
    );

    void processAudio(const float* input, float* output, unsigned long numFrames);
    void processCommands();
    // Live-code scheduled-note queue (docs/live-coding.md §3.2): parked
    // future-dated SendMidiToTrackMsgs; drained per block into
    // m_liveInputMidi with sub-block frame offsets.
    void enqueueScheduledNote(const SendMidiToTrackMsg& msg, double atBeat);
    void drainScheduledNotes(int nf);
    int  flushScheduledNotes();          // returns count flushed
    void emitPositionUpdate();
    void emitClipStates();
    void emitMeterUpdates();
    void maybeStopTransportRecording();
    void checkPendingRecordStops(int bufferSize);
    // Resolve count-in / record-quantize waits before the capture stage.
    // A pending take only starts on the exact grid beat it was armed
    // for; keeping this out of checkPendingRecordStops() means fixed-
    // length auto-stop never counts the pre-roll.
    void resolvePendingRecordStarts(int bufferSize);
    void startMidiRecord(int trackIndex, int sceneIndex, bool overdub,
                         int recordLengthBars, QuantizeMode quantize);
    void startAudioRecord(int trackIndex, int sceneIndex, bool overdub,
                          int recordLengthBars, QuantizeMode quantize);
    void finalizeMidiRecord(int trackIndex);
    void finalizeAudioRecord(int trackIndex);

    struct TestTone {
        bool enabled = false;
        float frequency = 440.0f;
        double phase = 0.0;
    };

    AudioEngineConfig m_config;

    // Cross-thread object retirement (see util/RtRetireList.h).
    // m_rtSeq is the audio-thread heartbeat; m_retireList is UI-thread
    // only and purged from pollRetirements() once per frame. Declared
    // before the subsystems so its address is stable for their
    // constructors (Mixer, MIDI chains, instruments).
    std::atomic<uint64_t> m_rtSeq{0};
    util::RtRetireList m_retireList;

    Transport m_transport;
    int64_t m_pluginContinuousSamples = 0; // audio-thread clock, also advances while stopped
    ClipEngine m_clipEngine;
    MidiClipEngine m_midiClipEngine;
    ArrangementPlayback m_arrPlayback;
    Mixer m_mixer;
    Metronome m_metronome;
    LinkManager m_linkManager;
    automation::AutomationEngine m_automationEngine;
    // Per-track automation lanes for recording (written by automation engine)
    std::vector<automation::AutomationLane> m_trackAutoLanes[kMaxTracks];
    midi::MidiEffectChain m_midiEffectChains[kMaxMidiTracks];
    std::unique_ptr<instruments::Instrument> m_instruments[kMaxTracks];
    // Audio-thread view of m_instruments. Written (release) only by
    // setInstrument/removeTrackSlot on the UI thread; read (acquire)
    // once per track per block in processAudio. Retired owners keep
    // the pointee alive until the grace period elapses.
    std::atomic<instruments::Instrument*> m_instrumentsPub[kMaxTracks]{};
    // Heap-allocated to avoid stack overflow (~1MB for 64 MidiBuffers)
    std::vector<midi::MidiBuffer> m_trackMidiBuffers;
    // Captures virtual keyboard / UI MIDI input for recording
    std::vector<midi::MidiBuffer> m_liveInputMidi;

    // ── Scheduled-note pending queue (audio thread only) ──
    // Future-dated SendMidiToTrackMsgs (live-code at_beat scheduling).
    // Bounded ring; entries are parked until the block whose beat window
    // contains their atBeat, then inserted into m_liveInputMidi with the
    // matching frameOffset. Heap-backed single allocation (AudioEngine
    // stack-size warning applies to inline members).
    struct ScheduledNote {
        double atBeat = 0.0;
        SendMidiToTrackMsg msg;
    };
    static constexpr int kMaxScheduledNotes = 1024;
    std::unique_ptr<std::array<ScheduledNote, kMaxScheduledNotes>> m_schedNotes;
    int                m_schedHead = 0;   // first live entry
    int                m_schedCount = 0;  // live entries
    int                m_blockFrames = 0; // block size seen by processCommands
    std::atomic<bool>  m_schedLateDrop{false};   // SetSchedLatePolicyMsg
    std::atomic<int>   m_schedOverflowCount{0};  // enqueues dropped (full)
    std::atomic<int>   m_schedLateDropped{0};    // late-dropped (drop policy)
    std::atomic<int>   m_schedFlushedTotal{0};   // flushes (seek/wrap/flush cmd)

    CommandQueue m_commandQueue;
    EventQueue m_eventQueue;

    // Command-consumption bookkeeping for quiesceCommands(). Produced:
    // incremented (release) by sendCommand() after a successful push.
    // Consumed: stored (release) at the end of each processCommands()
    // drain with the produced-count observed at the START of that
    // drain. A consumed value >= a produced value observed after a
    // batch of sends therefore proves that batch was popped by that
    // drain (the produced RMWs form a release sequence; see
    // quiesceCommands). Relaxed atomics elsewhere — only the relative
    // counts matter here, data visibility rides on the queue's own
    // release/acquire pairing.
    std::atomic<uint64_t> m_cmdsProduced{0};
    std::atomic<uint64_t> m_cmdsConsumed{0};

    PaStream* m_stream = nullptr;
    std::atomic<bool> m_running{false};
    std::atomic<uint32_t> m_callbackStatusFlags{0};
    bool m_paInitialized = false;

    // Live-monitoring latency measured in the PA callback from its
    // PaStreamCallbackTimeInfo: round-trip = outputBufferDacTime −
    // inputBufferAdcTime, output = outputBufferDacTime − currentTime.
    // Relaxed atomics (single writer = audio thread, single reader =
    // pollLatencyLog on the main thread). m_lastLatencyLog throttles
    // the periodic log line.
    std::atomic<double> m_measuredRoundTripSec{0.0};
    std::atomic<double> m_measuredOutputLatencySec{0.0};
    std::chrono::steady_clock::time_point m_lastLatencyLog{};
    // Set on stream open: input and output are different physical devices
    // (independent clocks → latency drift). Surfaced via the getter above.
    bool m_inOutDevicesDiffer = false;
    // Cumulative under/overrun count since start — incremented in the
    // callback, logged by pollLatencyLog. A rising count alongside
    // rising round-trip latency is the signature of clock-domain drift.
    std::atomic<uint64_t> m_xrunCount{0};

    // Per-channel input peak (read-and-reset by UI). Sized to
    // kMaxInputPeakChannels rather than m_config.inputChannels so the
    // array is fixed-size across config changes — extra channels just
    // stay at zero. See consumeInputPeak() above for the design note.
    std::atomic<float> m_inputPeak[kMaxInputPeakChannels]{};

    // Single-slot active private capture. UI thread CASes this in via
    // startPrivateCapture; audio thread reads + writes the request's
    // buffer + atomics; whoever fills/aborts the request stores
    // nullptr back. Caller owns the request's lifetime.
    std::atomic<PrivateCaptureRequest*> m_privateCapture{nullptr};

    TestTone m_testTone;
    int m_posUpdateCounter = 0;
    bool m_trackArmed[kMaxTracks] = {};
    // Side-channel mirror of ClipSlot::autoRecordDisabled for the
    // CURRENTLY-PLAYING clip on each track. Set by LaunchClipMsg /
    // LaunchMidiClipMsg / SetClipAutoRecordDisabledMsg; read in the
    // AutomationEngine context build to populate
    // ClipInfo::autoRecordDisabled. Cheaper than threading the flag
    // through ClipEngine internals — the AutomationEngine already
    // has a per-track view of "what's playing", so a parallel
    // per-track bool fits the same model.
    bool m_clipAutoRecordDisabled[kMaxTracks] = {};
    uint8_t m_trackMonitorMode[kMaxTracks] = {}; // 0=Auto, 1=In, 2=Off
    uint8_t m_trackType[kMaxTracks] = {};         // 0=Audio, 1=Midi
    // Mirrors Track::recordQuantize for the bare TransportRecordMsg
    // path (MIDI mapping / Lua set_recording), which starts armed
    // tracks without an explicit Start*RecordMsg. UI paths pass the
    // mode in the start message itself.
    QuantizeMode m_trackRecordQuantize[kMaxTracks] = {};
    int m_trackAudioInputCh[kMaxTracks] = {};     // 0=none, 1=In1, 2=In2, 3=In1+2...
    bool m_trackMono[kMaxTracks] = {};
    int m_trackMidiOutPort[kMaxTracks] = {};       // -1=none
    int m_trackMidiOutCh[kMaxTracks] = {};         // -1=all, 0-15
    int m_trackSidechainSource[kMaxTracks] = {};   // -1=none, 0..kMaxTracks-1 = source track
    int m_trackResampleSource[kMaxTracks] = {};    // -1=none, 0..kMaxTracks-1 = source track
    midi::MidiEngine* m_midiEngine = nullptr;

    // MIDI recording state per track
    struct TrackRecordState {
        bool recording = false;
        bool pendingStart = false;  // waiting for count-in or quantize grid
        bool usedCountIn = false;   // true if count-in was applied
        bool startAfterCountIn = false; // resolve at first non-count-in block
        int targetScene = -1;
        bool overdub = true;
        double recordStartBeat = 0.0;
        double startTargetBeat = 0.0;    // grid beat a pending take waits for
        QuantizeMode pendingStopQuantize = QuantizeMode::None;
        int targetLengthBars = 0;  // 0 = unlimited

        struct PendingNote {
            uint8_t pitch = 0;
            uint8_t channel = 0;
            uint16_t velocity = 0;
            double startBeat = 0.0;
            int liveIndex = -1;   // slot in liveNotes for held-note extend
        };
        std::vector<PendingNote> pendingNotes;
        std::vector<midi::MidiNote> recordedNotes;
        std::vector<midi::MidiCCEvent> recordedCCs;

        // Live UI visualisation snapshot. Heap-backed (NOT an inline
        // array) — an inline LiveMidiNote[1024] per track would add
        // ~768 KB to AudioEngine across kMaxTracks and overflow the
        // stack wherever an engine is stack-allocated (e.g. unit
        // tests). Sized once to kMaxLiveNotes at record-start, then the
        // audio thread only writes by index — capacity never changes
        // during recording, so .data() stays stable for the UI reader
        // (same contract the old fixed array gave). Overflow past
        // kMaxLiveNotes simply stops feeding the live view; the real
        // take in recordedNotes is unaffected.
        static constexpr int kMaxLiveNotes = 1024;
        std::vector<LiveMidiNote> liveNotes;
        std::atomic<int> liveNoteCount{0};

        void reset() {
            recording = false;
            pendingStart = false;
            usedCountIn = false;
            startAfterCountIn = false;
            targetScene = -1;
            overdub = true;
            recordStartBeat = 0.0;
            startTargetBeat = 0.0;
            pendingStopQuantize = QuantizeMode::None;
            targetLengthBars = 0;
            pendingNotes.clear();
            recordedNotes.clear();
            recordedCCs.clear();
            liveNoteCount.store(0, std::memory_order_release);
        }
    };

    TrackRecordState m_trackRecordStates[kMaxTracks];
    RecordedMidiData m_recordedMidi[kMaxTracks];
    RecordedAudioData m_recordedAudio[kMaxTracks];

    // Audio recording state per track
    struct AudioRecordState {
        bool recording = false;
        bool pendingStart = false;  // waiting for count-in or quantize grid
        bool usedCountIn = false;   // true if count-in was applied
        bool startAfterCountIn = false; // resolve at first non-count-in block
        int targetScene = -1;
        int64_t recordedFrames = 0;
        int64_t maxFrames = 0;
        std::vector<float> buffer;
        int channels = 2;
        bool overdub = false;
        QuantizeMode pendingStopQuantize = QuantizeMode::None;
        int targetLengthBars = 0;  // 0 = unlimited
        double recordStartBeat = 0.0;
        double startTargetBeat = 0.0;

        void reset() {
            recording = false;
            pendingStart = false;
            usedCountIn = false;
            startAfterCountIn = false;
            targetScene = -1;
            recordedFrames = 0;
            overdub = false;
            pendingStopQuantize = QuantizeMode::None;
            targetLengthBars = 0;
            recordStartBeat = 0.0;
            startTargetBeat = 0.0;
        }
    };
    AudioRecordState m_audioRecordStates[kMaxTracks];

    // Tracks the previous-callback's count-in state. Used to detect
    // the count-in → play transition so we can reset the per-engine
    // quantize-check sentinel — without it, a NextBar-quantized
    // launch scheduled before count-in would wait an extra bar
    // because the boundary detection compares "current bar" to
    // "last-checked bar" (both 0 throughout count-in).
    bool m_prevWasCountingIn = false;

    // Last-emitted ClipStateUpdate per track (for audio + MIDI). The
    // emitter compares the freshly-derived state against this cache
    // and only fires a message when something changed. The crucial
    // invariant: when state goes from Recording/Playing → Idle, the
    // emitter MUST fire the all-zero update so SessionPanel's mirror
    // clears. Previous "lazy" emitter (if state.clip || audioRec)
    // skipped that final all-zero update on tracks where the clip
    // pointer was nulled at stop, leaving the cell stuck red/green.
    struct LastEmittedClipState {
        bool   audioPlaying    = false;
        int    audioPlayScene  = -1;
        bool   audioRecording  = false;
        int    audioRecScene   = -1;
        bool   midiPlaying     = false;
        int    midiPlayScene   = -1;
        bool   midiRecording   = false;
        int    midiRecScene    = -1;
    };
    LastEmittedClipState m_lastEmittedClipState[kMaxTracks];

    // Per-track input buffer (interleaved from PortAudio, deinterleaved during processing)
    std::vector<float> m_inputBufferHeap;   // inputChannels * kMaxFramesPerBuffer
    bool m_hasInputDevice = false;

    // Live audio input mapped to OUTPUT channel layout, used as a
    // sidechain source when a track has m_trackSidechainSource[t] == -2
    // (the "Live Input" sentinel). Refilled at the top of every
    // processAudio() block from the PortAudio input pointer; channel
    // mapping (mono → L=R, stereo → direct, multi → first 2) keeps the
    // buffer in the same interleaved layout instruments already expect
    // for sidechain (which is sized by output channels, not input).
    std::vector<float> m_inputAsSidechainBuf;  // outputChannels * kMaxFramesPerBuffer

    // Per-track scratch buffers for mixer routing (heap-allocated, preallocated in init)
    std::vector<float> m_trackBufferHeap;     // kMaxTracks * kMaxFramesPerBuffer * 2
    float* m_trackBufferPtrs[kMaxTracks] = {};
};

} // namespace audio
} // namespace yawn
