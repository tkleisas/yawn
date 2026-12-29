#pragma once

#include "PianoParameters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace bokontep {

// Dense Acoustic Soundboard & Enclosure model:
//  1) 32-mode dense spruce soundboard resonator bank (78 Hz .. 3.6 kHz, broad woody Q)
//     modeling the overlapping structural modes of a Grand vs. Upright soundboard
//  2) 8-channel orthogonal Hadamard Feedback Delay Network (FDN) with prime acoustic
//     delay lengths modeling the wooden rim, cabinet, and lid/panel reflections
class SoundboardEnclosure {
public:
    static constexpr size_t kNumModes = 32;
    static constexpr size_t kFdnChannels = 8;

    void prepare(double sampleRate) {
        sampleRate_ = sampleRate;
        // Support up to 4.0x Giant Piano scale (2x FDN delay lengths -> ~110 ms max)
        const size_t maxFdnDelay = static_cast<size_t>(sampleRate * 0.125) + 16;
        for (auto& dl : fdnBuf_) {
            size_t sz = 1;
            while (sz < maxFdnDelay) {
                sz <<= 1;
            }
            dl.assign(sz, 0.0f);
        }
        fdnMask_ = fdnBuf_[0].size() - 1;
        reset();
        updateProfile(PianoModel::Grand, 0.85f, 1.0f, BoardMaterial::SpruceWood);
    }

    void reset() {
        z1_.fill(0.0f);
        z2_.fill(0.0f);
        for (size_t c = 0; c < kFdnChannels; ++c) {
            std::fill(fdnBuf_[c].begin(), fdnBuf_[c].end(), 0.0f);
            fdnWrite_[c] = 0;
            fdnLp_[c] = 0.0f;
        }
        lidLpL_ = 0.0f;
        lidLpR_ = 0.0f;
        tailEnergy_ = 0.0f;
    }

    void updateProfile(PianoModel model,
                       float lidPosition,
                       float pianoScale = 1.0f,
                       BoardMaterial material = BoardMaterial::SpruceWood) {
        const float lid = std::clamp(lidPosition, 0.0f, 1.0f);
        const float scale = std::clamp(pianoScale, 0.25f, 4.0f);
        if (lastModel_ == model &&
            std::abs(lastLid_ - lid) < 1e-4f &&
            std::abs(lastScale_ - scale) < 1e-4f &&
            lastMaterial_ == material) {
            return;
        }
        lastModel_ = model;
        lastLid_ = lid;
        lastScale_ = scale;
        lastMaterial_ = material;

        const bool isUpright = (model == PianoModel::Upright);
        constexpr double kTwoPi = 6.28318530717958647692;

        // Larger Piano Scale lowers soundboard modal frequencies (massive wooden monolith);
        // Micro scale raises them (tiny toy/celesta box).
        const double freqScale = 1.0 / std::sqrt(static_cast<double>(scale));
        const double fStart = (isUpright ? 112.0 : 78.0) * freqScale;
        const double fEnd   = (material == BoardMaterial::GlassCrystal ? 6200.0
                               : (material == BoardMaterial::MetallicPlate ? 5200.0
                                  : (isUpright ? 3400.0 : 3650.0))) * std::clamp(freqScale, 0.65, 1.45);
        const double ratio  = std::pow(fEnd / std::max(28.0, fStart), 1.0 / static_cast<double>(kNumModes - 1));

        for (size_t i = 0; i < kNumModes; ++i) {
            const double jitter = 1.0 + 0.032 * std::sin(static_cast<double>(i) * 2.17 + (isUpright ? 1.3 : 0.4));
            const double f = std::clamp(fStart * std::pow(ratio, static_cast<double>(i)) * jitter,
                                        28.0, sampleRate_ * 0.42);
            const double norm = static_cast<double>(i) / static_cast<double>(kNumModes - 1);

            double q = isUpright ? (3.2 + 2.2 * std::sin(norm * 3.14159))
                                 : (2.8 + 2.4 * std::sin(norm * 3.14159));
            double gain = 0.20 * std::pow(1.0 - 0.72 * norm, 1.35);

            if (material == BoardMaterial::MetallicPlate) {
                q *= 2.4; // Shimmering metallic plate/gong resonances
                gain = 0.18 * std::pow(1.0 - 0.42 * norm, 0.9);
            } else if (material == BoardMaterial::GlassCrystal) {
                q *= 3.2; // High-Q crystalline glass/bell body
                gain = 0.16 * (0.55 + 0.75 * std::sin(norm * 3.14159));
            } else {
                if (isUpright && f > 220.0 && f < 850.0) {
                    gain *= 1.25;
                } else if (!isUpright && f > 80.0 && f < 340.0) {
                    gain *= 1.22;
                }
            }

            const double w0 = kTwoPi * f / sampleRate_;
            const double alpha = std::sin(w0) / (2.0 * q);
            const double a0 = 1.0 + alpha;

            b0_[i] = static_cast<float>((alpha / a0) * gain);
            b2_[i] = -b0_[i];
            a1_[i] = static_cast<float>((-2.0 * std::cos(w0)) / a0);
            a2_[i] = static_cast<float>((1.0 - alpha) / a0);

            const float pan = 0.5f + 0.30f * std::sin(static_cast<float>(i) * 1.45f);
            panL_[i] = pan;
            panR_[i] = 1.0f - pan;
        }

        // 8-channel prime acoustic delay lengths scaled by sqrt(pianoScale)
        static constexpr std::array<float, kFdnChannels> kGrandMs = {
            9.7f, 13.1f, 17.9f, 22.7f, 28.3f, 34.9f, 41.9f, 49.1f
        };
        static constexpr std::array<float, kFdnChannels> kUprightMs = {
            5.3f, 7.9f, 10.7f, 13.9f, 17.3f, 21.1f, 25.7f, 30.7f
        };
        const auto& ms = isUpright ? kUprightMs : kGrandMs;
        const float delayScale = std::sqrt(scale);

        for (size_t c = 0; c < kFdnChannels; ++c) {
            const size_t d = static_cast<size_t>(sampleRate_ * ms[c] * delayScale * 0.001);
            fdnDelay_[c] = std::clamp<size_t>(d, 4, fdnMask_ - 2);
        }

        float fbBoost = (material == BoardMaterial::SpruceWood) ? 0.0f : 0.07f;
        fdnFeedback_ = std::clamp((isUpright ? (0.64f - 0.06f * lid) : (0.74f - 0.05f * lid)) + fbBoost, 0.35f, 0.84f);
        fdnDampCoeff_ = (material == BoardMaterial::GlassCrystal)
                            ? (0.45f + 0.40f * lid)
                            : (isUpright ? (0.15f + 0.24f * lid) : (0.18f + 0.32f * lid));

        const float lidCutoffHz = (material == BoardMaterial::GlassCrystal)
                                      ? (3200.0f + 12000.0f * lid * lid)
                                      : (isUpright ? (1600.0f + 6800.0f * lid * lid)
                                                   : (2000.0f + 9200.0f * lid * lid));
        const float rc = 1.0f / (6.2831853f * lidCutoffHz);
        const float dt = static_cast<float>(1.0 / sampleRate_);
        lidLpAlpha_ = std::clamp(dt / (rc + dt), 0.05f, 0.92f);
    }

