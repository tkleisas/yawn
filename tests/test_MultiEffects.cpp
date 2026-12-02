#include <gtest/gtest.h>

#include "effects/MultiDelay.h"
#include "effects/MultiReverb.h"
#include "util/EffectChainJson.h"
#include "util/Factory.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

using namespace yawn;
using namespace yawn::effects;

namespace {

constexpr double kSr = 48000.0;
constexpr int kBlock = 256;

struct TailStats {
    bool finite = true;
    float peak = 0.0f;
    double tailRms = 0.0;
};

TailStats renderTail(AudioEffect& fx, int type, bool delay) {
    fx.init(kSr, kBlock);
    if (delay)
        fx.setParameter(MultiDelay::kType, static_cast<float>(type));
    else
        fx.setParameter(MultiReverb::kType, static_cast<float>(type));
    fx.setParameter(delay ? int(MultiDelay::kFeedback)
                          : int(MultiReverb::kSize), 0.6f);
    fx.setParameter(delay ? int(MultiDelay::kMix)
                          : int(MultiReverb::kMix), 0.6f);
    fx.reset();

    TailStats st;
    std::vector<float> buf(size_t(kBlock) * 2, 0.0f);
    double tailSum = 0.0;
    int64_t tailCount = 0;
    constexpr int kDriveBlocks = 20;
    constexpr int kTailBlocks = 500;
    const int tailStart = 40;

    for (int b = 0; b < kDriveBlocks + kTailBlocks; ++b) {
        if (b < kDriveBlocks) {
            for (int i = 0; i < kBlock; ++i) {
                const float v = 0.2f * std::sin(
                    2.0f * 3.14159265f * 220.0f *
                    float(b * kBlock + i) / float(kSr));
                buf[size_t(i) * 2] = v;
                buf[size_t(i) * 2 + 1] = v * 0.9f;
            }
        } else {
            std::fill(buf.begin(), buf.end(), 0.0f);
        }

        fx.process(buf.data(), kBlock, 2);

        for (float v : buf) {
            if (!std::isfinite(v)) st.finite = false;
            st.peak = std::max(st.peak, std::abs(v));
            if (b >= tailStart) {
                tailSum += double(v) * double(v);
                ++tailCount;
            }
        }
    }

    st.tailRms = tailCount > 0 ? std::sqrt(tailSum / double(tailCount)) : 0.0;
    return st;
}

} // namespace

TEST(MultiEffects, FactoryRegistration) {
    auto delay = createAudioEffectByName("Multi Delay");
    ASSERT_NE(delay, nullptr);
    EXPECT_STREQ(delay->id(), "multidelay");

    auto reverb = createAudioEffectByName("Multi Reverb");
    ASSERT_NE(reverb, nullptr);
    EXPECT_STREQ(reverb->id(), "multireverb");
}

TEST(MultiEffects, DelaySchemaIsTypeAware) {
    MultiDelay fx;
    fx.init(kSr, kBlock);

    const uint32_t revDigital = fx.parameterLayoutRevision();
    fx.setParameter(MultiDelay::kType, float(MultiDelay::Sync));
    EXPECT_NE(fx.parameterLayoutRevision(), revDigital);

    auto& time = fx.parameterInfo(MultiDelay::kTime);
    EXPECT_STREQ(time.name, "Division");
    EXPECT_EQ(time.widgetHint, WidgetHint::StepSelector);
    EXPECT_EQ(time.valueLabelCount, 12);
    EXPECT_STREQ(time.valueLabels[0], "1/16");
    EXPECT_STREQ(time.valueLabels[11], "2/1");

    fx.setParameter(MultiDelay::kType, float(MultiDelay::Pitch));
    auto& mod = fx.parameterInfo(MultiDelay::kMod);
    EXPECT_STREQ(mod.name, "Pitch");
    EXPECT_EQ(mod.widgetHint, WidgetHint::StepSelector);
    EXPECT_EQ(mod.valueLabelCount, 6);
    EXPECT_STREQ(mod.valueLabels[0], "-12");
    EXPECT_STREQ(mod.valueLabels[5], "+12");
    EXPECT_FLOAT_EQ(fx.getParameter(MultiDelay::kMod), 0.0f);
    fx.setParameter(MultiDelay::kMod, 5.0f);
    EXPECT_FLOAT_EQ(fx.getParameter(MultiDelay::kMod), 5.0f);

    fx.setParameter(MultiDelay::kType, float(MultiDelay::Multitap));
    auto& pattern = fx.parameterInfo(MultiDelay::kMod);
    EXPECT_STREQ(pattern.name, "Pattern");
    EXPECT_EQ(pattern.widgetHint, WidgetHint::StepSelector);
    EXPECT_EQ(pattern.valueLabelCount, 3);

    fx.setParameter(MultiDelay::kType, float(MultiDelay::Reverse));
    EXPECT_EQ(fx.parameterInfo(MultiDelay::kMod).widgetHint,
              WidgetHint::Hidden);

    fx.setParameter(MultiDelay::kType, float(MultiDelay::Digital));
    auto& timeDigital = fx.parameterInfo(MultiDelay::kTime);
    EXPECT_STREQ(timeDigital.name, "Time");
    EXPECT_STREQ(timeDigital.unit, "ms");
    EXPECT_NEAR(timeDigital.maxValue, 1200.0f, 1.0f);

    fx.setParameter(MultiDelay::kType, float(MultiDelay::Bbd));
    EXPECT_NEAR(fx.parameterInfo(MultiDelay::kTime).maxValue, 330.0f, 1.0f);
}

