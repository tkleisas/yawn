#pragma once

#include "PedalState.h"
#include "PianoParameters.h"
#include "PianoVoice.h"
#include "SoundboardEnclosure.h"
#include "SympatheticHarp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace bokontep {

class PianoEngine {
public:
    static constexpr size_t kMaxVoices = 64;
    static constexpr int kFirstNote = kFirstMidiNote;
    static constexpr int kNumKeys = kNumPianoKeys;

    void prepare(double sampleRate) {
        sampleRate_ = sampleRate;
        pedals_.reset();
        for (auto& v : voices_) {
            v.prepare(sampleRate);
        }
        harp_.prepare(sampleRate);
        enclosure_.prepare(sampleRate);
        triggerCounter_ = 0;
    }

    void reset() {
        pedals_.reset();
        for (auto& v : voices_) {
            v.reset();
        }
        harp_.reset();
        enclosure_.reset();
    }

    void setGlobalParams(const GlobalParams& params) {
        params_ = params;
        harp_.updateTuning(params_);
        enclosure_.updateProfile(params_.model, params_.lidPosition, params_.pianoScale, params_.boardMaterial);
    }

    void fillSympatheticVisualBands(std::array<float, SympatheticHarp::kVisBands>& bands) const {
        harp_.fillVisualBands(bands);
    }

    void setAllPrepSlots(const std::array<KeyPrepSlot, kNumKeys>& slots) {
        prepSlots_ = slots;
    }

    void setKeyPrepSlot(int midiNote, const KeyPrepSlot& slot) {
        if (midiNote >= kFirstNote && midiNote < kFirstNote + kNumKeys) {
            prepSlots_[static_cast<size_t>(midiNote - kFirstNote)] = slot;
        }
    }

    void clearAllPreparations() {
        prepSlots_.fill(KeyPrepSlot{});
    }

    const KeyPrepSlot& getKeyPrepSlot(int midiNote) const {
        const int idx = std::clamp(midiNote - kFirstNote, 0, kNumKeys - 1);
        return prepSlots_[static_cast<size_t>(idx)];
    }

    const GlobalParams& getGlobalParams() const { return params_; }
    const PedalState& getPedalState() const { return pedals_; }

    void noteOn(int midiNote, float velocity) {
        if (midiNote < 0 || midiNote > 127) {
            return;
        }
        if (velocity <= 0.0f) {
            noteOff(midiNote);
            return;
        }

        pedals_.setKeyHeld(midiNote, true);
        const KeyPrepSlot& prep = getKeyPrepSlot(midiNote);

        // 1. If a voice is already sounding this exact note, re-strike it directly!
        for (auto& v : voices_) {
            if (v.isActive() && v.getMidiNote() == midiNote) {
                v.noteOn(midiNote, velocity, params_, pedals_, prep, ++triggerCounter_);
                return;
            }
        }

        // 2. Otherwise find a free voice
        for (auto& v : voices_) {
            if (!v.isActive()) {
                v.reset();
                v.noteOn(midiNote, velocity, params_, pedals_, prep, ++triggerCounter_);
                return;
            }
        }

        // 3. Voice stealing: pick the quietest active voice
        PianoVoice* victim = &voices_[0];
        float minEnergy = victim->getEnergy();
        for (auto& v : voices_) {
            if (v.getEnergy() < minEnergy) {
                minEnergy = v.getEnergy();
                victim = &v;
            }
        }
        victim->reset();
        victim->noteOn(midiNote, velocity, params_, pedals_, prep, ++triggerCounter_);
    }

    void noteOff(int midiNote) {
        if (midiNote < 0 || midiNote > 127) {
            return;
        }
        pedals_.setKeyHeld(midiNote, false);
    }

    void handleControlChange(int ccNumber, int ccValue) {
        const float norm = std::clamp(static_cast<float>(ccValue) / 127.0f, 0.0f, 1.0f);
        switch (ccNumber) {
            case 64: // Sustain / Damper (continuous for half-pedaling)
                pedals_.setSustain(norm);
                break;
            case 66: // Sostenuto
                pedals_.setSostenuto(norm);
                break;
            case 67: // Una Corda / Soft
                pedals_.setUnaCorda(norm);
                break;
            case 120: // All Sound Off
            case 123: // All Notes Off
                for (int n = 0; n < 128; ++n) {
                    pedals_.setKeyHeld(n, false);
                }
                if (ccNumber == 120) {
                    reset();
                }
                break;
            default:
                break;
        }
    }

    void processBlock(float* outL, float* outR, int numSamples) {
        const float gain = params_.masterGain;
        for (int i = 0; i < numSamples; ++i) {
            float voiceL = 0.0f;
            float voiceR = 0.0f;
            float bridgeSum = 0.0f;

            for (auto& v : voices_) {
                if (v.isActive()) {
                    v.processSample(pedals_, voiceL, voiceR, bridgeSum);
                }
            }

            // 88-string Sympathetic Harp excited by the summed bridge signal
            float sympL = 0.0f;
            float sympR = 0.0f;
            harp_.processSample(bridgeSum, pedals_, params_, prepSlots_, sympL, sympR);

            // Soundboard modal bank + FDN enclosure (Grand lid / Upright cabinet)
            float encL = 0.0f;
            float encR = 0.0f;
            enclosure_.processSample(voiceL + sympL, voiceR + sympR, params_, encL, encR);

            // Gentle soft-clip safety stage
            outL[i] = std::tanh(encL * gain);
            outR[i] = std::tanh(encR * gain);
        }
    }

    int getActiveVoiceCount() const {
        int count = 0;
        for (const auto& v : voices_) {
            if (v.isActive()) {
                ++count;
            }
        }
        return count;
    }

private:
    double sampleRate_ = 48000.0;
    GlobalParams params_{};
    std::array<KeyPrepSlot, kNumKeys> prepSlots_{};
    PedalState pedals_{};
    std::array<PianoVoice, kMaxVoices> voices_{};
    SympatheticHarp harp_;
    SoundboardEnclosure enclosure_;
    uint64_t triggerCounter_ = 0;
};

} // namespace bokontep
