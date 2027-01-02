#pragma once
// Vocoder.h — Vocoder instrument for YAWN
// Splits carrier (MIDI-triggered oscillator) and modulator (loaded sample or
// internal formant) into frequency bands, applies modulator envelope to carrier.

#include "instruments/Instrument.h"
#include "instruments/Envelope.h"
#include "instruments/SampleData.h"
#include "effects/FreqMap.h"
#include <atomic>
#include <memory>
#include <vector>
#include <algorithm>

namespace yawn::instruments {

class Vocoder : public Instrument {
public:
    static constexpr int kMaxVoices  = 8;
    static constexpr int kMaxBands   = 32;
    static constexpr int kParamCount = 17;

    // Cutoff stored normalized 0..1, log-mapped to 20..20000 Hz.
    static float cutoffNormToHz(float x) { return effects::logNormToHz(x, 20.0f, 20000.0f); }
    static float cutoffHzToNorm(float hz) { return effects::logHzToNorm(hz, 20.0f, 20000.0f); }
    static void  formatCutoffHz(float v, char* buf, int n) {
        effects::formatHz(cutoffNormToHz(v), buf, n);
    }

    enum Param {
        kBands = 0,       // 4–32 bands
        kCarrierType,     // 0=Saw, 1=Square, 2=Pulse, 3=Noise
        kModSource,       // 0=Sample, 1=FormantA, 2=FormantE, 3=FormantI, 4=FormantO, 5=FormantU, 6=Sidechain
        kBandwidth,       // 0.1–2.0 (Q multiplier)
        kAttack,          // 1–200 ms (envelope follower)
        kRelease,         // 1–500 ms (envelope follower)
        kFormantShift,    // -12 to +12 semitones
        kHighFreqTilt,    // -6 to +6 dB (boost/cut high bands)
        kUnvoicedSens,    // 0–1 (noise injection for sibilants)
        kDryCarrier,      // 0–1 (blend in dry carrier)
        kAmpAttack,       // 1–5000 ms
        kAmpRelease,      // 1–5000 ms
        kFilterCutoff,    // 0..1 normalized → 20..20000 Hz (log) output LP
        kVolume,          // 0–1
        kFreezeFormants,  // 0/1 toggle — sample-and-hold per-band envelopes
        kCarrierDetune,   // 0–25 cents — per-voice L/R detune for stereo width
        kCarrierFromSC,   // 0/1 toggle — use sidechain audio as carrier (talkbox)
    };

    const char* name() const override { return "Vocoder"; }
    const char* id() const override { return "vocoder"; }
    bool supportsSidechain() const override { return true; }

    void init(double sampleRate, int maxBlockSize) override;
    void reset() override;
    void process(float* buffer, int numFrames, int numChannels,
                 const midi::MidiBuffer& midi) override;

    void loadModulatorSample(const float* data, int numFrames, int numChannels) {
        // Store as mono, atomically published to the audio thread
        // (see Sampler::loadSample — the old buffer is retired, so
        // an in-flight block finishes on valid memory).
        auto sd = std::make_shared<SampleData>();
        sd->samples.resize(numFrames);
        for (int i = 0; i < numFrames; ++i) {
            float sum = 0.0f;
            for (int ch = 0; ch < numChannels; ++ch)
                sum += data[i * numChannels + ch];
            sd->samples[i] = sum / numChannels;
        }
        sd->frames = numFrames;
        sd->channels = 1;
        m_rtModSample.store(sd.get(), std::memory_order_release);
        auto old = std::move(m_uiModSample);
        m_uiModSample = std::move(sd);
        if (old) retireObject(std::move(old));
    }

    void clearModulatorSample() {
        m_rtModSample.store(nullptr, std::memory_order_release);
        auto old = std::move(m_uiModSample);
        if (old) retireObject(std::move(old));
    }

