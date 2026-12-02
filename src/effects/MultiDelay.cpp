#include "effects/MultiDelay.h"

#include <cstdio>

namespace yawn {
namespace effects {

using multifx::clamp01;
using multifx::kPi;
using multifx::readRing;

namespace {

const char* const kTypeLabels[MultiDelay::TypeCount] = {
    "Digital", "Tape", "BBD", "Ping-Pong", "Multitap",
    "Reverse", "Diffuse", "Pitch", "Dub", "Sync"
};

const char* const kSyncLabels[12] = {
    "1/16", "1/8T", "1/8", "1/8D", "1/4T", "1/4",
    "1/4D", "1/2T", "1/2", "1/2D", "1/1", "2/1"
};

const char* const kPitchLabels[6] = {
    "-12", "-7", "0", "+5", "+7", "+12"
};

const char* const kTapLabels[3] = {
    "Even", "Triplet", "Long"
};

constexpr float kOutputTrim = 0.6f;

} // namespace

float MultiDelay::timeSeconds(int type, float t) {
    t = clamp01(t);
    switch (static_cast<Type>(std::clamp(type, 0, TypeCount - 1))) {
        case Tape:     return 0.020f * std::pow(45.0f, t);
        case Bbd:      return 0.006f * std::pow(55.0f, t);
        case Multitap: return 0.040f * std::pow(28.0f, t);
        case Reverse:  return 0.050f * std::pow(22.0f, t);
        default:       return 0.015f * std::pow(80.0f, t);
    }
}

int MultiDelay::syncIndex(float t) {
    return std::clamp(static_cast<int>(std::lround(clamp01(t) * 11.0f)),
                      0, 11);
}

float MultiDelay::syncMultiplier(int idx) {
    static const float kDiv[12] = {
        0.25f, 0.333333f, 0.5f, 0.75f,
        0.666667f, 1.0f, 1.5f, 1.333333f,
        2.0f, 3.0f, 4.0f, 8.0f
    };
    return kDiv[std::clamp(idx, 0, 11)];
}

const char* MultiDelay::syncLabel(int idx) {
    return kSyncLabels[std::clamp(idx, 0, 11)];
}

int MultiDelay::pitchSemis(float mod) {
    static const int kSemis[6] = {-12, -7, 0, 5, 7, 12};
    return kSemis[std::clamp(
        static_cast<int>(std::lround(clamp01(mod) * 5.0f)), 0, 5)];
}

void MultiDelay::init(double sampleRate, int maxBlockSize) {
    m_sampleRate = sampleRate;
    m_maxBlockSize = maxBlockSize;
    m_sr = sampleRate > 8000.0 ? sampleRate : 48000.0;

    // Source uses a 131072-sample line at 44.1/48 kHz (~2.7 s). Scale
    // with the host rate so the maximum musical delay stays the same
    // at 96/192 kHz.
    m_cap = std::max(8192, static_cast<int>(std::ceil(m_sr * 2.75)));
    m_lineL.assign(size_t(m_cap), 0.0f);
    m_lineR.assign(size_t(m_cap), 0.0f);

    const float scale = float(m_sr / 44100.0);
    static const int kAp[4] = {113, 173, 257, 337};
    for (int i = 0; i < 4; ++i) {
        m_apL[i].resize(std::max(8, int(float(kAp[i]) * scale)));
        m_apR[i].resize(std::max(8, int(float(kAp[i] + 19) * scale)));
    }

    const int pitchBuf = std::max(8192, static_cast<int>(m_sr * 0.20));
    const int pitchGrain = std::max(256,
        static_cast<int>(m_sr * (2048.0 / 48000.0)));
    m_pitchL.prepare(pitchBuf, pitchGrain);
    m_pitchR.prepare(pitchBuf, pitchGrain);

    m_bumpLoL.compute(Biquad::Type::LowShelf,  m_sr, 90.0, 2.5, 0.707);
    m_bumpHiL.compute(Biquad::Type::HighShelf, m_sr, 7000.0, -2.0, 0.707);
    m_bumpLoR = m_bumpLoL;
    m_bumpHiR = m_bumpHiL;

    m_type = currentType();
    m_pending = -1;
    m_fade = 1.0f;
    m_fadeDir = 0;
    m_fresh = true;
    resetState();
    m_curDelayL = m_curDelayR = 0.0f;
}

void MultiDelay::reset() {
    resetState();
    m_type = currentType();
    m_pending = -1;
    m_fade = 1.0f;
    m_fadeDir = 0;
    m_fresh = true;
    m_curDelayL = m_curDelayR = 0.0f;
}

void MultiDelay::resetState() {
    std::fill(m_lineL.begin(), m_lineL.end(), 0.0f);
    std::fill(m_lineR.begin(), m_lineR.end(), 0.0f);
    m_write = 0;
    m_toneL = m_toneR = 0.0f;
    m_bbd1L = m_bbd2L = m_bbd1R = m_bbd2R = 0.0f;
    m_wowPhase = m_flutterPhase = m_modPhase = 0.0f;
    for (int i = 0; i < 4; ++i) {
        m_apL[i].reset();
        m_apR[i].reset();
    }
    m_pitchL.reset();
    m_pitchR.reset();
    m_bumpLoL.reset();
    m_bumpHiL.reset();
    m_bumpLoR.reset();
    m_bumpHiR.reset();
    m_dubL.reset();
    m_dubR.reset();
    for (auto& g : m_rev) g = RevGrain{};
    m_revSpawn = 0;
    m_duckEnv = 0.0f;
    m_noise = 0x9e3779b9u;
}

const ParameterInfo& MultiDelay::parameterInfo(int index) const {
    static thread_local ParameterInfo infos[kParamCount];
    const int type = currentType();
    const float timeLo = timeSeconds(type, 0.0f) * 1000.0f;
    const float timeHi = timeSeconds(type, 1.0f) * 1000.0f;
    const float timeDefault = timeSeconds(type, 0.35f) * 1000.0f;

    infos[kType] = ParameterInfo{
        "Type", 0.0f, float(TypeCount - 1), 0.0f, "", false, false,
        WidgetHint::StepSelector, kTypeLabels, TypeCount, nullptr};

    if (type == Sync) {
        infos[kTime] = ParameterInfo{
            "Division", 0.0f, 11.0f, 5.0f, "", false, false,
            WidgetHint::StepSelector, kSyncLabels, 12, nullptr};
    } else {
        infos[kTime] = ParameterInfo{
            "Time", timeLo, timeHi, timeDefault, "ms", false, false,
            WidgetHint::Knob, nullptr, 0, nullptr};
    }

    infos[kFeedback] = ParameterInfo{
        "Feedback", 0.0f, 1.0f, 0.35f, "", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};
    infos[kTone] = ParameterInfo{
        "Tone", 0.0f, 1.0f, 0.70f, "", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};

    switch (static_cast<Type>(type)) {
        case Pitch:
            infos[kMod] = ParameterInfo{
                "Pitch", 0.0f, 5.0f, 2.0f, "", false, false,
                WidgetHint::StepSelector, kPitchLabels, 6, nullptr};
            break;
        case Multitap:
            infos[kMod] = ParameterInfo{
                "Pattern", 0.0f, 2.0f, 0.0f, "", false, false,
                WidgetHint::StepSelector, kTapLabels, 3, nullptr};
            break;
        case Dub:
            infos[kMod] = ParameterInfo{
                "Resonance", 0.0f, 1.0f, 0.35f, "", false, false,
                WidgetHint::Knob, nullptr, 0, nullptr};
            break;
        case Sync:
            infos[kMod] = ParameterInfo{
                "Duck", 0.0f, 1.0f, 0.0f, "", false, false,
                WidgetHint::Knob, nullptr, 0, nullptr};
            break;
        case Reverse:
            // Reverse grains don't use MOD — keep the slot for preset /
            // automation compatibility but hide it in the strip.
            infos[kMod] = ParameterInfo{
                "Mod", 0.0f, 1.0f, 0.0f, "", false, false,
                WidgetHint::Hidden, nullptr, 0, nullptr};
            break;
        default:
            infos[kMod] = ParameterInfo{
                "Mod", 0.0f, 1.0f, 0.0f, "", false, false,
                WidgetHint::Knob, nullptr, 0, nullptr};
            break;
    }

    infos[kMix] = ParameterInfo{
        "Mix", 0.0f, 1.0f, 0.30f, "", false, false,
        WidgetHint::Knob, nullptr, 0, nullptr};

    return infos[std::clamp(index, 0, kParamCount - 1)];
}

float MultiDelay::getParameter(int index) const {
    if (index == kType) return m_params[kType];
    if (index == kTime) {
        const int type = currentType();
        if (type == Sync)
            return static_cast<float>(syncIndex(m_params[kTime]));
        const float lo = timeSeconds(type, 0.0f) * 1000.0f;
        const float hi = timeSeconds(type, 1.0f) * 1000.0f;
        return lo + timeNorm() * (hi - lo);
    }
    if (index == kMod) {
        const float n = modNorm();
        if (currentType() == Pitch)
            return std::round(n * 5.0f);
        if (currentType() == Multitap)
            return std::round(n * 2.0f);
        return n;
    }
    if (index >= 0 && index < kParamCount) return m_params[index];
    return 0.0f;
}

void MultiDelay::setParameter(int index, float value) {
    if (index < 0 || index >= kParamCount) return;

    if (index == kType) {
        m_params[kType] = std::clamp(
            std::round(value), 0.0f, float(TypeCount - 1));
        return;
    }

    if (index == kTime) {
        const int type = currentType();
        if (type == Sync) {
            m_params[kTime] = clamp01(value / 11.0f);
        } else {
            const float lo = timeSeconds(type, 0.0f) * 1000.0f;
            const float hi = timeSeconds(type, 1.0f) * 1000.0f;
            m_params[kTime] = clamp01((value - lo) / std::max(1e-6f, hi - lo));
        }
        return;
    }

    if (index == kMod) {
        if (currentType() == Pitch)
            m_params[kMod] = clamp01(std::round(value) / 5.0f);
        else if (currentType() == Multitap)
            m_params[kMod] = clamp01(std::round(value) / 2.0f);
        else
            m_params[kMod] = clamp01(value);
        return;
    }

    m_params[index] = clamp01(value);
}

void MultiDelay::process(float* buffer, int numFrames, int numChannels) {
    if (m_bypassed || numFrames <= 0 || m_lineL.empty() || numChannels <= 0)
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

    const int type = m_type;
    const float sr = float(m_sr);
    float typeGain = 1.0f;
    switch (static_cast<Type>(type)) {
        case Tape:     typeGain = 1.25f; break;
        case Bbd:      typeGain = 3.0f;  break;
        case PingPong: typeGain = 0.90f; break;
        case Reverse:  typeGain = 12.0f; break;
        case Pitch:    typeGain = 1.70f; break;
        case Dub:      typeGain = 4.0f;  break;
        case Sync:     typeGain = 0.45f; break;
        default: break;
    }

    const float t = timeNorm();
    const float mod = modNorm();
    const float fb = clamp01(m_params[kFeedback]) * 0.95f;
    const float tone = clamp01(m_params[kTone]);
    const float mix = clamp01(m_params[kMix]);
    const float dryGain = 1.0f - mix;
    const float wetGain = mix * kOutputTrim * typeGain;

    const float toneCut = 200.0f * std::pow(90.0f, tone);
    const float toneCoef = 1.0f - std::exp(
        -2.0f * kPi * std::min(toneCut, sr * 0.45f) / sr);
    const float bbdCut = 500.0f * std::pow(16.0f, tone);
    const float bbdCoef = 1.0f - std::exp(
        -2.0f * kPi * std::min(bbdCut, sr * 0.45f) / sr);
    const float dubCut = 80.0f * std::pow(100.0f, tone);
    const float dubG = std::tan(kPi * std::min(dubCut, sr * 0.45f) / sr);
    const float dubK = 1.0f / (0.65f + mod * 16.0f);

    float targetL = 0.0f, targetR = 0.0f;
    if (type == Sync) {
        const float quarter = 60.0f / m_bpm * sr;
        targetL = targetR = std::clamp(
            quarter * syncMultiplier(syncIndex(t)),
            64.0f, float(m_cap - 8));
    } else {
        const float seconds = timeSeconds(type, t);
        targetL = std::clamp(seconds * sr, 32.0f, float(m_cap - 8));
        targetR = std::clamp(targetL * 1.013f, 32.0f, float(m_cap - 8));
    }

    const float smooth = type == Sync ? 0.0025f : 0.0007f;
    if (type == Tape) {
        m_wowPhase += 0.27f / sr;
        if (m_wowPhase >= 1.0f) m_wowPhase -= 1.0f;
        m_flutterPhase += 5.3f / sr;
        if (m_flutterPhase >= 1.0f) m_flutterPhase -= 1.0f;
    }
    if (type == Digital || type == PingPong || type == Diffuse ||
        type == Pitch || type == Dub) {
        m_modPhase += 0.37f / sr;
        if (m_modPhase >= 1.0f) m_modPhase -= 1.0f;
    }

    if (type == Pitch) {
        const float rate = std::pow(
            2.0f, float(pitchSemis(mod)) / 12.0f);
        m_pitchL.setRate(rate);
        m_pitchR.setRate(rate);
    }

    for (int i = 0; i < numFrames; ++i) {
        m_curDelayL += (targetL - m_curDelayL) * smooth;
        m_curDelayR += (targetR - m_curDelayR) * smooth;

        const float inLv = buffer[i * numChannels];
        const float inRv = (numChannels > 1)
            ? buffer[i * numChannels + 1] : inLv;

        float modOffsetL = 0.0f, modOffsetR = 0.0f;
        if (type == Tape) {
            const float wow = std::sin(2.0f * kPi * m_wowPhase) *
                              (0.0005f + 0.0015f * mod) * sr;
            const float flut = std::sin(2.0f * kPi * m_flutterPhase + 1.7f) *
                               (0.00005f + 0.00035f * mod) * sr;
            modOffsetL = wow + flut;
            modOffsetR = wow * 1.03f - flut * 0.9f;
        } else if (type == Bbd) {
            m_noise ^= m_noise << 13;
            m_noise ^= m_noise >> 17;
            m_noise ^= m_noise << 5;
            const float n = float(int32_t(m_noise)) * (1.0f / 2147483648.0f);
            modOffsetL = n * (0.5f + 2.5f * mod);
            modOffsetR = n * (0.45f + 2.2f * mod) * 0.9f;
        } else if (mod > 0.0001f &&
                   (type == Digital || type == PingPong || type == Diffuse)) {
            const float m = std::sin(2.0f * kPi * m_modPhase) *
                            mod * 0.002f * sr;
            modOffsetL = m;
            modOffsetR = -m * 0.85f;
        }

        float dL = std::max(1.0f, m_curDelayL + modOffsetL);
        float dR = std::max(1.0f, m_curDelayR + modOffsetR);
        dL = std::min(dL, float(m_cap - 2));
        dR = std::min(dR, float(m_cap - 2));

        float wetL = 0.0f, wetR = 0.0f;

        if (type == PingPong) {
            const float dl = readRing(m_lineL, float(m_write) - dL);
            const float dr = readRing(m_lineR, float(m_write) - dR);
            m_toneL += (dl - m_toneL) * toneCoef;
            m_toneR += (dr - m_toneR) * toneCoef;
            wetL = m_toneL;
            wetR = m_toneR;
            m_lineL[size_t(m_write)] = inLv + m_toneR * fb;
            m_lineR[size_t(m_write)] = inRv + m_toneL * fb;
        } else if (type == Multitap) {
            static const float kMul[3][4] = {
                {1.0f, 0.75f, 0.50f, 0.25f},
                {1.0f, 0.666667f, 0.333333f, 0.50f},
                {1.0f, 0.50f, 0.25f, 0.75f}
            };
            const int pat = std::clamp(int(mod * 2.999f), 0, 2);
            float sl = 0.0f, sr2 = 0.0f;
            float longL = 0.0f, longR = 0.0f;
            for (int k = 0; k < 4; ++k) {
                const float tapL = readRing(
                    m_lineL, float(m_write) - dL * kMul[pat][k]);
                const float tapR = readRing(
                    m_lineR, float(m_write) - dR * kMul[pat][k]);
                const float pan = (k & 1) ? 0.72f : 0.28f;
                sl += tapL * std::cos(pan * kPi * 0.5f);
                sr2 += tapR * std::sin(pan * kPi * 0.5f);
                if (k == 0) {
                    longL = tapL;
                    longR = tapR;
                }
            }
            wetL = sl * 0.55f;
            wetR = sr2 * 0.55f;
            m_toneL += (wetL - m_toneL) * toneCoef;
            m_toneR += (wetR - m_toneR) * toneCoef;
            m_lineL[size_t(m_write)] = inLv + longL * fb;
            m_lineR[size_t(m_write)] = inRv + longR * fb;
        } else if (type == Reverse) {
            const int len = std::clamp(int(dL), 64, m_cap - 8);
            if (--m_revSpawn <= 0) {
                RevGrain* g = &m_rev[0];
                for (auto& c : m_rev)
                    if (!c.active || c.age > g->age) g = &c;
                g->active = true;
                g->age = 0;
                g->len = len;
                g->start = (m_write - 1 + m_cap) % m_cap;
                m_revSpawn = std::max(1, len / 4);
            }
            float rl = 0.0f, rr = 0.0f;
            for (auto& g : m_rev) {
                if (!g.active) continue;
                if (g.age >= g.len) {
                    g.active = false;
                    continue;
                }
                const float w = 0.5f - 0.5f * std::cos(
                    2.0f * kPi * float(g.age) / float(g.len));
                const float pos = float(g.start) - float(g.age);
                rl += readRing(m_lineL, pos) * w;
                rr += readRing(m_lineR, pos) * w;
                ++g.age;
            }
            wetL = rl * 0.65f;
            wetR = rr * 0.65f;
            m_toneL += (wetL - m_toneL) * toneCoef;
            m_toneR += (wetR - m_toneR) * toneCoef;
            m_lineL[size_t(m_write)] = inLv + m_toneL * fb * 0.4f;
            m_lineR[size_t(m_write)] = inRv + m_toneR * fb * 0.4f;
        } else {
            const float dl = readRing(m_lineL, float(m_write) - dL);
            const float dr = readRing(m_lineR, float(m_write) - dR);
            wetL = dl;
            wetR = dr;

            if (type == Bbd) {
                m_bbd1L += (dl - m_bbd1L) * bbdCoef;
                m_bbd2L += (m_bbd1L - m_bbd2L) * bbdCoef;
                m_bbd1R += (dr - m_bbd1R) * bbdCoef;
                m_bbd2R += (m_bbd1R - m_bbd2R) * bbdCoef;
                wetL = m_bbd2L;
                wetR = m_bbd2R;
                m_noise ^= m_noise << 13;
                m_noise ^= m_noise >> 17;
                m_noise ^= m_noise << 5;
                const float n = float(int32_t(m_noise)) *
                                (1.0f / 2147483648.0f) *
                                (0.0002f + 0.0012f * mod);
                wetL += n;
                wetR -= n * 0.8f;
                m_lineL[size_t(m_write)] = std::tanh(inLv + wetL * fb);
                m_lineR[size_t(m_write)] = std::tanh(inRv + wetR * fb);
            } else if (type == Tape) {
                wetL = m_bumpHiL.process(m_bumpLoL.process(dl));
                wetR = m_bumpHiR.process(m_bumpLoR.process(dr));
                m_lineL[size_t(m_write)] =
                    std::tanh(inLv + wetL * fb) * 0.92f;
                m_lineR[size_t(m_write)] =
                    std::tanh(inRv + wetR * fb) * 0.92f;
            } else if (type == Diffuse) {
                m_toneL += (dl - m_toneL) * toneCoef;
                m_toneR += (dr - m_toneR) * toneCoef;
                float fbl = m_toneL * fb;
                float fbr = m_toneR * fb;
                for (int k = 0; k < 4; ++k) {
                    fbl = m_apL[k].process(fbl, 0.62f);
                    fbr = m_apR[k].process(fbr, 0.62f);
                }
                m_lineL[size_t(m_write)] = inLv + fbl;
                m_lineR[size_t(m_write)] = inRv + fbr;
                wetL = m_toneL;
                wetR = m_toneR;
            } else if (type == Pitch) {
                m_toneL += (dl - m_toneL) * toneCoef;
                m_toneR += (dr - m_toneR) * toneCoef;
                const float pl = m_pitchL.process(m_toneL);
                const float pr = m_pitchR.process(m_toneR);
                m_lineL[size_t(m_write)] = inLv + pl * fb * 0.85f;
                m_lineR[size_t(m_write)] = inRv + pr * fb * 0.85f;
                wetL = m_toneL;
                wetR = m_toneR;
            } else if (type == Dub) {
                const float norm = 1.0f / (1.0f + mod * 8.0f);
                const float fl = m_dubL.bandpass(dl, dubG, dubK) * norm;
                const float fr = m_dubR.bandpass(dr, dubG, dubK) * norm;
                m_lineL[size_t(m_write)] =
                    std::tanh(inLv * 1.3f + m_toneL * fb);
                m_lineR[size_t(m_write)] =
                    std::tanh(inRv * 1.3f + m_toneR * fb);
                m_toneL += (dl - m_toneL) * toneCoef;
                m_toneR += (dr - m_toneR) * toneCoef;
                wetL = fl * 0.8f;
                wetR = fr * 0.8f;
            } else if (type == Sync) {
                const float level = std::max(std::fabs(inLv), std::fabs(inRv));
                m_duckEnv += (level - m_duckEnv) *
                             (level > m_duckEnv ? 0.010f : 0.0004f);
                const float duck = 1.0f -
                    mod * std::min(1.0f, m_duckEnv * 3.0f);
                m_toneL += (dl - m_toneL) * toneCoef;
                m_toneR += (dr - m_toneR) * toneCoef;
                wetL = m_toneL * duck;
                wetR = m_toneR * duck;
                m_lineL[size_t(m_write)] = inLv + m_toneL * fb;
                m_lineR[size_t(m_write)] = inRv + m_toneR * fb;
            } else {  // Digital
                m_toneL += (dl - m_toneL) * toneCoef;
                m_toneR += (dr - m_toneR) * toneCoef;
                wetL = m_toneL;
                wetR = m_toneR;
                m_lineL[size_t(m_write)] = inLv + wetL * fb;
                m_lineR[size_t(m_write)] = inRv + wetR * fb;
            }
        }

        m_write = (m_write + 1) % m_cap;

        const float gL = wetGain * fade;
        const float gR = wetGain * fade;
        buffer[i * numChannels] = dryGain * inLv + gL * wetL;
        if (numChannels > 1)
            buffer[i * numChannels + 1] = dryGain * inRv + gR * wetR;

        fade += fadeStep;
    }

    if (switchAfter) {
        m_type = m_pending >= 0 ? m_pending : m_type;
        m_pending = -1;
        resetState();
        m_fade = 0.0f;
        m_fadeDir = 1;
        m_curDelayL = m_curDelayR = 0.0f;
    }
}

} // namespace effects
} // namespace yawn
