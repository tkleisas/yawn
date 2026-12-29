#pragma once

#include "PedalState.h"
#include "PianoParameters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace bokontep {

// Pianoteq-style Modal Piano Voice with Extended/Surreal Physics:
// - Up to 32 paired Prompt (vertical) + Singing (horizontal/unison) complex phasor modes
// - Exact stiff-string inharmonicity + Piano Scale (0.25x Micro .. 4.0x Giant) + Inharmonicity Warp (-1..+1)
// - 4 Exciters: Hammer (acoustic felt), Plucked (harpsichord/harp), Bowed (continuous rosin), E-Bow (magnetic swell)
// - Full per-key Prepared Piano support (Felt/Mute, Bolt/Screw mode shifting + rattle, Tack)
class PianoVoice {
public:
    static constexpr int kMaxPartials = 32;

    void prepare(double sampleRate) {
        sampleRate_ = sampleRate;
        reset();
    }

    void reset() {
        active_ = false;
        midiNote_ = -1;
        numPartials_ = 0;
        ageSamples_ = 0;
        smoothedDamper_ = 0.0f;
        energy_ = 0.0f;
        bowEnv_ = 0.0f;
        bowLp_ = 0.0f;
        thumpEnv_ = 0.0f;
        thumpLp_ = 0.0f;
        thumpHpX_ = 0.0f;
        thumpHpY_ = 0.0f;
        rattleHpX_ = 0.0f;
        rattleHpY_ = 0.0f;
        reA_.fill(0.0f);
        imA_.fill(0.0f);
        reB_.fill(0.0f);
        imB_.fill(0.0f);
        driveWeight_.fill(0.0f);
    }

    void noteOn(int midiNote,
                float velocity,
                const GlobalParams& params,
                const PedalState& pedals,
                const KeyPrepSlot& prep,
                uint64_t triggerStamp) {
        const bool isRestrike = (active_ && midiNote_ == midiNote);
        midiNote_ = midiNote;
        triggerStamp_ = triggerStamp;
        ageSamples_ = 0;
        active_ = true;
        prep_ = prep;
        exciterMode_ = params.exciterMode;

        physics_ = computeKeyPhysics(midiNote, params);
        const bool isUpright = (params.model == PianoModel::Upright);
        const float keyPos = std::clamp((static_cast<float>(midiNote) - 21.0f) / 87.0f, 0.0f, 1.0f);
        const float vel = std::clamp(velocity, 0.01f, 1.0f);
        const float unaCorda = pedals.getUnaCorda();
        const float scale = std::clamp(params.pianoScale, 0.25f, 4.0f);

        float effVel = vel;
        float effHardness = std::clamp(params.hammerHardness, 0.0f, 1.0f);
        if (isUpright) {
            effVel *= (1.0f - 0.30f * unaCorda);
            effHardness *= (1.0f - 0.15f * unaCorda);
        } else {
            effVel *= (1.0f - 0.14f * unaCorda);
            effHardness *= (1.0f - 0.38f * unaCorda);
        }

        // Physical piano inharmonicity B(keyPos) scaled by Piano Scale:
        // Longer strings (scale > 1) -> much lower B (purer, massive grand harmonics);
        // Shorter micro strings (scale < 1) -> much higher B (bell/celesta/toy piano!).
        const float baseB = (0.00009f * std::pow(1.0f - keyPos, 2.0f) +
                             0.00018f * std::pow(10.0f, 1.85f * keyPos));
        const float userInharm = 0.25f + 1.5f * std::clamp(params.inharmonicity, 0.0f, 1.0f);
        const float scaleInharm = 1.0f / (scale * scale); // B scales as 1/L^2 physically!
        float B = baseB * userInharm * (isUpright ? 1.42f : 1.0f) * scaleInharm;

        // Extended Inharmonicity Warp [-1..+1]:
        //   > 0: pushes B massively positive -> bells, chimes, glass bars
        //   < 0: bends B negative -> impossible hollow/alien tones (partials bend flat!)
        const float warp = std::clamp(params.inharmonicityWarp, -1.0f, 1.0f);
        if (warp > 0.01f) {
            B += 0.028f * warp * warp;
        } else if (warp < -0.01f) {
            B = -0.0045f * warp * warp;
        }

        // Hammer / Exciter contact duration tau (seconds)
        float tauMs = (3.4f - 2.35f * std::pow(effVel, 0.72f)) * (1.35f - 0.72f * effHardness);
        tauMs *= (1.25f - 0.50f * keyPos);
        if (exciterMode_ == ExciterMode::Plucked) {
            tauMs = 0.22f + 0.35f * (1.0f - effHardness);
        } else if (exciterMode_ == ExciterMode::Bowed || exciterMode_ == ExciterMode::EBow) {
            tauMs = 1.8f;
        }
        if (prep.type == PrepType::Tack) {
            tauMs *= (1.0f - 0.72f * std::clamp(prep.intensity, 0.0f, 1.0f));
        }
        tauMs = std::clamp(tauMs, 0.16f, 4.5f);
        const float tauSec = tauMs * 0.001f;

        attackSamples_ = std::max(8, static_cast<int>(sampleRate_ * tauSec * 0.65));

        const float brightScale = 0.45f + 1.15f * std::clamp(params.brightness, 0.0f, 1.0f);
        const float hammerCutoffHz = std::clamp((1.15f / tauSec) * brightScale, 320.0f, 12500.0f);

        const float nyquistLimit = static_cast<float>(sampleRate_ * 0.43);
        const float f0 = physics_.fundamentalHz;
        const float beta = std::clamp(params.strikePosition, 0.05f, 0.45f);

        const float detuneRatio = physics_.unisonDetuneCents / 1200.0f;
        const bool isMultiString = (physics_.numStrings >= 2);
        const float baseT60 = physics_.baseDecaySeconds;

        uint32_t seed = static_cast<uint32_t>(midiNote * 747796405u + 2891336453u);
        auto nextRand01 = [&seed]() -> float {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed & 0xFFFFu) / 65536.0f;
        };

