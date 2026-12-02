#include <gtest/gtest.h>

#include "audio/AudioEngine.h"
#include "midi/MidiTypes.h"

#include <algorithm>
#include <cmath>
#include <memory>

using namespace yawn;
using namespace yawn::audio;

namespace {

constexpr int kBufferFrames = 256;

struct RecordingFixture {
    std::unique_ptr<AudioEngine> engine = std::make_unique<AudioEngine>();
    int track = 0;

    RecordingFixture() {
        engine->initHeadlessForTest();
        engine->sendCommand(SetTrackTypeMsg{track, 1});   // MIDI track
        engine->sendCommand(SetTrackArmedMsg{track, true});
        engine->sendCommand(TransportSetBPMMsg{120.0});
        pump(1);   // apply type/arm/tempo
    }

    void pump(int blocks) {
        for (int i = 0; i < blocks; ++i)
            engine->pumpInputForTest(nullptr, kBufferFrames);
    }

    void pumpFrames(int frames) {
        int remaining = frames;
        while (remaining > 0) {
            const int n = std::min(remaining, kBufferFrames);
            engine->pumpInputForTest(nullptr, n);
            remaining -= n;
        }
    }

    void setPositionBeats(double beat) {
        const double spb = engine->transport().samplesPerBeat();
        engine->transport().setPositionInSamples(
            static_cast<int64_t>(std::llround(beat * spb)));
    }

    void play() { engine->sendCommand(TransportPlayMsg{}); }

    void noteOn(int note, uint16_t vel = 0x6000) {
        engine->sendCommand(SendMidiToTrackMsg{
            track,
            static_cast<uint8_t>(midi::MidiMessage::Type::NoteOn),
            0, static_cast<uint8_t>(note), vel, 0, 0, 0.0});
    }

    void noteOff(int note) {
        engine->sendCommand(SendMidiToTrackMsg{
            track,
            static_cast<uint8_t>(midi::MidiMessage::Type::NoteOff),
            0, static_cast<uint8_t>(note), 0, 0, 0, 0.0});
    }

    void startRecord(QuantizeMode q) {
        engine->sendCommand(StartMidiRecordMsg{track, 0, false, 0, q});
    }

    void stopRecord() {
        engine->sendCommand(StopMidiRecordMsg{track, QuantizeMode::None});
    }
};

} // namespace

TEST(Recording, NextBarStartDropsPreRollAndCapturesFromGridBeat) {
    RecordingFixture f;
    f.setPositionBeats(3.5);   // mid-bar in 4/4
    f.play();
    f.startRecord(QuantizeMode::NextBar);

    // This note belongs to the pre-roll before the next bar and must
    // not be folded onto clip beat 0.
    f.noteOn(60);
    f.pump(2);
    f.noteOff(60);

    // Cross the bar boundary (4.0 beats). 50 blocks ≈ 0.53 beats at
    // 120 BPM / 48 kHz / 256 frames, comfortably past the boundary.
    f.pump(50);

    f.noteOn(64);
    f.pump(4);
    f.noteOff(64);
    f.pump(4);
    f.stopRecord();
    f.pump(2);

    auto& data = f.engine->recordedMidiData(f.track);
    ASSERT_TRUE(data.ready.load());
    ASSERT_EQ(data.notes.size(), 1u);
    EXPECT_EQ(data.notes[0].pitch, 64);
    // The take begins on the bar, so the first captured note sits in
    // the first fraction of the clip — not a bar late, and not moved
    // before beat 0.
    EXPECT_GE(data.notes[0].startBeat, 0.0);
    EXPECT_LT(data.notes[0].startBeat, 0.25);
}

TEST(Recording, NextBeatStartWaitsForTheBeatGrid) {
    RecordingFixture f;
    f.setPositionBeats(2.25);   // next beat = 3.0, next bar = 4.0
    f.play();
    f.startRecord(QuantizeMode::NextBeat);

    f.noteOn(60);               // pre-roll
    f.pump(2);
    f.noteOff(60);

    // 75 blocks ≈ 0.8 beats: past beat 3, still before bar 4.
    f.pump(75);
    f.noteOn(67);
    f.pump(4);
    f.noteOff(67);
    f.pump(4);
    f.stopRecord();
    f.pump(2);

    auto& data = f.engine->recordedMidiData(f.track);
    ASSERT_TRUE(data.ready.load());
    ASSERT_EQ(data.notes.size(), 1u);
    EXPECT_EQ(data.notes[0].pitch, 67);
    EXPECT_GE(data.notes[0].startBeat, 0.0);
    EXPECT_LT(data.notes[0].startBeat, 0.25);
}