    // UI-thread accessors (read the UI-owned copy).
    bool hasModulatorSample() const { return m_uiModSample && m_uiModSample->frames > 0; }
    int modulatorFrames() const { return m_uiModSample ? m_uiModSample->frames : 0; }
    const float* modulatorData() const {
        return (m_uiModSample && !m_uiModSample->samples.empty())
                 ? m_uiModSample->samples.data() : nullptr;
    }
    float modulatorPlayhead() const {
        const int frames = modulatorFrames();
        if (frames <= 0) return 0.0f;
        return static_cast<float>(m_modPlayPos / frames);
    }
    bool isPlaying() const {
        for (auto& v : m_voices) if (v.active) return true;
        return false;
    }

    // Modulator-input level meter — returns the peak |modSig| seen by
    // process() since the last call, atomically swapped to zero so the
    // next read sees only "peak since last poll". Used by the Vocoder
    // display panel to render a live level meter regardless of which
    // modulator source is selected (sample, formant, sidechain). Cheap
    // when no audio is flowing through the vocoder.
    float consumeModulatorLevel() {
        return m_modLevelPeak.exchange(0.0f, std::memory_order_acq_rel);
    }

    // Per-band envelope peak meter. Drains the kMaxBands atomic peaks
    // into `out` (caller-owned, length kMaxBands; trailing entries
    // beyond the active band count read as 0). Each slot reflects the
    // max of envLevel_L / envLevel_R seen by process() since the last
    // poll — exactly what the spectrum-analyzer-style band display
    // wants. Same exchange-to-zero pattern as consumeModulatorLevel.
    void consumeBandLevels(float* out, int outSize) {
        const int n = std::min(outSize, kMaxBands);
        for (int i = 0; i < n; ++i)
            out[i] = m_bandPeak[i].exchange(0.0f, std::memory_order_acq_rel);
    }

    int parameterCount() const override { return kParamCount; }

    const InstrumentParameterInfo& parameterInfo(int index) const override {
        static constexpr const char* kCarrierLabels[] = {"Saw", "Sqr", "Pulse", "Noise"};
        static constexpr const char* kModSourceLabels[] = {"Sample", "A", "E", "I", "O", "U", "SC"};
        static const InstrumentParameterInfo info[kParamCount] = {
            {"Bands",         4.0f,   32.0f,  16.0f, "",    false, false, WidgetHint::StepSelector},
            {"Carrier Type",  0.0f,    3.0f,   0.0f, "",    false, false, WidgetHint::StepSelector, kCarrierLabels, 4},
            {"Mod Source",    0.0f,    6.0f,   1.0f, "",    false, false, WidgetHint::StepSelector, kModSourceLabels, 7},
            {"Bandwidth",     0.1f,    2.0f,   1.0f, "",    false, false, WidgetHint::DentedKnob},
            {"Env Attack",    1.0f,  200.0f,   5.0f, "ms",  false},
            {"Env Release",   1.0f,  500.0f,  20.0f, "ms",  false},
            {"Formant Shift",-12.0f,  12.0f,   0.0f, "st",  false, false, WidgetHint::DentedKnob},
            {"HF Tilt",      -6.0f,    6.0f,   0.0f, "dB",  false, false, WidgetHint::DentedKnob},
            {"Unvoiced",      0.0f,    1.0f,   0.3f, "",    false},
            {"Dry Carrier",   0.0f,    1.0f,   0.0f, "",    false},
            {"Amp Attack",    1.0f, 5000.0f,   5.0f, "ms",  false},
            {"Amp Release",   1.0f, 5000.0f, 200.0f, "ms",  false},
            {"Output Filter",0.0f,1.0f,1.0f,"", false, false,
                WidgetHint::Knob, nullptr, 0, &formatCutoffHz},
            {"Volume",        0.0f,    1.0f,   0.8f, "",    false, false, WidgetHint::DentedKnob},
            // Freeze: when on, the per-band envelope followers stop
            // updating and the carrier keeps imposing the last
            // spectral envelope it saw — turn the knob to 1, sing a
            // vowel, the carrier holds that vowel forever.
            {"Freeze",        0.0f,    1.0f,   0.0f, "",    false, false, WidgetHint::Toggle},
            // Detune: per-voice L/R carrier-oscillator detune in
            // cents. 0 = mono carrier (identical to pre-3.2 behaviour),
            // >0 splits the carrier oscillator into a slightly-flat
            // L and slightly-sharp R copy. Combined with the per-side
            // band envelopes from Phase 2.1, this gives the carrier
            // genuine stereo width rather than just a stereo modulator
            // image painted onto a mono carrier.
            {"Detune",        0.0f,   25.0f,   0.0f, "ct",  false, false, WidgetHint::DentedKnob},
            // Talkbox: when on, the carrier oscillator is bypassed
            // and the routed sidechain audio becomes the carrier
            // instead. The MIDI amp envelope still gates the signal
            // so playing keys controls when the vocoded result is
            // audible — this is the "talkbox" / cross-synthesis mode
            // (vocode one external sound through another's spectral
            // envelope). Modulator source still determines what
            // shapes the spectrum; routing both modulator AND carrier
            // from the same sidechain is allowed but mostly produces
            // an identity-ish passthrough.
            {"Talkbox",       0.0f,    1.0f,   0.0f, "",    false, false, WidgetHint::Toggle},
        };
        return info[std::clamp(index, 0, kParamCount - 1)];
    }