        const float baseReleaseT60 = 0.46f * std::pow(0.38f, keyPos) * std::pow(scale, 0.35f);
        damperSmoothAlpha_ = std::clamp(1.0f / static_cast<float>(sampleRate_ * 0.020), 0.0004f, 0.05f);

        int count = 0;
        constexpr float kTwoPi = 6.28318530718f;
        const float invSr = static_cast<float>(1.0 / sampleRate_);

        const float velGain = 0.065f + 0.52f * std::pow(effVel, 1.45f);
        bowVelocity_ = effVel;
        bowEnv_ = isRestrike ? bowEnv_ : 0.0f;
        bowAttackAlpha_ = (exciterMode_ == ExciterMode::EBow)
                              ? std::clamp(1.0f / static_cast<float>(sampleRate_ * 0.28), 0.00005f, 0.01f)
                              : std::clamp(1.0f / static_cast<float>(sampleRate_ * 0.095), 0.0001f, 0.02f);
        bowReleaseAlpha_ = std::clamp(1.0f / static_cast<float>(sampleRate_ * 0.035), 0.0002f, 0.03f);

        // Continuous exciters (Bowed / E-Bow) start softly and swell up while the key is held
        const float initImpulseScale = (exciterMode_ == ExciterMode::Bowed) ? 0.14f
                                       : (exciterMode_ == ExciterMode::EBow) ? 0.06f
                                                                             : 1.0f;

