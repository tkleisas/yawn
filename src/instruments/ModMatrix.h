#pragma once

// ModMatrix.h — Reusable zero-allocation modulation LFO + routing matrix
// for YAWN instruments (Sampler, Multisampler, and future synths).
//
// All label tables are constexpr so ParameterInfo::valueLabels can point
// directly at them and render human-readable text on every UI control.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace yawn {
namespace instruments {

enum class ModLfoShape : int {
    Sine = 0,
    Triangle = 1,
    Saw = 2,
    Square = 3,
    SampleAndHold = 4,
    Count = 5
};

enum class ModSource : int {
    Off = 0,
    LFO = 1,
    Velocity = 2,
    Keytrack = 3,
    ModWheel = 4,
    Env = 5,
    Count = 6
};

enum class ModTarget : int {
    Off = 0,
    Cutoff = 1,
    Resonance = 2,
    Pitch = 3,
    Amp = 4,
    Pan = 5,
    Count = 6
};

inline constexpr const char* kModLfoShapeLabels[5] = {
    "Sin", "Tri", "Saw", "Sqr", "S&H"
};

inline constexpr const char* kModSourceLabels[6] = {
    "Off", "LFO", "Vel", "Key", "Wheel", "Env"
};

inline constexpr const char* kModTargetLabels[6] = {
    "Off", "Cutoff", "Reso", "Pitch", "Amp", "Pan"
};

inline constexpr const char* kFilterTypeLabels[3] = {
    "LP", "HP", "BP"
};

inline constexpr const char* kLoopModeLabels[3] = {
    "OneShot", "Loop", "PingPng"
};

class ModLfo {
public:
    void reset() {
        m_phase = 0.0f;
        m_shValue = 0.0f;
        m_rng = 0x12345678u;
    }

    float process(double sampleRate, float rateHz, ModLfoShape shape) {
        if (sampleRate <= 0.0) return 0.0f;
        const float inc = static_cast<float>(rateHz / sampleRate);
        m_phase += inc;
        if (m_phase >= 1.0f) {
            m_phase -= std::floor(m_phase);
            // Fast xorshift32 for S&H (audio-thread safe, zero alloc)
            m_rng ^= m_rng << 13;
            m_rng ^= m_rng >> 17;
            m_rng ^= m_rng << 5;
            m_shValue = (static_cast<float>(m_rng & 0xFFFFu) / 32767.5f) - 1.0f;
        }
        switch (shape) {
            case ModLfoShape::Sine:
                return std::sin(m_phase * 6.28318530718f);
            case ModLfoShape::Triangle:
                return (m_phase < 0.5f) ? (4.0f * m_phase - 1.0f) : (3.0f - 4.0f * m_phase);
            case ModLfoShape::Saw:
                return 2.0f * m_phase - 1.0f;
            case ModLfoShape::Square:
                return (m_phase < 0.5f) ? 1.0f : -1.0f;
            case ModLfoShape::SampleAndHold:
                return m_shValue;
            default:
                return 0.0f;
        }
    }

private:
    float    m_phase   = 0.0f;
    float    m_shValue = 0.0f;
    uint32_t m_rng     = 0x12345678u;
};

struct ModSlot {
    ModSource source = ModSource::Off;
    ModTarget target = ModTarget::Off;
    float     amount = 0.0f; // [-1.0, +1.0]
};

struct ModInputs {
    float lfo      = 0.0f; // [-1, +1]
    float velocity = 0.0f; // [0, 1]
    float keytrack = 0.0f; // [-1, +1] centered at C4 (60)
    float modWheel = 0.0f; // [0, 1]
    float env      = 0.0f; // [0, 1]
};

struct ModOutputs {
    float cutoff    = 0.0f; // normalized cutoff offset [-1, +1]
    float resonance = 0.0f; // resonance offset [-1, +1]
    float pitchSemi = 0.0f; // pitch offset in semitones (amount=1 -> ±12 st)
    float amp       = 0.0f; // gain modulation [-1, +1]
    float pan       = 0.0f; // pan offset [-1, +1]
};

inline float evalModSource(ModSource src, const ModInputs& in) {
    switch (src) {
        case ModSource::LFO:      return in.lfo;
        case ModSource::Velocity: return in.velocity;
        case ModSource::Keytrack: return in.keytrack;
        case ModSource::ModWheel: return in.modWheel;
        case ModSource::Env:      return in.env;
        default:                  return 0.0f;
    }
}

template <size_t N>
inline ModOutputs evalModMatrix(const std::array<ModSlot, N>& slots, const ModInputs& in) {
    ModOutputs out{};
    for (const auto& s : slots) {
        if (s.source == ModSource::Off || s.target == ModTarget::Off || s.amount == 0.0f)
            continue;
        const float val = evalModSource(s.source, in) * s.amount;
        switch (s.target) {
            case ModTarget::Cutoff:    out.cutoff    += val * 0.5f; break;
            case ModTarget::Resonance: out.resonance += val * 0.5f; break;
            case ModTarget::Pitch:     out.pitchSemi += val * 12.0f; break;
            case ModTarget::Amp:       out.amp       += val * 0.5f; break;
            case ModTarget::Pan:       out.pan       += val; break;
            default: break;
        }
    }
    return out;
}

} // namespace instruments
} // namespace yawn