    float getParameter(int index) const override {
        if (index < 0 || index >= kParamCount) return 0.0f;
        return m_params[index];
    }

    void setParameter(int index, float value) override {
        if (index < 0 || index >= kParamCount) return;
        auto& pi = parameterInfo(index);
        m_params[index] = std::clamp(value, pi.minValue, pi.maxValue);
        if (index == kBands || index == kBandwidth || index == kFormantShift)
            m_bandsDirty.store(true, std::memory_order_release);
    }

private:
    // ── Biquad filter state ──
    struct BiquadState {
        float b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        float z1 = 0, z2 = 0;
    };

    struct BandState {
        // 4-pole (24 dB/oct) cascaded constant-0dB-peak bandpass per band
        // (two 2-pole stages in series for both modulator analysis and carrier
        // synthesis, split L/R for true stereo image preservation).
        BiquadState modBQ1_L;
        BiquadState modBQ2_L;
        BiquadState modBQ1_R;
        BiquadState modBQ2_R;
        BiquadState carrBQ1_L;
        BiquadState carrBQ2_L;
        BiquadState carrBQ1_R;
        BiquadState carrBQ2_R;
        float envLevel_L = 0.0f;
        float envLevel_R = 0.0f;
    };

    struct Voice {
        bool active = false;
        uint8_t note = 0;
        uint8_t channel = 0;
        float velocity = 0.0f;
        int64_t startOrder = 0;
        // Per-side phase accumulators. With kCarrierDetune == 0 these
        // are stepped by the same increment from the same starting
        // value, so phaseL == phaseR forever and the carrier is
        // mono. With detune > 0 the right side's increment is
        // slightly higher, so the two phases drift apart and the
        // resulting waveforms decorrelate — that's the entire effect.
        // Reset to 0 on noteOn so re-articulation starts crisp.
        double phaseL = 0.0;
        double phaseR = 0.0;
        Envelope ampEnv;
    };

    // ── Biquad filter design ──
    void designBandpass(BiquadState& bq, float freq, float q, bool resetMem) const;
    void designHighpass(BiquadState& bq, float freq, float q, bool resetMem) const;
    float biquadProcess(float in, BiquadState& bq) const;

    // ── Band initialization / coefficient update ──
    void initBands(bool resetMem = true);

    // ── Carrier oscillator ──
    // `phase` is updated by `inc` after sampling. Per-side detune is
    // baked into the caller's `inc` value so this routine stays
    // unaware of stereo bookkeeping.
    float generateCarrier(double& phase, double inc, int type);

