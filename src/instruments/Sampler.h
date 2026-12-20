#pragma once

#include "instruments/Instrument.h"
#include "instruments/Envelope.h"
#include "instruments/ModMatrix.h"
#include "instruments/SampleData.h"
#include "effects/FreqMap.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

namespace yawn {
namespace instruments {

// Simple sample playback instrument with pitch tracking, ADSR, and SVF filter.
// 16-voice polyphony. Maps a single sample across the keyboard.
class Sampler : public Instrument {
public:
    static constexpr int kMaxVoices = 16;

    enum Params {
        kRootNote = 0, kAttack, kDecay, kSustain, kRelease,
        kFilterCutoff, kFilterResonance, kVolume,
        kLoopStart, kLoopEnd, kReverse, kSampleGain,
        // Extended controls + built-in LFO & 2-slot Mod Matrix
        kFilterType,      // 0=LP, 1=HP, 2=BP
        kLoopMode,        // 0=OneShot, 1=Loop, 2=PingPong
        kTranspose,       // -24..+24 semitones
        kFineTune,        // -100..+100 cents
        kLfoShape,        // 0..4 (Sin/Tri/Saw/Sqr/S&H)
        kLfoRate,         // 0.1..20 Hz
        kModSrc1, kModDst1, kModAmt1,
        kModSrc2, kModDst2, kModAmt2,
        kNumParams
    };

    // Cutoff stored normalized 0..1, log-mapped to 20..20000 Hz.
    static float cutoffNormToHz(float x) { return effects::logNormToHz(x, 20.0f, 20000.0f); }
    static float cutoffHzToNorm(float hz) { return effects::logHzToNorm(hz, 20.0f, 20000.0f); }
    static void  formatCutoffHz(float v, char* buf, int n) {
        effects::formatHz(cutoffNormToHz(v), buf, n);
    }

    void init(double sampleRate, int maxBlockSize) override;
    void reset() override;
    void process(float* buffer, int numFrames, int numChannels,
                 const midi::MidiBuffer& midi) override;

    // Load sample data (copies into internal buffer). UI thread only —
    // safe against the running audio thread: the new buffer is fully
    // built, then atomically published; the old one is retired and
    // destroyed after the audio grace period (see Instrument::
    // retireObject). Voices mid-block finish on the old buffer.
    void loadSample(const float* data, int numFrames, int numChannels,
                    int rootNote = 60);
    void clearSample();

    // UI-thread accessors (read the UI-owned copy).
    bool hasSample() const { return m_uiSample && m_uiSample->frames > 0; }
    const float* sampleData() const {
        return m_uiSample ? m_uiSample->samples.data() : nullptr;
    }
    int sampleFrames() const { return m_uiSample ? m_uiSample->frames : 0; }
    int sampleChannels() const { return m_uiSample ? m_uiSample->channels : 1; }

    // Normalized playhead position (0..1) of the most recently triggered voice
    float playheadPosition() const {
        int best = -1;
        int64_t bestOrder = -1;
        for (int i = 0; i < kMaxVoices; ++i) {
            if (m_voices[i].active && m_voices[i].startOrder > bestOrder) {
                best = i; bestOrder = m_voices[i].startOrder;
            }
        }
        const int frames = sampleFrames();
        if (best < 0 || frames <= 0) return 0.0f;
        return std::clamp(static_cast<float>(m_voices[best].playPos / frames), 0.0f, 1.0f);
    }

    bool isPlaying() const {
        for (int i = 0; i < kMaxVoices; ++i)
            if (m_voices[i].active) return true;
        return false;
    }

    const char* name() const override { return "Sampler"; }
    const char* id()   const override { return "sampler"; }

    int parameterCount() const override { return kNumParams; }

    static void formatMidiNote(float v, char* buf, int n) {
        static const char* kNotes[12] = {"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"};
        int note = std::clamp(static_cast<int>(std::round(v)), 0, 127);
        int oct  = (note / 12) - 1;
        std::snprintf(buf, n, "%s%d", kNotes[note % 12], oct);
    }

