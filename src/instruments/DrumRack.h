#pragma once

#include "instruments/Instrument.h"
#include "instruments/Envelope.h"
#include "instruments/SampleData.h"
#include "effects/EffectChain.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace yawn {
namespace instruments {

// Drum Rack — pad-based percussion instrument (like Ableton Drum Rack).
// 128 pads (one per MIDI note 0-127), each with a sample, volume, pan, pitch.
// Monophonic per pad (retrigger on repeated hits), all pads play simultaneously.
class DrumRack : public Instrument {
public:
    static constexpr int kNumPads = 128;

    struct Pad {
        // Sample buffer, swapped atomically (see Sampler::loadSample).
        // `sample` is the UI-side owner, accessed via the C++17
        // std::atomic_load/store free functions so the audio thread
        // can safely pin a ref in `playData` at trigger time. The pin
        // (not a retire grace) keeps the buffer alive for the whole
        // render — drum tails (10 s decay) outlive any grace period.
        std::shared_ptr<const SampleData> sample;
        // Audio thread only: the buffer the current render is reading.
        // Set at note-on, cleared when the pad stops. A UI-side
        // loadPad/clearPad mid-render does NOT disturb it — the pad
        // finishes on the old buffer, next trigger uses the new one.
        std::shared_ptr<const SampleData> playData;

        float volume          = 1.0f;
        float pan             = 0.0f;
        float pitchAdjust     = 0.0f; // semitones

        // Choke group. 0 = no group (pad never chokes anything). 1..4
        // = membership in that mute group — triggering ANY pad in
        // group N stops every other pad already playing in group N.
        // Classic use: closed + open hi-hats sharing a group so
        // closing the hat cuts off the open. 4 groups is enough for
        // the kits this rack is sized for.
        uint8_t chokeGroup    = 0;

        // Per-pad amplitude envelope. AR (attack-release) shape —
        // we run the underlying ADSR with sustain=0 so decay rolls
        // straight to silence, no hold stage. Defaults: 0.001s
        // attack (instant — preserves the sample's natural
        // transient), 10s decay (long enough that most one-shot
        // samples just play through naturally — user shortens to
        // gate / shape the tail).
        float    attackS = 0.001f;
        float    decayS  = 10.0f;
        Envelope env;

        // Playback region within the loaded sample. Both stored
        // normalised (0..1 fraction of sampleFrames). Defaults
        // = full sample. Trim either end to gate to a transient,
        // skip a noisy tail, or chop a long sample to taste
        // without re-recording. start >= end disables playback
        // (the render loop checks endFrame > startFrame).
        float    startNorm = 0.0f;
        float    endNorm   = 1.0f;

        // Per-pad resonant stereo SVF (LP=0, HP=1, BP=2). Default
        // LP @ 20 kHz / reso 0 is bypassed for zero CPU overhead.
        float    filterCutoff = 20000.0f;
        float    filterReso   = 0.0f;
        uint8_t  filterType   = 0;      // 0=LP, 1=HP, 2=BP
        float    velSens      = 1.0f;   // 0=fixed velocity, 1=full dynamics
        float    svfLowL = 0.0f, svfBandL = 0.0f;
        float    svfLowR = 0.0f, svfBandR = 0.0f;

        // Anti-click choke fade state
        bool     choking   = false;
        float    chokeGain = 1.0f;

        // Per-pad audio effect chain. Lazy-allocated — nullptr
        // until the user adds the first effect to this pad, so
        // unused pads cost zero memory + zero CPU. When present,
        // the chain processes the pad's PRE-MIX signal: pad
        // volume × velocity × pan × env × sample → fx → sum into
        // master. Pre-fx pan/velocity feels natural for compressors
        // and saturation; m_volume (rack master) is applied AFTER
        // the chain on accumulation.
        //
        // Lifetime: the chain stays alive even when the pad is not
        // playing — that's the whole point of "let fx tail keep
        // ringing" after a choke or natural end. process() always
        // runs the chain when it exists, with zero input when the
        // pad isn't currently rendering audio.
        //
        // UI owns the shared_ptr (created/cleared via atomic_store so
        // the audio thread can pin a per-block ref with atomic_load —
        // the chain can't die mid-block even if clearPadFx lands
        // between callbacks).
        std::shared_ptr<effects::EffectChain> fx;

