#pragma once

// MultiDelay — ten delay algorithms in one device:
//   Digital, Tape, BBD, Ping-Pong, Multitap, Reverse, Diffuse,
//   Pitch, Dub, Sync.
//
// Ported/adapted from the Michanisma DSP engine (same author), then
// fitted to YAWN's insert-effect model: the algorithm renders wet
// stereo into a preallocated side buffer and the effect blends it with
// the dry signal using the Mix parameter. Type changes crossfade over
// 25 ms and reset state at the block boundary, so no allocation or
// click occurs on the audio thread.
//
// Type-specific UI: the Time knob becomes a musical Division selector
// for Sync; Mod becomes Pitch / Pattern / Resonance / Duck where the
// algorithm gives it a different meaning. Those schema changes are
// advertised through parameterLayoutRevision() so the detail panel can
// rebuild labels/ranges live.

#include "effects/AudioEffect.h"
#include "effects/Biquad.h"
#include "effects/MultiFxDsp.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace yawn {
namespace effects {

class MultiDelay : public AudioEffect {
public:
    enum Param {
        kType = 0,
        kTime,
        kFeedback,
        kTone,
        kMod,
        kMix,
        kParamCount
    };

    enum Type : int {
        Digital = 0, Tape, Bbd, PingPong, Multitap,
        Reverse, Diffuse, Pitch, Dub, Sync, TypeCount
    };

    const char* name() const override { return "Multi Delay"; }
    const char* id()   const override { return "multidelay"; }

    void init(double sampleRate, int maxBlockSize) override;
    void reset() override;
    void process(float* buffer, int numFrames, int numChannels) override;

    int parameterCount() const override { return kParamCount; }
    const ParameterInfo& parameterInfo(int index) const override;
    float getParameter(int index) const override;
    void setParameter(int index, float value) override;

    // Changes whenever the dynamic parameter schema changes (Type).
    uint32_t parameterLayoutRevision() const override {
        return 1u + static_cast<uint32_t>(currentType());
    }

    void setTempo(double bpm, double, bool) override {
        if (bpm > 0.0) m_bpm = static_cast<float>(bpm);
    }

    static float timeSeconds(int type, float t);
    static int syncIndex(float t);
    static float syncMultiplier(int idx);
    static const char* syncLabel(int idx);
    static int pitchSemis(float mod);

private:
    int currentType() const {
        return std::clamp(static_cast<int>(std::lround(m_params[kType])),
                          0, TypeCount - 1);
    }

    float timeNorm() const { return multifx::clamp01(m_params[kTime]); }
    float modNorm()  const { return multifx::clamp01(m_params[kMod]); }

    void resetState();

    double m_sr = 48000.0;
    float  m_bpm = 120.0f;
    int    m_cap = 0;
    int    m_type = 0;
    int    m_pending = -1;
    float  m_fade = 1.0f;
    int    m_fadeDir = 0;
    bool   m_fresh = true;

    std::vector<float> m_lineL, m_lineR;
    int m_write = 0;

    float m_curDelayL = 0.0f, m_curDelayR = 0.0f;
    float m_toneL = 0.0f, m_toneR = 0.0f;
    float m_bbd1L = 0.0f, m_bbd2L = 0.0f;
    float m_bbd1R = 0.0f, m_bbd2R = 0.0f;
    float m_wowPhase = 0.0f, m_flutterPhase = 0.0f, m_modPhase = 0.0f;

    multifx::Allpass m_apL[4], m_apR[4];
    multifx::PitchShifter m_pitchL, m_pitchR;
    Biquad m_bumpLoL, m_bumpHiL, m_bumpLoR, m_bumpHiR;
    multifx::Svf m_dubL, m_dubR;

    struct RevGrain {
        bool active = false;
        int age = 0;
        int len = 0;
        int start = 0;
    };
    RevGrain m_rev[4];
    int m_revSpawn = 0;

    float m_duckEnv = 0.0f;
    uint32_t m_noise = 0x9e3779b9u;

    float m_params[kParamCount] = {
        0.0f,   // Type = Digital
        0.35f,  // Time (normalised)
        0.35f,  // Feedback
        0.70f,  // Tone
        0.0f,   // Mod (normalised)
        0.30f   // Mix
    };
};

} // namespace effects
} // namespace yawn