        for (int k = 1; k <= kMaxPartials; ++k) {
            const float kf = static_cast<float>(k);
            // Safe sqrt even for negative B (clamped at 0.12 so alien partials bend flat cleanly!)
            const float stiffTerm = std::max(0.12f, 1.0f + B * kf * kf);
            float fk = kf * f0 * std::sqrt(stiffTerm);

            if (prep.type == PrepType::Bolt) {
                const float inten = std::clamp(prep.intensity, 0.0f, 1.0f);
                const float pos = std::clamp(prep.position, 0.08f, 0.48f);
                const float nodeFactor = std::sin(3.14159265f * kf * pos);
                fk *= (1.0f + inten * 0.28f * nodeFactor * (k % 2 == 0 ? 1.0f : -0.75f));
            }

            if (fk >= nyquistLimit || fk < 18.0f) {
                break;
            }

            const size_t idx = static_cast<size_t>(count);

            const float strikeComb = std::abs(std::sin(3.14159265f * kf * beta));
            const float strikeAmp = (exciterMode_ == ExciterMode::Plucked)
                                        ? (0.06f + 0.94f * strikeComb) // sharper pluck comb
                                        : (0.14f + 0.86f * strikeComb);

            const float ratio = fk / hammerCutoffHz;
            float specAmp = 1.0f / (1.0f + std::pow(ratio, 2.2f));
            const float bassRad = std::clamp(fk / (fk + 75.0f / std::sqrt(scale)), 0.28f, 1.0f);

            const float slopeExp = (exciterMode_ == ExciterMode::Plucked) ? 0.58f : 0.72f;
            float partialAmp = (1.0f / std::pow(kf, slopeExp)) * strikeAmp * specAmp * bassRad;
            partialAmp *= (0.78f + 0.44f * nextRand01());

            if (prep.type == PrepType::FeltMute) {
                const float inten = std::clamp(prep.intensity, 0.0f, 1.0f);
                partialAmp *= std::exp(-0.42f * inten * (kf - 1.0f));
            } else if (prep.type == PrepType::Tack) {
                const float inten = std::clamp(prep.intensity, 0.0f, 1.0f);
                if (k >= 3) {
                    partialAmp *= (1.0f + 1.35f * inten);
                }
            } else if (prep.type == PrepType::Bolt) {
                const float inten = std::clamp(prep.intensity, 0.0f, 1.0f);
                if (k >= 2 && k <= 10) {
                    partialAmp *= (1.0f + 0.55f * inten);
                }
            }

            const float freqDecayFactor = 1.0f / (1.0f + 0.18f * std::pow(fk / 440.0f, 1.45f));
            float t60Prompt = std::max(0.08f, baseT60 * 0.52f * freqDecayFactor);
            float t60Sing   = std::max(0.14f, baseT60 * 1.18f * freqDecayFactor);

            if (prep.type == PrepType::FeltMute) {
                const float inten = std::clamp(prep.intensity, 0.0f, 1.0f);
                const float muteScale = (1.0f - 0.82f * inten) / (1.0f + 0.35f * inten * kf);
                t60Prompt = std::max(0.03f, t60Prompt * muteScale);
                t60Sing   = std::max(0.04f, t60Sing * muteScale);
            } else if (prep.type == PrepType::Bolt) {
                const float inten = std::clamp(prep.intensity, 0.0f, 1.0f);
                t60Prompt *= (1.0f - 0.30f * inten);
                t60Sing   *= (1.0f - 0.25f * inten);
            }

            rA_[idx] = std::exp(-6.907755f / (static_cast<float>(sampleRate_) * t60Prompt));
            rB_[idx] = std::exp(-6.907755f / (static_cast<float>(sampleRate_) * t60Sing));

            const float dampT60 = std::max(0.045f, baseReleaseT60 / (1.0f + 0.12f * kf));
            rDamp_[idx] = std::exp(-6.907755f / (static_cast<float>(sampleRate_) * dampT60));

            const float wA = kTwoPi * fk * invSr;
            const float beatScale = isMultiString ? (0.65f + 0.70f * nextRand01()) : 0.28f;
            const float beatSign = (k % 2 == 0) ? 1.0f : -1.0f;
            const float fkB = fk * (1.0f + beatSign * detuneRatio * beatScale);
            const float wB = kTwoPi * std::min(fkB, nyquistLimit) * invSr;

            cosA_[idx] = std::cos(wA);
            sinA_[idx] = std::sin(wA);
            cosB_[idx] = std::cos(wB);
            sinB_[idx] = std::sin(wB);

            // Continuous drive weights for Bowed & E-Bow modes
            if (exciterMode_ == ExciterMode::Bowed) {
                // Rosin bow drives fundamental + rich odd/even upper harmonics
                driveWeight_[idx] = partialAmp * (k <= 12 ? 1.0f : 0.45f) * 0.0022f;
            } else if (exciterMode_ == ExciterMode::EBow) {
                // Magnetic E-Bow drives fundamental + 2nd + 3rd harmonic cleanly (singing harmonic bloom!)
                if (k == 1)      driveWeight_[idx] = partialAmp * 0.0018f;
                else if (k == 2) driveWeight_[idx] = partialAmp * 0.0013f;
                else if (k == 3) driveWeight_[idx] = partialAmp * 0.0007f;
                else if (k == 4) driveWeight_[idx] = partialAmp * 0.00025f;
                else             driveWeight_[idx] = 0.0f;
            } else {
                driveWeight_[idx] = 0.0f;
            }

            const float ampTotal = partialAmp * velGain * initImpulseScale;
            const float singRatio = (!isUpright && isMultiString)
                                        ? (0.48f + 0.32f * unaCorda)
                                        : (isMultiString ? 0.48f : 0.32f);
            const float ampA = ampTotal * (1.0f - 0.35f * singRatio);
            const float ampB = ampTotal * singRatio;

            const float phaseB = nextRand01() * kTwoPi;
            if (!isRestrike) {
                reA_[idx] = 0.0f;
                imA_[idx] = ampA;
                reB_[idx] = std::cos(phaseB) * ampB * 0.25f;
                imB_[idx] = std::sin(phaseB) * ampB;
            } else {
                imA_[idx] += ampA;
                imB_[idx] += ampB * 0.85f;
            }

            ++count;
        }

