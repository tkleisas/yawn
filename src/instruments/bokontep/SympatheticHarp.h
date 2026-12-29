#pragma once

#include "PedalState.h"
#include "PianoParameters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace bokontep {

// 88-string Tunable Sympathetic Resonance Harp (MIDI 21..108).
// Supports:
//  - Natural 88-key piano sympathetic resonance (sustain, half-pedal, silently held keys, undamped treble)
//  - Transposed sympathetic shimmer (-24..+24 semitones)
//  - Scale/Drone Lock modes (Open Fifths, Major/Minor Pentatonic, Sitar/Taraf) with Root & Drone Sustain
//  - 24-band live energy telemetry for the UI Sympathetic Harp Visualizer
class SympatheticHarp {
public:
    static constexpr int kFirstNote = 21;
    static constexpr int kNumKeys = 88;
    static constexpr int kVisBands = 24;

    void prepare(double sampleRate) {
        sampleRate_ = sampleRate;
        // Allocate enough delay for lowest possible transposed sympathetic string (24 Hz)
        const size_t maxBassSamples = static_cast<size_t>(sampleRate / 22.0) + 16;
        for (int i = 0; i < kNumKeys; ++i) {
            const int midiNote = kFirstNote + i;
            const float approxHz = 440.0f * std::pow(2.0f, (static_cast<float>(midiNote - 12) - 69.0f) / 12.0f);
            const size_t maxSamples = std::min(maxBassSamples,
                                               static_cast<size_t>(sampleRate / std::max(24.0f, approxHz * 0.85f)) + 8);
            strings_[static_cast<size_t>(i)].allocate(maxSamples);
        }
        reset();
        updateTuning(GlobalParams{});
    }

    void reset() {
        for (auto& s : strings_) {
            s.reset();
        }
        inLp_ = 0.0f;
        inHpX1_ = 0.0f;
        inHpY1_ = 0.0f;
        outDcXL_ = 0.0f;
        outDcYL_ = 0.0f;
        outDcXR_ = 0.0f;
        outDcYR_ = 0.0f;
        harpEnergy_ = 0.0f;
    }

    static int quantizeNoteToScale(int midiNote, SympatheticMode mode, int root) {
        if (mode == SympatheticMode::Natural || mode == SympatheticMode::Transpose) {
            return midiNote;
        }
        static constexpr int kFifths[2]   = {0, 7};
        static constexpr int kMajPent[5]  = {0, 2, 4, 7, 9};
        static constexpr int kMinPent[5]  = {0, 3, 5, 7, 10};
        static constexpr int kSitar[7]    = {0, 2, 4, 6, 7, 9, 11}; // Raga Yaman / Taraf

        const int* scale = kFifths;
        int len = 2;
        if (mode == SympatheticMode::MajorPentatonic)      { scale = kMajPent; len = 5; }
        else if (mode == SympatheticMode::MinorPentatonic) { scale = kMinPent; len = 5; }
        else if (mode == SympatheticMode::SitarTaraf)      { scale = kSitar;   len = 7; }

        const int r = ((root % 12) + 12) % 12;
        const int rel = ((midiNote - r) % 12 + 12) % 12;
        const int baseOct = midiNote - rel;

        int bestDist = 99;
        int bestSemi = scale[0];
        for (int i = 0; i < len; ++i) {
            int d = std::abs(rel - scale[i]);
            if (d > 6) d = 12 - d;
            if (d < bestDist) {
                bestDist = d;
                bestSemi = scale[i];
            }
        }
        return baseOct + bestSemi;
    }

