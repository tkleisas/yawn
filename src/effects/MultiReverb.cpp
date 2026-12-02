#include "effects/MultiReverb.h"

namespace yawn {
namespace effects {

using multifx::clamp01;
using multifx::kPi;
using multifx::readRing;

namespace {

const char* const kTypeLabels[MultiReverb::TypeCount] = {
    "Room", "Hall", "Plate", "Chamber", "Cathedral",
    "Spring", "Shimmer", "Gated", "Reverse", "Cloud"
};

} // namespace

float MultiReverb::rt60(int type, float decay) {
    float lo = 0.8f, hi = 6.0f;
    switch (static_cast<Type>(std::clamp(type, 0, TypeCount - 1))) {
        case Room:      lo = 0.25f; hi = 2.2f;  break;
        case Hall:      lo = 1.0f;  hi = 9.0f;  break;
        case Plate:     lo = 0.8f;  hi = 8.0f;  break;
        case Chamber:   lo = 0.55f; hi = 4.5f;  break;
        case Cathedral: lo = 2.5f;  hi = 16.0f; break;
        case Spring:    lo = 0.4f;  hi = 3.0f;  break;
        case Shimmer:   lo = 1.5f;  hi = 10.0f; break;
        case Gated:     lo = 0.30f; hi = 2.0f;  break;
        case Reverse:   lo = 1.0f;  hi = 7.0f;  break;
        case Cloud:     lo = 1.0f;  hi = 8.0f;  break;
        default: break;
    }
    return lo * std::pow(hi / lo, clamp01(decay));
}

float MultiReverb::predelayMaxMs(int type) {
    switch (static_cast<Type>(std::clamp(type, 0, TypeCount - 1))) {
        case Room:      return 35.0f;
        case Hall:      return 100.0f;
        case Plate:     return 55.0f;
        case Chamber:   return 50.0f;
        case Cathedral: return 220.0f;
        case Spring:    return 30.0f;
        case Shimmer:   return 120.0f;
        case Gated:     return 35.0f;
        case Reverse:   return 60.0f;
        case Cloud:     return 140.0f;
        default:        return 40.0f;
    }
}

void MultiReverb::init(double sampleRate, int maxBlockSize) {
    m_sampleRate = sampleRate;
    m_maxBlockSize = maxBlockSize;
    m_sr = sampleRate > 8000.0 ? sampleRate : 48000.0;
    const float scale = float(m_sr / 44100.0);

    m_preMax = std::max(16384, static_cast<int>(std::ceil(m_sr * 0.50)));
    m_preL.assign(size_t(m_preMax), 0.0f);
    m_preR.assign(size_t(m_preMax), 0.0f);

    m_fdnCap = std::max(8192, static_cast<int>(std::ceil(m_sr * 0.17)));
    for (int i = 0; i < kFdn; ++i)
        m_fdn[i].assign(size_t(m_fdnCap), 0.0f);

    static const int kDiff[4] = {142, 107, 379, 277};
    for (int i = 0; i < 4; ++i) {
        m_diffL[i].resize(std::max(8, int(float(kDiff[i]) * scale)));
        m_diffR[i].resize(std::max(8, int(float(kDiff[i] + 23) * scale)));
    }

    m_plateCap = m_fdnCap;
    m_plateL1.assign(size_t(m_plateCap), 0.0f);
    m_plateL2.assign(size_t(m_plateCap), 0.0f);
    m_plateR1.assign(size_t(m_plateCap), 0.0f);
    m_plateR2.assign(size_t(m_plateCap), 0.0f);
    static const int kPlateApL[2] = {672, 1800};
    static const int kPlateApR[2] = {908, 2656};
    for (int i = 0; i < 2; ++i) {
        m_plateApL[i].resize(std::max(8, int(float(kPlateApL[i]) * scale)));
        m_plateApR[i].resize(std::max(8, int(float(kPlateApR[i]) * scale)));
    }

    m_springCap = m_fdnCap;
    static const int kSpringAp[6] = {37, 53, 71, 97, 131, 173};
    for (int i = 0; i < 6; ++i)
        m_springAp[i].resize(std::max(8, int(float(kSpringAp[i]) * scale)));
    m_springL.assign(size_t(m_springCap), 0.0f);
    m_springR.assign(size_t(m_springCap), 0.0f);

    const int shimBuf = std::max(8192, static_cast<int>(m_sr * 0.20));
    const int shimGrain = std::max(256,
        static_cast<int>(m_sr * (2048.0 / 48000.0)));
    m_shimmerL.prepare(shimBuf, shimGrain);
    m_shimmerR.prepare(shimBuf, shimGrain);
    m_shimmerL.setRate(2.0f);
    m_shimmerR.setRate(2.0f);

    m_grainCap = std::max(98304, static_cast<int>(std::ceil(m_sr * 2.10)));
    m_grainL.assign(size_t(m_grainCap), 0.0f);
    m_grainR.assign(size_t(m_grainCap), 0.0f);

    m_type = currentType();
    m_pending = -1;
    m_fade = 1.0f;
    m_fadeDir = 0;
    m_fresh = true;
    m_curSize = clamp01(m_params[kSize]);
    m_curDecay = decayNorm();
    m_curDamp = clamp01(m_params[kDamp]);
    m_curRet = 0.5f;
    m_preSamples = 0.0f;
    resetState();
}

void MultiReverb::reset() {
    resetState();
    m_type = currentType();
    m_pending = -1;
    m_fade = 1.0f;
    m_fadeDir = 0;
    m_fresh = true;
    m_curSize = clamp01(m_params[kSize]);
    m_curDecay = decayNorm();
    m_curDamp = clamp01(m_params[kDamp]);
    m_curRet = 0.5f;
    m_preSamples = 0.0f;
}

void MultiReverb::resetState() {
    std::fill(m_preL.begin(), m_preL.end(), 0.0f);
    std::fill(m_preR.begin(), m_preR.end(), 0.0f);
    m_preWrite = 0;
    for (int i = 0; i < kFdn; ++i) {
        std::fill(m_fdn[i].begin(), m_fdn[i].end(), 0.0f);
        m_fdnWrite[i] = 0;
        m_fdnDamp[i] = 0.0f;
        m_fdnPhase[i] = 0.03f * float(i);
    }
    for (int i = 0; i < 4; ++i) {
        m_diffL[i].reset();
        m_diffR[i].reset();
    }
    std::fill(m_plateL1.begin(), m_plateL1.end(), 0.0f);
    std::fill(m_plateL2.begin(), m_plateL2.end(), 0.0f);
    std::fill(m_plateR1.begin(), m_plateR1.end(), 0.0f);
    std::fill(m_plateR2.begin(), m_plateR2.end(), 0.0f);
    for (int i = 0; i < 4; ++i) m_plateW[i] = 0;
    m_plateApL[0].reset();
    m_plateApL[1].reset();
    m_plateApR[0].reset();
    m_plateApR[1].reset();
    m_plateFbL = m_plateFbR = 0.0f;
    m_plateDampL = m_plateDampR = 0.0f;
    m_platePhase = 0.0f;
    for (int i = 0; i < 6; ++i) m_springAp[i].reset();
    std::fill(m_springL.begin(), m_springL.end(), 0.0f);
    std::fill(m_springR.begin(), m_springR.end(), 0.0f);
    m_springWriteL = m_springWriteR = 0;
    m_springPhase = 0.0f;
    m_springDampL = m_springDampR = 0.0f;
    m_springFb = 0.7f;
    m_shimmerL.reset();
    m_shimmerR.reset();
    m_shimmerFbL = m_shimmerFbR = 0.0f;
    std::fill(m_grainL.begin(), m_grainL.end(), 0.0f);
    std::fill(m_grainR.begin(), m_grainR.end(), 0.0f);
    m_grainWrite = 0;
    for (auto& g : m_cloud) g = CloudGrain{};
    m_cloudSpawn = 0;
    m_cloudLastL = m_cloudLastR = 0.0f;
    for (auto& g : m_rev) g = RevGrain{};
    m_revSpawn = 0;
    m_revL = m_revR = 0.0f;
    m_gateEnv = m_gateTarget = 0.0f;
    m_gateHold = 0;
    m_dcL = m_dcR = 0.0f;
    m_rng = 0x1234567u;
}

const ParameterInfo& MultiReverb::parameterInfo(int index) const {
    static thread_local ParameterInfo infos[kParamCount];
    const int type = currentType();
    const float decayLo = rt60(type, 0.0f);
    const float decayHi = rt60(type, 1.0f);
    const float decayDefault = rt60(type, 0.55f);
    const float preMax = predelayMaxMs(type);

    infos[kType] = ParameterInfo{
        "Type", 0.0f, float(TypeCount - 1), 0.0f, "", false, false,
        WidgetHint::StepSelector, kTypeLabels, TypeCount, nullptr};
    infos[kSize] = ParameterInfo{
        "Size", 0.0f, 1.0f, 0.60f, "", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};
    infos[kDecay] = ParameterInfo{
        "Decay", decayLo, decayHi, decayDefault, "s", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};
    infos[kDamp] = ParameterInfo{
        "Damp", 0.0f, 1.0f, 0.50f, "", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};
    infos[kPreDelay] = ParameterInfo{
        "Pre-Delay", 0.0f, preMax, preMax * 0.15f, "ms", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};
    infos[kMix] = ParameterInfo{
        "Mix", 0.0f, 1.0f, 0.30f, "", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};

    return infos[std::clamp(index, 0, kParamCount - 1)];
}

float MultiReverb::getParameter(int index) const {
    if (index == kType) return m_params[kType];
    if (index == kDecay) {
        return rt60(currentType(), decayNorm());
    }
    if (index == kPreDelay) {
        return clamp01(m_params[kPreDelay]) * predelayMaxMs(currentType());
    }
    if (index >= 0 && index < kParamCount) return m_params[index];
    return 0.0f;
}

void MultiReverb::setParameter(int index, float value) {
    if (index < 0 || index >= kParamCount) return;

    if (index == kType) {
        m_params[kType] = std::clamp(
            std::round(value), 0.0f, float(TypeCount - 1));
        return;
    }
    if (index == kDecay) {
        const int type = currentType();
        const float lo = rt60(type, 0.0f);
        const float hi = rt60(type, 1.0f);
        const float v = std::clamp(value, lo, hi);
        m_params[kDecay] = clamp01(
            std::log(v / lo) / std::log(hi / lo));
        return;
    }
    if (index == kPreDelay) {
        const float maxMs = predelayMaxMs(currentType());
        m_params[kPreDelay] = clamp01(value / std::max(1e-6f, maxMs));
        return;
    }
    m_params[index] = clamp01(value);
}

void MultiReverb::process(float* buffer, int numFrames, int numChannels) {
    if (m_bypassed || numFrames <= 0 || m_preL.empty() || numChannels <= 0)
        return;

    const int want = currentType();
    if (m_fresh) {
        m_type = want;
        m_fresh = false;
        resetState();
    }

    if (want == m_type) {
        if (m_fadeDir < 0) {
            m_pending = -1;
            m_fadeDir = 1;
        }
    } else if (want != m_pending) {
        m_pending = want;
        m_fadeDir = -1;
    }

    float fade = m_fade;
    float fadeTarget = m_fade;
    bool switchAfter = false;
    if (m_fadeDir < 0) {
        fadeTarget = m_fade - float(numFrames) / float(0.025 * m_sr);
        if (fadeTarget <= 0.0f) {
            fadeTarget = 0.0f;
            switchAfter = true;
        }
    } else if (m_fadeDir > 0) {
        fadeTarget = m_fade + float(numFrames) / float(0.025 * m_sr);
        if (fadeTarget >= 1.0f) {
            fadeTarget = 1.0f;
            m_fadeDir = 0;
        }
    }
    const float fadeStep = (fadeTarget - m_fade) / float(numFrames);
    m_fade = fadeTarget;

    m_curSize += (clamp01(m_params[kSize]) - m_curSize) * 0.05f;
    m_curDecay += (decayNorm() - m_curDecay) * 0.05f;
    m_curDamp += (clamp01(m_params[kDamp]) - m_curDamp) * 0.05f;

    const int type = m_type;
    const float sr = float(m_sr);
    const float mix = clamp01(m_params[kMix]);
    const float dryGain = 1.0f - mix;

    float typeGain = 3.0f;
    if (type == Cloud) typeGain = 12.0f;
    else if (type == Room) typeGain = 3.5f;
    else if (type == Plate) typeGain = 3.0f;
    else if (type == Cathedral) typeGain = 2.4f;
    else if (type == Shimmer) typeGain = 2.6f;

    const float wetBase = mix * m_curRet * typeGain;
    const float dampCoef = 1.0f - std::exp(
        -2.0f * kPi * (18000.0f * std::pow(0.035f, m_curDamp)) / sr);
    const float dcCoef = 1.0f - std::exp(-2.0f * kPi * 18.0f / sr);

    const float preMaxMs = predelayMaxMs(type);
    const float preTarget = clamp01(m_params[kPreDelay]) * preMaxMs * 0.001f * sr;

    configureFdn(type);
    configurePlate(type);

    const float gateSeconds = 0.05f + 0.60f * m_curDecay;
    const float gateAttack = 1.0f - std::exp(-1.0f / (0.0015f * sr));
    const float gateRelease = 1.0f - std::exp(-1.0f / (0.020f * sr));

    for (int i = 0; i < numFrames; ++i) {
        m_preSamples += (preTarget - m_preSamples) * 0.0008f;
        float preDelay = m_preSamples;
        preDelay = std::clamp(preDelay, 0.0f, float(m_preMax - 2));

        const float inLv = buffer[i * numChannels];
        const float inRv = (numChannels > 1)
            ? buffer[i * numChannels + 1] : inLv;

        m_preL[size_t(m_preWrite)] = inLv;
        m_preR[size_t(m_preWrite)] = inRv;
        const float dryPreL = readRing(m_preL, float(m_preWrite) - preDelay);
        const float dryPreR = readRing(m_preR, float(m_preWrite) - preDelay);
        m_preWrite = (m_preWrite + 1) % m_preMax;

        float wetL = 0.0f, wetR = 0.0f;

        if (type == Spring) {
            processSpring(dryPreL, dryPreR, dampCoef, wetL, wetR);
        } else if (type == Plate) {
            float l = dryPreL, r = dryPreR;
            for (int k = 0; k < 4; ++k) {
                l = m_diffL[k].process(l, 0.72f);
                r = m_diffR[k].process(r, 0.72f);
            }
            processPlate(l * 0.7f, r * 0.7f, dampCoef, wetL, wetR);
        } else {
            float l = dryPreL, r = dryPreR;

            if (type == Reverse) {
                reverseGrains(l, r);
                l = m_revL * 0.8f;
                r = m_revR * 0.8f;
            } else if (type == Cloud) {
                cloudGrains(dryPreL, dryPreR, l, r);
                l *= 0.8f;
                r *= 0.8f;
            }

            for (int k = 0; k < 4; ++k) {
                l = m_diffL[k].process(l, 0.72f);
                r = m_diffR[k].process(r, 0.72f);
            }

            if (type == Shimmer) {
                l += m_shimmerFbL;
                r += m_shimmerFbR;
            }

            processFdn(l * 0.65f, r * 0.65f, dampCoef, wetL, wetR);

            float early = 0.0f;
            if (type == Room) early = 1.0f;
            else if (type == Chamber) early = 0.55f;
            else if (type == Cathedral) early = 0.35f;
            if (early > 0.0f) {
                static const float kTapMs[6] = {
                    7.0f, 11.0f, 13.0f, 17.0f, 23.0f, 29.0f
                };
                static const float kTapGain[6] = {
                    0.50f, -0.34f, 0.26f, -0.19f, 0.14f, -0.10f
                };
                float el = 0.0f, er = 0.0f;
                for (int k = 0; k < 6; ++k) {
                    const float tap = kTapMs[k] * 0.001f * sr;
                    el += readRing(m_preL, float(m_preWrite) - tap) *
                          kTapGain[k];
                    er += readRing(m_preR, float(m_preWrite) - tap) *
                          kTapGain[k];
                }
                wetL += el * early * 0.55f;
                wetR += er * early * 0.55f;
            }

            if (type == Shimmer) {
                m_shimmerFbL = m_shimmerL.process(wetL) * 0.28f;
                m_shimmerFbR = m_shimmerR.process(wetR) * 0.28f;
            }

            if (type == Gated) {
                const float level = std::max(std::fabs(dryPreL),
                                             std::fabs(dryPreR));
                if (level > 0.008f) {
                    m_gateHold = int(gateSeconds * sr);
                    m_gateTarget = 1.0f;
                } else if (m_gateHold > 0) {
                    --m_gateHold;
                } else {
                    m_gateTarget = 0.0f;
                }
                const float coef = m_gateTarget > m_gateEnv
                    ? gateAttack : gateRelease;
                m_gateEnv += (m_gateTarget - m_gateEnv) * coef;
                wetL *= m_gateEnv;
                wetR *= m_gateEnv;
            }
        }

        m_dcL += (wetL - m_dcL) * dcCoef;
        m_dcR += (wetR - m_dcR) * dcCoef;
        wetL -= m_dcL;
        wetR -= m_dcR;

        const float g = wetBase * fade;
        buffer[i * numChannels] = dryGain * inLv + g * wetL;
        if (numChannels > 1)
            buffer[i * numChannels + 1] = dryGain * inRv + g * wetR;

        fade += fadeStep;
    }

    if (switchAfter) {
        m_type = m_pending >= 0 ? m_pending : m_type;
        m_pending = -1;
        resetState();
        m_fade = 0.0f;
        m_fadeDir = 1;
    }
}

void MultiReverb::configureFdn(int type) {
    static const int kBase[8] = {
        1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617
    };
    static const int kOff[8] = {0, 11, 23, 37, 53, 71, 89, 107};
    float scale = 0.7f;
    switch (static_cast<Type>(type)) {
        case Room:      scale = 0.45f + 0.35f * m_curSize; break;
        case Hall:      scale = 0.80f + 1.00f * m_curSize; break;
        case Chamber:   scale = 0.55f + 0.55f * m_curSize; break;
        case Cathedral: scale = 1.20f + 1.20f * m_curSize; break;
        case Shimmer:   scale = 0.80f + 0.80f * m_curSize; break;
        case Gated:     scale = 0.55f + 0.55f * m_curSize; break;
        case Reverse:   scale = 0.75f + 0.75f * m_curSize; break;
        case Cloud:     scale = 0.75f + 0.75f * m_curSize; break;
        default: break;
    }
    const float rt = rt60(type, m_curDecay);
    const float sr = float(m_sr);
    for (int i = 0; i < kFdn; ++i) {
        int len = int(float(kBase[i] * scale + float(kOff[i])) * sr / 44100.0f);
        len = std::clamp(len, 64, m_fdnCap - 8);
        m_fdnLen[i] = len;
        const float g = std::pow(10.0f, -3.0f * float(len) / (rt * sr));
        m_fdnGain[i] = std::min(g, 0.9990f);
    }
}

void MultiReverb::configurePlate(int type) {
    if (type != Plate) return;
    const float scale = (0.50f + 0.90f * m_curSize) *
                        float(m_sr / 44100.0);
    static const int kLen[4] = {4453, 3720, 4217, 3163};
    for (int i = 0; i < 4; ++i)
        m_plateLen[i] = std::clamp(int(float(kLen[i]) * scale),
                                   64, m_plateCap - 8);
    const float rt = 0.8f * std::pow(10.0f, m_curDecay);
    const float loop = float(m_plateLen[0] + m_plateLen[1]);
    const float g = std::pow(10.0f, -3.0f * loop / (rt * float(m_sr)));
    m_plateGain = std::min(g, 0.975f);
}

void MultiReverb::processFdn(float inL, float inR, float dampCoef,
                             float& outL, float& outR) {
    const int cap = m_fdnCap;
    float y[kFdn];
    const float modDepth = 1.5f + 4.0f * m_curSize;
    const float sr = float(m_sr);

    for (int i = 0; i < kFdn; ++i) {
        const float ph = m_fdnPhase[i] * 2.0f * kPi;
        const float mod = modDepth * std::sin(ph);
        m_fdnPhase[i] += (0.07f + 0.03f * float(i)) / sr;
        if (m_fdnPhase[i] >= 1.0f) m_fdnPhase[i] -= 1.0f;

        const float pos = float(m_fdnWrite[i]) - float(m_fdnLen[i]) + mod;
        const float raw = readRing(m_fdn[i], pos);
        m_fdnDamp[i] += (raw - m_fdnDamp[i]) * dampCoef;
        y[i] = m_fdnDamp[i];
    }

    outL = (y[0] - y[2] + y[4] - y[6]) * 0.24f;
    outR = (y[1] - y[3] + y[5] - y[7]) * 0.24f;

    float v[kFdn];
    for (int i = 0; i < kFdn; ++i) v[i] = y[i] * m_fdnGain[i];
    multifx::hadamard8(v);

    const float inj[8] = {
        inL, inR, -inL, -inR,
        inL * 0.72f, inR * 0.72f, -inL * 0.72f, -inR * 0.72f
    };
    for (int i = 0; i < kFdn; ++i) {
        m_fdn[i][size_t(m_fdnWrite[i])] = inj[i] + v[i];
        m_fdnWrite[i] = (m_fdnWrite[i] + 1) % cap;
    }
}

void MultiReverb::processPlate(float inL, float inR, float dampCoef,
                               float& outL, float& outR) {
    const float sr = float(m_sr);
    m_platePhase += 0.13f / sr;
    if (m_platePhase >= 1.0f) m_platePhase -= 1.0f;
    const float mod = 2.5f * std::sin(2.0f * kPi * m_platePhase);
    const float mod2 = 1.8f * std::sin(
        2.0f * kPi * (m_platePhase + 0.31f));

    const float in = (inL + inR) * 0.5f;
    float l = in + m_plateFbR * m_plateGain;
    float r = in + m_plateFbL * m_plateGain;

    l = m_plateApL[0].process(l, 0.70f);
    r = m_plateApR[0].process(r, 0.70f);

    const float y1 = readRing(m_plateL1, float(m_plateW[0]) -
                              float(m_plateLen[0]) + mod);
    const float y4 = readRing(m_plateR1, float(m_plateW[2]) -
                              float(m_plateLen[2]) + mod2);
    m_plateL1[size_t(m_plateW[0])] = l;
    m_plateR1[size_t(m_plateW[2])] = r;
    m_plateW[0] = (m_plateW[0] + 1) % m_plateCap;
    m_plateW[2] = (m_plateW[2] + 1) % m_plateCap;

    l = m_plateApL[1].process(y1, 0.70f);
    r = m_plateApR[1].process(y4, 0.70f);

    const float y2 = readRing(m_plateL2, float(m_plateW[1]) -
                              float(m_plateLen[1]) + mod2);
    const float y5 = readRing(m_plateR2, float(m_plateW[3]) -
                              float(m_plateLen[3]) + mod);
    m_plateL2[size_t(m_plateW[1])] = l;
    m_plateR2[size_t(m_plateW[3])] = r;
    m_plateW[1] = (m_plateW[1] + 1) % m_plateCap;
    m_plateW[3] = (m_plateW[3] + 1) % m_plateCap;

    m_plateDampL += (y2 - m_plateDampL) * dampCoef;
    m_plateDampR += (y5 - m_plateDampR) * dampCoef;
    m_plateFbL = m_plateDampL;
    m_plateFbR = m_plateDampR;

    outL = (y1 * 0.55f + y2 * 0.45f) * 0.55f;
    outR = (y4 * 0.55f + y5 * 0.45f) * 0.55f;
}

void MultiReverb::processSpring(float inL, float inR, float dampCoef,
                                float& outL, float& outR) {
    const float sr = float(m_sr);
    m_springPhase += 0.23f / sr;
    if (m_springPhase >= 1.0f) m_springPhase -= 1.0f;
    const float mod = 1.8f * std::sin(2.0f * kPi * m_springPhase);

    float x = (inL + inR) * 0.5f;
    for (int i = 0; i < 6; ++i) x = m_springAp[i].process(x, 0.68f);

    m_springLenL = std::clamp(
        int((0.040f + 0.030f * m_curSize) * sr), 64, m_springCap - 8);
    m_springLenR = std::clamp(
        int((0.049f + 0.034f * m_curSize) * sr), 64, m_springCap - 8);
    m_springFb = 0.55f + 0.36f * m_curDecay;

    const float yL = readRing(m_springL, float(m_springWriteL) -
                              float(m_springLenL) + mod);
    const float yR = readRing(m_springR, float(m_springWriteR) -
                              float(m_springLenR) - mod);
    m_springDampL += (yL - m_springDampL) * dampCoef;
    m_springDampR += (yR - m_springDampR) * dampCoef;

    m_springL[size_t(m_springWriteL)] = x + m_springDampL * m_springFb;
    m_springR[size_t(m_springWriteR)] = x + m_springDampR * m_springFb;
    m_springWriteL = (m_springWriteL + 1) % m_springCap;
    m_springWriteR = (m_springWriteR + 1) % m_springCap;

    outL = (yL * 0.75f + x * 0.12f) * 0.55f;
    outR = (yR * 0.75f + x * 0.12f) * 0.55f;
}

void MultiReverb::reverseGrains(float inL, float inR) {
    m_grainL[size_t(m_grainWrite)] = inL;
    m_grainR[size_t(m_grainWrite)] = inR;

    const int len = std::clamp(
        int((0.16f + 0.80f * m_curDecay) * float(m_sr)),
        512, m_grainCap - 8);
    if (--m_revSpawn <= 0) {
        RevGrain* g = &m_rev[0];
        for (auto& c : m_rev)
            if (!c.active || c.age > g->age) g = &c;
        g->active = true;
        g->age = 0;
        g->len = len;
        g->start = m_grainWrite;
        m_revSpawn = std::max(1, len / 4);
    }

    float l = 0.0f, r = 0.0f;
    for (auto& g : m_rev) {
        if (!g.active) continue;
        if (g.age >= g.len) {
            g.active = false;
            continue;
        }
        const float w = 0.5f - 0.5f * std::cos(
            2.0f * kPi * float(g.age) / float(g.len));
        const float pos = float(g.start) - 1.0f - float(g.age);
        l += readRing(m_grainL, pos) * w;
        r += readRing(m_grainR, pos) * w;
        ++g.age;
    }
    m_revL = l * 0.55f;
    m_revR = r * 0.55f;

    m_grainWrite = (m_grainWrite + 1) % m_grainCap;
}

void MultiReverb::cloudGrains(float inL, float inR,
                              float& outL, float& outR) {
    const int len = std::clamp(
        int((0.025f + 0.140f * m_curSize) * float(m_sr)),
        128, m_grainCap / 8);
    m_grainL[size_t(m_grainWrite)] = inL + m_cloudLastL * 0.20f;
    m_grainR[size_t(m_grainWrite)] = inR + m_cloudLastR * 0.20f;

    if (--m_cloudSpawn <= 0) {
        CloudGrain* g = &m_cloud[0];
        for (auto& c : m_cloud)
            if (!c.active || c.age > g->age) g = &c;
        g->active = true;
        g->age = 0;
        g->len = len;
        const int span = std::min(m_grainCap - len - 8,
                                  int(1.6f * float(m_sr)));
        const int back = len + int((0.001f + 0.999f *
                                    (0.5f + 0.5f * frand())) *
                                   float(std::max(1, span)));
        g->pos = float(m_grainWrite - (back % m_grainCap));
        g->rate = 0.90f + 0.20f * (0.5f + 0.5f * frand());
        const float pan = 0.5f + 0.5f * frand();
        g->panL = std::cos(pan * kPi * 0.5f);
        g->panR = std::sin(pan * kPi * 0.5f);
        m_cloudSpawn = std::max(1, len / 4);
    }

    float l = 0.0f, r = 0.0f;
    for (auto& g : m_cloud) {
        if (!g.active) continue;
        if (g.age >= g.len) {
            g.active = false;
            continue;
        }
        const float w = 0.5f - 0.5f * std::cos(
            2.0f * kPi * float(g.age) / float(g.len));
        const float pl = readRing(m_grainL, g.pos);
        const float pr = readRing(m_grainR, g.pos);
        l += pl * w * g.panL;
        r += pr * w * g.panR;
        g.pos += g.rate;
        if (g.pos >= float(m_grainCap)) g.pos -= float(m_grainCap);
        ++g.age;
    }

    outL = l * 0.45f;
    outR = r * 0.45f;
    m_cloudLastL = outL;
    m_cloudLastR = outR;
    m_grainWrite = (m_grainWrite + 1) % m_grainCap;
}

float MultiReverb::frand() {
    m_rng ^= m_rng << 13;
    m_rng ^= m_rng >> 17;
    m_rng ^= m_rng << 5;
    return float(int32_t(m_rng)) * (1.0f / 2147483648.0f);
}

} // namespace effects
} // namespace yawn