        numPartials_ = count;

        // Mechanical onset knock (Hammer = warm wood knock, Plucked = tiny crisp plectrum click, Bowed/EBow = none)
        const float unaSoft = 1.0f - 0.35f * unaCorda;
        if (exciterMode_ == ExciterMode::Hammer) {
            thumpEnv_ = (0.032f + 0.11f * std::pow(effVel, 1.4f)) * unaSoft;
            thumpDecay_ = std::exp(-1.0f / static_cast<float>(sampleRate_ * (isUpright ? 0.009 : 0.013)));
            const float knockHz = (prep.type == PrepType::Tack)
                                      ? 2400.0f
                                      : (380.0f + 460.0f * effHardness + 260.0f * keyPos);
            thumpLpAlpha_ = std::clamp(kTwoPi * knockHz * invSr, 0.03f, 0.42f);
        } else if (exciterMode_ == ExciterMode::Plucked) {
            thumpEnv_ = (0.015f + 0.055f * effVel) * unaSoft;
            thumpDecay_ = std::exp(-1.0f / static_cast<float>(sampleRate_ * 0.0025));
            thumpLpAlpha_ = std::clamp(kTwoPi * 3400.0f * invSr, 0.15f, 0.65f);
        } else {
            thumpEnv_ = 0.0f;
        }

        rngState_ = static_cast<uint32_t>(midiNote * 2654435761u ^ static_cast<uint32_t>(triggerStamp * 1013904223u)) | 1u;

        const float pan = (keyPos * 2.0f - 1.0f) * 0.72f * std::clamp(params.stereoWidth, 0.0f, 1.0f);
        const float angle = (pan + 1.0f) * 0.25f * 3.1415926535f;
        panL_ = std::cos(angle);
        panR_ = std::sin(angle);