        // Playback state
        bool   playing   = false;
        double playPos   = 0.0;
        // Signed: positive = forward, negative = reverse. Set at
        // note-on from pitch + (endNorm < startNorm) → reverse.
        double playSpeed = 1.0;
        // End-of-region in sample frames, computed at note-on.
        // The render loop bails when playPos crosses this in the
        // playback direction (pos >= endFrameI for forward,
        // pos <= endFrameI for reverse).
        int    endFrameI = 0;
        float  velocity  = 1.0f;
        std::string sampleName;
    };

    void init(double sampleRate, int maxBlockSize) override;
    void reset() override;
    void process(float* buffer, int numFrames, int numChannels,
                 const midi::MidiBuffer& midi) override;

    // Forward the retire list to any already-allocated pad chains
    // (later allocations pick it up in padFxChain()).
    void setRetireList(util::RtRetireList* rl) override {
        Instrument::setRetireList(rl);
        for (auto& p : m_pads)
            if (p.fx) p.fx->setRetireList(rl);
    }

    // Load a sample into a pad. Note = MIDI note number (0-127).
    // UI thread only — safe against the running audio thread: the new
    // buffer is atomically published, the old one retired; a pad
    // currently playing finishes on its pinned copy.
    void loadPad(int note, const float* data, int numFrames, int numChannels) {
        if (note < 0 || note >= kNumPads || !data || numFrames <= 0) return;
        auto sd = std::make_shared<SampleData>();
        sd->samples.assign(data, data + numFrames * numChannels);
        sd->frames = numFrames;
        sd->channels = numChannels;
        auto old = std::atomic_exchange_explicit(
            &m_pads[note].sample, std::shared_ptr<const SampleData>(std::move(sd)),
            std::memory_order_acq_rel);
        if (old) retireObject(std::move(old));
    }

    void clearPad(int note) {
        if (note < 0 || note >= kNumPads) return;
        auto old = std::atomic_exchange_explicit(
            &m_pads[note].sample, std::shared_ptr<const SampleData>{},
            std::memory_order_acq_rel);
        if (old) retireObject(std::move(old));
    }