    void processBlock(const float* inL,
                      const float* inR,
                      const GlobalParams& params,
                      float* outL,
                      float* outR,
                      int numSamples) {
        if (numSamples <= 0) return;

        // Update coefficients at most once per block
        updateProfile(params.model, params.lidPosition, params.pianoScale, params.boardMaterial);

        float maxIn = 0.0f;
        for (int s = 0; s < numSamples; ++s) {
            const float a = std::max(std::abs(inL[s]), std::abs(inR[s]));
            if (a > maxIn) maxIn = a;
        }

        // Auto-sleep when both input and enclosure tail are silent
        if (maxIn < 1.0e-7f && tailEnergy_ < 1.0e-7f) {
            std::fill(outL, outL + numSamples, 0.0f);
            std::fill(outR, outR + numSamples, 0.0f);
            return;
        }

        const float bodyMix = std::clamp(params.bodyResonance, 0.0f, 1.0f);
        if (bodyMix <= 0.001f) {
            float maxOut = 0.0f;
            for (int s = 0; s < numSamples; ++s) {
                lidLpL_ += lidLpAlpha_ * (inL[s] - lidLpL_);
                lidLpR_ += lidLpAlpha_ * (inR[s] - lidLpR_);
                outL[s] = lidLpL_;
                outR[s] = lidLpR_;
                const float a = std::max(std::abs(lidLpL_), std::abs(lidLpR_));
                if (a > maxOut) maxOut = a;
            }
            tailEnergy_ = std::max(maxOut, tailEnergy_ * 0.90f);
            return;
        }

        const float dryGain  = 1.0f - 0.32f * bodyMix;
        const float wetModal = 0.68f * bodyMix;
        const float wetFdn   = 0.52f * bodyMix;

        const float* b0 = b0_.data();
        const float* b2 = b2_.data();
        const float* a1 = a1_.data();
        const float* a2 = a2_.data();
        float* z1 = z1_.data();
        float* z2 = z2_.data();
        const float* panL = panL_.data();
        const float* panR = panR_.data();

        float maxOut = 0.0f;
        for (int s = 0; s < numSamples; ++s) {
            const float xL = inL[s];
            const float xR = inR[s];

            lidLpL_ += lidLpAlpha_ * (xL - lidLpL_);
            lidLpR_ += lidLpAlpha_ * (xR - lidLpR_);

            // 1. 32-mode SoA soundboard plate (auto-vectorizable across modes)
            const float monoIn = 0.5f * (xL + xR);
            float modalL = 0.0f;
            float modalR = 0.0f;
            for (size_t i = 0; i < kNumModes; ++i) {
                const float y = b0[i] * monoIn + z1[i];
                z1[i] = z2[i] - a1[i] * y;
                z2[i] = b2[i] * monoIn - a2[i] * y;
                modalL += y * panL[i];
                modalR += y * panR[i];
            }

            // 2. 8-channel orthogonal Hadamard FDN
            float d[kFdnChannels];
            for (size_t c = 0; c < kFdnChannels; ++c) {
                const size_t readIdx = (fdnWrite_[c] - fdnDelay_[c]) & fdnMask_;
                const float raw = fdnBuf_[c][readIdx];
                fdnLp_[c] += fdnDampCoeff_ * (raw - fdnLp_[c]);
                d[c] = fdnLp_[c] * fdnFeedback_;
            }

            const float a0_ = d[0] + d[1], a1_ = d[0] - d[1];
            const float a2_ = d[2] + d[3], a3_ = d[2] - d[3];
            const float a4_ = d[4] + d[5], a5_ = d[4] - d[5];
            const float a6_ = d[6] + d[7], a7_ = d[6] - d[7];

            const float b0_ = a0_ + a2_, b1_ = a1_ + a3_, b2_ = a0_ - a2_, b3_ = a1_ - a3_;
            const float b4_ = a4_ + a6_, b5_ = a5_ + a7_, b6_ = a4_ - a6_, b7_ = a5_ - a7_;

            constexpr float kInvSqrt8 = 0.35355339f;
            const float h[kFdnChannels] = {
                (b0_ + b4_) * kInvSqrt8, (b1_ + b5_) * kInvSqrt8,
                (b2_ + b6_) * kInvSqrt8, (b3_ + b7_) * kInvSqrt8,
                (b0_ - b4_) * kInvSqrt8, (b1_ - b5_) * kInvSqrt8,
                (b2_ - b6_) * kInvSqrt8, (b3_ - b7_) * kInvSqrt8
            };

            const float encInL = xL * 0.40f + modalL * 0.60f;
            const float encInR = xR * 0.40f + modalR * 0.60f;

            const float inject[kFdnChannels] = {
                encInL, encInR, encInL * 0.8f, encInR * 0.8f,
                (encInL - encInR) * 0.6f, (encInR - encInL) * 0.6f,
                (encInL + encInR) * 0.5f, (encInL + encInR) * 0.5f
            };

            for (size_t c = 0; c < kFdnChannels; ++c) {
                float v = h[c] + inject[c] * 0.45f;
                if (std::abs(v) < 1.0e-18f) {
                    v = 0.0f;
                }
                fdnBuf_[c][fdnWrite_[c]] = v;
                fdnWrite_[c] = (fdnWrite_[c] + 1) & fdnMask_;
            }

            const float fdnL = 0.28f * (d[0] + d[2] + d[4] + d[6]);
            const float fdnR = 0.28f * (d[1] + d[3] + d[5] + d[7]);

            const float yL = lidLpL_ * dryGain + modalL * wetModal + fdnL * wetFdn;
            const float yR = lidLpR_ * dryGain + modalR * wetModal + fdnR * wetFdn;
            outL[s] = yL;
            outR[s] = yR;

            const float a = std::max(std::abs(yL), std::abs(yR));
            if (a > maxOut) maxOut = a;
        }

        tailEnergy_ = std::max(maxOut, std::max(maxIn, tailEnergy_ * 0.92f));
    }

