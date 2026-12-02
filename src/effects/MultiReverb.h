#pragma once

// MultiReverb — ten reverb algorithms in one device:
//   Room, Hall, Plate, Chamber, Cathedral, Spring, Shimmer, Gated,
//   Reverse, Cloud.
//
// Ported/adapted from the Michanisma DSP engine (same author), fitted
// to YAWN's insert-effect model. Type changes crossfade over 25 ms and
// reset at a block boundary; buffers are allocated in init() only.
//
// The UI schema is type-aware: Decay is exposed in real RT60 seconds
// (range changes per algorithm), Pre-Delay in milliseconds (range
// changes per algorithm), and the algorithm list is a StepSelector.
// parameterLayoutRevision() lets the detail panel rebuild the strip
// when Type changes.

#include "effects/AudioEffect.h"
#include "effects/MultiFxDsp.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace yawn {
namespace effects {

class MultiReverb : public AudioEffect {
public:
    enum Param {
        kType = 0,
        kSize,
        kDecay,
        kDamp,
        kPreDelay,
        kMix,
        kParamCount
    };

    enum Type : int {
        Room = 0, Hall, Plate, Chamber, Cathedral,
        Spring, Shimmer, Gated, Reverse, Cloud, TypeCount
    };

    const char* name() const override { return "Multi Reverb"; }
    const char* id()   const override { return "multireverb"; }

    void init(double sampleRate, int maxBlockSize) override;
    void reset() override;
    void process(float* buffer, int numFrames, int numChannels) override;

    int parameterCount() const override { return kParamCount; }
    const ParameterInfo& parameterInfo(int index) const override;
    float getParameter(int index) const override;
    void setParameter(int index, float value) override;

    uint32_t parameterLayoutRevision() const override {
        return 1u + static_cast<uint32_t>(currentType());
    }

    static float rt60(int type, float decay);
    static float predelayMaxMs(int type);

private:
    static constexpr int kFdn = 8;

    struct CloudGrain {
        bool active = false;
        int age = 0;
        int len = 0;
        float pos = 0.0f;
        float rate = 1.0f;
        float panL = 0.707f, panR = 0.707f;
    };
    struct RevGrain {
        bool active = false;
        int age = 0;
        int len = 0;
        int start = 0;
    };

    int currentType() const {
        return std::clamp(static_cast<int>(std::lround(m_params[kType])),
                          0, TypeCount - 1);
    }
    float decayNorm() const { return multifx::clamp01(m_params[kDecay]); }

    void resetState();
    void configureFdn(int type);
    void configurePlate(int type);
    void processFdn(float inL, float inR, float dampCoef,
                    float& outL, float& outR);
    void processPlate(float inL, float inR, float dampCoef,
                      float& outL, float& outR);
    void processSpring(float inL, float inR, float dampCoef,
                       float& outL, float& outR);
    void reverseGrains(float inL, float inR);
    void cloudGrains(float inL, float inR, float& outL, float& outR);
    float frand();

    double m_sr = 48000.0;
    int    m_type = 0;
    int    m_pending = -1;
    float  m_fade = 1.0f;
    int    m_fadeDir = 0;
    bool   m_fresh = true;

    float m_curSize = 0.6f, m_curDecay = 0.55f;
    float m_curDamp = 0.5f, m_curRet = 0.5f;
    float m_preSamples = 0.0f;

    int m_preMax = 0;
    std::vector<float> m_preL, m_preR;
    int m_preWrite = 0;

    int m_fdnCap = 0;
    std::vector<float> m_fdn[kFdn];
    int m_fdnWrite[kFdn] = {};
    int m_fdnLen[kFdn] = {};
    float m_fdnDamp[kFdn] = {};
    float m_fdnGain[kFdn] = {};
    float m_fdnPhase[kFdn] = {};

    multifx::Allpass m_diffL[4], m_diffR[4];

    int m_plateCap = 0;
    std::vector<float> m_plateL1, m_plateL2, m_plateR1, m_plateR2;
    int m_plateW[4] = {};
    int m_plateLen[4] = {};
    multifx::Allpass m_plateApL[2], m_plateApR[2];
    float m_plateFbL = 0.0f, m_plateFbR = 0.0f;
    float m_plateDampL = 0.0f, m_plateDampR = 0.0f;
    float m_platePhase = 0.0f;
    float m_plateGain = 0.8f;

    multifx::Allpass m_springAp[6];
    int m_springCap = 0;
    std::vector<float> m_springL, m_springR;
    int m_springWriteL = 0, m_springWriteR = 0;
    int m_springLenL = 0, m_springLenR = 0;
    float m_springFb = 0.7f, m_springPhase = 0.0f;
    float m_springDampL = 0.0f, m_springDampR = 0.0f;

    multifx::PitchShifter m_shimmerL, m_shimmerR;
    float m_shimmerFbL = 0.0f, m_shimmerFbR = 0.0f;

    int m_grainCap = 0;
    std::vector<float> m_grainL, m_grainR;
    int m_grainWrite = 0;

    CloudGrain m_cloud[8];
    int m_cloudSpawn = 0;
    RevGrain m_rev[4];
    int m_revSpawn = 0;
    float m_revL = 0.0f, m_revR = 0.0f;
    float m_cloudLastL = 0.0f, m_cloudLastR = 0.0f;

    float m_gateEnv = 0.0f, m_gateTarget = 0.0f;
    int m_gateHold = 0;
    float m_dcL = 0.0f, m_dcR = 0.0f;
    uint32_t m_rng = 0x1234567u;

    float m_params[kParamCount] = {
        0.0f,   // Type = Room
        0.60f,  // Size (normalised)
        0.55f,  // Decay (normalised -> RT60 by type)
        0.50f,  // Damp
        0.15f,  // Pre-Delay (normalised -> ms by type)
        0.30f   // Mix
    };
};

} // namespace effects
} // namespace yawn
