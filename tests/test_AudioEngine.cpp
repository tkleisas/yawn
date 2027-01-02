#include <gtest/gtest.h>
#include "audio/AudioEngine.h"
#include "audio/Transport.h"
#include "audio/Mixer.h"
#include "audio/ClipEngine.h"
#include "audio/MidiClipEngine.h"
#include "audio/Metronome.h"
#include "instruments/SubtractiveSynth.h"
#include "midi/MidiEffectChain.h"
#include "core/Constants.h"
#include <memory>

using namespace yawn;
using namespace yawn::audio;

// ==================== AudioEngine Construction & State ====================

TEST(AudioEngine, DefaultConstruction) {
    AudioEngine engine;
    EXPECT_GT(engine.sampleRate(), 0.0);
    EXPECT_EQ(engine.config().framesPerBuffer, 256);
    EXPECT_FALSE(engine.isRunning());
    EXPECT_FALSE(engine.hasStream());
    EXPECT_DOUBLE_EQ(engine.cpuLoad(), 0.0);
}

TEST(AudioEngine, SuspendResume) {
    AudioEngine engine;
    EXPECT_FALSE(engine.isRunning());
    engine.resume();
    EXPECT_TRUE(engine.isRunning());
    engine.suspend();
    EXPECT_FALSE(engine.isRunning());
}

TEST(AudioEngine, CallbackStatusFlags) {
    AudioEngine engine;
    EXPECT_EQ(engine.consumeCallbackStatusFlags(), 0u);
}

TEST(AudioEngine, EnumerateDevices) {
    auto devices = AudioEngine::enumerateDevices();
    EXPECT_GE(devices.size(), 0u);
}

// ==================== Transport ====================

TEST(AudioEngine, TransportDefaultBPM) {
    AudioEngine engine;
    EXPECT_DOUBLE_EQ(engine.transport().bpm(), 120.0);
}

TEST(AudioEngine, TransportSetBPM) {
    AudioEngine engine;
    engine.transport().setBPM(140.0);
    EXPECT_DOUBLE_EQ(engine.transport().bpm(), 140.0);
}

TEST(AudioEngine, TransportTimeSignature) {
    AudioEngine engine;
    engine.transport().setTimeSignature(3, 4);
    EXPECT_EQ(engine.transport().numerator(), 3);
    EXPECT_EQ(engine.transport().denominator(), 4);
}

TEST(AudioEngine, TransportLoopRange) {
    AudioEngine engine;
    engine.transport().setLoopRange(1.0, 8.0);
    EXPECT_DOUBLE_EQ(engine.transport().loopStartBeats(), 1.0);
    EXPECT_DOUBLE_EQ(engine.transport().loopEndBeats(), 8.0);
}

TEST(AudioEngine, TransportCountingIn) {
    AudioEngine engine;
    EXPECT_FALSE(engine.transport().isCountingIn());
}

TEST(AudioEngine, TransportPositionReset) {
    AudioEngine engine;
    engine.transport().setPositionInSamples(44100);
    EXPECT_EQ(engine.transport().positionInSamples(), 44100);
    engine.transport().setPositionInSamples(0);
    EXPECT_EQ(engine.transport().positionInSamples(), 0);
}

// ==================== Instrument Management ====================

TEST(AudioEngine, SetInstrumentOnTrack) {
    AudioEngine engine;
    auto synth = std::make_unique<instruments::SubtractiveSynth>();
    engine.setInstrument(0, std::move(synth));
    EXPECT_NE(engine.instrument(0), nullptr);
    EXPECT_EQ(engine.instrument(0)->id(), std::string("subsynth"));
}

TEST(AudioEngine, NullInstrument) {
    AudioEngine engine;
    EXPECT_EQ(engine.instrument(0), nullptr);
    EXPECT_EQ(engine.instrument(-1), nullptr);
    EXPECT_EQ(engine.instrument(kMaxTracks), nullptr);
}

TEST(AudioEngine, SetInstrumentOutOfBounds) {
    AudioEngine engine;
    engine.setInstrument(-1, std::make_unique<instruments::SubtractiveSynth>());
    engine.setInstrument(kMaxTracks, std::make_unique<instruments::SubtractiveSynth>());
    EXPECT_EQ(engine.instrument(-1), nullptr);
    EXPECT_EQ(engine.instrument(kMaxTracks), nullptr);
}