TEST(MultiEffects, ReverbSchemaIsTypeAware) {
    MultiReverb fx;
    fx.init(kSr, kBlock);

    auto& type = fx.parameterInfo(MultiReverb::kType);
    EXPECT_EQ(type.widgetHint, WidgetHint::StepSelector);
    EXPECT_EQ(type.valueLabelCount, MultiReverb::TypeCount);
    EXPECT_STREQ(type.valueLabels[MultiReverb::Spring], "Spring");

    auto& roomDecay = fx.parameterInfo(MultiReverb::kDecay);
    EXPECT_STREQ(roomDecay.name, "Decay");
    EXPECT_STREQ(roomDecay.unit, "s");
    EXPECT_NEAR(roomDecay.maxValue, 2.2f, 0.01f);

    const uint32_t revRoom = fx.parameterLayoutRevision();
    fx.setParameter(MultiReverb::kType, float(MultiReverb::Cathedral));
    EXPECT_NE(fx.parameterLayoutRevision(), revRoom);
    EXPECT_NEAR(fx.parameterInfo(MultiReverb::kDecay).maxValue, 16.0f, 0.01f);
    EXPECT_NEAR(fx.parameterInfo(MultiReverb::kPreDelay).maxValue, 220.0f, 0.01f);

    // Decay is exposed as RT60 seconds and round-trips through the
    // normalised internal value.
    fx.setParameter(MultiReverb::kDecay, 6.0f);
    EXPECT_NEAR(fx.getParameter(MultiReverb::kDecay), 6.0f, 0.01f);

    fx.setParameter(MultiReverb::kType, float(MultiReverb::Spring));
    EXPECT_NEAR(fx.parameterInfo(MultiReverb::kPreDelay).maxValue, 30.0f, 0.01f);
}

TEST(MultiEffects, EveryDelayTypeProducesAStableAudibleTail) {
    for (int t = 0; t < MultiDelay::TypeCount; ++t) {
        MultiDelay fx;
        const TailStats st = renderTail(fx, t, /*delay*/true);
        EXPECT_TRUE(st.finite) << "type " << t;
        EXPECT_LT(st.peak, 8.0f) << "type " << t;
        EXPECT_GT(st.tailRms, 1.0e-5) << "type " << t;
    }
}

TEST(MultiEffects, EveryReverbTypeProducesAStableAudibleTail) {
    for (int t = 0; t < MultiReverb::TypeCount; ++t) {
        MultiReverb fx;
        const TailStats st = renderTail(fx, t, /*delay*/false);
        EXPECT_TRUE(st.finite) << "type " << t;
        EXPECT_LT(st.peak, 8.0f) << "type " << t;
        EXPECT_GT(st.tailRms, 1.0e-5) << "type " << t;
    }
}

TEST(MultiEffects, TypeSwitchStaysFiniteAndClickFree) {
    MultiDelay delay;
    delay.init(kSr, kBlock);
    delay.setParameter(MultiDelay::kMix, 0.5f);

    std::vector<float> buf(size_t(kBlock) * 2, 0.0f);
    for (int b = 0; b < 180; ++b) {
        if (b == 60) delay.setParameter(MultiDelay::kType, float(MultiDelay::Tape));
        if (b == 90) delay.setParameter(MultiDelay::kType, float(MultiDelay::Dub));
        if (b == 120) delay.setParameter(MultiDelay::kType, float(MultiDelay::Pitch));
        for (int i = 0; i < kBlock; ++i) {
            const float v = 0.15f * std::sin(
                2.0f * 3.14159265f * 330.0f *
                float(b * kBlock + i) / float(kSr));
            buf[size_t(i) * 2] = v;
            buf[size_t(i) * 2 + 1] = v;
        }
        delay.process(buf.data(), kBlock, 2);
        for (float v : buf) {
            EXPECT_TRUE(std::isfinite(v));
            EXPECT_LT(std::abs(v), 4.0f);
        }
    }

    MultiReverb reverb;
    reverb.init(kSr, kBlock);
    reverb.setParameter(MultiReverb::kMix, 0.5f);
    for (int b = 0; b < 180; ++b) {
        if (b == 60) reverb.setParameter(MultiReverb::kType, float(MultiReverb::Shimmer));
        if (b == 90) reverb.setParameter(MultiReverb::kType, float(MultiReverb::Spring));
        if (b == 120) reverb.setParameter(MultiReverb::kType, float(MultiReverb::Cloud));
        for (int i = 0; i < kBlock; ++i) {
            const float v = 0.15f * std::sin(
                2.0f * 3.14159265f * 330.0f *
                float(b * kBlock + i) / float(kSr));
            buf[size_t(i) * 2] = v;
            buf[size_t(i) * 2 + 1] = v;
        }
        reverb.process(buf.data(), kBlock, 2);
        for (float v : buf) {
            EXPECT_TRUE(std::isfinite(v));
            EXPECT_LT(std::abs(v), 4.0f);
        }
    }
}

