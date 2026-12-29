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

    static inline float fastTanh(float x) {
        if (x > 3.0f) return 1.0f;
        if (x < -3.0f) return -1.0f;
        const float x2 = x * x;
        return x * (27.0f + x2) / (27.0f + 9.0f * x2);
    }

    void processBlock(float* outL, float* outR, int numSamples) {
        if (numSamples <= 0) return;

        const float gain = params_.masterGain;
        constexpr int kChunk = 64;
        alignas(32) float voiceL[kChunk];
        alignas(32) float voiceR[kChunk];
        alignas(32) float bridge[kChunk];
        alignas(32) float sympL[kChunk];
        alignas(32) float sympR[kChunk];
        alignas(32) float encL[kChunk];
        alignas(32) float encR[kChunk];

        int offset = 0;
        while (offset < numSamples) {
            const int n = std::min(kChunk, numSamples - offset);

            std::fill(voiceL, voiceL + n, 0.0f);
            std::fill(voiceR, voiceR + n, 0.0f);
            std::fill(bridge, bridge + n, 0.0f);

            for (auto& v : voices_) {
                if (v.isActive()) {
                    v.processBlock(pedals_, voiceL, voiceR, bridge, n);
                }
            }

            // 88-string Sympathetic Harp (auto-sleeps when silent)
            harp_.processBlock(bridge, pedals_, params_, prepSlots_, sympL, sympR, n);

            for (int i = 0; i < n; ++i) {
                voiceL[i] += sympL[i];
                voiceR[i] += sympR[i];
            }

            // Soundboard modal bank + FDN enclosure (auto-sleeps when silent)
            enclosure_.processBlock(voiceL, voiceR, params_, encL, encR, n);

            // Fast Padé soft-clip safety stage
            for (int i = 0; i < n; ++i) {
                outL[offset + i] = fastTanh(encL[i] * gain);
                outR[offset + i] = fastTanh(encR[i] * gain);
            }

            offset += n;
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