TEST(AudioEngine, ReplaceInstrument) {
    AudioEngine engine;
    engine.setInstrument(0, std::make_unique<instruments::SubtractiveSynth>());
    auto* first = engine.instrument(0);
    EXPECT_NE(first, nullptr);

    engine.setInstrument(0, std::make_unique<instruments::SubtractiveSynth>());
    auto* second = engine.instrument(0);
    EXPECT_NE(second, nullptr);
    EXPECT_NE(first, second);
}

// ==================== Mixer ====================

TEST(AudioEngine, MixerTrackVolumePan) {
    AudioEngine engine;
    engine.mixer().setTrackVolume(0, 0.5f);
    engine.mixer().setTrackPan(0, 0.25f);
    EXPECT_FLOAT_EQ(engine.mixer().trackChannel(0).volume, 0.5f);
    EXPECT_FLOAT_EQ(engine.mixer().trackChannel(0).pan, 0.25f);
}

TEST(AudioEngine, MixerMuteSolo) {
    AudioEngine engine;
    engine.mixer().setTrackMute(0, true);
    engine.mixer().setTrackSolo(0, true);
    EXPECT_TRUE(engine.mixer().trackChannel(0).muted);
    EXPECT_TRUE(engine.mixer().trackChannel(0).soloed);

    engine.mixer().setTrackMute(0, false);
    engine.mixer().setTrackSolo(0, false);
    EXPECT_FALSE(engine.mixer().trackChannel(0).muted);
    EXPECT_FALSE(engine.mixer().trackChannel(0).soloed);
}

TEST(AudioEngine, MixerMasterVolume) {
    AudioEngine engine;
    engine.mixer().setMasterVolume(0.75f);
    EXPECT_FLOAT_EQ(engine.mixer().master().volume, 0.75f);
}

TEST(AudioEngine, MixerSendLevels) {
    AudioEngine engine;
    engine.mixer().setSendLevel(0, 0, 0.3f);
    engine.mixer().setSendEnabled(0, 0, true);
    EXPECT_FLOAT_EQ(engine.mixer().trackChannel(0).sends[0].level, 0.3f);
    EXPECT_TRUE(engine.mixer().trackChannel(0).sends[0].enabled);
}

TEST(AudioEngine, MixerReturnBuses) {
    AudioEngine engine;
    engine.mixer().setReturnVolume(0, 0.6f);
    engine.mixer().setReturnPan(0, -0.2f);
    EXPECT_FLOAT_EQ(engine.mixer().returnBus(0).volume, 0.6f);
    EXPECT_FLOAT_EQ(engine.mixer().returnBus(0).pan, -0.2f);
}

// ==================== MIDI Effect Chain ====================

TEST(AudioEngine, MidiEffectChainAccess) {
    AudioEngine engine;
    auto& chain = engine.midiEffectChain(0);
    EXPECT_TRUE(chain.empty());
    EXPECT_EQ(chain.count(), 0);
}

// ==================== Track Management ====================

TEST(AudioEngine, RemoveTrackSlotShiftsInstruments) {
    AudioEngine engine;
    engine.setInstrument(0, std::make_unique<instruments::SubtractiveSynth>());
    engine.setInstrument(1, std::make_unique<instruments::SubtractiveSynth>());
    engine.setInstrument(2, std::make_unique<instruments::SubtractiveSynth>());

    EXPECT_NE(engine.instrument(0), nullptr);
    EXPECT_NE(engine.instrument(1), nullptr);
    EXPECT_NE(engine.instrument(2), nullptr);

    engine.removeTrackSlot(1, 3);

    EXPECT_NE(engine.instrument(0), nullptr);
    EXPECT_NE(engine.instrument(1), nullptr);
    EXPECT_EQ(engine.instrument(2), nullptr);
}