TEST(Recording, NextBarAtExactBoundaryDoesNotSkipTheFirstBar) {
    RecordingFixture f;
    f.setPositionBeats(0.0);
    f.startRecord(QuantizeMode::NextBar);
    f.pump(1);                 // target 0 resolves immediately

    f.noteOn(60);
    f.pump(4);
    f.noteOff(60);
    f.pump(4);
    f.stopRecord();
    f.pump(2);

    auto& data = f.engine->recordedMidiData(f.track);
    ASSERT_TRUE(data.ready.load());
    ASSERT_EQ(data.notes.size(), 1u);
    EXPECT_EQ(data.notes[0].pitch, 60);
    EXPECT_GE(data.notes[0].startBeat, 0.0);
    EXPECT_LT(data.notes[0].startBeat, 0.1);
}

TEST(Recording, RecordJustAfterBarDoesNotWaitAWholeBar) {
    RecordingFixture f;
    f.setPositionBeats(4.01);  // a few callback-frames past the bar
    f.play();
    f.startRecord(QuantizeMode::NextBar);

    f.noteOn(65);
    f.pump(4);
    f.noteOff(65);
    f.pump(4);
    f.stopRecord();
    f.pump(2);

    auto& data = f.engine->recordedMidiData(f.track);
    ASSERT_TRUE(data.ready.load());
    ASSERT_EQ(data.notes.size(), 1u);
    EXPECT_EQ(data.notes[0].pitch, 65);
    EXPECT_GE(data.notes[0].startBeat, 0.0);
    EXPECT_LT(data.notes[0].startBeat, 0.15);
}

TEST(Recording, StoppedMidBarHonoursNextBarQuantize) {
    RecordingFixture f;
    f.setPositionBeats(1.5);   // stopped mid-bar, no count-in
    f.startRecord(QuantizeMode::NextBar);
    f.pump(1);                 // start message processed; transport rolling

    f.noteOn(60);              // pre-roll
    f.pump(2);
    f.noteOff(60);

    // 1.5 → 4.0 beats needs ~235 blocks; give it 250.
    f.pump(250);
    f.noteOn(71);
    f.pump(4);
    f.noteOff(71);
    f.pump(4);
    f.stopRecord();
    f.pump(2);

    auto& data = f.engine->recordedMidiData(f.track);
    ASSERT_TRUE(data.ready.load());
    ASSERT_EQ(data.notes.size(), 1u);
    EXPECT_EQ(data.notes[0].pitch, 71);
    EXPECT_GE(data.notes[0].startBeat, 0.0);
    EXPECT_LT(data.notes[0].startBeat, 0.25);
}

TEST(Recording, NoneStartsImmediately) {
    RecordingFixture f;
    f.setPositionBeats(3.5);
    f.play();
    f.startRecord(QuantizeMode::None);

    f.noteOn(62);
    f.pump(4);                  // captured on the next block
    f.noteOff(62);
    f.pump(4);
    f.stopRecord();
    f.pump(2);

    auto& data = f.engine->recordedMidiData(f.track);
    ASSERT_TRUE(data.ready.load());
    ASSERT_EQ(data.notes.size(), 1u);
    EXPECT_EQ(data.notes[0].pitch, 62);
    EXPECT_GE(data.notes[0].startBeat, 0.0);
    EXPECT_LT(data.notes[0].startBeat, 0.1);
}

TEST(Recording, CountInDoesNotEatTheFirstBar) {
    RecordingFixture f;
    f.engine->sendCommand(TransportSetCountInMsg{1});
    f.pump(1);
    f.setPositionBeats(0.0);

    // Stopped-transport start: count-in is the timing reference, so
    // the take begins when it ends (no extra quantize wait).
    f.startRecord(QuantizeMode::NextBar);
    f.pump(1);                  // process the start message / begin count-in

    int guard = 0;
    while (f.engine->transport().isCountingIn() && guard++ < 500)
        f.pump(1);
    ASSERT_FALSE(f.engine->transport().isCountingIn());

    // Half a bar into the recording: the first bar must still be live.
    f.pump(188);                // 188 * 256 / 24000 ≈ 2.0 beats
    const double beat = f.engine->transport().positionInBeats();
    ASSERT_GT(beat, 0.25);
    ASSERT_LT(beat, 2.5);

    f.noteOn(69);
    f.pump(4);
    f.noteOff(69);
    f.pump(4);
    f.stopRecord();
    f.pump(2);

    auto& data = f.engine->recordedMidiData(f.track);
    ASSERT_TRUE(data.ready.load());
    ASSERT_EQ(data.notes.size(), 1u);
    EXPECT_EQ(data.notes[0].pitch, 69);
    EXPECT_NEAR(data.notes[0].startBeat, beat, 0.1);
}
