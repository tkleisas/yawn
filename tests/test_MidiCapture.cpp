#include <gtest/gtest.h>

#include "midi/MidiCapture.h"
#include "midi/MidiMonitorBuffer.h"

#include <cmath>
#include <memory>

using namespace yawn::midi;

namespace {

void pushNote(MidiMonitorBuffer& buf, uint8_t pitch, uint8_t vel,
              uint32_t startMs, uint32_t durMs, uint8_t ch = 0) {
    MidiMonitorEntry on{};
    on.type      = MidiMonitorEntry::Type::NoteOn;
    on.channel   = ch;
    on.data1     = pitch;
    on.data2     = vel;
    on.timestamp = startMs;
    buf.push(on);

    MidiMonitorEntry off{};
    off.type      = MidiMonitorEntry::Type::NoteOff;
    off.channel   = ch;
    off.data1     = pitch;
    off.data2     = 0;
    off.timestamp = startMs + durMs;
    buf.push(off);
}

} // namespace

TEST(MidiCaptureTest, SplitsPhraseAfterIdleGap) {
    auto buf = std::make_unique<MidiMonitorBuffer>();
    // Old riff at t = 1.0s..2.5s
    pushNote(*buf, 60, 100, 1000, 200);
    pushNote(*buf, 64, 100, 1500, 200);
    pushNote(*buf, 67, 100, 2000, 200);

    // 10-second idle silence!
    // New phrase at t = 12.0s..13.5s
    pushNote(*buf, 72, 110, 12000, 250);
    pushNote(*buf, 74, 105, 12500, 250);
    pushNote(*buf, 76, 100, 13000, 250);
    pushNote(*buf, 79, 100, 13500, 250);

    auto phrase = MidiCapture::extractRecentPhrase(*buf, /*silenceGapSec*/ 4.0);
    ASSERT_EQ(phrase.notes.size(), 4u);
    EXPECT_EQ(phrase.notes[0].pitch, 72);
    EXPECT_NEAR(phrase.notes[0].startSec, 0.0, 1e-4);
    EXPECT_EQ(phrase.notes[3].pitch, 79);
    EXPECT_NEAR(phrase.notes[3].startSec, 1.5, 1e-4);
}

TEST(MidiCaptureTest, Detects120BpmQuarterNotesAndThreeDistinctAlternatives) {
    auto buf = std::make_unique<MidiMonitorBuffer>();
    // 8 quarter notes at exact 120 BPM (500ms apart)
    for (int i = 0; i < 8; ++i) {
        pushNote(*buf, static_cast<uint8_t>(60 + (i % 4) * 2), 100,
                 static_cast<uint32_t>(1000 + i * 500), 250);
    }

    auto phrase = MidiCapture::extractRecentPhrase(*buf, 4.0);
    ASSERT_EQ(phrase.notes.size(), 8u);

    auto cands = MidiCapture::detectTempoCandidates(phrase, /*projectBpm*/ 105.0, 4);
    // Primary should lock cleanly onto ~120 BPM (within ±1.5 BPM)
    EXPECT_NEAR(cands[0].bpm, 120.0, 1.5);
    EXPECT_EQ(cands[0].bars, 2);

    // All 3 candidates should be distinct and valid
    EXPECT_GT(std::fabs(cands[0].bpm - cands[1].bpm), 4.0);
    EXPECT_GT(std::fabs(cands[0].bpm - cands[2].bpm), 4.0);
    EXPECT_GT(std::fabs(cands[1].bpm - cands[2].bpm), 4.0);
    for (const auto& c : cands) {
        EXPECT_GE(c.bpm, 45.0);
        EXPECT_LE(c.bpm, 220.0);
        EXPECT_GE(c.bars, 1);
        EXPECT_FALSE(c.tag.empty());
    }
}

TEST(MidiCaptureTest, Detects92BpmEighthNoteGroove) {
    auto buf = std::make_unique<MidiMonitorBuffer>();
    // 92 BPM -> beat = 652.17ms, eighth = 326.09ms
    const double beatMs = 60000.0 / 92.0;
    const double grid[] = {0.0, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 3.5, 4.0, 5.0, 6.0, 7.0};
    for (int i = 0; i < 12; ++i) {
        uint32_t tMs = static_cast<uint32_t>(std::lround(500.0 + grid[i] * beatMs));
        pushNote(*buf, static_cast<uint8_t>(48 + (i % 5) * 3), 96, tMs, 180);
    }

    auto phrase = MidiCapture::extractRecentPhrase(*buf, 4.0);
    auto cands = MidiCapture::detectTempoCandidates(phrase, /*projectBpm*/ 120.0, 4);
    EXPECT_NEAR(cands[0].bpm, 92.0, 2.0);
    // Secondary should offer double-time (~184 BPM) since 92 < 106
    EXPECT_NEAR(cands[1].bpm, cands[0].bpm * 2.0, 2.0);
}

TEST(MidiCaptureTest, SingleNoteMinimumAndClipBuilding) {
    auto buf = std::make_unique<MidiMonitorBuffer>();
    pushNote(*buf, 60, 100, 2000, 400);

    EXPECT_TRUE(MidiCapture::hasNewNotesSince(*buf, 0));
    auto phrase = MidiCapture::extractRecentPhrase(*buf, 4.0);
    ASSERT_EQ(phrase.notes.size(), 1u);
    EXPECT_FALSE(MidiCapture::hasNewNotesSince(*buf, phrase.newestHeadIdx));

    auto cands = MidiCapture::detectTempoCandidates(phrase, 120.0, 4);
    auto clip = MidiCapture::buildClip(phrase, cands[0], 4, /*quantizeDiv*/ 4);
    ASSERT_NE(clip, nullptr);
    EXPECT_EQ(clip->noteCount(), 1);
    EXPECT_EQ(clip->note(0).pitch, 60);
    EXPECT_NEAR(clip->note(0).startBeat, 0.0, 1e-4);
    EXPECT_GT(clip->note(0).duration, 0.5);
    EXPECT_TRUE(clip->loop());
}

TEST(MidiCaptureTest, HeldLongNoteDoesNotTriggerIdleSplit) {
    auto buf = std::make_unique<MidiMonitorBuffer>();
    // Old riff at t = 1.0s..1.5s
    pushNote(*buf, 48, 90, 1000, 300);

    // 6-second real silence -> should split here!
    // Long 6.0-second held pad note (t = 7.5s..13.5s) > 4.0s idle threshold!
    pushNote(*buf, 60, 100, 7500, 6000);
    // Followed 0.3s later by a melody note (t = 13.8s..14.3s)
    pushNote(*buf, 67, 105, 13800, 500);

    auto phrase = MidiCapture::extractRecentPhrase(*buf, /*silenceGapSec*/ 4.0);
    // Must capture BOTH the 6s held pad AND the following melody note, but NOT the old riff!
    ASSERT_EQ(phrase.notes.size(), 2u);
    EXPECT_EQ(phrase.notes[0].pitch, 60);
    EXPECT_NEAR(phrase.notes[0].durationSec, 6.0, 1e-3);
    EXPECT_EQ(phrase.notes[1].pitch, 67);
    EXPECT_NEAR(phrase.notes[1].startSec, 6.3, 1e-3);
}