TEST(AudioEngine, RemoveTrackSlotFirstClearsFirst) {
    AudioEngine engine;
    engine.setInstrument(0, std::make_unique<instruments::SubtractiveSynth>());
    engine.setInstrument(1, std::make_unique<instruments::SubtractiveSynth>());

    engine.removeTrackSlot(0, 2);

    EXPECT_NE(engine.instrument(0), nullptr);
    EXPECT_EQ(engine.instrument(1), nullptr);
}

// ==================== Clip Engine Access ====================

TEST(AudioEngine, ClipEngineNoTracksPlaying) {
    AudioEngine engine;
    for (int t = 0; t < 8; ++t) {
        EXPECT_FALSE(engine.clipEngine().isTrackPlaying(t));
    }
}

TEST(AudioEngine, MidiClipEngineNoTracksPlaying) {
    AudioEngine engine;
    for (int t = 0; t < 8; ++t) {
        EXPECT_FALSE(engine.midiClipEngine().isTrackPlaying(t));
    }
}

// ==================== Metronome ====================

TEST(AudioEngine, MetronomeDefaults) {
    AudioEngine engine;
    EXPECT_FALSE(engine.metronome().enabled());
    EXPECT_EQ(engine.metronome().beatsPerBar(), 4);
}

TEST(AudioEngine, MetronomeSetParams) {
    AudioEngine engine;
    engine.metronome().setEnabled(true);
    engine.metronome().setVolume(0.5f);
    engine.metronome().setBeatsPerBar(3);
    EXPECT_TRUE(engine.metronome().enabled());
    EXPECT_FLOAT_EQ(engine.metronome().volume(), 0.5f);
    EXPECT_EQ(engine.metronome().beatsPerBar(), 3);
}

// ==================== Command Queue ====================

TEST(AudioEngine, CommandQueueTransportBPM) {
    AudioEngine engine;
    engine.sendCommand(TransportSetBPMMsg{160.0});
    // Commands are processed in the audio callback; calling processCommands
    // directly would require a running stream. Verify the command was enqueued
    // by checking no crash (ring buffer write shouldn't block).
    SUCCEED();
}

TEST(AudioEngine, CommandQueueMultipleCommands) {
    AudioEngine engine;
    for (int i = 0; i < 100; ++i) {
        engine.sendCommand(TransportSetBPMMsg{100.0 + i});
    }
    SUCCEED();
}

TEST(AudioEngine, PollEventOnNewEngine) {
    AudioEngine engine;
    AudioEvent event;
    EXPECT_FALSE(engine.pollEvent(event));
}

// ==================== Transport State Integrity ====================

TEST(AudioEngine, TransportMinMaxBPM) {
    AudioEngine engine;
    engine.transport().setBPM(20.0);
    EXPECT_DOUBLE_EQ(engine.transport().bpm(), 20.0);
    engine.transport().setBPM(300.0);
    EXPECT_DOUBLE_EQ(engine.transport().bpm(), 300.0);
}

TEST(AudioEngine, TransportTimeSignatureDefault) {
    AudioEngine engine;
    EXPECT_EQ(engine.transport().numerator(), 4);
    EXPECT_EQ(engine.transport().denominator(), 4);
}

TEST(AudioEngine, TransportSetPosition) {
    AudioEngine engine;
    engine.transport().setPositionInSamples(0);
    EXPECT_EQ(engine.transport().positionInSamples(), 0);
    engine.transport().setPositionInSamples(88200);
    EXPECT_EQ(engine.transport().positionInSamples(), 88200);
}

// ==================== MidiEngine Integration ====================

TEST(AudioEngine, MidiEngineCanBeSet) {
    AudioEngine engine;
    EXPECT_NO_THROW(engine.setMidiEngine(nullptr));
}

// ==================== Record State ====================

TEST(AudioEngine, RecordedMidiDataInitialState) {
    AudioEngine engine;
    auto& data = engine.recordedMidiData(0);
    EXPECT_FALSE(data.ready.load());
    EXPECT_EQ(data.trackIndex, -1);
    EXPECT_TRUE(data.notes.empty());
    EXPECT_TRUE(data.ccs.empty());
}

TEST(AudioEngine, RecordedAudioDataInitialState) {
    AudioEngine engine;
    auto& data = engine.recordedAudioData(0);
    EXPECT_FALSE(data.ready.load());
    EXPECT_EQ(data.trackIndex, -1);
    EXPECT_EQ(data.frameCount, 0);
}

