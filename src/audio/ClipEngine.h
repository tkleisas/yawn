#pragma once

#include "core/Constants.h"
#include "audio/Clip.h"
#include "audio/FollowAction.h"
#include "audio/Transport.h"
#include "audio/TimeStretcher.h"
#include <array>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

namespace yawn {
namespace audio {

// Quantize mode for clip launching
enum class QuantizeMode {
    None,       // Launch immediately
    NextBeat,   // Quantize to next beat
    NextBar     // Quantize to next bar
};

// A pending clip launch waiting for quantization
struct PendingLaunch {
    int trackIndex = -1;
    int sceneIndex = -1;
    const Clip* clip = nullptr;   // nullptr means stop
    QuantizeMode quantizeMode = QuantizeMode::NextBar;
    bool valid = false;
    const std::vector<automation::AutomationLane>* clipAutomation = nullptr;
    FollowAction followAction;
};

// Per-track time stretcher state (one stretcher per channel, max 2 for stereo)
struct TrackStretcher {
    static constexpr int kMaxChannels = 2;
    static constexpr int kOutBufSize = 8192;
    TimeStretcher stretchers[kMaxChannels];
    WarpMode activeMode = WarpMode::Off;
    int numChannels = 0;
    bool initialized = false;

    // Intermediate output buffer per channel (heap-allocated on init)
    std::vector<float> outBuf[kMaxChannels];
    int outBufAvail[kMaxChannels]{};
    int outBufRead[kMaxChannels]{};

    // Fractional read position for pitch-shift resampling (post-stretch)
    double resamplePos[kMaxChannels]{};

    // Allocate every per-mode buffer up-front (UI thread, engine
    // init). After this, init() is allocation-free on the audio
    // thread; it still self-heals (fallback allocation) if the engine
    // wasn't pre-inited or the sample rate changed underneath us.
    void preallocate(double sampleRate, int blockSize) {
        for (int ch = 0; ch < kMaxChannels; ++ch) {
            stretchers[ch].preallocate(sampleRate, blockSize);
            if (static_cast<int>(outBuf[ch].size()) < kOutBufSize)
                outBuf[ch].resize(kOutBufSize, 0.0f);
        }
    }

    void init(double sampleRate, int blockSize, WarpMode mode, int channels) {
        // PGHI variant maps to its own algorithm; classic PV
        // covers Tones / Texture; everything else falls back to
        // WSOLA. Existing projects with Tones / Texture stay on
        // the classic PV — PGHI is opt-in per clip.
        TimeStretcher::Algorithm algo;
        if (mode == WarpMode::Complex) {
            algo = TimeStretcher::Algorithm::Complex;
        } else if (mode == WarpMode::TonesPGHI) {
            algo = TimeStretcher::Algorithm::PhaseVocoderPGHI;
        } else if (mode == WarpMode::Tones || mode == WarpMode::Texture) {
            algo = TimeStretcher::Algorithm::PhaseVocoder;
        } else {
            algo = TimeStretcher::Algorithm::WSOLA;
        }
        numChannels = std::min(channels, kMaxChannels);
        // Cheap once preallocate() has run (engine init); allocates
        // only as a fallback.
        preallocate(sampleRate, blockSize);
        for (int ch = 0; ch < numChannels; ++ch)
            stretchers[ch].init(sampleRate, blockSize, algo);
        activeMode = mode;
        initialized = true;
        for (int ch = 0; ch < kMaxChannels; ++ch) {
            outBufAvail[ch] = 0;
            outBufRead[ch] = 0;
            resamplePos[ch] = 0.0;
        }
    }

    void reset() {
        for (int ch = 0; ch < numChannels; ++ch)
            stretchers[ch].reset();
        for (int ch = 0; ch < kMaxChannels; ++ch) {
            outBufAvail[ch] = 0;
            outBufRead[ch] = 0;
            resamplePos[ch] = 0.0;
        }
    }

    void setSpeedRatio(double ratio) {
        for (int ch = 0; ch < numChannels; ++ch)
            stretchers[ch].setSpeedRatio(ratio);
    }
};

// ClipEngine: manages playback of clips across multiple tracks.
// Runs entirely on the audio thread. The UI communicates via the
// AudioEngine's command queue.
class ClipEngine {
public:
    ClipEngine() = default;

    void setTransport(Transport* transport) { m_transport = transport; }
    void setSampleRate(double sampleRate) { m_sampleRate = sampleRate; }
    void setQuantizeMode(QuantizeMode mode) { m_quantizeMode = mode; }
    QuantizeMode quantizeMode() const { return m_quantizeMode; }

