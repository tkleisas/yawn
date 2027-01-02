#include "DrumSynth.h"
#include "util/Logger.h"
#include <cmath>
#include <cstring>

namespace yawn {
namespace instruments {

// ───────────────────────────────────────────────────────────────────
// Per-drum auto-pan. Classic pop/rock kit positioning seen from
// the drummer's perspective: kick centred, snare near-centred, toms
// spread L→R, hi-hats slightly right (drummer-right), tambourine
// right, clap left for contrast. Predictable enough that the mixer
// doesn't surprise users; can still be overridden via track-level pan.
// ───────────────────────────────────────────────────────────────────
static constexpr float kDrumPan[8] = {
    0.0f,   // Kick
    -0.05f, // Snare
    -0.40f, // Clap (left to balance hi-hat right)
    -0.25f, // Tom1
    +0.30f, // ClosedHH
    +0.30f, // OpenHH
    +0.25f, // Tom2
    +0.45f, // Tambourine
};

// Classic TR-808 6-oscillator metallic hi-hat ratios (base ≈ 205 Hz →
// 205, 304, 369, 522, 540, 800 Hz). Summed squares produce a dense
// inharmonic cluster whose upper harmonics are carved out by a 2-pole
// high-pass biquad in renderHiHat().
static constexpr float kHiHatRatios[6] = {
    1.0f, 1.483f, 1.800f, 2.546f, 2.634f, 3.902f
};

// Tambourine "jingle" frequencies — pairs of high tuned partials
// give the metallic shake character. Same ratio-times-base scheme.
static constexpr float kTambRatios[4] = {
    1.0f, 1.193f, 1.486f, 1.738f
};

void DrumSynth::init(double sampleRate, int maxBlockSize) {
    m_sampleRate = sampleRate;
    m_maxBlockSize = maxBlockSize;
    for (int i = 0; i < kParamCount; ++i)
        m_params[i] = parameterInfo(i).defaultValue;
    // Pre-size scratch buffers against the host contract. Audio
    // thread does no allocation thereafter — it only writes to the
    // fixed-capacity vectors.
    m_scratchL.assign(static_cast<size_t>(maxBlockSize), 0.0f);
    m_scratchR.assign(static_cast<size_t>(maxBlockSize), 0.0f);
    // 2× oversampling render scratch (twice the block).
    m_osScratchL.assign(static_cast<size_t>(maxBlockSize) * 2, 0.0f);
    m_osScratchR.assign(static_cast<size_t>(maxBlockSize) * 2, 0.0f);
    m_oversizedBlockWarned = false;

    reset();
    LOG_INFO("DrumSynth", "init sr=%.0f maxBlockSize=%d",
             sampleRate, maxBlockSize);
}

void DrumSynth::reset() {
    for (auto& v : m_voices) v = DrumVoice{};
    m_rngState = 0xC0FFEEu;
    std::memset(m_pinkRows, 0, sizeof(m_pinkRows));
    m_pinkSum = 0.0f;
    m_pinkCounter = 0;
    m_decL.reset();
    m_decR.reset();
}

float DrumSynth::pinkNoise() {
    // Voss-McCartney pink noise approximation. Cheap, ~3 dB/oct
    // tilt — close enough to pink for the kick-thump tail role
    // we use it for. Each row updates at 1/2^row sample period.
    int idx = ++m_pinkCounter;
    int row = 0;
    while ((idx & 1) == 0 && row < 5) { idx >>= 1; ++row; }
    if (row < 5) {
        m_pinkSum -= m_pinkRows[row];
        m_pinkRows[row] = randFloat() - 0.5f;
        m_pinkSum += m_pinkRows[row];
    }
    return m_pinkSum * 0.5f;
}

void DrumSynth::noteOn(int slot, float velocity) {
    if (slot < 0 || slot >= kNumDrums) return;
    auto& v = m_voices[slot];
    v.active = true;
    v.choking = false;
    v.justTriggered = true;
    v.velocity = std::clamp(velocity, 0.0f, 1.0f);
    v.ampLevel = 0.0f;
    v.stage = 0;            // Attack
    v.ageSamples = 0;
    v.phase0 = 0.0;
    for (auto& p : v.phases) p = 0.0;
    v.bpZ1 = v.bpZ2 = 0.0f;

    LOG_DEBUG("DrumSynth", "noteOn slot=%d note=%d vel=%.2f",
              slot, kDrumNotes[slot], v.velocity);

    // Auto-choke: triggering ClosedHH cuts OpenHH — matches how a
    // hi-hat foot pedal mutes a previously-open ride. The reverse
    // (open hat triggers don't choke a closed-hat ring) is the
    // natural physical behaviour, and a 60-ms-decay closed hat is
    // already inaudible by the time you'd notice a missing choke,
    // so we don't bother. Other choke groups are uncommon enough to
    // skip — kits with multiple cymbals can wire it through MIDI
    // effects.
    // Auto-choke: triggering ClosedHH smoothly chokes OpenHH over ~2.5 ms
    // (avoids the 1-sample click of hard-cutting active=false).
    if (slot == ClosedHH && m_voices[OpenHH].active)
        m_voices[OpenHH].choking = true;
}

void DrumSynth::noteOff(int /*slot*/) {
    // Drums are one-shot. Note-off doesn't gate them — the envelope
    // releases on its own decay. Holding a key has no effect beyond
    // the initial trigger; that matches every drum machine in
    // existence and sidesteps weird edge cases with sustained kicks.
}

// ───────────────────────────────────────────────────────────────────
// Render helpers. Each operates on one voice and adds its output
// (with auto-pan) to the L/R buffers for `n` samples. The voice's
// envelope and phase state advances inside the loop; if the
// envelope crosses below the deactivation threshold the voice goes
// inactive mid-buffer (no further work).
//
// Envelope shape: linear attack toward 1.0 (target reached in
// `attackMs` real-time), then exponential decay toward 0 with
// time-constant `decayMs`. We don't bother with a sustain stage —
// drums always release once they fire.
// ───────────────────────────────────────────────────────────────────

void DrumSynth::renderKick(DrumVoice& v, float* outL, float* outR, int n) {
    const float baseHz   = tuneToHz(m_params[pKickTune], 30.0f, 120.0f);
    const float atkMs    = m_params[pKickAttack];
    const float decMs    = m_params[pKickDecay];
    const float sineAmt  = m_params[pKickSine];
    const float whiteAmt = m_params[pKickWhite];
    const float pinkAmt  = m_params[pKickPink];
    const float drv      = m_params[pKickDrive];
    const float bodyAmt  = m_params[pBody];

    const float sr       = static_cast<float>(m_sampleRate);
    const float atkInc   = 1.0f / std::max(1.0f, atkMs * 0.001f * sr);
    const float decCoef  = std::exp(-1.0f / std::max(0.001f, decMs * 0.001f * sr));
    // Pitch sweep: drops from baseHz × ~3 down to baseHz over ~30 ms.
    // Gives the kick its "thump" — the click-to-tone transition is
    // basically the whole kick character. Kept independent of the
    // amp decay so even very long kicks have a tight pitch attack.
    const float pitchTau = std::max(0.001f, 0.030f * sr);
    const float pitchCoef = std::exp(-1.0f / pitchTau);
    const float clickCoef = std::exp(-1.0f / std::max(1.0f, 0.005f * sr));

    const float pL = panL(kDrumPan[Kick]);
    const float pR = panR(kDrumPan[Kick]);

    for (int i = 0; i < n; ++i) {
        // Envelope
        if (v.stage == 0) {
            v.ampLevel += atkInc;
            if (v.ampLevel >= 1.0f) { v.ampLevel = 1.0f; v.stage = 1; }
        } else {
            v.ampLevel *= decCoef;
            if (v.ampLevel < 0.0001f) { v.active = false; return; }
        }
        // Pitch sweep — pitchEnv is reused via phase0's own role; we
        // store the sweep multiplier in v.phases[0] so we don't need
        // an extra DrumVoice field. White-noise click decays much
        // faster than the body — the first ~5 ms gives the kick its
        // initial transient (phases[1]).
        if (v.justTriggered) {
            v.phases[0] = 1.0f;   // pitch sweep
            v.phases[1] = 1.0f;   // white click envelope
            v.justTriggered = false;
        } else {
            v.phases[0] *= pitchCoef;
            v.phases[1] *= clickCoef; // SR-invariant ~5 ms beater click
        }
        const float pitchMul = 1.0f + 2.0f * static_cast<float>(v.phases[0]);
        const double freq = baseHz * pitchMul;
        v.phase0 += freq / m_sampleRate;
        if (v.phase0 >= 1.0) v.phase0 -= 1.0;

        const float ph = static_cast<float>(v.phase0) * 6.2831853f;
        const float sine = std::sin(ph);
        // Body = second and third harmonics at the fundamental. Small
        // speakers reproduce these where the 45-60 Hz fundamental is
        // inaudible, which is what makes the kick read as "full".
        const float body = bodyAmt * (0.38f * std::sin(ph * 2.0f)
                                    + 0.14f * std::sin(ph * 3.0f));
        const float white = (randFloat() - 0.5f) * 2.0f
                           * static_cast<float>(v.phases[1]);
        const float pink  = pinkNoise() * 2.0f;

        float out = sineAmt  * (sine + body)
                  + whiteAmt * white
                  + pinkAmt  * pink * v.ampLevel;   // pink rides amp env
        out *= v.ampLevel * v.velocity;
        out = drive(out, drv);

        outL[i] += out * pL;
        outR[i] += out * pR;
        ++v.ageSamples;
    }
}

void DrumSynth::renderSnare(DrumVoice& v, float* outL, float* outR, int n) {
    const float baseHz = tuneToHz(m_params[pSnareTune], 120.0f, 350.0f);
    const float atkMs  = m_params[pSnareAttack];
    const float decMs  = m_params[pSnareDecay];
    const float drv    = m_params[pSnareDrive];
    const float bodyAmt = m_params[pBody];

    const float sr       = static_cast<float>(m_sampleRate);
    const float atkInc   = 1.0f / std::max(1.0f, atkMs * 0.001f * sr);
    const float decCoef  = std::exp(-1.0f / std::max(0.001f, decMs * 0.001f * sr));

    // Bandpass biquad for the noise tail, centred around baseHz × 4
    // (the snare wires resonate ~3–8× the body fundamental). Direct-
    // Form-II Transposed — z1/z2 stored on the voice so the filter
    // memory survives across blocks.
    const float bpHz = std::min(baseHz * 4.0f, sr * 0.45f);
    const float w0   = 2.0f * 3.14159265f * bpHz / sr;
    const float sinW = std::sin(w0), cosW = std::cos(w0);
    const float alpha = sinW / (2.0f * 1.5f);   // Q ≈ 1.5
    const float a0 = 1.0f + alpha;
    const float b0 = (sinW * 0.5f) / a0;
    // BPF: b1 = 0, b2 = -b0
    const float a1 = (-2.0f * cosW) / a0;
    const float a2 = (1.0f - alpha) / a0;

    const float pL = panL(kDrumPan[Snare]);
    const float pR = panR(kDrumPan[Snare]);
    const float bodyPitchCoef = std::exp(-1.0f / std::max(1.0f, 0.015f * sr));
    const float clickCoef     = std::exp(-1.0f / std::max(1.0f, 0.002f * sr));

    for (int i = 0; i < n; ++i) {
        if (v.stage == 0) {
            v.ampLevel += atkInc;
            if (v.ampLevel >= 1.0f) { v.ampLevel = 1.0f; v.stage = 1; }
        } else {
            v.ampLevel *= decCoef;
            if (v.ampLevel < 0.0001f) { v.active = false; return; }
        }
        // Body: triangle at baseHz with fast pitch decay (~15 ms)
        if (v.justTriggered) {
            v.phases[0] = 1.0f;   // body pitch drop
            v.phases[1] = 0.0;    // sub oscillator phase
            v.phases[2] = 1.0f;   // transient click
            v.justTriggered = false;
        } else {
            v.phases[0] *= bodyPitchCoef;
            v.phases[2] *= clickCoef;
        }
        const double freq = baseHz * (1.0f + static_cast<float>(v.phases[0]) * 0.5f);
        v.phase0 += freq / m_sampleRate;
        if (v.phase0 >= 1.0) v.phase0 -= 1.0;
        v.phases[1] += (baseHz * 0.5) / m_sampleRate;
        if (v.phases[1] >= 1.0) v.phases[1] -= 1.0;
        const float t = static_cast<float>(v.phase0);
        const float tri = (t < 0.5f ? 4.0f * t - 1.0f : 3.0f - 4.0f * t);
        const float sub = std::sin(static_cast<float>(v.phases[1]) * 6.2831853f);
        const float body = 0.42f * tri + bodyAmt * (0.22f * sub
                          + 0.10f * std::sin(t * 12.5663706f));
        const float click = (randFloat() - 0.5f) * 2.0f
                          * static_cast<float>(v.phases[2]);

        // Noise through bandpass — DF-II Transposed:
        //   y[n] = b0*x[n] + z1[n-1]
        //   z1   = b1*x[n] - a1*y + z2[n-1]   (b1=0 here)
        //   z2   = b2*x[n] - a2*y             (b2 = -b0)
        const float x = (randFloat() - 0.5f) * 2.0f;
        const float y = b0 * x + v.bpZ1;
        v.bpZ1 = -a1 * y + v.bpZ2;
        v.bpZ2 = -b0 * x - a2 * y;

        float out = body * (0.65f + 0.35f * static_cast<float>(v.phases[0]))
                  + 0.58f * y + 0.20f * click;
        out *= v.ampLevel * v.velocity;
        out = drive(out, drv);

        outL[i] += out * pL;
        outR[i] += out * pR;
        ++v.ageSamples;
    }
}

void DrumSynth::renderClap(DrumVoice& v, float* outL, float* outR, int n) {
    const float baseHz = tuneToHz(m_params[pClapTune], 800.0f, 2400.0f);
    const float atkMs  = m_params[pClapAttack];
    const float decMs  = m_params[pClapDecay];
    const float drv    = m_params[pClapDrive];

    const float sr      = static_cast<float>(m_sampleRate);
    const float atkInc  = 1.0f / std::max(1.0f, atkMs * 0.001f * sr);
    const float decCoef = std::exp(-1.0f / std::max(0.001f, decMs * 0.001f * sr));

    // Three quick bursts ~10 ms apart, then a longer noise tail.
    // burstSamples lists trigger-relative sample positions where
    // the burst-envelope re-arms back to ~1.0; between bursts the
    // burst envelope decays at ~3 ms time-constant. The result is
    // a textured "kha-kha-kha-shhh" classic clap shape.
    const float burstTau = std::max(0.001f, 0.003f * sr);
    const float burstCoef = std::exp(-1.0f / burstTau);
    const int burstSamples[3] = {
        static_cast<int>(0.010f * sr),
        static_cast<int>(0.020f * sr),
        static_cast<int>(0.030f * sr),
    };

    const float pL = panL(kDrumPan[Clap]);
    const float pR = panR(kDrumPan[Clap]);

    // Resonant 2-pole bandpass biquad centred at baseHz (classic 808/909
    // clap sits around 1.0–1.8 kHz with Q ≈ 1.8). SR-invariant.
    const float bpHz  = std::min(baseHz, sr * 0.45f);
    const float w0    = 2.0f * 3.14159265f * bpHz / sr;
    const float sinW  = std::sin(w0), cosW = std::cos(w0);
    const float alpha = sinW / (2.0f * 1.8f);
    const float a0    = 1.0f + alpha;
    const float b0    = (sinW * 0.5f) / a0;
    const float a1    = (-2.0f * cosW) / a0;
    const float a2    = (1.0f - alpha) / a0;

    for (int i = 0; i < n; ++i) {
        if (v.stage == 0) {
            v.ampLevel += atkInc;
            if (v.ampLevel >= 1.0f) { v.ampLevel = 1.0f; v.stage = 1; }
        } else {
            v.ampLevel *= decCoef;
            if (v.ampLevel < 0.0001f) { v.active = false; return; }
        }
        // Burst envelope — phases[0] is the burst level. The clap's
        // signature "kha-kha-kha-shhh" texture comes from re-arming
        // this envelope to 1.0 at three preset sample offsets after
        // trigger, then letting it decay between bursts. After the
        // last burst, the noise-tail floor of 0.55 keeps the body
        // audible until the amp envelope fades out.
        if (v.justTriggered) {
            v.phases[0] = 1.0f;     // first burst is at age=0
            v.justTriggered = false;
        }
        for (int b = 0; b < 3; ++b)
            if (v.ageSamples == burstSamples[b]) v.phases[0] = 1.0f;
        v.phases[0] *= burstCoef;
        const float burstAmp = std::max(static_cast<float>(v.phases[0]), 0.55f);

        // White noise through DF-II Transposed bandpass biquad
        const float x = (randFloat() - 0.5f) * 2.0f;
        const float y = b0 * x + v.bpZ1;
        v.bpZ1 = -a1 * y + v.bpZ2;
        v.bpZ2 = -b0 * x - a2 * y;

        float out = y * 1.65f * burstAmp * v.ampLevel * v.velocity;
        out = drive(out, drv);
        outL[i] += out * pL;
        outR[i] += out * pR;
        ++v.ageSamples;
    }
}

void DrumSynth::renderTom(DrumVoice& v, float* outL, float* outR, int n,
                           int slot) {
    const int pBase = (slot == Tom1) ? pTom1Tune : pTom2Tune;
    // Tom1 sits low, Tom2 high — the tune ranges differ accordingly.
    const float lo = (slot == Tom1) ? 60.0f  : 110.0f;
    const float hi = (slot == Tom1) ? 220.0f : 380.0f;
    const float baseHz = tuneToHz(m_params[pBase + 0], lo, hi);
    const float atkMs  = m_params[pBase + 1];
    const float decMs  = m_params[pBase + 2];
    const float drv    = m_params[pBase + 3];
    const float bodyAmt = m_params[pBody];

    const float sr      = static_cast<float>(m_sampleRate);
    const float atkInc  = 1.0f / std::max(1.0f, atkMs * 0.001f * sr);
    const float decCoef = std::exp(-1.0f / std::max(0.001f, decMs * 0.001f * sr));
    const float pitchCoef = std::exp(-1.0f / std::max(0.001f, 0.060f * sr));

    const float pL = panL(kDrumPan[slot]);
    const float pR = panR(kDrumPan[slot]);
    const float stickCoef = std::exp(-1.0f / std::max(1.0f, 0.0018f * sr));

    for (int i = 0; i < n; ++i) {
        if (v.stage == 0) {
            v.ampLevel += atkInc;
            if (v.ampLevel >= 1.0f) { v.ampLevel = 1.0f; v.stage = 1; }
        } else {
            v.ampLevel *= decCoef;
            if (v.ampLevel < 0.0001f) { v.active = false; return; }
        }
        if (v.justTriggered) {
            v.phases[0] = 1.0f;   // pitch drop
            v.phases[1] = 0.0;    // sub phase
            v.phases[2] = 1.0f;   // stick transient
            v.justTriggered = false;
        } else {
            v.phases[0] *= pitchCoef;
            v.phases[2] *= stickCoef;
        }
        const double freq = baseHz * (1.0f + static_cast<float>(v.phases[0]) * 0.4f);
        v.phase0 += freq / m_sampleRate;
        if (v.phase0 >= 1.0) v.phase0 -= 1.0;
        v.phases[1] += (baseHz * 0.5) / m_sampleRate;
        if (v.phases[1] >= 1.0) v.phases[1] -= 1.0;

        const float ph = static_cast<float>(v.phase0) * 6.2831853f;
        const float sine = std::sin(ph);
        const float sub = std::sin(static_cast<float>(v.phases[1]) * 6.2831853f);
        const float thump = (randFloat() - 0.5f) * 0.14f;
        float out = (sine + bodyAmt * (0.28f * std::sin(ph * 2.0f)
                                     + 0.18f * sub)
                     + thump * static_cast<float>(v.phases[2]))
                  * v.ampLevel * v.velocity;
        out = drive(out, drv);
        outL[i] += out * pL;
        outR[i] += out * pR;
        ++v.ageSamples;
    }
}

void DrumSynth::renderHiHat(DrumVoice& v, float* outL, float* outR, int n,
                             bool open, int slot) {
    const int pBase = open ? pOHHTune : pCHHTune;
    const float tune   = m_params[pBase + 0];
    // 6-oscillator metallic cluster in the classic TR-808 180–450 Hz base range
    // (produces a dense inharmonic spectrum well below Nyquist), then carved by
    // a resonant 2-pole high-pass biquad at 5.5–10.5 kHz.
    const float baseHz = tuneToHz(tune, 180.0f, 450.0f);
    const float hpHz   = std::min(tuneToHz(tune, 5500.0f, 10500.0f),
                                  static_cast<float>(m_sampleRate) * 0.44f);
    const float atkMs  = m_params[pBase + 1];
    const float decMs  = m_params[pBase + 2];
    const float drv    = m_params[pBase + 3];

    const float sr        = static_cast<float>(m_sampleRate);
    const float atkInc    = 1.0f / std::max(1.0f, atkMs * 0.001f * sr);
    const float decCoef   = std::exp(-1.0f / std::max(0.001f, decMs * 0.001f * sr));
    const float chokeCoef = std::exp(-1.0f / std::max(1.0f, 0.0025f * sr));

    // 2-pole high-pass biquad (Q = 1.1 for crisp metallic sizzle, zero mud)
    const float w0    = 2.0f * 3.14159265f * hpHz / sr;
    const float sinW  = std::sin(w0), cosW = std::cos(w0);
    const float alpha = sinW / (2.0f * 1.1f);
    const float a0    = 1.0f + alpha;
    const float b0    = ((1.0f + cosW) * 0.5f) / a0;
    const float b1    = -(1.0f + cosW) / a0;
    const float b2    = b0;
    const float a1    = (-2.0f * cosW) / a0;
    const float a2    = (1.0f - alpha) / a0;

    const float pL = panL(kDrumPan[slot]);
    const float pR = panR(kDrumPan[slot]);

    double inc[6];
    for (int p = 0; p < 6; ++p)
        inc[p] = baseHz * kHiHatRatios[p] / m_sampleRate;

    v.justTriggered = false;

    for (int i = 0; i < n; ++i) {
        if (v.choking) {
            v.ampLevel *= chokeCoef;
            if (v.ampLevel < 0.0001f) { v.active = false; v.choking = false; return; }
        } else if (v.stage == 0) {
            v.ampLevel += atkInc;
            if (v.ampLevel >= 1.0f) { v.ampLevel = 1.0f; v.stage = 1; }
        } else {
            v.ampLevel *= decCoef;
            if (v.ampLevel < 0.0001f) { v.active = false; return; }
        }
        // Sum 6 inharmonic square waves + touch of white noise BEFORE the HPF
        // so both metallic partials and air are cleanly high-passed (zero rumble).
        float sum = 0.0f;
        for (int p = 0; p < 6; ++p) {
            v.phases[p] += inc[p];
            if (v.phases[p] >= 1.0) v.phases[p] -= 1.0;
            sum += (v.phases[p] < 0.5) ? 1.0f : -1.0f;
        }
        const float raw = sum * 0.16f + (randFloat() - 0.5f) * 0.45f;

        // DF-II Transposed 2-pole HPF
        const float hp = b0 * raw + v.bpZ1;
        v.bpZ1 = b1 * raw - a1 * hp + v.bpZ2;
        v.bpZ2 = b2 * raw - a2 * hp;

        float out = hp * 1.15f * v.ampLevel * v.velocity;
        out = drive(out, drv);
        outL[i] += out * pL;
        outR[i] += out * pR;
        ++v.ageSamples;
    }
}

void DrumSynth::renderTambourine(DrumVoice& v, float* outL, float* outR, int n) {
    const float tune   = m_params[pTambTune];
    const float baseHz = tuneToHz(tune, 2600.0f, 5200.0f);
    const float hpHz   = std::min(tuneToHz(tune, 4500.0f, 8500.0f),
                                  static_cast<float>(m_sampleRate) * 0.44f);
    const float atkMs  = m_params[pTambAttack];
    const float decMs  = m_params[pTambDecay];
    const float drv    = m_params[pTambDrive];

    const float sr      = static_cast<float>(m_sampleRate);
    const float atkInc  = 1.0f / std::max(1.0f, atkMs * 0.001f * sr);
    const float decCoef = std::exp(-1.0f / std::max(0.001f, decMs * 0.001f * sr));

    // 2-pole HPF for the bead noise so there is no low/mid mud
    const float w0    = 2.0f * 3.14159265f * hpHz / sr;
    const float sinW  = std::sin(w0), cosW = std::cos(w0);
    const float alpha = sinW / (2.0f * 0.85f);
    const float a0    = 1.0f + alpha;
    const float b0    = ((1.0f + cosW) * 0.5f) / a0;
    const float b1    = -(1.0f + cosW) / a0;
    const float b2    = b0;
    const float a1    = (-2.0f * cosW) / a0;
    const float a2    = (1.0f - alpha) / a0;

    const float pL = panL(kDrumPan[Tambourine]);
    const float pR = panR(kDrumPan[Tambourine]);

    double inc[4];
    for (int p = 0; p < 4; ++p) {
        const double hz = std::min(static_cast<double>(baseHz * kTambRatios[p]),
                                   m_sampleRate * 0.42);
        inc[p] = hz / m_sampleRate;
    }

    v.justTriggered = false;

    for (int i = 0; i < n; ++i) {
        if (v.stage == 0) {
            v.ampLevel += atkInc;
            if (v.ampLevel >= 1.0f) { v.ampLevel = 1.0f; v.stage = 1; }
        } else {
            v.ampLevel *= decCoef;
            if (v.ampLevel < 0.0001f) { v.active = false; return; }
        }
        // 4 inharmonic jingle sines
        float sum = 0.0f;
        for (int p = 0; p < 4; ++p) {
            v.phases[p] += inc[p];
            if (v.phases[p] >= 1.0) v.phases[p] -= 1.0;
            sum += std::sin(static_cast<float>(v.phases[p]) * 6.2831853f);
        }
        sum *= 0.22f;

        // High-passed bright noise — the tambourine's shimmer beads
        const float x = (randFloat() - 0.5f) * 2.0f;
        const float hpNoise = b0 * x + v.bpZ1;
        v.bpZ1 = b1 * x - a1 * hpNoise + v.bpZ2;
        v.bpZ2 = b2 * x - a2 * hpNoise;

        float out = (sum * 0.45f + hpNoise * 0.65f) * v.ampLevel * v.velocity;
        out = drive(out, drv);
        outL[i] += out * pL;
        outR[i] += out * pR;
        ++v.ageSamples;
    }
}

void DrumSynth::process(float* buffer, int numFrames, int numChannels,
                         const midi::MidiBuffer& midi) {
    if (m_bypassed) return;
    const bool stereo = (numChannels > 1);

    // ── Process MIDI ──
    // We don't sample-accurate-step each event because drum DSP is
    // already coarse-grained (envelopes are ms-scale, not sample-
    // accurate). All events for the block fire at block start; that
    // matches every classic drum machine and keeps the renderer
    // routines simple.
    for (int i = 0; i < midi.count(); ++i) {
        const auto& msg = midi[i];
        if (msg.isNoteOn() && msg.velocity > 0) {
            const int slot = slotForNote(msg.note);
            if (slot >= 0) noteOn(slot, velocityToGain(msg.velocity));
        } else if (msg.isNoteOff()) {
            // intentional no-op — drums are one-shot
        } else if (msg.isCC() && msg.ccNumber == 123) {
            // All Notes Off: silence everything immediately. Count
            // active voices first so the log line is informative
            // (and skip the log entirely if nothing was playing).
            int silenced = 0;
            for (auto& vv : m_voices) if (vv.active) { vv.active = false; ++silenced; }
            // Flush the oversampling decimator too so the panic is truly
            // immediate — otherwise its FIR delay line would bleed the last
            // few samples of the killed voices into the next block.
            m_decL.reset();
            m_decR.reset();
            if (silenced > 0)
                LOG_INFO("DrumSynth", "All Notes Off (CC 123) — silenced %d voice%s",
                         silenced, silenced == 1 ? "" : "s");
        }
    }

    // ── Render each active drum into the output buffer ──
    //
    // Member-owned scratch buffers were sized at init() against the
    // host's m_maxBlockSize contract; if the host violates that
    // contract (sends a bigger block than it promised) we log once
    // and bail rather than write past the end of the vector.
    if (numFrames > static_cast<int>(m_scratchL.size())) {
        if (!m_oversizedBlockWarned) {
            LOG_WARN("DrumSynth",
                "process called with numFrames=%d but scratch sized for %zu — "
                "host is exceeding the m_maxBlockSize contract. Block dropped.",
                numFrames, m_scratchL.size());
            m_oversizedBlockWarned = true;
        }
        return;
    }

    // ── 2× oversampled path ──
    //
    // Render the whole kit at twice the host rate, then half-band-decimate
    // back down. Doubling m_sampleRate while doubling the frame count keeps
    // every envelope/oscillator increment (all derived from sr) musically
    // identical — only the per-sample resolution changes — so the per-drum
    // tanh `drive` saturators produce harmonics that stay below the 2×
    // Nyquist and get filtered out before they could fold back as aliasing.
    if (m_params[pOversample] > 0.5f) {
        const int osN = numFrames * 2;
        std::memset(m_osScratchL.data(), 0, static_cast<size_t>(osN) * sizeof(float));
        std::memset(m_osScratchR.data(), 0, static_cast<size_t>(osN) * sizeof(float));

        const double baseSr = m_sampleRate;
        m_sampleRate = baseSr * 2.0;
        renderActiveVoices(m_osScratchL.data(), m_osScratchR.data(), osN);
        m_sampleRate = baseSr;

        const float* osL = m_osScratchL.data();
        const float* osR = m_osScratchR.data();
        for (int i = 0; i < numFrames; ++i) {
            const float l = m_decL.process(osL[2 * i], osL[2 * i + 1]);
            const float r = m_decR.process(osR[2 * i], osR[2 * i + 1]);
            buffer[i * numChannels] += l;
            if (stereo) buffer[i * numChannels + 1] += r;
        }
        return;
    }

    // ── Base-rate path ──
    // Zero the scratch (we ADD to it, matching the Instrument
    // convention that process() is additive into `buffer`).
    std::memset(m_scratchL.data(), 0, static_cast<size_t>(numFrames) * sizeof(float));
    std::memset(m_scratchR.data(), 0, static_cast<size_t>(numFrames) * sizeof(float));
    renderActiveVoices(m_scratchL.data(), m_scratchR.data(), numFrames);

    for (int i = 0; i < numFrames; ++i) {
        buffer[i * numChannels] += m_scratchL[i];
        if (stereo) buffer[i * numChannels + 1] += m_scratchR[i];
    }
}

void DrumSynth::renderActiveVoices(float* outL, float* outR, int n) {
    for (int slot = 0; slot < kNumDrums; ++slot) {
        auto& v = m_voices[slot];
        if (!v.active) continue;
        switch (slot) {
            case Kick:       renderKick(v, outL, outR, n); break;
            case Snare:      renderSnare(v, outL, outR, n); break;
            case Clap:       renderClap(v, outL, outR, n); break;
            case Tom1:
            case Tom2:       renderTom(v, outL, outR, n, slot); break;
            case ClosedHH:   renderHiHat(v, outL, outR, n, false, slot); break;
            case OpenHH:     renderHiHat(v, outL, outR, n, true,  slot); break;
            case Tambourine: renderTambourine(v, outL, outR, n); break;
        }
    }
}

} // namespace instruments
} // namespace yawn