    void updateTuning(const GlobalParams& params) {
        if (lastModel_ == params.model &&
            std::abs(lastStretch_ - params.stretchTuning) < 1e-4f &&
            std::abs(lastDecay_ - params.decay) < 1e-4f &&
            std::abs(lastScale_ - params.pianoScale) < 1e-4f &&
            lastSympMode_ == params.sympMode &&
            lastSympRoot_ == params.sympRoot &&
            lastSympTranspose_ == params.sympTranspose) {
            return;
        }
        lastModel_ = params.model;
        lastStretch_ = params.stretchTuning;
        lastDecay_ = params.decay;
        lastScale_ = params.pianoScale;
        lastSympMode_ = params.sympMode;
        lastSympRoot_ = params.sympRoot;
        lastSympTranspose_ = params.sympTranspose;

        const bool isUpright = (params.model == PianoModel::Upright);
        const float decayScale = (0.45f + 1.15f * std::clamp(params.decay, 0.0f, 1.0f)) *
                                 std::pow(std::clamp(params.pianoScale, 0.25f, 4.0f), 0.5f);
        const float modelDecay = isUpright ? 0.72f : 1.0f;

        for (int i = 0; i < kNumKeys; ++i) {
            const int midiNote = kFirstNote + i;
            const float keyPos = static_cast<float>(i) / 87.0f;

            // Apply scale lock + transpose
            int targetNote = quantizeNoteToScale(midiNote, params.sympMode, params.sympRoot);
            if (params.sympMode != SympatheticMode::Natural) {
                targetNote += std::clamp(params.sympTranspose, -24, 24);
            }
            targetNote = std::clamp(targetNote, 21, 114);

            const float stretchCents = computeRailsbackCents(std::clamp(targetNote, 21, 108), isUpright, params.stretchTuning);
            const float totalSemitones = (static_cast<float>(targetNote) - 69.0f) + (stretchCents / 100.0f);
            const float freq = std::clamp(440.0f * std::pow(2.0f, totalSemitones / 12.0f),
                                          26.0f, static_cast<float>(sampleRate_ * 0.40));

            const float lpCoeff = isUpright ? (0.30f + 0.30f * keyPos) : (0.36f + 0.36f * keyPos);
            const float lpDelay = (1.0f - lpCoeff) / std::max(0.05f, lpCoeff) * 0.5f;
            const float delaySamples = std::max(2.0f, static_cast<float>(sampleRate_) / freq - lpDelay);

            const float t60 = (8.5f * std::pow(0.10f, keyPos) + 0.60f) * decayScale * modelDecay;
            const float cycles = std::max(1.0f, freq * t60);
            const float loopGain = std::clamp(std::pow(10.0f, -3.0f / cycles), 0.90f, 0.9993f);

            auto& s = strings_[static_cast<size_t>(i)];
            s.setParameters(delaySamples, loopGain, lpCoeff, midiNote <= 88, keyPos);
        }
    }

