#include <gtest/gtest.h>

#if defined(YAWN_HAS_VST3) && defined(YAWN_HAS_ARA)

#include "vst3/ARAHost.h"
#include "vst3/VST3Host.h"
#include "vst3/VST3Effect.h"
#include "vst3/VST3Transport.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <thread>
#include <vector>

namespace {

std::string findBokontepVst3() {
    std::vector<std::filesystem::path> candidates = {
        "/home/tkleisas/Projects/BokontepVSingerVST/build/BokontepVSinger_artefacts/Release/VST3/BokontepVSinger.vst3",
        std::filesystem::current_path() / ".." / ".." / "BokontepVSingerVST" / "build" /
            "BokontepVSinger_artefacts" / "Release" / "VST3" / "BokontepVSinger.vst3",
    };
    for (const auto& p : candidates) {
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec))
            return std::filesystem::weakly_canonical(p, ec).string();
    }
    return {};
}

} // namespace

TEST(ARAHostTest, BindSyncRenderAndArchiveBokontepVSinger) {
    const std::string vst3Path = findBokontepVst3();
    if (vst3Path.empty()) {
        GTEST_SKIP() << "BokontepVSinger.vst3 not built at sibling path";
    }

    yawn::vst3::VST3ModuleHandle mod;
    std::string err;
    ASSERT_TRUE(mod.load(vst3Path, err)) << "Failed to load module: " << err;

    auto classes = mod.enumerate();
    ASSERT_FALSE(classes.empty()) << "Expected at least one Audio Module Class";

    const double sr = 44100.0;
    const int blockSize = 512;
    auto inst = yawn::vst3::VST3PluginInstance::create(
        mod.module(), classes[0].classIDString, sr, blockSize);
    ASSERT_NE(inst, nullptr);
    EXPECT_TRUE(inst->isARABound()) << "BokontepVSinger.vst3 should bind via ARA2";
    EXPECT_FALSE(inst->araHost()->factoryID().empty());

    // Build a 0.6s 220Hz harmonic vocal-like clip in a YAWN AudioBuffer
    const int numFrames = static_cast<int>(sr * 0.6);
    auto buf = std::make_shared<yawn::audio::AudioBuffer>(2, numFrames);
    constexpr double kPi = 3.14159265358979323846;
    for (int i = 0; i < numFrames; ++i) {
        double t = static_cast<double>(i) / sr;
        float s = 0.0f;
        for (int h = 1; h <= 5; ++h)
            s += static_cast<float>((0.25 / h) * std::sin(2.0 * kPi * 220.0 * h * t));
        buf->channelData(0)[i] = s;
        buf->channelData(1)[i] = s;
    }

    yawn::vst3::ARAClipDescriptor clip;
    clip.persistentID = "test_vocal_clip_1";
    clip.name = "Test Vocal";
    clip.buffer = buf;
    clip.sourceSampleRate = sr;
    clip.startInPlaybackSec = 0.0;
    clip.durationInPlaybackSec = 0.6;
    clip.startInSourceSec = 0.0;

    ASSERT_TRUE(inst->araHost()->syncClips({clip}, 120.0));

    // Give BokontepVSinger's background YIN/PSOLA worker a moment to finish analyzing
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    // Store & restore ARA2 archive round-trip
    std::vector<uint8_t> archiveBytes;
    EXPECT_TRUE(inst->araHost()->storeArchive(archiveBytes));
    EXPECT_GT(archiveBytes.size(), 16u) << "ARA2 archive should contain serialized VocalDocument state";
    EXPECT_TRUE(inst->araHost()->restoreArchive(archiveBytes));

    // Verify ARA2 playback rendering produces non-silent audio during playback!
    ASSERT_TRUE(inst->setProcessing(true));
    std::vector<float> inL(blockSize, 0.0f), inR(blockSize, 0.0f);
    std::vector<float> outL(blockSize, 0.0f), outR(blockSize, 0.0f);
    float* mainIn[2] = {inL.data(), inR.data()};
    float* mainOut[2] = {outL.data(), outR.data()};

    std::vector<Steinberg::Vst::AudioBusBuffers> inBuses(
        std::max<size_t>(1, inst->inputBusChannelCounts().size()));
    std::vector<Steinberg::Vst::AudioBusBuffers> outBuses(
        std::max<size_t>(1, inst->outputBusChannelCounts().size()));

    float peakOut = 0.0f;
    for (int block = 0; block < 20; ++block) {
        std::fill(outL.begin(), outL.end(), 0.0f);
        std::fill(outR.begin(), outR.end(), 0.0f);
        inst->buildInputBuses(inBuses.data(), mainIn, 2, blockSize);
        inst->buildOutputBuses(outBuses.data(), mainOut, 2, blockSize);

        Steinberg::Vst::ProcessContext ctx{};
        ctx.state = Steinberg::Vst::ProcessContext::kPlaying |
                    Steinberg::Vst::ProcessContext::kTempoValid;
        ctx.sampleRate = sr;
        ctx.projectTimeSamples = static_cast<Steinberg::Vst::TSamples>(block * blockSize);
        ctx.tempo = 120.0;

        Steinberg::Vst::ProcessData data{};
        data.processMode = Steinberg::Vst::kRealtime;
        data.symbolicSampleSize = Steinberg::Vst::kSample32;
        data.numSamples = blockSize;
        data.numInputs = static_cast<Steinberg::int32>(inst->inputBusChannelCounts().size());
        data.inputs = inBuses.data();
        data.numOutputs = static_cast<Steinberg::int32>(inst->outputBusChannelCounts().size());
        data.outputs = outBuses.data();
        data.processContext = &ctx;

        ASSERT_EQ(inst->processor()->process(data), Steinberg::kResultOk);
        for (float s : outL) peakOut = std::max(peakOut, std::abs(s));
    }

    EXPECT_GT(peakOut, 0.05f) << "ARA2 playback renderer should output audible vocal audio";
}

#endif // YAWN_HAS_VST3 && YAWN_HAS_ARA