TEST(MultiEffects, DynamicSchemaRoundTripsByParameterName) {
    MultiDelay delay;
    delay.init(kSr, kBlock);
    delay.setParameter(MultiDelay::kType, float(MultiDelay::Sync));
    delay.setParameter(MultiDelay::kTime, 5.0f);       // 1/4
    delay.setParameter(MultiDelay::kMod, 0.7f);        // Duck
    delay.setParameter(MultiDelay::kFeedback, 0.42f);

    const EcJson params = ecSerializeParams(delay);
    MultiDelay loaded;
    loaded.init(kSr, kBlock);
    ecDeserializeParams(loaded, params);

    EXPECT_EQ(int(loaded.getParameter(MultiDelay::kType)), int(MultiDelay::Sync));
    EXPECT_NEAR(loaded.getParameter(MultiDelay::kTime), 5.0f, 0.001f);
    EXPECT_NEAR(loaded.getParameter(MultiDelay::kMod), 0.7f, 0.001f);
    EXPECT_NEAR(loaded.getParameter(MultiDelay::kFeedback), 0.42f, 0.001f);

    MultiReverb reverb;
    reverb.init(kSr, kBlock);
    reverb.setParameter(MultiReverb::kType, float(MultiReverb::Cathedral));
    reverb.setParameter(MultiReverb::kDecay, 6.0f);
    reverb.setParameter(MultiReverb::kPreDelay, 100.0f);
    const EcJson rparams = ecSerializeParams(reverb);

    MultiReverb rloaded;
    rloaded.init(kSr, kBlock);
    ecDeserializeParams(rloaded, rparams);
    EXPECT_EQ(int(rloaded.getParameter(MultiReverb::kType)),
              int(MultiReverb::Cathedral));
    EXPECT_NEAR(rloaded.getParameter(MultiReverb::kDecay), 6.0f, 0.01f);
    EXPECT_NEAR(rloaded.getParameter(MultiReverb::kPreDelay), 100.0f, 0.1f);
}

TEST(MultiEffects, HighSampleRateBuffersStayFinite) {
    constexpr double sr = 96000.0;
    std::vector<float> buf(size_t(kBlock) * 2, 0.0f);

    MultiDelay delay;
    delay.init(sr, kBlock);
    delay.setParameter(MultiDelay::kType, float(MultiDelay::Multitap));
    delay.setParameter(MultiDelay::kFeedback, 0.9f);
    delay.setParameter(MultiDelay::kMix, 0.5f);
    for (int b = 0; b < 120; ++b) {
        for (int i = 0; i < kBlock; ++i) {
            const float v = 0.1f * std::sin(
                2.0f * 3.14159265f * 180.0f *
                float(b * kBlock + i) / float(sr));
            buf[size_t(i) * 2] = v;
            buf[size_t(i) * 2 + 1] = v;
        }
        delay.process(buf.data(), kBlock, 2);
        for (float v : buf) EXPECT_TRUE(std::isfinite(v));
    }

    MultiReverb reverb;
    reverb.init(sr, kBlock);
    reverb.setParameter(MultiReverb::kType, float(MultiReverb::Cloud));
    reverb.setParameter(MultiReverb::kDecay, 0.85f);
    reverb.setParameter(MultiReverb::kMix, 0.5f);
    for (int b = 0; b < 120; ++b) {
        for (int i = 0; i < kBlock; ++i) {
            const float v = 0.1f * std::sin(
                2.0f * 3.14159265f * 180.0f *
                float(b * kBlock + i) / float(sr));
            buf[size_t(i) * 2] = v;
            buf[size_t(i) * 2 + 1] = v;
        }
        reverb.process(buf.data(), kBlock, 2);
        for (float v : buf) EXPECT_TRUE(std::isfinite(v));
    }
}