// ==================== Private capture (auto-sampler side channel) ====

TEST(AudioEngine, PrivateCaptureNoActiveByDefault) {
    AudioEngine engine;
    EXPECT_FALSE(engine.isPrivateCaptureActive());
}

TEST(AudioEngine, PrivateCaptureNullRequestRejected) {
    AudioEngine engine;
    EXPECT_FALSE(engine.startPrivateCapture(nullptr));
    EXPECT_FALSE(engine.isPrivateCaptureActive());
}

TEST(AudioEngine, PrivateCaptureSecondRequestRejectedWhileFirstInFlight) {
    AudioEngine engine;
    AudioEngine::PrivateCaptureRequest a, b;
    a.frames = 1024;  a.channels = 1;
    b.frames = 1024;  b.channels = 1;
    EXPECT_TRUE(engine.startPrivateCapture(&a));
    EXPECT_TRUE(engine.isPrivateCaptureActive());
    EXPECT_FALSE(engine.startPrivateCapture(&b));
    engine.abortPrivateCapture();
    EXPECT_FALSE(engine.isPrivateCaptureActive());
    // After abort, the second request can claim the slot.
    EXPECT_TRUE(engine.startPrivateCapture(&b));
    engine.abortPrivateCapture();
}

TEST(AudioEngine, PrivateCaptureAbortMarksDoneAndAborted) {
    AudioEngine engine;
    AudioEngine::PrivateCaptureRequest req;
    req.frames = 4096;  req.channels = 1;
    ASSERT_TRUE(engine.startPrivateCapture(&req));
    EXPECT_FALSE(req.done.load());
    EXPECT_FALSE(req.aborted.load());
    engine.abortPrivateCapture();
    EXPECT_TRUE(req.done.load());
    EXPECT_TRUE(req.aborted.load());
    EXPECT_FALSE(engine.isPrivateCaptureActive());
}

TEST(AudioEngine, PrivateCaptureFillsBufferOverMultiplePumps) {
    // Drives the audio-thread copy path via pumpInputForTest with a
    // synthetic input ramp. Verifies that:
    //   1. the request's buffer fills exactly `frames` samples
    //   2. data lands at the correct offsets across multiple pumps
    //   3. done flips and the slot releases when frames is reached
    //   4. extra pumps after done don't keep writing
    AudioEngine engine;
    // No engine.init(): pumpInputForTest self-initializes the engine
    // headlessly (initHeadlessForTest), and the private-capture path
    // doesn't gate on a real input device.
    AudioEngineConfig cfg;
    cfg.inputChannels = 2;
    cfg.outputChannels = 2;

    constexpr int kBufFrames = 256;
    constexpr int kCaptureFrames = 1024;   // 4 buffers' worth
    AudioEngine::PrivateCaptureRequest req;
    req.frames = kCaptureFrames;
    req.channels = 1;
    req.inputChannel = 0;
    req.buffer.resize(kCaptureFrames, 0.0f);
    ASSERT_TRUE(engine.startPrivateCapture(&req));

    // Synthetic input: ramp 0..N where N = framesPushed * inCh + ch.
    // Pump enough buffers to overfill — we expect exactly kCaptureFrames
    // to land, no more.
    std::vector<float> input(kBufFrames * cfg.inputChannels);
    int64_t globalFrame = 0;
    for (int pump = 0; pump < 6; ++pump) {
        for (int f = 0; f < kBufFrames; ++f) {
            for (int c = 0; c < cfg.inputChannels; ++c) {
                input[f * cfg.inputChannels + c] =
                    static_cast<float>(globalFrame + f) + c * 0.001f;
            }
        }
        engine.pumpInputForTest(input.data(), kBufFrames);
        globalFrame += kBufFrames;
    }

    EXPECT_TRUE(req.done.load());
    EXPECT_FALSE(req.aborted.load());
    EXPECT_EQ(req.framesWritten.load(), kCaptureFrames);
    EXPECT_FALSE(engine.isPrivateCaptureActive());

    // Verify the captured samples match our synthetic ramp.
    for (int f = 0; f < kCaptureFrames; ++f) {
        EXPECT_NEAR(req.buffer[f], static_cast<float>(f), 1e-3f)
            << "mismatch at frame " << f;
    }
}