        voiceGain_ = 1.15f - 0.18f * keyPos;
    }

    void processBlock(const PedalState& pedals,
                      float* outL,
                      float* outR,
                      float* bridgeSum,
                      int numSamples) {
        if (!active_ || numSamples <= 0) {
            return;
        }

        const float targetDamper = pedals.getDamperAmount(midiNote_, physics_.hasDamper);
        const bool isContinuous = (exciterMode_ == ExciterMode::Bowed || exciterMode_ == ExciterMode::EBow);
        const bool keyHeld = isContinuous ? pedals.isKeyHeld(midiNote_) : false;
        const bool hasRattle = (prep_.type != PrepType::None && prep_.rattle > 0.01f);
        const float rattleR = hasRattle ? std::clamp(prep_.rattle, 0.0f, 1.0f) : 0.0f;
        const float rattleThresh = 0.020f * (1.15f - 0.75f * rattleR);
        const float rattleDrive = 8.0f + 16.0f * rattleR;
        const float rattleGain = 0.24f * rattleR;
        const uint64_t minActiveSamples = static_cast<uint64_t>(sampleRate_ * 0.08);

        const int nP = numPartials_;
        float* reA = reA_.data();
        float* imA = imA_.data();
        const float* cosA = cosA_.data();
        const float* sinA = sinA_.data();
        const float* rA = rA_.data();
        float* reB = reB_.data();
        float* imB = imB_.data();
        const float* cosB = cosB_.data();
        const float* sinB = sinB_.data();
        const float* rB = rB_.data();
        const float* rDamp = rDamp_.data();
        const float* driveW = driveWeight_.data();

        const float gL = voiceGain_ * panL_;
        const float gR = voiceGain_ * panR_;
        const float gB = voiceGain_;

        for (int s = 0; s < numSamples; ++s) {
            smoothedDamper_ += damperSmoothAlpha_ * (targetDamper - smoothedDamper_);
            const float d = smoothedDamper_;
            const bool isDamping = (d > 0.001f);

            float bowDrive = 0.0f;
            float bowRosinNoise = 0.0f;
            if (isContinuous) {
                const float targetBow = keyHeld ? (0.30f + 0.70f * bowVelocity_) : 0.0f;
                const float alpha = keyHeld ? bowAttackAlpha_ : bowReleaseAlpha_;
                bowEnv_ += alpha * (targetBow - bowEnv_);
                bowDrive = bowEnv_;

                if (exciterMode_ == ExciterMode::Bowed && bowDrive > 0.002f) {
                    rngState_ ^= rngState_ << 13;
                    rngState_ ^= rngState_ >> 17;
                    rngState_ ^= rngState_ << 5;
                    const float white = (static_cast<float>(rngState_ & 0xFFFFu) / 32768.0f) - 1.0f;
                    bowLp_ += 0.14f * (white - bowLp_);
                    bowRosinNoise = bowLp_ * bowDrive * 0.018f;
                }
            }

            const float driveCeiling = isContinuous ? std::clamp(1.0f - energy_ * 3.2f, 0.0f, 1.0f) : 0.0f;
            const float effDrive = bowDrive * driveCeiling;
            const bool hasDrive = (effDrive > 0.0005f);

            float sum = 0.0f;
            if (!hasDrive) {
                if (!isDamping) {
                    // Branchless SoA fast path (auto-vectorizes across partials)
                    for (int i = 0; i < nP; ++i) {
                        const float gAi = rA[i];
                        const float gBi = rB[i];
                        const float ra = reA[i], ia = imA[i];
                        const float rb = reB[i], ib = imB[i];
                        const float nReA = (ra * cosA[i] - ia * sinA[i]) * gAi;
                        const float nImA = (ra * sinA[i] + ia * cosA[i]) * gAi;
                        const float nReB = (rb * cosB[i] - ib * sinB[i]) * gBi;
                        const float nImB = (rb * sinB[i] + ib * cosB[i]) * gBi;
                        reA[i] = nReA;
                        imA[i] = nImA;
                        reB[i] = nReB;
                        imB[i] = nImB;
                        sum += nReA + nReB;
                    }
                } else {
                    // Branchless SoA damping path with hoisted d2
                    const float d2 = d * d;
                    for (int i = 0; i < nP; ++i) {
                        const float gAi = rA[i] + (rDamp[i] - rA[i]) * d2;
                        const float gBi = rB[i] + (rDamp[i] - rB[i]) * d2;
                        const float ra = reA[i], ia = imA[i];
                        const float rb = reB[i], ib = imB[i];
                        const float nReA = (ra * cosA[i] - ia * sinA[i]) * gAi;
                        const float nImA = (ra * sinA[i] + ia * cosA[i]) * gAi;
                        const float nReB = (rb * cosB[i] - ib * sinB[i]) * gBi;
                        const float nImB = (rb * sinB[i] + ib * cosB[i]) * gBi;
                        reA[i] = nReA;
                        imA[i] = nImA;
                        reB[i] = nReB;
                        imB[i] = nImB;
                        sum += nReA + nReB;
                    }
                }
            } else {
                const float d2 = isDamping ? (d * d) : 0.0f;
                for (int i = 0; i < nP; ++i) {
                    const float gAi = isDamping ? (rA[i] + (rDamp[i] - rA[i]) * d2) : rA[i];
                    const float gBi = isDamping ? (rB[i] + (rDamp[i] - rB[i]) * d2) : rB[i];
                    float nReA = (reA[i] * cosA[i] - imA[i] * sinA[i]) * gAi;
                    float nImA = (reA[i] * sinA[i] + imA[i] * cosA[i]) * gAi;
                    float nReB = (reB[i] * cosB[i] - imB[i] * sinB[i]) * gBi;
                    float nImB = (reB[i] * sinB[i] + imB[i] * cosB[i]) * gBi;

                    const float dw = driveW[i];
                    if (dw > 0.0f) {
                        const float invMagA = 1.0f / (std::sqrt(nReA * nReA + nImA * nImA) + 1.0e-5f);
                        const float pushA = effDrive * dw * invMagA;
                        nReA += nReA * pushA;
                        nImA += nImA * pushA;

                        const float invMagB = 1.0f / (std::sqrt(nReB * nReB + nImB * nImB) + 1.0e-5f);
                        const float pushB = effDrive * dw * 0.72f * invMagB;
                        nReB += nReB * pushB;
                        nImB += nImB * pushB;
                    }

                    reA[i] = nReA;
                    imA[i] = nImA;
                    reB[i] = nReB;
                    imB[i] = nImB;
                    sum += nReA + nReB;
                }
            }

            sum += bowRosinNoise;

            if (ageSamples_ < static_cast<uint64_t>(attackSamples_)) {
                const float t = static_cast<float>(ageSamples_) / static_cast<float>(attackSamples_);
                const float env = 0.5f - 0.5f * std::cos(3.14159265f * t);
                sum *= env;
            }

            if (hasRattle) {
                const float absV = std::abs(sum);
                if (absV > rattleThresh) {
                    const float excess = absV - rattleThresh;
                    const float buzz = std::tanh(excess * rattleDrive) * rattleGain;
                    const float hp = buzz - rattleHpX_ + 0.78f * rattleHpY_;
                    rattleHpX_ = buzz;
                    rattleHpY_ = hp;
                    sum += hp;
                }
            }

            if (thumpEnv_ > 1.0e-5f) {
                rngState_ ^= rngState_ << 13;
                rngState_ ^= rngState_ >> 17;
                rngState_ ^= rngState_ << 5;
                const float white = (static_cast<float>(rngState_ & 0xFFFFu) / 32768.0f) - 1.0f;
                thumpLp_ += thumpLpAlpha_ * (white - thumpLp_);
                const float hp = thumpLp_ - thumpHpX_ + 0.94f * thumpHpY_;
                thumpHpX_ = thumpLp_;
                thumpHpY_ = hp;
                sum += hp * thumpEnv_;
                thumpEnv_ *= thumpDecay_;
            }

            outL[s]      += sum * gL;
            outR[s]      += sum * gR;
            bridgeSum[s] += sum * gB;

            energy_ = energy_ * 0.998f + std::abs(sum * gB) * 0.002f;
            ++ageSamples_;

            if (!isContinuous || bowEnv_ < 0.001f) {
                if (ageSamples_ > minActiveSamples && energy_ < 1.5e-5f) {
                    active_ = false;
                    return;
                }
            }
        }
    }

    void processSample(const PedalState& pedals, float& outL, float& outR, float& bridgeSum) {
        processBlock(pedals, &outL, &outR, &bridgeSum, 1);
    }

    bool isActive() const { return active_; }
    int getMidiNote() const { return midiNote_; }
    uint64_t getTriggerStamp() const { return triggerStamp_; }
    float getEnergy() const { return energy_; }