    void processSample(float inL, float inR, const GlobalParams& params, float& outL, float& outR) {
        processBlock(&inL, &inR, params, &outL, &outR, 1);
    }

private:
    double sampleRate_ = 48000.0;
    // Aligned Structure-of-Arrays (SoA) modal biquads for SIMD vectorization
    alignas(32) std::array<float, kNumModes> b0_{};
    alignas(32) std::array<float, kNumModes> b2_{};
    alignas(32) std::array<float, kNumModes> a1_{};
    alignas(32) std::array<float, kNumModes> a2_{};
    alignas(32) std::array<float, kNumModes> z1_{};
    alignas(32) std::array<float, kNumModes> z2_{};
    alignas(32) std::array<float, kNumModes> panL_{};
    alignas(32) std::array<float, kNumModes> panR_{};

    std::array<std::vector<float>, kFdnChannels> fdnBuf_{};
    size_t fdnMask_ = 0;
    std::array<size_t, kFdnChannels> fdnDelay_{};
    std::array<size_t, kFdnChannels> fdnWrite_{};
    std::array<float, kFdnChannels> fdnLp_{};

    float fdnFeedback_ = 0.68f;
    float fdnDampCoeff_ = 0.4f;
    float lidLpAlpha_ = 0.8f;
    float tailEnergy_ = 0.0f;
    float lidLpL_ = 0.0f;
    float lidLpR_ = 0.0f;

    PianoModel lastModel_ = PianoModel::Upright; // force initial update
    float lastLid_ = -1.0f;
    float lastScale_ = -1.0f;
    BoardMaterial lastMaterial_ = BoardMaterial::GlassCrystal;
};

} // namespace bokontep
