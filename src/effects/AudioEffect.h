#pragma once

#include "core/ParameterInfo.h"
#include "util/RtRetireList.h"
#include <nlohmann/json.hpp>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace yawn {
namespace effects {

using ParameterInfo = ::yawn::ParameterInfo;

class AudioEffect {
public:
    virtual ~AudioEffect() = default;

    // Lifecycle — init() preallocates all memory, reset() clears state
    virtual void init(double sampleRate, int maxBlockSize) = 0;
    virtual void reset() = 0;

    // Process interleaved stereo buffer in-place
    virtual void process(float* buffer, int numFrames, int numChannels) = 0;

    // Parameter access
    virtual int parameterCount() const = 0;
    virtual const ParameterInfo& parameterInfo(int index) const = 0;
    virtual float getParameter(int index) const = 0;
    virtual void setParameter(int index, float value) = 0;

    // Changes when the parameter *schema* changes (e.g. a Type selector
    // switches labels/ranges/widget kinds). The detail panel polls this
    // and rebuilds the device's controls without rebuilding the whole
    // chain. Static-schema devices leave the default 0.
    virtual uint32_t parameterLayoutRevision() const { return 0; }

    // Identity
    virtual const char* name() const = 0;
    virtual const char* id() const = 0;

    // Bypass
    bool bypassed() const { return m_bypassed; }
    void setBypassed(bool b) { m_bypassed = b; }

    // Name of the preset currently loaded onto this device (empty = none).
    // Display-only metadata, set by the preset load/save helpers and
    // persisted with the project so the device strip can show it.
    const std::string& currentPresetName() const { return m_currentPresetName; }
    void setCurrentPresetName(const std::string& n) { m_currentPresetName = n; }

    // Wet/dry mix (0.0 = fully dry, 1.0 = fully wet)
    float mix() const { return m_mix; }
    void setMix(float m) { m_mix = (m < 0.0f) ? 0.0f : (m > 1.0f) ? 1.0f : m; }

    // Visualization support (override in visualizer effects)
    virtual bool isVisualizer() const { return false; }
    virtual const char* visualizerType() const { return ""; }
    virtual const float* displayData() const { return nullptr; }
    virtual int displaySize() const { return 0; }
    virtual bool hasNewData() const { return false; }
    virtual void clearNewData() {}

    // ── Latency ────────────────────────────────────────────────────
    // Number of samples this effect delays the dry signal by.
    // Default 0 — the vast majority of YAWN's effects are
    // sample-accurate-causal: filters, EQs, distortions, modulation
    // delays (their wet output may be delayed but the dry passes
    // through), reverbs (algorithmic + uniformly-partitioned conv —
    // see Convolution.h's "Latency: zero" note), tape, amp, etc.
    //
    // Effects that DO delay the signal — currently NoiseGate
    // (lookahead) and Limiter (lookahead) — override to return their
    // current lookahead in samples. Bypassed effects always count as
    // zero (the audio passes through untouched, so no delay).
    //
    // Reported by EffectChain::latencySamples() and surfaced
    // per-track / per-bus / master via Mixer's accessors. Phase 2
    // (Latency P2 on the roadmap) uses these values to insert
    // delay lines on faster signal paths so all routes line up at
    // the master out — this phase is just the reporting plumbing.
    virtual int latencySamples() const { return 0; }

    // ── Host tempo ─────────────────────────────────────────────────
    // Pushed by the engine once per block (before process) on every
    // chain: bpm = current tempo, beatPosition = transport position in
    // quarter-note beats, playing = transport running. Tempo-synced
    // effects (Beat Repeat, Delay sync, …) override this; the default
    // ignores it. Always called, even when stopped (playing=false).
    virtual void setTempo(double bpm, double beatPosition, bool playing) {
        (void)bpm; (void)beatPosition; (void)playing;
    }

    // ── Sidechain input ────────────────────────────────────────────
    // Mirrors Instrument's sidechain plumbing — set by AudioEngine
    // each buffer cycle to point at the source track's interleaved
    // stereo buffer (or nullptr when the effect has no sidechain
    // routed). Effects that don't read it just ignore the pointer.
    // supportsSidechain() advertises the capability so the routing
    // UI can hide / disable the picker for effects that don't use
    // it (the same convention Instrument uses).
    void setSidechainInput(const float* buffer) { m_sidechainBuffer = buffer; }
    const float* sidechainInput() const { return m_sidechainBuffer; }
    virtual bool supportsSidechain() const { return false; }

    // ── Modulation-source output ───────────────────────────────────
    // Effects that produce a control-rate output for routing to
    // other devices' parameters (Envelope Follower, future LFO-as-
    // audio-effect, etc.) override hasModulationOutput() and
    // modulationValue(). The audio engine polls modulationValue()
    // once per block and feeds it into the modulation matrix the
    // same way LFO MidiEffect output is consumed today. Default:
    // no modulation output (LFO-style MIDI effects still own that
    // role for synths; this is the audio-side counterpart).
    virtual bool  hasModulationOutput() const { return false; }
    virtual float modulationValue() const { return 0.0f; }

    // ── Preset extra state ─────────────────────────────────────────
    // Mirrors Instrument's hooks for effects that hold state outside
    // the parameter list (e.g. NeuralAmp's loaded model file path,
    // ConvolutionReverb's loaded IR). Default: no extra state — pure
    // parametric effects (Distortion, EQ, Reverb, …) ignore the
    // hooks. Implementations may write supporting binary files
    // (typically WAVs or model files) into `assetDir` and store
    // paths-relative-to-assetDir inside the returned JSON.
    virtual nlohmann::json saveExtraState(
            const std::filesystem::path& assetDir) const {
        (void)assetDir;
        return {};
    }
    virtual void loadExtraState(const nlohmann::json& state,
                                 const std::filesystem::path& assetDir) {
        (void)state; (void)assetDir;
    }

    // Retire list for cross-thread buffer swaps (see util/RtRetireList.h).
    // Injected by EffectChain::insert. Effects that swap large internal
    // buffers live park the old one here so the audio thread's in-flight
    // block can finish on it.
    virtual void setRetireList(util::RtRetireList* rl) { m_retireList = rl; }

protected:
    // Park a swapped-out object for deferred destruction. Immediate
    // when no retire list is set (unit tests, single-threaded use).
    template <typename T>
    void retireObject(std::unique_ptr<T> obj) {
        if (m_retireList) m_retireList->retire(std::move(obj));
    }
    template <typename T>
    void retireObject(std::shared_ptr<T> obj) {
        if (m_retireList) m_retireList->retire(std::move(obj));
    }

    double m_sampleRate = kDefaultSampleRate;
    int    m_maxBlockSize = 4096;
    bool   m_bypassed = false;
    float  m_mix = 1.0f;
    const float* m_sidechainBuffer = nullptr;
    std::string m_currentPresetName;
    util::RtRetireList* m_retireList = nullptr;
};

} // namespace effects
} // namespace yawn