    void setPadVolume(int note, float v)     { if (note >= 0 && note < kNumPads) m_pads[note].volume = std::clamp(v, 0.0f, 2.0f); }
    void setPadPan(int note, float p)        { if (note >= 0 && note < kNumPads) m_pads[note].pan = std::clamp(p, -1.0f, 1.0f); }
    void setPadPitch(int note, float semi)   { if (note >= 0 && note < kNumPads) m_pads[note].pitchAdjust = std::clamp(semi, -24.0f, 24.0f); }
    void setPadChokeGroup(int note, int g)   { if (note >= 0 && note < kNumPads) m_pads[note].chokeGroup = static_cast<uint8_t>(std::clamp(g, 0, 4)); }
    int  padChokeGroup(int note) const       { return (note >= 0 && note < kNumPads) ? m_pads[note].chokeGroup : 0; }
    void setPadAttack(int note, float s)     { if (note >= 0 && note < kNumPads) m_pads[note].attackS = std::clamp(s, 0.001f, 2.0f); }
    void setPadDecay(int note, float s)      { if (note >= 0 && note < kNumPads) m_pads[note].decayS  = std::clamp(s, 0.001f, 10.0f); }
    float padAttack(int note) const          { return (note >= 0 && note < kNumPads) ? m_pads[note].attackS : 0.001f; }
    float padDecay(int note) const           { return (note >= 0 && note < kNumPads) ? m_pads[note].decayS  : 10.0f; }
    void setPadStart(int note, float n)      { if (note >= 0 && note < kNumPads) m_pads[note].startNorm = std::clamp(n, 0.0f, 1.0f); }
    void setPadEnd(int note, float n)        { if (note >= 0 && note < kNumPads) m_pads[note].endNorm   = std::clamp(n, 0.0f, 1.0f); }
    float padStart(int note) const           { return (note >= 0 && note < kNumPads) ? m_pads[note].startNorm : 0.0f; }
    float padEnd(int note) const             { return (note >= 0 && note < kNumPads) ? m_pads[note].endNorm   : 1.0f; }
    void setPadFilterCutoff(int note, float hz) { if (note >= 0 && note < kNumPads) m_pads[note].filterCutoff = std::clamp(hz, 20.0f, 20000.0f); }
    void setPadFilterReso(int note, float r)    { if (note >= 0 && note < kNumPads) m_pads[note].filterReso   = std::clamp(r, 0.0f, 1.0f); }
    void setPadFilterType(int note, int t)      { if (note >= 0 && note < kNumPads) m_pads[note].filterType   = static_cast<uint8_t>(std::clamp(t, 0, 2)); }
    void setPadVelSens(int note, float s)       { if (note >= 0 && note < kNumPads) m_pads[note].velSens      = std::clamp(s, 0.0f, 1.0f); }
    float padFilterCutoff(int note) const       { return (note >= 0 && note < kNumPads) ? m_pads[note].filterCutoff : 20000.0f; }
    float padFilterReso(int note) const         { return (note >= 0 && note < kNumPads) ? m_pads[note].filterReso   : 0.0f; }
    int   padFilterType(int note) const         { return (note >= 0 && note < kNumPads) ? m_pads[note].filterType   : 0; }
    float padVelSens(int note) const            { return (note >= 0 && note < kNumPads) ? m_pads[note].velSens      : 1.0f; }

    // Per-pad effect chain access. Lazy-allocates on first call so
    // the user can directly start adding effects to the returned
    // chain. Returns nullptr only for an out-of-range note.
    // UI thread only.
    effects::EffectChain* padFxChain(int note) {
        if (note < 0 || note >= kNumPads) return nullptr;
        auto& p = m_pads[note];
        if (!p.fx) {
            auto chain = std::make_shared<effects::EffectChain>();
            chain->setRetireList(m_retireList);
            if (m_sampleRate > 0)
                chain->init(m_sampleRate, m_maxBlockSize);
            std::atomic_store_explicit(&p.fx, std::move(chain),
                                       std::memory_order_release);
        }
        return p.fx.get();
    }
    // Const view — returns nullptr if no chain has been allocated
    // (no effects added yet). Project / preset save uses this so
    // unused pads don't pollute JSON. UI thread only.
    const effects::EffectChain* padFxChainOrNull(int note) const {
        if (note < 0 || note >= kNumPads) return nullptr;
        return m_pads[note].fx.get();
    }
    void clearPadFx(int note) {
        if (note < 0 || note >= kNumPads) return;
        auto old = std::atomic_exchange_explicit(
            &m_pads[note].fx, std::shared_ptr<effects::EffectChain>{},
            std::memory_order_acq_rel);
        if (old) retireObject(std::move(old));
    }

    Pad&       pad(int note)       { return m_pads[note & 0x7F]; }
    const Pad& pad(int note) const { return m_pads[note & 0x7F]; }

    // Selected pad for UI editing
    void setPadName(int note, std::string n) { if (note >= 0 && note < kNumPads) m_pads[note].sampleName = std::move(n); }
    const std::string& padName(int note) const {
        static const std::string kEmpty;
        return (note >= 0 && note < kNumPads) ? m_pads[note].sampleName : kEmpty;
    }

    int  selectedPad() const { return m_selectedPad; }
    void setSelectedPad(int note) { m_selectedPad = std::clamp(note, 0, kNumPads - 1); }

