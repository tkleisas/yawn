#include "Vocoder.h"
#include <cmath>
#include <climits>

namespace yawn::instruments {

void Vocoder::init(double sampleRate, int maxBlockSize) {
    m_sampleRate = sampleRate;
    m_maxBlockSize = maxBlockSize;
    for (auto& v : m_voices) v = Voice{};
    resetParams();
    initBands(true);
    designHighpass(m_unvoicedHP_L, 3800.0f, 0.85f, true);
    designHighpass(m_unvoicedHP_R, 3800.0f, 0.85f, true);
    m_unvoicedEnv = 0.0f;
    m_bandsDirty.store(false, std::memory_order_release);
}

void Vocoder::reset() {
    for (auto& v : m_voices) v.active = false;
    m_modPlayPos = 0.0;
    m_rngState = 12345u;
    for (auto& b : m_bandState) b = BandState{};
    m_outFilterIcL[0] = m_outFilterIcL[1] = 0.0f;
    m_outFilterIcR[0] = m_outFilterIcR[1] = 0.0f;
    m_unvoicedHP_L.z1 = m_unvoicedHP_L.z2 = 0.0f;
    m_unvoicedHP_R.z1 = m_unvoicedHP_R.z2 = 0.0f;
    m_unvoicedEnv = 0.0f;
    // Formant synthesizer state — phase rewinds, filter memory zeros,
    // and "last vowel" tag invalidates so coefficients re-design on
    // the next formant-mode sample.
    m_glottalPhase = 0.0;
    for (auto& bq : m_formantBQ) bq = BiquadState{};
    m_formantLastVowel = -1;
    m_formantShiftRatio = 1.0f;
    initBands(true);
    m_bandsDirty.store(false, std::memory_order_release);
}

void Vocoder::designBandpass(BiquadState& bq, float freq, float q, bool resetMem) const {
    // RBJ constant-0dB-peak bandpass: |H(w0)| == 1.0 regardless of Q, so
    // sweeping Bands or Bandwidth never explodes or collapses gain.
    const float w0 = 2.0f * 3.14159265f * freq / static_cast<float>(m_sampleRate);
    const float sinW0 = std::sin(w0);
    const float cosW0 = std::cos(w0);
    const float alpha = sinW0 / (2.0f * std::max(0.25f, q));

    const float a0 = 1.0f + alpha;
    bq.b0 =  alpha / a0;
    bq.b1 =  0.0f;
    bq.b2 = -alpha / a0;
    bq.a1 = (-2.0f * cosW0) / a0;
    bq.a2 = (1.0f - alpha) / a0;
    if (resetMem) bq.z1 = bq.z2 = 0.0f;
}

void Vocoder::designHighpass(BiquadState& bq, float freq, float q, bool resetMem) const {
    const float fc = std::clamp(freq, 20.0f, static_cast<float>(m_sampleRate) * 0.45f);
    const float w0 = 2.0f * 3.14159265f * fc / static_cast<float>(m_sampleRate);
    const float sinW0 = std::sin(w0);
    const float cosW0 = std::cos(w0);
    const float alpha = sinW0 / (2.0f * std::max(0.25f, q));

    const float a0 = 1.0f + alpha;
    bq.b0 =  ((1.0f + cosW0) * 0.5f) / a0;
    bq.b1 = -(1.0f + cosW0) / a0;
    bq.b2 =  bq.b0;
    bq.a1 = (-2.0f * cosW0) / a0;
    bq.a2 = (1.0f - alpha) / a0;
    if (resetMem) bq.z1 = bq.z2 = 0.0f;
}

float Vocoder::biquadProcess(float in, BiquadState& bq) const {
    float out = bq.b0 * in + bq.z1;
    bq.z1 = bq.b1 * in - bq.a1 * out + bq.z2;
    bq.z2 = bq.b2 * in - bq.a2 * out;
    return out;
}

void Vocoder::initBands(bool resetMem) {
    int numBands = static_cast<int>(m_params[kBands]);
    float bwMult = std::clamp(m_params[kBandwidth], 0.1f, 2.0f);
    float formantShift = m_params[kFormantShift];
    float shiftRatio = std::pow(2.0f, formantShift / 12.0f);

    // Logarithmically spaced bands from 80 Hz to 11000 Hz
    const float lowFreq  = 80.0f;
    const float highFreq = 11000.0f;
    const float logLow   = std::log(lowFreq);
    const float logHigh  = std::log(highFreq);
    const float nyquist  = static_cast<float>(m_sampleRate) * 0.45f;

    // Band spacing in octaves → natural Q so adjacent bands cross near -3 dB.
    // Higher Bandwidth knob = wider filter (lower Q); lower Bandwidth = sharper Q.
    const float octaves = std::log2(highFreq / lowFreq);
    const float bwOct = (octaves / std::max(1.0f, static_cast<float>(numBands - 1))) * bwMult;
    const float twoPow = std::pow(2.0f, bwOct);
    const float q = std::clamp(std::sqrt(twoPow) / std::max(0.05f, twoPow - 1.0f), 0.6f, 24.0f);
    m_bandQ = q;

    for (int b = 0; b < numBands && b < kMaxBands; ++b) {
        float t = (numBands > 1) ? static_cast<float>(b) / (numBands - 1) : 0.0f;
        float centerFreq  = std::clamp(std::exp(logLow + t * (logHigh - logLow)), 20.0f, nyquist);
        float shiftedFreq = std::clamp(centerFreq * shiftRatio, 20.0f, nyquist);

        designBandpass(m_bandState[b].modBQ1_L,  centerFreq,  q, resetMem);
        designBandpass(m_bandState[b].modBQ2_L,  centerFreq,  q, resetMem);
        designBandpass(m_bandState[b].modBQ1_R,  centerFreq,  q, resetMem);
        designBandpass(m_bandState[b].modBQ2_R,  centerFreq,  q, resetMem);
        designBandpass(m_bandState[b].carrBQ1_L, shiftedFreq, q, resetMem);
        designBandpass(m_bandState[b].carrBQ2_L, shiftedFreq, q, resetMem);
        designBandpass(m_bandState[b].carrBQ1_R, shiftedFreq, q, resetMem);
        designBandpass(m_bandState[b].carrBQ2_R, shiftedFreq, q, resetMem);
        if (resetMem) {
            m_bandState[b].envLevel_L = 0.0f;
            m_bandState[b].envLevel_R = 0.0f;
        }
    }
}

namespace {
inline float polyBlep(double t, double dt) {
    if (dt <= 0.0) return 0.0f;
    if (t < dt) {
        double x = t / dt;
        return static_cast<float>(x + x - x * x - 1.0);
    }
    if (t > 1.0 - dt) {
        double x = (t - 1.0) / dt;
        return static_cast<float>(x * x + x + x + 1.0);
    }
    return 0.0f;
}
} // namespace

float Vocoder::generateCarrier(double& phase, double inc, int type) {
    float out = 0.0f;
    switch (type) {
    case 0: // Anti-aliased PolyBLEP Saw
        out = static_cast<float>(2.0 * phase - 1.0) - polyBlep(phase, inc);
        break;
    case 1: { // Anti-aliased PolyBLEP Square (50% duty)
        out = (phase < 0.5) ? 1.0f : -1.0f;
        out += polyBlep(phase, inc);
        double p2 = phase + 0.5;
        if (p2 >= 1.0) p2 -= 1.0;
        out -= polyBlep(p2, inc);
        break;
    }
    case 2: { // Anti-aliased PolyBLEP Pulse (25% duty)
        out = (phase < 0.25) ? 1.0f : -1.0f;
        out += polyBlep(phase, inc);
        double p2 = phase + 0.75;
        if (p2 >= 1.0) p2 -= 1.0;
        out -= polyBlep(p2, inc);
        break;
    }
    case 3: // Noise (stereo-decorrelated per-side calls)
        out = (randFloat() - 0.5f) * 2.0f;
        break;
    }
    phase += inc;
    if (phase >= 1.0) phase -= 1.0;
    return out;
}

// Vowel formant table (Hz). Standard cardinal vowel data, averaged
// from male-voice references. Three formants per vowel — F1, F2, F3
// — covers enough spectral shape for the analysis bands to extract
// recognisably distinct vowels.
//
//   Vowel | F1   F2    F3
//   ──────┼──────────────────
//     A   | 730  1090  2440
//     E   | 530  1840  2480
//     I   | 270  2290  3010
//     O   | 570   840  2410
//     U   | 300   870  2240
//
// Order matches Vocoder::Param::kModSource values 1..5 (Formant A/E/I/O/U).
static constexpr float s_vowelFormants[5][3] = {
    { 730.0f, 1090.0f, 2440.0f },   // A
    { 530.0f, 1840.0f, 2480.0f },   // E
    { 270.0f, 2290.0f, 3010.0f },   // I
    { 570.0f,  840.0f, 2410.0f },   // O
    { 300.0f,  870.0f, 2240.0f },   // U
};

// Per-formant amplitude weights — F1 is the loudest energy peak in
// vowel spectra, F2 is roughly half as loud, F3 is dimmer still.
// These match the rough source-filter perceptual weighting and keep
// the formant output from saturating the analysis bands.
static constexpr float s_formantAmp[3] = { 1.0f, 0.5f, 0.25f };

float Vocoder::getModulatorSample(int source) {
    const SampleData* sd = m_blockModSample;
    if (source == 0 && sd && sd->frames > 0) {
        // Sample playback (looped)
        const int frames = sd->frames;
        const float* data = sd->samples.data();
        int idx = static_cast<int>(m_modPlayPos);
        float frac = static_cast<float>(m_modPlayPos - idx);
        int next = (idx + 1) % frames;
        idx %= frames;
        float s = data[idx] + frac * (data[next] - data[idx]);
        m_modPlayPos += 1.0;
        if (m_modPlayPos >= frames) m_modPlayPos -= frames;
        return s;
    }

    // ── Internal formant synthesizer (sources 1..5 = A/E/I/O/U) ──
    //
    // Glottal pulse train (saw approximation) at ~110 Hz, fed in
    // parallel through three highly-resonant bandpass filters tuned
    // to the chosen vowel's F1, F2, F3. The analysis bands then
    // extract that spectral envelope and impose it on the MIDI-keyed
    // carrier — i.e. you "speak" the vowel with the carrier oscillator.
    //
    // Pitch is intentionally fixed: a pitch-tracking modulator would
    // produce harmonics that exactly coincide with the carrier
    // harmonics and the band envelopes would just trace the carrier's
    // own spectrum (boring tonally and no formant character at all).
    // 110 Hz gives a dense enough harmonic series that the formant
    // resonators have something to colour.
    //
    // Vowel-change detection: re-design the resonator coefficients
    // only when the selected vowel actually changes (or when Formant
    // Shift moves them), not per-sample — that's still ~64 mults per
    // change, but it amortises across the whole block in practice
    // since vowel changes are mode-switches.
    int vowel = std::clamp(source, 1, 5) - 1;   // 0..4 = A/E/I/O/U

    const float shiftRatio = std::pow(2.0f, m_params[kFormantShift] / 12.0f);
    if (vowel != m_formantLastVowel ||
        std::abs(shiftRatio - m_formantShiftRatio) > 1e-4f) {
        const float nyquist = static_cast<float>(m_sampleRate) * 0.49f;
        // Q≈12 — sharp enough to give each formant a distinct peak,
        // not so sharp that the resonator rings into self-oscillation.
        constexpr float kFormantQ = 10.0f;
        for (int f = 0; f < 3; ++f) {
            float fc = std::clamp(s_vowelFormants[vowel][f] * shiftRatio,
                                  20.0f, nyquist);
            designBandpass(m_formantBQ[f], fc, kFormantQ, true);
        }
        m_formantLastVowel = vowel;
        m_formantShiftRatio = shiftRatio;
    }

    // Glottal pulse train as PolyBLEP sawtooth at 110 Hz + subtle breath.
    constexpr double kGlottalHz = 110.0;
    const double inc = kGlottalHz / m_sampleRate;
    const float saw = static_cast<float>(2.0 * m_glottalPhase - 1.0) - polyBlep(m_glottalPhase, inc);
    m_glottalPhase += inc;
    if (m_glottalPhase >= 1.0) m_glottalPhase -= 1.0;
    const float breath = (randFloat() - 0.5f) * 0.10f;
    const float excite = saw * 0.9f + breath;

    // Three parallel constant-0dB-peak formant resonators.
    float out = 0.0f;
    for (int f = 0; f < 3; ++f) {
        out += biquadProcess(excite, m_formantBQ[f]) * s_formantAmp[f];
    }
    return out * 0.85f;
}

void Vocoder::noteOn(uint8_t note, uint16_t vel16, uint8_t ch) {
    Voice* slot = nullptr;
    for (auto& v : m_voices)
        if (!v.active) { slot = &v; break; }
    if (!slot) {
        int64_t oldest = INT64_MAX;
        for (auto& v : m_voices)
            if (v.startOrder < oldest) { oldest = v.startOrder; slot = &v; }
    }
    if (!slot) return;

    slot->active = true;
    slot->note = note;
    slot->channel = ch;
    slot->velocity = velocityToGain(vel16);
    slot->startOrder = m_voiceCounter++;
    slot->phaseL = 0.0;
    slot->phaseR = 0.0;

    float atkSec = m_params[kAmpAttack] * 0.001f;
    float relSec = m_params[kAmpRelease] * 0.001f;
    slot->ampEnv.setSampleRate(m_sampleRate);
    slot->ampEnv.setADSR(atkSec, 0.01f, 1.0f, relSec);
    slot->ampEnv.gate(true);
}

void Vocoder::noteOff(uint8_t note, uint8_t ch) {
    for (auto& v : m_voices) {
        if (v.active && v.note == note && v.channel == ch) {
            v.ampEnv.gate(false);
            break;
        }
    }
}

void Vocoder::resetParams() {
    for (int i = 0; i < kParamCount; ++i)
        m_params[i] = parameterInfo(i).defaultValue;
    m_voiceCounter = 0;
    m_modPlayPos = 0.0;
    m_rngState = 12345u;
    m_outFilterIcL[0] = m_outFilterIcL[1] = 0.0f;
    m_outFilterIcR[0] = m_outFilterIcR[1] = 0.0f;
    for (auto& b : m_bandState) b = BandState{};
    m_glottalPhase = 0.0;
    for (auto& bq : m_formantBQ) bq = BiquadState{};
    m_formantLastVowel = -1;
    m_formantShiftRatio = 1.0f;
}

void Vocoder::process(float* buffer, int numFrames, int numChannels,
             const midi::MidiBuffer& midi) {
    if (m_bypassed) return;

    // Apply any pending band coefficient changes on the audio thread without
    // zeroing filter memory or envelopes (click-free, race-free).
    if (m_bandsDirty.exchange(false, std::memory_order_acq_rel))
        initBands(false);

    // Load the published modulator sample once for this block (see
    // Sampler) — a UI-side swap can't change or free it mid-render.
    m_blockModSample = m_rtModSample.load(std::memory_order_acquire);

    const int   numBands     = static_cast<int>(m_params[kBands]);
    // Energy compensation for constant-0dB-peak 4-pole bands: a broadband
    // signal passing through a narrow bandpass of quality Q has RMS ∝ 1/sqrt(Q).
    // Multiplying modulator envelope by sqrt(Q) and synthesis sum by sqrt(Q)
    // yields exact Q-invariant loudness across Bands (4..32) and Bandwidth
    // (0.1..2.0), while keeping UI band meters nicely scaled in 0..1.
    const float sqrtQ        = std::sqrt(std::max(0.6f, m_bandQ));
    const float modEnvGain   = sqrtQ * 2.2f;
    const float bandGain     = (sqrtQ * 3.0f) /
        std::sqrt(static_cast<float>(std::max(1, numBands)) / 16.0f);
    const int   carrierType  = static_cast<int>(m_params[kCarrierType]);
    const int   modSource    = static_cast<int>(m_params[kModSource]);
    const float envAtk       = m_params[kAttack] * 0.001f;
    const float envRel       = m_params[kRelease] * 0.001f;
    const float hfTiltDb     = m_params[kHighFreqTilt];
    const float unvoicedSens = m_params[kUnvoicedSens];
    const float dryCarrier   = m_params[kDryCarrier];
    const float filterCut    = cutoffNormToHz(m_params[kFilterCutoff]);
    const float volume       = m_params[kVolume];
    // Carrier detune (cents → ratio). 0 cents → ratio == 1 → both
    // sides increment identically and the carrier is mono. >0 cents
    // → R side runs slightly sharp (multiplied by detuneRatio), L
    // unchanged. We use full-detune-on-R (asymmetric) rather than
    // ±half-detune (symmetric); the perceived width is identical and
    // the L side stays pitch-locked to the MIDI note for accurate
    // monophonic-pitch interaction with downstream effects.
    const float detuneCents  = m_params[kCarrierDetune];
    const double detuneRatio = std::pow(2.0, detuneCents / 1200.0);
    // When on, replace the internal oscillator with the sidechain
    // audio as the carrier signal (talkbox / cross-synthesis). MIDI
    // envelope still gates output, so the user controls timing via
    // the keyboard. If no sidechain is routed, the path falls back
    // to the internal oscillator silently — the toggle is harmless
    // when no source is selected.
    const bool  carrierFromSC = (m_params[kCarrierFromSC] >= 0.5f) &&
                                (m_sidechainBuffer != nullptr);
    // Freeze formants: when on, the per-band envelope followers stop
    // tracking the modulator entirely — bs.envLevel_L/R keep their
    // last-snapshot values. The carrier keeps being shaped by that
    // frozen spectral envelope, so the held vowel/timbre persists
    // even after the modulator goes silent. Modulator analysis
    // (biquad filtering) still runs because we use bandL/bandR for
    // the unvoiced-noise injection level — but the envelope SAMPLE
    // step that's normally absR-driven is skipped.
    const bool  freeze       = m_params[kFreezeFormants] >= 0.5f;

    // Envelope follower coefficients
    const float atkCoeff = std::exp(-1.0f / std::max(0.001f, envAtk * (float)m_sampleRate));
    const float relCoeff = std::exp(-1.0f / std::max(0.001f, envRel * (float)m_sampleRate));

    // HF tilt: linear gain per band (band 0 = 0dB, band N-1 = tiltDb)
    float tiltGains[kMaxBands];
    for (int b = 0; b < numBands; ++b) {
        float t = (numBands > 1) ? static_cast<float>(b) / (numBands - 1) : 0.0f;
        tiltGains[b] = std::pow(10.0f, (hfTiltDb * t) / 20.0f);
    }

    // Output LP filter
    const float cutNorm = std::clamp(filterCut / static_cast<float>(m_sampleRate), 0.001f, 0.499f);
    const float fg = std::tan(3.14159265f * cutNorm);
    const float fa1 = 1.0f / (1.0f + fg * (fg + 1.414f));
    const float fa2 = fg * fa1;
    const float fa3 = fg * fa2;

    // Process MIDI
    for (int i = 0; i < midi.count(); ++i) {
        const auto& msg = midi[i];
        if (msg.isNoteOn())
            noteOn(msg.note, msg.velocity, msg.channel);
        else if (msg.isNoteOff())
            noteOff(msg.note, msg.channel);
        else if (msg.isCC() && msg.ccNumber == 123)
            for (auto& v : m_voices) if (v.active) v.ampEnv.gate(false);
    }

    int activeVoices = 0;
    for (auto& v : m_voices) if (v.active) ++activeVoices;

    float blockModPeak = 0.0f;
    float blockBandPeak[kMaxBands] = {};
    const bool stereoOut = (numChannels > 1);

    // Even with no MIDI keys held, keep modulator analysis & meters alive
    // (when a sidechain or loaded sample is active) so the UI level meter,
    // band spectrum, and Freeze button respond before you play a chord.
    if (activeVoices == 0) {
        if ((modSource == 6 && m_sidechainBuffer) ||
            (modSource == 0 && m_blockModSample && m_blockModSample->frames > 0)) {
            for (int s = 0; s < numFrames; ++s) {
                float modL, modR;
                if (modSource == 6 && m_sidechainBuffer) {
                    modL = m_sidechainBuffer[s * numChannels];
                    modR = stereoOut ? m_sidechainBuffer[s * numChannels + 1] : modL;
                } else {
                    const float m = getModulatorSample(modSource);
                    modL = m;
                    modR = m;
                }
                const float modAbs0 = std::max(std::abs(modL), std::abs(modR));
                if (modAbs0 > blockModPeak) blockModPeak = modAbs0;

                for (int b = 0; b < numBands; ++b) {
                    auto& bs = m_bandState[b];
                    const float bL1 = biquadProcess(modL, bs.modBQ1_L);
                    const float bL2 = biquadProcess(bL1,  bs.modBQ2_L);
                    const float bR1 = biquadProcess(modR, bs.modBQ1_R);
                    const float bR2 = biquadProcess(bR1,  bs.modBQ2_R);
                    if (!freeze) {
                        const float absL = std::abs(bL2) * modEnvGain;
                        const float absR = std::abs(bR2) * modEnvGain;
                        bs.envLevel_L = (absL > bs.envLevel_L)
                            ? (atkCoeff * bs.envLevel_L + (1.0f - atkCoeff) * absL)
                            : (relCoeff * bs.envLevel_L + (1.0f - relCoeff) * absL);
                        bs.envLevel_R = (absR > bs.envLevel_R)
                            ? (atkCoeff * bs.envLevel_R + (1.0f - atkCoeff) * absR)
                            : (relCoeff * bs.envLevel_R + (1.0f - relCoeff) * absR);
                    }
                    const float bandLvl = std::max(bs.envLevel_L, bs.envLevel_R);
                    if (bandLvl > blockBandPeak[b]) blockBandPeak[b] = bandLvl;
                }
            }
            float prev = m_modLevelPeak.load(std::memory_order_relaxed);
            while (blockModPeak > prev) {
                if (m_modLevelPeak.compare_exchange_weak(
                        prev, blockModPeak,
                        std::memory_order_release, std::memory_order_relaxed))
                    break;
            }
            for (int b = 0; b < numBands; ++b) {
                float bp = m_bandPeak[b].load(std::memory_order_relaxed);
                while (blockBandPeak[b] > bp) {
                    if (m_bandPeak[b].compare_exchange_weak(
                            bp, blockBandPeak[b],
                            std::memory_order_release, std::memory_order_relaxed))
                        break;
                }
            }
        }
        return;
    }

    const float sibilantCoeff = std::exp(-1.0f / std::max(1.0f, 0.008f * static_cast<float>(m_sampleRate)));
    const int highBandStart = (numBands * 2) / 3;

    for (int s = 0; s < numFrames; ++s) {
        // ── Modulator (stereo) ──
        // Split L/R when we have a real stereo source (sidechain on a
        // stereo buffer); collapse to mono for sample / formant
        // sources where the analysis is single-channel. Mono inputs
        // produce identical L/R envelopes so the output is the same
        // mono signal duplicated across channels (matches pre-stereo
        // behaviour for mono modulator sources).
        float modL, modR;
        if (modSource == 6 && m_sidechainBuffer) {
            modL = m_sidechainBuffer[s * numChannels];
            modR = stereoOut ? m_sidechainBuffer[s * numChannels + 1] : modL;
        } else {
            const float m = getModulatorSample(modSource);
            modL = m;
            modR = m;
        }
        const float modAbs0 = std::max(std::abs(modL), std::abs(modR));
        if (modAbs0 > blockModPeak) blockModPeak = modAbs0;

        // ── Carrier ──
        // Two paths:
        //
        //   carrierFromSC == true  → talkbox mode. The routed sidechain
        //     audio (already L/R-split) is the carrier. We still walk
        //     the voice list to compute the MIDI envelope sum, so
        //     playing keys gates the signal — release all keys and
        //     output goes silent even if the sidechain is loud. This
        //     keeps the panel-level workflow consistent: the keyboard
        //     drives WHEN you hear the vocoded result, regardless of
        //     where the carrier audio comes from.
        //
        //   carrierFromSC == false → internal oscillator (Phase 3.2
        //     stereo carrier). Per-side phase accumulators with
        //     detune-driven decorrelation, summed over voices.
        float carrierSigL = 0.0f, carrierSigR = 0.0f;
        if (carrierFromSC) {
            float voiceGainSum = 0.0f;
            for (auto& v : m_voices) {
                if (!v.active) continue;
                float e = v.ampEnv.process();
                if (v.ampEnv.isIdle()) { v.active = false; continue; }
                voiceGainSum += e * v.velocity;
            }
            const float scL = m_sidechainBuffer[s * numChannels];
            const float scR = stereoOut ? m_sidechainBuffer[s * numChannels + 1]
                                        : scL;
            carrierSigL = scL * voiceGainSum;
            carrierSigR = scR * voiceGainSum;
        } else {
            for (auto& v : m_voices) {
                if (!v.active) continue;
                float e = v.ampEnv.process();
                if (v.ampEnv.isIdle()) { v.active = false; continue; }
                const float freq = noteToFreq(v.note);
                const double incL = freq / m_sampleRate;
                const double incR = (freq * detuneRatio) / m_sampleRate;
                const float gain = e * v.velocity;
                carrierSigL += generateCarrier(v.phaseL, incL, carrierType) * gain;
                carrierSigR += generateCarrier(v.phaseR, incR, carrierType) * gain;
            }
        }

        // ── Per-band analysis (split L/R) + synthesis ──
        // Each band runs two parallel envelope followers (one per
        // modulator channel) but a single carrier bandpass. The
        // carrier band's contribution is scaled by the per-side
        // envelope, so the L/R balance of the modulator drives the
        // L/R balance of the vocoded output.
        float vocodedL = 0.0f, vocodedR = 0.0f;
        float lowEnvSum = 0.0f;
        float highEnvSum = 0.0f;

        for (int b = 0; b < numBands; ++b) {
            auto& bs = m_bandState[b];

            // 4-pole (24 dB/oct) modulator analysis
            const float mL1 = biquadProcess(modL, bs.modBQ1_L);
            const float bandL = biquadProcess(mL1, bs.modBQ2_L);
            const float mR1 = biquadProcess(modR, bs.modBQ1_R);
            const float bandR = biquadProcess(mR1, bs.modBQ2_R);
            const float absL = std::abs(bandL) * modEnvGain;
            const float absR = std::abs(bandR) * modEnvGain;

            if (!freeze) {
                if (absL > bs.envLevel_L)
                    bs.envLevel_L = atkCoeff * bs.envLevel_L + (1.0f - atkCoeff) * absL;
                else
                    bs.envLevel_L = relCoeff * bs.envLevel_L + (1.0f - relCoeff) * absL;

                if (absR > bs.envLevel_R)
                    bs.envLevel_R = atkCoeff * bs.envLevel_R + (1.0f - atkCoeff) * absR;
                else
                    bs.envLevel_R = relCoeff * bs.envLevel_R + (1.0f - relCoeff) * absR;
            }

            // 4-pole (24 dB/oct) carrier synthesis
            const float cL1 = biquadProcess(carrierSigL, bs.carrBQ1_L);
            const float carrBandL = biquadProcess(cL1, bs.carrBQ2_L);
            const float cR1 = biquadProcess(carrierSigR, bs.carrBQ1_R);
            const float carrBandR = biquadProcess(cR1, bs.carrBQ2_R);

            const float gT = tiltGains[b] * bandGain;
            vocodedL += carrBandL * bs.envLevel_L * gT;
            vocodedR += carrBandR * bs.envLevel_R * gT;

            const float bandLvl = std::max(bs.envLevel_L, bs.envLevel_R);
            if (b >= highBandStart) highEnvSum += bandLvl;
            else                    lowEnvSum  += bandLvl;

            if (bandLvl > blockBandPeak[b]) blockBandPeak[b] = bandLvl;
        }

        // Unvoiced/sibilant consonant injection: detect high-frequency
        // dominance (s/t/sh/f/k consonants) and inject high-passed (>3.8 kHz)
        // stereo-decorrelated noise — zero bass/mid mud!
        if (unvoicedSens > 0.0f) {
            const float totalEnv = lowEnvSum + highEnvSum + 1e-5f;
            const float hfRatio = highEnvSum / totalEnv;
            // Only engage strongly when upper bands carry real sibilant energy
            const float sibilantTarget = highEnvSum * std::clamp((hfRatio - 0.18f) * 2.5f, 0.0f, 1.0f);
            m_unvoicedEnv = sibilantCoeff * m_unvoicedEnv + (1.0f - sibilantCoeff) * sibilantTarget;

            const float raw0 = (randFloat() - 0.5f) * 2.0f;
            const float raw1 = (randFloat() - 0.5f) * 2.0f;
            const float hp0 = biquadProcess(raw0, m_unvoicedHP_L);
            const float hp1 = biquadProcess(raw1, m_unvoicedHP_R);
            const float gain = m_unvoicedEnv * unvoicedSens * 1.2f;
            vocodedL += hp0 * gain;
            vocodedR += hp1 * gain;
        }

        if (dryCarrier > 0.0f) {
            vocodedL += carrierSigL * dryCarrier;
            vocodedR += carrierSigR * dryCarrier;
        }

        // Output low-pass filter — independent state per side so L/R
        // don't bleed through the integrator memory.
        if (filterCut < 19999.0f) {
            {
                float v3 = vocodedL - m_outFilterIcL[1];
                float v1 = fa1 * m_outFilterIcL[0] + fa2 * v3;
                float v2 = m_outFilterIcL[1] + fa2 * m_outFilterIcL[0] + fa3 * v3;
                m_outFilterIcL[0] = 2.0f * v1 - m_outFilterIcL[0];
                m_outFilterIcL[1] = 2.0f * v2 - m_outFilterIcL[1];
                vocodedL = v2;
            }
            {
                float v3 = vocodedR - m_outFilterIcR[1];
                float v1 = fa1 * m_outFilterIcR[0] + fa2 * v3;
                float v2 = m_outFilterIcR[1] + fa2 * m_outFilterIcR[0] + fa3 * v3;
                m_outFilterIcR[0] = 2.0f * v1 - m_outFilterIcR[0];
                m_outFilterIcR[1] = 2.0f * v2 - m_outFilterIcR[1];
                vocodedR = v2;
            }
        }

        // Soft safety saturation so hot polyphonic chords never hard-clip
        const float outL = std::tanh(vocodedL * volume);
        const float outR = std::tanh(vocodedR * volume);
        buffer[s * numChannels] += outL;
        if (stereoOut)
            buffer[s * numChannels + 1] += outR;
    }

    // CAS-merge the block's modulator peak into the atomic so the UI
    // meter reads "max since last poll". Cheap — one atomic op per
    // block, not per sample.
    float prev = m_modLevelPeak.load(std::memory_order_relaxed);
    while (blockModPeak > prev) {
        if (m_modLevelPeak.compare_exchange_weak(
                prev, blockModPeak,
                std::memory_order_release,
                std::memory_order_relaxed))
            break;
    }

    // Same pattern for the per-band peaks driving the spectrum
    // display. One CAS per active band per block — even at 32 bands
    // and a tiny block size that's well under the noise compared to
    // the per-sample biquad work.
    for (int b = 0; b < numBands; ++b) {
        float bp = m_bandPeak[b].load(std::memory_order_relaxed);
        while (blockBandPeak[b] > bp) {
            if (m_bandPeak[b].compare_exchange_weak(
                    bp, blockBandPeak[b],
                    std::memory_order_release,
                    std::memory_order_relaxed))
                break;
        }
    }
}

} // namespace yawn::instruments