TEST(AudioEngine, PrivateCaptureStereoChannelInterleaved) {
    AudioEngine engine;
    // No engine.init(): pumpInputForTest self-initializes the engine
    // headlessly (initHeadlessForTest), and the private-capture path
    // doesn't gate on a real input device.
    AudioEngineConfig cfg;
    cfg.inputChannels = 2;
    cfg.outputChannels = 2;

    constexpr int kBufFrames = 64;
    constexpr int kCaptureFrames = 64;
    AudioEngine::PrivateCaptureRequest req;
    req.frames = kCaptureFrames;
    req.channels = 2;
    req.inputChannel = 0;
    req.buffer.resize(kCaptureFrames * 2, 0.0f);
    ASSERT_TRUE(engine.startPrivateCapture(&req));

    // Distinct-per-channel input (left = +1, right = -1) so we can
    // verify no channel cross-talk in the de-interleave.
    std::vector<float> input(kBufFrames * 2);
    for (int f = 0; f < kBufFrames; ++f) {
        input[f * 2 + 0] = +1.0f;
        input[f * 2 + 1] = -1.0f;
    }
    engine.pumpInputForTest(input.data(), kBufFrames);

    EXPECT_TRUE(req.done.load());
    for (int f = 0; f < kCaptureFrames; ++f) {
        EXPECT_NEAR(req.buffer[f * 2 + 0], +1.0f, 1e-3f);
        EXPECT_NEAR(req.buffer[f * 2 + 1], -1.0f, 1e-3f);
    }
}

// ==================== quiesceCommands handshake ====================
//
// Structural scene edits (scene insert/delete/duplicate) send
// unquantized stops and then quiesce: block until the audio thread has
// CONSUMED those stops before the clip-slot vectors move. These tests
// verify the command-counter plumbing headlessly (no PortAudio stream):
// pumpInputForTest drives processAudio → processCommands, which is what
// advances the consumed counter.

TEST(AudioEngineQuiesce, NoStreamReturnsImmediately) {
    AudioEngine engine;
    engine.sendCommand(TransportSetBPMMsg{100.0});
    // No stream → no audio thread → quiesce must not wait even though
    // the command is still sitting in the queue.
    engine.quiesceCommands(std::chrono::milliseconds(50));
    EXPECT_EQ(engine.cmdsProducedForTest(), 1u);
    EXPECT_EQ(engine.cmdsConsumedForTest(), 0u);
}

TEST(AudioEngineQuiesce, CommandsConsumedAfterPump) {
    AudioEngine engine;
    engine.sendCommand(TransportSetBPMMsg{100.0});
    engine.sendCommand(TransportSetBPMMsg{140.0});
    ASSERT_EQ(engine.cmdsProducedForTest(), 2u);
    ASSERT_EQ(engine.cmdsConsumedForTest(), 0u);

    // One processAudio pass drains the whole queue.
    engine.pumpInputForTest(nullptr, 256);
    EXPECT_EQ(engine.cmdsConsumedForTest(), 2u);
    EXPECT_DOUBLE_EQ(engine.transport().bpm(), 140.0);

    // A quiesce after the drain observes consumed >= produced and
    // returns without touching the queue again.
    engine.quiesceCommands(std::chrono::milliseconds(50));
    EXPECT_EQ(engine.cmdsConsumedForTest(), 2u);
}

TEST(AudioEngineQuiesce, ConsumedCounterIsMonotonicAcrossPumps) {
    AudioEngine engine;
    for (int i = 0; i < 3; ++i) {
        engine.sendCommand(TransportSetBPMMsg{120.0 + i});
        engine.pumpInputForTest(nullptr, 64);
        EXPECT_EQ(engine.cmdsConsumedForTest(), engine.cmdsProducedForTest());
    }
}