    bool isPadPlaying(int note) const {
        return (note >= 0 && note < kNumPads) ? m_pads[note].playing : false;
    }

    bool hasSample(int note) const {
        return (note >= 0 && note < kNumPads)
                 ? (m_pads[note].sample && m_pads[note].sample->frames > 0) : false;
    }

    // Sample data accessors for waveform display (UI thread)
    const float* padSampleData(int note) const {
        if (note < 0 || note >= kNumPads) return nullptr;
        const auto& s = m_pads[note].sample;
        return (s && s->frames > 0) ? s->samples.data() : nullptr;
    }
    int padSampleFrames(int note) const {
        return (note >= 0 && note < kNumPads && m_pads[note].sample)
                 ? m_pads[note].sample->frames : 0;
    }
    int padSampleChannels(int note) const {
        return (note >= 0 && note < kNumPads && m_pads[note].sample)
                 ? m_pads[note].sample->channels : 1;
    }

    const char* name() const override { return "Drum Rack"; }
    const char* id()   const override { return "drumrack"; }

    // Parameter indices
    static constexpr int kVolume          = 0;
    static constexpr int kPadVolume       = 1;
    static constexpr int kPadPan          = 2;
    static constexpr int kPadPitch        = 3;
    static constexpr int kPadChoke        = 4;
    static constexpr int kPadAttack       = 5;
    static constexpr int kPadDecay        = 6;
    static constexpr int kPadStart        = 7;
    static constexpr int kPadEnd          = 8;
    static constexpr int kPadFilterCutoff = 9;
    static constexpr int kPadFilterReso   = 10;
    static constexpr int kPadFilterType   = 11;
    static constexpr int kPadVelSens      = 12;
    static constexpr int kParamCount      = 13;

    int parameterCount() const override { return kParamCount; }

    const InstrumentParameterInfo& parameterInfo(int idx) const override {
        static constexpr const char* kChokeLabels[] = {"None", "1", "2", "3", "4"};
        static constexpr const char* kFilterLabels[] = {"LP", "HP", "BP"};
        static const InstrumentParameterInfo infos[] = {
            {"Volume",     0,   1,   0.8f, "",   false, false, WidgetHint::DentedKnob},
            {"Pad Volume", 0,   2,   1.0f, "",   false, false, WidgetHint::DentedKnob},
            {"Pad Pan",   -1,   1,   0.0f, "",   false, false, WidgetHint::DentedKnob},
            {"Pad Pitch", -24,  24,  0.0f, "st", false, false, WidgetHint::DentedKnob},
            {"Choke",      0,   4,   0.0f, "",   false, false,
                WidgetHint::StepSelector, kChokeLabels, 5},
            {"Attack",     0.001f, 2.0f,  0.001f, "s", false, false, WidgetHint::Knob},
            {"Decay",      0.001f, 10.0f, 10.0f,  "s", false, false, WidgetHint::Knob},
            {"Start",      0,   1,   0.0f, "",   false, false, WidgetHint::DentedKnob},
            {"End",        0,   1,   1.0f, "",   false, false, WidgetHint::DentedKnob},
            {"Cutoff",     20,  20000, 20000.0f, "Hz", false, false, WidgetHint::Knob},
            {"Reso",       0,   1,   0.0f, "",   false, false, WidgetHint::Knob},
            {"Flt Type",   0,   2,   0.0f, "",   false, false,
                WidgetHint::StepSelector, kFilterLabels, 3},
            {"Vel Sens",   0,   1,   1.0f, "",   false, false, WidgetHint::DentedKnob},
        };
        return infos[std::clamp(idx, 0, kParamCount - 1)];
    }