    void processBlock(const float* bridgeInput,
                      const PedalState& pedals,
                      const GlobalParams& params,
                      const std::array<KeyPrepSlot, kNumKeys>& prepSlots,
                      float* outL,
                      float* outR,
                      int numSamples) {
        if (numSamples <= 0) return;

        const float sympAmount = std::clamp(params.sympathetic, 0.0f, 1.0f);
        if (sympAmount <= 0.001f) {
            std::fill(outL, outL + numSamples, 0.0f);
            std::fill(outR, outR + numSamples, 0.0f);
            return;
        }

        const bool isUpright = (params.model == PianoModel::Upright);
        const float lpAlpha = isUpright ? 0.32f : 0.44f;
        const float modelCoupling = isUpright ? 0.012f : 0.017f;
        const float exciteGain = modelCoupling * sympAmount;
        const float width = std::clamp(params.stereoWidth, 0.0f, 1.0f);
        const float droneLift = std::clamp(params.sympDrone, 0.0f, 1.0f);
        const float outScale = 0.48f * sympAmount;

        // Process in fixed-size stack chunks (zero heap allocation, L1-cache friendly)
        constexpr int kChunk = 64;
        float exciteBuf[kChunk];
        float sumL[kChunk];
        float sumR[kChunk];

        int offset = 0;
        while (offset < numSamples) {
            const int n = std::min(kChunk, numSamples - offset);

            // 1. Pre-filter bridge excitation and measure peak input energy
            float maxExcite = 0.0f;
            for (int s = 0; s < n; ++s) {
                const float bi = bridgeInput[offset + s];
                const float hp = bi - inHpX1_ + 0.991f * inHpY1_;
                inHpX1_ = bi;
                inHpY1_ = hp;
                inLp_ += lpAlpha * (hp - inLp_);
                const float ex = inLp_ * exciteGain;
                exciteBuf[s] = ex;
                const float aex = std::abs(ex);
                if (aex > maxExcite) maxExcite = aex;
            }

            // Auto-sleep when bridge input and sympathetic harp are both silent
            if (maxExcite < 1.0e-7f && harpEnergy_ < 1.0e-7f) {
                std::fill(outL + offset, outL + offset + n, 0.0f);
                std::fill(outR + offset, outR + offset + n, 0.0f);
                offset += n;
                continue;
            }

            std::fill(sumL, sumL + n, 0.0f);
            std::fill(sumR, sumR + n, 0.0f);

            float maxStringEnergy = 0.0f;
            for (int i = 0; i < kNumKeys; ++i) {
                auto& str = strings_[static_cast<size_t>(i)];
                const int midiNote = kFirstNote + i;
                float damper = pedals.getDamperAmount(midiNote, str.hasDamper);
                damper *= (1.0f - droneLift);

                const auto& prep = prepSlots[static_cast<size_t>(i)];
                if (prep.type == PrepType::FeltMute) {
                    damper = std::clamp(damper + 0.85f * prep.intensity, 0.0f, 1.0f);
                }

                const float exScale = 1.0f - 0.92f * damper;
                if (str.energy < 1.0e-6f && (damper > 0.98f || maxExcite * exScale < 1.0e-7f)) {
                    continue;
                }

                const float pan = (str.keyPos * 2.0f - 1.0f) * 0.72f * width;
                const float gR = 0.5f * (1.0f + pan);
                const float gL = 1.0f - gR;
                const float dampAtten = (damper > 0.001f) ? (1.0f - 0.16f * damper * damper) : 1.0f;
                const float effLoopGain = str.loopGain * dampAtten;
                const size_t mask = str.mask;
                const size_t intDelay = str.intDelay;
                const float frac = str.frac;
                const float lpCoeff = str.lpCoeff;
                float* buf = str.buf.data();
                size_t wIdx = str.writeIdx;
                float lpSt = str.lpState;
                float eng = str.energy;

                for (int s = 0; s < n; ++s) {
                    const size_t idx0 = (wIdx - intDelay) & mask;
                    const size_t idx1 = (idx0 - 1) & mask;
                    const float delayed = buf[idx0] + frac * (buf[idx1] - buf[idx0]);

                    lpSt += lpCoeff * (delayed - lpSt);
                    float next = lpSt * effLoopGain + exciteBuf[s] * exScale;
                    if (std::abs(next) < 1.0e-18f) {
                        next = 0.0f;
                    }

                    buf[wIdx] = next;
                    wIdx = (wIdx + 1) & mask;

                    eng = eng * 0.997f + std::abs(delayed) * 0.003f;
                    sumL[s] += delayed * gL;
                    sumR[s] += delayed * gR;
                }

                str.writeIdx = wIdx;
                str.lpState = lpSt;
                str.energy = eng;
                if (eng > maxStringEnergy) maxStringEnergy = eng;
            }

            harpEnergy_ = std::max(maxStringEnergy, maxExcite);

            for (int s = 0; s < n; ++s) {
                const float dcL = sumL[s] - outDcXL_ + 0.996f * outDcYL_;
                outDcXL_ = sumL[s];
                outDcYL_ = dcL;

                const float dcR = sumR[s] - outDcXR_ + 0.996f * outDcYR_;
                outDcXR_ = sumR[s];
                outDcYR_ = dcR;

                outL[offset + s] = dcL * outScale;
                outR[offset + s] = dcR * outScale;
            }

            offset += n;
        }
    }