    // Pre-allocate all per-track stretchers (UI thread, engine init).
    // After this, clip launches / warp-mode changes never allocate on
    // the audio thread. Call again on sample-rate change.
    void preallocateStretchers(double sampleRate, int blockSize) {
        for (auto& ts : m_stretchers)
            ts.preallocate(sampleRate, blockSize);
    }

    // Schedule a clip to launch on a track (called from audio thread after command processing)
    void scheduleClip(int trackIndex, int sceneIndex, const Clip* clip,
                      QuantizeMode quantize = QuantizeMode::NextBar,
                      const std::vector<automation::AutomationLane>* clipAutomation = nullptr,
                      const FollowAction& followAction = FollowAction{});

    // Schedule a track to stop
    void scheduleStop(int trackIndex,
                      QuantizeMode quantize = QuantizeMode::NextBar);

    // Re-point a playing/pending clip at its slot's current automation
    // box (audio thread, via UpdateClipAutomationMsg). The UI swapped
    // the box; the retired old one lives in the project graveyard
    // until its TTL elapses, so re-pointing here never dangles.
    void updateClipAutomation(
        int trackIndex, int sceneIndex,
        const std::vector<automation::AutomationLane>* lanes) {
        if (trackIndex < 0 || trackIndex >= kMaxTracks) return;
        if (m_tracks[trackIndex].active &&
            m_tracks[trackIndex].sceneIndex == sceneIndex)
            m_tracks[trackIndex].clipAutomation = lanes;
        if (m_pending[trackIndex].valid &&
            m_pending[trackIndex].sceneIndex == sceneIndex)
            m_pending[trackIndex].clipAutomation = lanes;
    }

    // Process one audio buffer worth of frames. Writes into output (interleaved stereo).
    void process(float* output, int numFrames, int numChannels);

    // Render a single track into its own buffer (for per-track mixer routing).
    // Buffer must be pre-zeroed. Only renders if the track is active.
    void processTrackToBuffer(int trackIndex, float* buffer, int numFrames, int numChannels);

    // Check and fire pending quantized launches. Call once per buffer before processing tracks.
    void checkAndFirePending();

    // Advance per-clip bar counters and fire follow actions. Call once per
    // buffer. process() calls this itself, but AudioEngine drives the clip
    // engine via processTrackToBuffer() (for per-track mixer routing), so it
    // must call this explicitly — otherwise audio follow actions never fire.
    void checkFollowActions();

    // Force the next checkAndFirePending call to behave as if it
    // were the first invocation — sets m_lastQuantizeCheck back to
    // -1 (the "always at boundary" sentinel). AudioEngine calls this
    // when count-in just ended, so a pending NextBar launch fires AT
    // the boundary count-in just crossed (position ~0) rather than
    // waiting one more bar (the boundary detection compares
    // lastQuantizeCheck/iInterval to currentPos/iInterval; both 0
    // during count-in → no crossing → no fire on first post-count-in
    // block → user's "scene click → other tracks come in 1 bar
    // late" report).
    void resetQuantizeCheck() { m_lastQuantizeCheck = -1; }

    // Query state
    bool isTrackPlaying(int trackIndex) const;
    const ClipPlayState& trackState(int trackIndex) const { return m_tracks[trackIndex]; }

    // Follow action callback: called when a follow action triggers
    // Parameters: trackIndex, sceneIndex, resolvedAction
    using FollowActionCallback = std::function<void(int, int, FollowActionType)>;
    void setFollowActionCallback(FollowActionCallback cb) { m_followActionCb = std::move(cb); }

    void removeTrackSlot(int index, int last) {
        for (int i = index; i < last; ++i) {
            m_tracks[i] = std::move(m_tracks[i + 1]);
            m_pending[i] = std::move(m_pending[i + 1]);
            m_stretchers[i] = std::move(m_stretchers[i + 1]);
        }
        m_tracks[last] = {};
        m_pending[last] = {};
        m_stretchers[last] = {};
    }

private:
    void checkPendingLaunches();
    void processTrack(int trackIndex, float* output, int numFrames, int numChannels);
    void processTrackStretched(int trackIndex, float* output, int numFrames, int numChannels);
    double computeLocalSpeedRatio(const Clip& clip, double samplePos, double projectBPM) const;

    Transport* m_transport = nullptr;
    double m_sampleRate = kDefaultSampleRate;
    QuantizeMode m_quantizeMode = QuantizeMode::NextBar;

    std::array<ClipPlayState, kMaxTracks> m_tracks{};
    std::array<PendingLaunch, kMaxTracks> m_pending{};
    std::array<TrackStretcher, kMaxTracks> m_stretchers{};

    int64_t m_lastQuantizeCheck = -1;
    FollowActionCallback m_followActionCb;
    std::mt19937 m_rng{std::random_device{}()};
};

} // namespace audio
} // namespace yawn