    // ── Modulator source ──
    float getModulatorSample(int source);

    // ── Note management ──
    void noteOn(uint8_t note, uint16_t vel16, uint8_t ch);
    void noteOff(uint8_t note, uint8_t ch);

    float randFloat() {
        m_rngState ^= m_rngState << 13;
        m_rngState ^= m_rngState >> 17;
        m_rngState ^= m_rngState << 5;
        return static_cast<float>(m_rngState & 0x7FFFFF) / 8388607.0f;
    }

    void resetParams();

    // ── State ──
    float m_params[kParamCount] = {};
    Voice m_voices[kMaxVoices] = {};
    BandState m_bandState[kMaxBands] = {};

    // Modulator sample (mono), atomically swapped (see Sampler).
    // m_blockModSample caches the published pointer for one process()
    // call so getModulatorSample doesn't load the atomic per sample.
    std::shared_ptr<const SampleData> m_uiModSample;
    std::atomic<const SampleData*> m_rtModSample{nullptr};
    const SampleData* m_blockModSample = nullptr;
    double m_modPlayPos = 0.0;

    // ── Internal formant synthesizer ──
    // Glottal-pulse (band-limited sawtooth) excitation fed through
    // three parallel resonant bandpass filters tuned per-vowel to F1,
    // F2, F3. Replaces the original "noise * constant" stub so the
    // formant modulator sources actually produce vowel-shaped spectra
    // for the analysis bands to extract.
    //
    // Design notes:
    //   * Glottal pitch is fixed at ~110 Hz (typical male F0); we do
    //     NOT track MIDI note frequency here, because the modulator's
    //     job is to provide a stable formant ENVELOPE that the bands
    //     can lift onto the carrier. A pitch-tracking modulator would
    //     just multiply the carrier's harmonics by themselves.
    //   * Resonator Q is high (~12) so each formant has a distinct
    //     spectral peak. Lower Q smears the vowel; higher Q rings.
    //   * Vowel data lives in s_vowelFormants[5][3] in Vocoder.cpp.
    double m_glottalPhase = 0.0;
    BiquadState m_formantBQ[3] = {};
    int m_formantLastVowel = -1;     // re-design filters when vowel changes
    float m_formantShiftRatio = 1.0f; // re-design filters when Formant Shift changes

    uint32_t m_rngState = 12345u;
    int64_t m_voiceCounter = 0;
    // Output low-pass filter — separate state per stereo side so the
    // L/R signal paths don't bleed into each other through the shared
    // integrator memory.
    float m_outFilterIcL[2] = {};
    float m_outFilterIcR[2] = {};

    // High-pass filter (>3.8 kHz) for unvoiced/sibilant consonant noise
    // injection (stereo-independent) + smoothed sibilance envelope.
    BiquadState m_unvoicedHP_L;
    BiquadState m_unvoicedHP_R;
    float m_unvoicedEnv = 0.0f;

    // Deferred audio-thread band coefficient update flag (avoids UI-thread
    // data races and click-inducing memory clears while tweaking knobs).
    std::atomic<bool> m_bandsDirty{true};
    float m_bandQ = 3.0f;

    // Atomic peak |modSig| seen during process(), drained by the UI
    // via consumeModulatorLevel(). Allows the display panel to render
    // a meter that reflects the actual signal hitting the analysis
    // bands — works the same whether the modulator is a sample, a
    // formant generator, or a sidechain.
    std::atomic<float> m_modLevelPeak{0.0f};

    // Per-band envelope peaks, refilled once per audio block (CAS-merge
    // of max(envLevel_L, envLevel_R)) and drained by the display panel
    // via consumeBandLevels() at UI rate. Lets the panel render a
    // proper spectrum-analyzer view that visibly tracks the modulator's
    // formant content rather than just a static colour gradient. The
    // size is fixed at kMaxBands; only [0, currentBands) carry signal.
    std::atomic<float> m_bandPeak[kMaxBands] = {};
};

} // namespace yawn::instruments