private:
    double sampleRate_ = 48000.0;
    bool active_ = false;
    int midiNote_ = -1;
    int numPartials_ = 0;
    int attackSamples_ = 32;
    uint64_t triggerStamp_ = 0;
    uint64_t ageSamples_ = 0;

    KeyPhysics physics_{};
    KeyPrepSlot prep_{};
    ExciterMode exciterMode_ = ExciterMode::Hammer;

    // Aligned Structure-of-Arrays (SoA) partial storage for SIMD vectorization
    alignas(32) std::array<float, kMaxPartials> reA_{};
    alignas(32) std::array<float, kMaxPartials> imA_{};
    alignas(32) std::array<float, kMaxPartials> cosA_{};
    alignas(32) std::array<float, kMaxPartials> sinA_{};
    alignas(32) std::array<float, kMaxPartials> rA_{};

    alignas(32) std::array<float, kMaxPartials> reB_{};
    alignas(32) std::array<float, kMaxPartials> imB_{};
    alignas(32) std::array<float, kMaxPartials> cosB_{};
    alignas(32) std::array<float, kMaxPartials> sinB_{};
    alignas(32) std::array<float, kMaxPartials> rB_{};

    alignas(32) std::array<float, kMaxPartials> rDamp_{};
    alignas(32) std::array<float, kMaxPartials> driveWeight_{};

    float smoothedDamper_ = 0.0f;
    float damperSmoothAlpha_ = 0.001f;
    float panL_ = 0.707f;
    float panR_ = 0.707f;
    float voiceGain_ = 1.0f;
    float energy_ = 0.0f;

    float bowVelocity_ = 0.5f;
    float bowEnv_ = 0.0f;
    float bowAttackAlpha_ = 0.0002f;
    float bowReleaseAlpha_ = 0.001f;
    float bowLp_ = 0.0f;

    float thumpEnv_ = 0.0f;
    float thumpDecay_ = 0.995f;
    float thumpLpAlpha_ = 0.15f;
    float thumpLp_ = 0.0f;
    float thumpHpX_ = 0.0f;
    float thumpHpY_ = 0.0f;
    float rattleHpX_ = 0.0f;
    float rattleHpY_ = 0.0f;
    uint32_t rngState_ = 1u;
};

} // namespace bokontep