    const InstrumentParameterInfo& parameterInfo(int index) const override {
        static const InstrumentParameterInfo p[kNumParams] = {
            {"Root Note",   0, 127, 60, "", false, false, WidgetHint::StepSelector, nullptr, 0, &formatMidiNote},
            {"Attack",      0.001f, 5, 0.005f, "s", false},
            {"Decay",       0.001f, 5, 0.1f, "s", false},
            {"Sustain",     0, 1, 1, "", false, false, WidgetHint::DentedKnob},
            {"Release",     0.001f, 5, 0.1f, "s", false},
            {"Filter Cut",  0.0f, 1.0f, 1.0f, "", false, false,
                WidgetHint::Knob, nullptr, 0, &formatCutoffHz},
            {"Filter Reso", 0, 1, 0, "", false},
            {"Volume",      0, 1, 0.8f, "", false, false, WidgetHint::DentedKnob},
            {"Loop Start",  0, 1, 0, "", false},
            {"Loop End",    0, 1, 1, "", false},
            {"Reverse",     0, 1, 0, "", true},
            {"Sample Gain", 0, 2, 1, "x", false, false, WidgetHint::DentedKnob},
            {"Filter Type", 0, 2, 0, "", false, false, WidgetHint::StepSelector, kFilterTypeLabels, 3},
            {"Loop Mode",   0, 2, 0, "", false, false, WidgetHint::StepSelector, kLoopModeLabels,   3},
            {"Transpose", -24, 24, 0, "st", false, false, WidgetHint::DentedKnob},
            {"Fine Tune", -100, 100, 0, "ct", false, false, WidgetHint::DentedKnob},
            {"LFO Shape",   0, 4, 0, "", false, false, WidgetHint::StepSelector, kModLfoShapeLabels, 5},
            {"LFO Rate",    0.1f, 20.0f, 2.0f, "Hz", false},
            {"Mod1 Src",    0, 5, 1, "", false, false, WidgetHint::StepSelector, kModSourceLabels, 6},
            {"Mod1 Dst",    0, 5, 1, "", false, false, WidgetHint::StepSelector, kModTargetLabels, 6},
            {"Mod1 Amt",   -1, 1, 0, "", false, false, WidgetHint::DentedKnob},
            {"Mod2 Src",    0, 5, 2, "", false, false, WidgetHint::StepSelector, kModSourceLabels, 6},
            {"Mod2 Dst",    0, 5, 1, "", false, false, WidgetHint::StepSelector, kModTargetLabels, 6},
            {"Mod2 Amt",   -1, 1, 0, "", false, false, WidgetHint::DentedKnob},
        };
        return p[std::clamp(index, 0, kNumParams - 1)];
    }

    float getParameter(int index) const override {
        switch (index) {
            case kRootNote:        return (float)m_rootNote;
            case kAttack:          return m_attack;
            case kDecay:           return m_decay;
            case kSustain:         return m_sustain;
            case kRelease:         return m_release;
            case kFilterCutoff:    return m_filterCutoff;
            case kFilterResonance: return m_filterResonance;
            case kVolume:          return m_volume;
            case kLoopStart:       return m_loopStart;
            case kLoopEnd:         return m_loopEnd;
            case kReverse:         return m_reverse ? 1.0f : 0.0f;
            case kSampleGain:      return m_sampleGain;
            case kFilterType:      return (float)m_filterType;
            case kLoopMode:        return (float)m_loopMode;
            case kTranspose:       return m_transpose;
            case kFineTune:        return m_fineTune;
            case kLfoShape:        return (float)static_cast<int>(m_lfoShape);
            case kLfoRate:         return m_lfoRate;
            case kModSrc1:         return (float)static_cast<int>(m_modSlots[0].source);
            case kModDst1:         return (float)static_cast<int>(m_modSlots[0].target);
            case kModAmt1:         return m_modSlots[0].amount;
            case kModSrc2:         return (float)static_cast<int>(m_modSlots[1].source);
            case kModDst2:         return (float)static_cast<int>(m_modSlots[1].target);
            case kModAmt2:         return m_modSlots[1].amount;
            default:               return 0.0f;
        }
    }