    float getParameter(int idx) const override {
        switch (idx) {
        case kVolume:          return m_volume;
        case kPadVolume:       return m_pads[m_selectedPad].volume;
        case kPadPan:          return m_pads[m_selectedPad].pan;
        case kPadPitch:        return m_pads[m_selectedPad].pitchAdjust;
        case kPadChoke:        return static_cast<float>(m_pads[m_selectedPad].chokeGroup);
        case kPadAttack:       return m_pads[m_selectedPad].attackS;
        case kPadDecay:        return m_pads[m_selectedPad].decayS;
        case kPadStart:        return m_pads[m_selectedPad].startNorm;
        case kPadEnd:          return m_pads[m_selectedPad].endNorm;
        case kPadFilterCutoff: return m_pads[m_selectedPad].filterCutoff;
        case kPadFilterReso:   return m_pads[m_selectedPad].filterReso;
        case kPadFilterType:   return static_cast<float>(m_pads[m_selectedPad].filterType);
        case kPadVelSens:      return m_pads[m_selectedPad].velSens;
        default:               return 0.0f;
        }
    }

    void setParameter(int idx, float v) override {
        switch (idx) {
        case kVolume:          m_volume = std::clamp(v, 0.0f, 1.0f); break;
        case kPadVolume:       m_pads[m_selectedPad].volume = std::clamp(v, 0.0f, 2.0f); break;
        case kPadPan:          m_pads[m_selectedPad].pan = std::clamp(v, -1.0f, 1.0f); break;
        case kPadPitch:        m_pads[m_selectedPad].pitchAdjust = std::clamp(v, -24.0f, 24.0f); break;
        case kPadChoke:        m_pads[m_selectedPad].chokeGroup =
                                  static_cast<uint8_t>(std::clamp(static_cast<int>(v + 0.5f), 0, 4));
                               break;
        case kPadAttack:       m_pads[m_selectedPad].attackS = std::clamp(v, 0.001f, 2.0f); break;
        case kPadDecay:        m_pads[m_selectedPad].decayS  = std::clamp(v, 0.001f, 10.0f); break;
        case kPadStart:        m_pads[m_selectedPad].startNorm = std::clamp(v, 0.0f, 1.0f); break;
        case kPadEnd:          m_pads[m_selectedPad].endNorm   = std::clamp(v, 0.0f, 1.0f); break;
        case kPadFilterCutoff: m_pads[m_selectedPad].filterCutoff = std::clamp(v, 20.0f, 20000.0f); break;
        case kPadFilterReso:   m_pads[m_selectedPad].filterReso   = std::clamp(v, 0.0f, 1.0f); break;
        case kPadFilterType:   m_pads[m_selectedPad].filterType   =
                                  static_cast<uint8_t>(std::clamp(static_cast<int>(v + 0.5f), 0, 2));
                               break;
        case kPadVelSens:      m_pads[m_selectedPad].velSens = std::clamp(v, 0.0f, 1.0f); break;
        }
    }

    // Kit preset save/load. Hooks into the standard
    // saveDevicePreset / loadDevicePreset path: the manager
    // creates an asset directory for this preset and we drop
    // every loaded pad's WAV in there + a JSON sidecar with the
    // per-pad params (vol/pan/pitch/choke/AR/region). Loading
    // wipes existing pads first so partial overlap doesn't leak
    // half-old / half-new state.
    nlohmann::json saveExtraState(
            const std::filesystem::path& assetDir) const override;
    void loadExtraState(const nlohmann::json& state,
                        const std::filesystem::path& assetDir) override;

private:
    Pad   m_pads[kNumPads];
    float m_volume = 0.8f;
    int   m_selectedPad = 36; // Default to C2 (standard GM kick drum)

    // Scratch interleaved-stereo buffer for per-pad fx routing.
    // Each pad with state (playing OR has fx with possibly-still-
    // ringing tail) renders here, then the chain processes it,
    // then we accumulate into the rack's output. Sized in init()
    // for maxBlockSize × 2 channels — capped at the engine's max
    // block size, never reallocated mid-process.
    std::vector<float> m_scratch;
};

} // namespace instruments
} // namespace yawn