    void processSample(float bridgeInput,
                       const PedalState& pedals,
                       const GlobalParams& params,
                       const std::array<KeyPrepSlot, kNumKeys>& prepSlots,
                       float& outL,
                       float& outR) {
        processBlock(&bridgeInput, pedals, params, prepSlots, &outL, &outR, 1);
    }

    // Aggregates the 88 sympathetic string energies into 24 visual harp bins for UI telemetry.
    void fillVisualBands(std::array<float, kVisBands>& bands) const {
        bands.fill(0.0f);
        for (int i = 0; i < kNumKeys; ++i) {
            const int b = std::min(kVisBands - 1, (i * kVisBands) / kNumKeys);
            bands[static_cast<size_t>(b)] = std::max(bands[static_cast<size_t>(b)],
                                                     strings_[static_cast<size_t>(i)].energy);
        }
    }

private:
    struct SympString {
        std::vector<float> buf;
        size_t mask = 0;
        size_t writeIdx = 0;
        size_t intDelay = 2;
        float frac = 0.0f;
        float loopGain = 0.99f;
        float lpCoeff = 0.4f;
        float lpState = 0.0f;
        float energy = 0.0f;
        float keyPos = 0.5f;
        bool hasDamper = true;

        void allocate(size_t maxSamples) {
            size_t sz = 1;
            while (sz < maxSamples + 4) {
                sz <<= 1;
            }
            buf.assign(sz, 0.0f);
            mask = sz - 1;
            reset();
        }

        void reset() {
            std::fill(buf.begin(), buf.end(), 0.0f);
            writeIdx = 0;
            lpState = 0.0f;
            energy = 0.0f;
        }

        void setParameters(float delaySamples, float gain, float lp, bool damper, float pos) {
            const float maxAllowed = static_cast<float>(mask - 2);
            const float d = std::clamp(delaySamples, 2.0f, maxAllowed);
            intDelay = static_cast<size_t>(std::floor(d));
            frac = d - static_cast<float>(intDelay);
            loopGain = gain;
            lpCoeff = lp;
            hasDamper = damper;
            keyPos = pos;
        }

        inline float step(float input, float damper) {
            const size_t idx0 = (writeIdx - intDelay) & mask;
            const size_t idx1 = (idx0 - 1) & mask;
            const float delayed = buf[idx0] + frac * (buf[idx1] - buf[idx0]);

            lpState += lpCoeff * (delayed - lpState);

            const float dampAtten = (damper > 0.001f) ? (1.0f - 0.16f * damper * damper) : 1.0f;
            float next = lpState * loopGain * dampAtten + input;

            if (std::abs(next) < 1.0e-18f) {
                next = 0.0f;
            }

            buf[writeIdx] = next;
            writeIdx = (writeIdx + 1) & mask;

            energy = energy * 0.997f + std::abs(delayed) * 0.003f;
            return delayed;
        }
    };

    double sampleRate_ = 48000.0;
    std::array<SympString, kNumKeys> strings_{};

    PianoModel lastModel_ = PianoModel::Upright;
    float lastStretch_ = -1.0f;
    float lastDecay_ = -1.0f;
    float lastScale_ = -1.0f;
    SympatheticMode lastSympMode_ = SympatheticMode::SitarTaraf;
    int lastSympRoot_ = -1;
    int lastSympTranspose_ = 99;

    float inLp_ = 0.0f;
    float inHpX1_ = 0.0f;
    float inHpY1_ = 0.0f;
    float outDcXL_ = 0.0f;
    float outDcYL_ = 0.0f;
    float outDcXR_ = 0.0f;
    float outDcYR_ = 0.0f;
    float harpEnergy_ = 0.0f;
};

} // namespace bokontep