    void setParameter(int index, float value) override {
        switch (index) {
            case kRootNote:        m_rootNote = std::clamp((int)value, 0, 127); break;
            case kAttack:          m_attack = value; break;
            case kDecay:           m_decay = value; break;
            case kSustain:         m_sustain = std::clamp(value, 0.0f, 1.0f); break;
            case kRelease:         m_release = value; break;
            case kFilterCutoff:    m_filterCutoff = std::clamp(value, 0.0f, 1.0f); break;
            case kFilterResonance: m_filterResonance = std::clamp(value, 0.0f, 1.0f); break;
            case kVolume:          m_volume = std::clamp(value, 0.0f, 1.0f); break;
            case kLoopStart:       m_loopStart = std::clamp(value, 0.0f, m_loopEnd - 0.001f); break;
            case kLoopEnd:         m_loopEnd = std::clamp(value, m_loopStart + 0.001f, 1.0f); break;
            case kReverse:         m_reverse = value > 0.5f; break;
            case kSampleGain:      m_sampleGain = std::clamp(value, 0.0f, 2.0f); break;
            case kFilterType:      m_filterType = std::clamp((int)std::round(value), 0, 2); break;
            case kLoopMode:        m_loopMode = std::clamp((int)std::round(value), 0, 2); break;
            case kTranspose:       m_transpose = std::clamp(value, -24.0f, 24.0f); break;
            case kFineTune:        m_fineTune = std::clamp(value, -100.0f, 100.0f); break;
            case kLfoShape:        m_lfoShape = static_cast<ModLfoShape>(std::clamp((int)std::round(value), 0, 4)); break;
            case kLfoRate:         m_lfoRate = std::clamp(value, 0.1f, 20.0f); break;
            case kModSrc1:         m_modSlots[0].source = static_cast<ModSource>(std::clamp((int)std::round(value), 0, 5)); break;
            case kModDst1:         m_modSlots[0].target = static_cast<ModTarget>(std::clamp((int)std::round(value), 0, 5)); break;
            case kModAmt1:         m_modSlots[0].amount = std::clamp(value, -1.0f, 1.0f); break;
            case kModSrc2:         m_modSlots[1].source = static_cast<ModSource>(std::clamp((int)std::round(value), 0, 5)); break;
            case kModDst2:         m_modSlots[1].target = static_cast<ModTarget>(std::clamp((int)std::round(value), 0, 5)); break;
            case kModAmt2:         m_modSlots[1].amount = std::clamp(value, -1.0f, 1.0f); break;
        }
    }

private:
    struct Voice {
        bool active = false;
        uint8_t note = 0, channel = 0;
        float velocity = 0.0f;
        double playPos = 0.0, playSpeed = 1.0;
        int playDir = 1; // +1 forward, -1 backward (for Ping-Pong)
        int64_t startOrder = 0;
        Envelope env;
        float filterLow = 0.0f, filterBand = 0.0f;
    };

    void noteOn(uint8_t note, uint16_t vel16, uint8_t ch, int sampleFrames);
    void noteOff(uint8_t note, uint8_t ch);
    int findFreeVoice();
    void applyDefaults();
    void publishSample(std::shared_ptr<const SampleData> sd);

    Voice m_voices[kMaxVoices];
    int64_t m_voiceCounter = 0;

    // Immutable sample buffer, atomically swapped (see loadSample).
    // m_uiSample owns it (UI thread); m_rtSample is the audio thread's
    // view, loaded once per block in process(). The retired previous
    // buffer stays alive past any in-flight block.
    std::shared_ptr<const SampleData> m_uiSample;
    std::atomic<const SampleData*> m_rtSample{nullptr};

    int m_rootNote        = 60;

    float m_attack = 0.005f, m_decay = 0.1f, m_sustain = 1.0f, m_release = 0.1f;
    float m_filterCutoff = 1.0f, m_filterResonance = 0.0f;
    float m_volume = 0.8f;
    int   m_filterType = 0;
    int   m_loopMode   = 0;
    float m_transpose  = 0.0f;
    float m_fineTune   = 0.0f;
    ModLfo      m_lfo;
    ModLfoShape m_lfoShape = ModLfoShape::Sine;
    float       m_lfoRate  = 2.0f;
    float       m_modWheel = 0.0f;
    std::array<ModSlot, 2> m_modSlots{{
        {ModSource::LFO,      ModTarget::Cutoff, 0.0f},
        {ModSource::Velocity, ModTarget::Cutoff, 0.0f},
    }};
    float m_loopStart = 0.0f, m_loopEnd = 1.0f;
    bool  m_reverse = false;
    float m_sampleGain = 1.0f;
};

} // namespace instruments
} // namespace yawn