namespace {
class TestToneEffect : public yawn::effects::AudioEffect {
public:
    void init(double sr, int) override { m_sr = sr; }
    void reset() override { m_phase = 0.0; }
    void process(float* buf, int numFrames, int numCh) override {
        for (int i = 0; i < numFrames; ++i) {
            float s = 0.5f * static_cast<float>(std::sin(m_phase));
            m_phase += 2.0 * 3.14159265358979323846 * 440.0 / m_sr;
            for (int c = 0; c < numCh; ++c) buf[i * numCh + c] = s;
        }
    }
    const char* name() const override { return "TestTone"; }
    const char* id() const override { return "test_tone"; }
    int parameterCount() const override { return 0; }
    const yawn::effects::ParameterInfo& parameterInfo(int) const override {
        static const yawn::effects::ParameterInfo p{};
        return p;
    }
    float getParameter(int) const override { return 0.0f; }
    void setParameter(int, float) override {}
private:
    double m_sr = 44100.0;
    double m_phase = 0.0;
};
} // namespace

TEST(AudioEngineResample, CapturesPostFxAudioFromSourceTrack) {
    AudioEngine engine;
    // Track 0 (Audio 1) has an insert effect that generates a 440 Hz tone
    // even with no clip playing (same pattern as BokontepVSinger).
    auto fx = std::make_unique<TestToneEffect>();
    fx->init(engine.sampleRate(), 256);
    engine.mixer().trackEffects(0).append(std::move(fx));

    // Track 1 (Audio 2) resamples from Track 0, armed for recording.
    engine.prepareRecording(1);
    engine.sendCommand(SetTrackTypeMsg{0, 0});
    engine.sendCommand(SetTrackTypeMsg{1, 0});
    engine.sendCommand(SetResampleSourceMsg{1, 0});
    engine.sendCommand(SetTrackArmedMsg{1, true});
    engine.sendCommand(StartAudioRecordMsg{1, 0, false, 0, QuantizeMode::None});

    // Pump 16 blocks (4096 frames > 2048 min frames).
    for (int b = 0; b < 16; ++b) {
        engine.pumpInputForTest(nullptr, 256);
    }

    engine.sendCommand(StopAudioRecordMsg{1, QuantizeMode::None});
    engine.pumpInputForTest(nullptr, 256);

    const auto& rec = engine.recordedAudioData(1);
    ASSERT_TRUE(rec.ready.load(std::memory_order_acquire));
    ASSERT_GE(rec.frameCount, 2048);
    ASSERT_EQ(rec.channels, 2);

    const int64_t stride = (rec.strideFrames > 0) ? rec.strideFrames : rec.frameCount;
    float peakL = 0.0f, peakR = 0.0f;
    for (int64_t f = 0; f < rec.frameCount; ++f) {
        peakL = std::max(peakL, std::abs(rec.buffer[f]));
        peakR = std::max(peakR, std::abs(rec.buffer[stride + f]));
    }
    EXPECT_GT(peakL, 0.4f) << "Resampled left channel should capture Track 0 post-FX output";
    EXPECT_GT(peakR, 0.4f) << "Resampled right channel should capture Track 0 post-FX output";
}

TEST(AudioEngineLaunchSync, QuantizedClipLaunchFromStoppedStartsOnBarOne) {
    AudioEngine engine;
    // Pump while stopped so ClipEngine's m_lastQuantizeCheck is stamped to 0
    // (the exact state after loading a project or pressing Stop).
    engine.pumpInputForTest(nullptr, 256);
    ASSERT_FALSE(engine.transport().isPlaying());

    auto buf = std::make_shared<AudioBuffer>(2, 48000);
    for (int i = 0; i < 48000; ++i) {
        buf->sample(0, i) = 0.5f;
        buf->sample(1, i) = 0.5f;
    }
    Clip clip;
    clip.buffer = buf;
    clip.loopEnd = 48000;

    // Launch Track 1 with default NextBar quantize while transport is stopped.
    engine.sendCommand(LaunchClipMsg{1, 0, &clip, QuantizeMode::NextBar});
    engine.pumpInputForTest(nullptr, 256);

    EXPECT_TRUE(engine.transport().isPlaying());
    EXPECT_TRUE(engine.clipEngine().isTrackPlaying(1))
        << "Quantized clip launched from stopped transport must start on bar 1, not bar 2";
}
