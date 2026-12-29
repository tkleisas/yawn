#pragma once

// MidiCapture — Ableton Move-style retrospective MIDI capture with
// multi-candidate BPM detection and clip generation.
//
// Reads NoteOn / NoteOff events from MidiMonitorBuffer (already fed lock-free
// by hardware MIDI inputs, controllers, and the virtual keyboard), isolates
// the most recent musical phrase, estimates 3 alternative BPM + bar-length
// interpretations, and builds a ready-to-play MidiClip.
//
// Header-only, zero audio-thread allocations, no GL/SDL dependencies.

#include "midi/MidiClip.h"
#include "midi/MidiMonitorBuffer.h"
#include "midi/MidiTypes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace yawn {
namespace midi {

struct CapturedNote {
    double  startSec    = 0.0;   // seconds relative to phrase start (first note = 0.0)
    double  durationSec = 0.25;  // note duration in seconds
    uint8_t pitch       = 60;    // MIDI note 0..127
    uint8_t velocity7   = 100;   // 7-bit velocity 1..127
    uint8_t channel     = 0;     // MIDI channel 0..15
};

struct MidiCapturePhrase {
    std::vector<CapturedNote> notes;
    double durationSec   = 0.0;  // total span from first note-on to last note-off
    size_t newestHeadIdx = 0;    // MidiMonitorBuffer head index at capture time

    bool empty() const { return notes.empty(); }
};

struct BpmCandidate {
    double      bpm         = 120.0;
    int         bars        = 1;
    double      lengthBeats = 4.0;
    double      score       = 0.0;
    std::string tag;             // e.g. "Best match", "Half-time", "Double-time", "Project BPM"
};

class MidiCapture {
public:
    // Quick check for Transport bar indicator: are there any NoteOn events
    // recorded after `sinceHeadIndex`?
    static bool hasNewNotesSince(const MidiMonitorBuffer& buf, size_t sinceHeadIndex) {
        const size_t head = buf.headIndex();
        const size_t oldest = buf.oldestValid();
        const size_t start = std::max(oldest, sinceHeadIndex);
        if (start >= head) return false;
        // Scan backwards — typically finds a NoteOn within the last few entries.
        for (size_t i = head; i > start; --i) {
            const auto& e = buf.at(i - 1);
            if (e.type == MidiMonitorEntry::Type::NoteOn && e.data2 > 0) {
                return true;
            }
        }
        return false;
    }

    // Extract the most recent contiguous musical phrase of notes from `buf`.
    // Splits whenever there is a gap > `silenceGapSec` between consecutive
    // note-on events, and caps total lookback at `maxLookbackSec`.
    static MidiCapturePhrase extractRecentPhrase(const MidiMonitorBuffer& buf,
                                                 double silenceGapSec = 4.0,
                                                 double maxLookbackSec = 45.0) {
        MidiCapturePhrase result;
        const size_t head = buf.headIndex();
        const size_t oldest = buf.oldestValid();
        result.newestHeadIdx = head;
        if (oldest >= head) return result;

        // 1. Walk backwards to find the start index of the most recent phrase.
        // Track currently-held notes while walking backwards so a long held note
        // (e.g., a 6-second pad or sustained chord) is NEVER mistaken for silence.
        bool foundAny = false;
        uint32_t latestNoteMs = 0;
        uint32_t prevEventMs  = 0;
        size_t phraseStartIdx = head;
        const uint32_t gapMs = static_cast<uint32_t>(silenceGapSec * 1000.0);
        const uint32_t maxSpanMs = static_cast<uint32_t>(maxLookbackSec * 1000.0);
        std::array<uint8_t, 16 * 128> heldBack{};
        int heldCount = 0;

        for (size_t i = head; i > oldest; --i) {
            const auto& e = buf.at(i - 1);
            const bool isNoteOn  = (e.type == MidiMonitorEntry::Type::NoteOn && e.data2 > 0);
            const bool isNoteOff = (e.type == MidiMonitorEntry::Type::NoteOff) ||
                                   (e.type == MidiMonitorEntry::Type::NoteOn && e.data2 == 0);
            if (!isNoteOn && !isNoteOff) continue;

            const int key = ((e.channel & 0x0F) << 7) | (e.data1 & 0x7F);

            if (!foundAny) {
                if (!isNoteOn) {
                    // Record trailing NoteOff of a note whose NoteOn precedes it
                    if (heldBack[key] == 0) { heldBack[key] = 1; ++heldCount; }
                    latestNoteMs = e.timestamp;
                    prevEventMs  = e.timestamp;
                    continue;
                }
                foundAny = true;
                if (latestNoteMs == 0) latestNoteMs = e.timestamp;
                prevEventMs = e.timestamp;
                if (heldBack[key]) { heldBack[key] = 0; --heldCount; }
                phraseStartIdx = i - 1;
                continue;
            }

            // Guard against uint32 wrap or out-of-order timestamps
            const uint32_t fromLatest = (latestNoteMs >= e.timestamp) ? (latestNoteMs - e.timestamp) : 0;
            if (fromLatest > maxSpanMs) break;

            // Only split on true silence (zero notes held across the gap).
            if (heldCount == 0) {
                const uint32_t gap = (prevEventMs >= e.timestamp) ? (prevEventMs - e.timestamp) : 0;
                if (gap > gapMs) break;
            }

            if (isNoteOff) {
                if (heldBack[key] == 0) { heldBack[key] = 1; ++heldCount; }
            } else if (isNoteOn) {
                if (heldBack[key]) { heldBack[key] = 0; --heldCount; }
            }
            prevEventMs = e.timestamp;
            phraseStartIdx = i - 1;
        }

        if (!foundAny) return result;

        // 2. Walk forwards from phraseStartIdx..head pairing NoteOn with NoteOff.
        struct ActiveNote {
            bool     active = false;
            uint32_t startMs = 0;
            uint8_t  vel7 = 100;
            uint8_t  channel = 0;
        };
        // Indexed by (channel * 128 + pitch)
        std::vector<ActiveNote> active(16 * 128);
        uint32_t firstNoteMs = 0;
        bool hasFirst = false;
        uint32_t lastEventMs = 0;

        for (size_t i = phraseStartIdx; i < head; ++i) {
            const auto& e = buf.at(i);
            const uint8_t ch = e.channel & 0x0F;
            const uint8_t pitch = e.data1 & 0x7F;
            const int key = ch * 128 + pitch;

            if (e.type == MidiMonitorEntry::Type::NoteOn && e.data2 > 0) {
                if (!hasFirst) {
                    firstNoteMs = e.timestamp;
                    hasFirst = true;
                }
                // If the same pitch was already held, close it first
                if (active[key].active) {
                    double s = (active[key].startMs >= firstNoteMs)
                                   ? (active[key].startMs - firstNoteMs) * 0.001 : 0.0;
                    double dur = (e.timestamp > active[key].startMs)
                                     ? (e.timestamp - active[key].startMs) * 0.001 : 0.05;
                    result.notes.push_back({s, std::max(0.02, dur), pitch, active[key].vel7, ch});
                }
                active[key] = {true, e.timestamp, e.data2, ch};
                lastEventMs = std::max(lastEventMs, e.timestamp);
            } else if (e.type == MidiMonitorEntry::Type::NoteOff ||
                       (e.type == MidiMonitorEntry::Type::NoteOn && e.data2 == 0)) {
                if (active[key].active && hasFirst) {
                    double s = (active[key].startMs >= firstNoteMs)
                                   ? (active[key].startMs - firstNoteMs) * 0.001 : 0.0;
                    double dur = (e.timestamp > active[key].startMs)
                                     ? (e.timestamp - active[key].startMs) * 0.001 : 0.05;
                    result.notes.push_back({s, std::max(0.02, dur), pitch, active[key].vel7, ch});
                    active[key].active = false;
                    lastEventMs = std::max(lastEventMs, e.timestamp);
                }
            }
        }

        // Close any still-held notes cleanly at lastEventMs + 120ms
        if (hasFirst) {
            const uint32_t closeMs = lastEventMs + 120;
            for (int key = 0; key < 16 * 128; ++key) {
                if (active[key].active) {
                    double s = (active[key].startMs >= firstNoteMs)
                                   ? (active[key].startMs - firstNoteMs) * 0.001 : 0.0;
                    double dur = (closeMs > active[key].startMs)
                                     ? (closeMs - active[key].startMs) * 0.001 : 0.25;
                    result.notes.push_back({
                        s, std::clamp(dur, 0.05, 4.0),
                        static_cast<uint8_t>(key & 0x7F),
                        active[key].vel7,
                        static_cast<uint8_t>((key >> 7) & 0x0F)
                    });
                }
            }
        }

        std::sort(result.notes.begin(), result.notes.end(),
                  [](const CapturedNote& a, const CapturedNote& b) {
                      if (a.startSec != b.startSec) return a.startSec < b.startSec;
                      return a.pitch < b.pitch;
                  });

        double maxEnd = 0.0;
        for (const auto& n : result.notes) {
            maxEnd = std::max(maxEnd, n.startSec + n.durationSec);
        }
        result.durationSec = maxEnd;
        return result;
    }

    // Choose a clean musical bar length for `durationSec` at `bpm`.
    static int computeCleanBars(double durationSec, double bpm, int beatsPerBar = 4) {
        if (bpm <= 1.0 || beatsPerBar <= 0) return 1;
        const double totalBeats = std::max(0.25, durationSec * (bpm / 60.0));
        const double rawBars = totalBeats / static_cast<double>(beatsPerBar);

        // Prefer power-of-two bar counts (1, 2, 4, 8, 16) unless the phrase
        // sits tightly inside 3 or 6 bars.
        static constexpr int kBarChoices[] = {1, 2, 4, 8, 16, 32};
        for (int b : kBarChoices) {
            // Allow a small pickup/release overhang (up to 15% of a beat) without
            // doubling the loop length unnecessarily.
            if (rawBars <= static_cast<double>(b) + 0.12) {
                return b;
            }
        }
        return std::clamp(static_cast<int>(std::ceil(rawBars)), 1, 64);
    }

    // Ableton Move-style BPM detector: returns 3 distinct, musically sensible
    // BPM + bar-length candidates sorted with the best match first.
    static std::array<BpmCandidate, 3> detectTempoCandidates(const MidiCapturePhrase& phrase,
                                                             double projectBpm,
                                                             int beatsPerBar = 4) {
        projectBpm = std::clamp(projectBpm, 40.0, 240.0);
        beatsPerBar = std::max(1, beatsPerBar);

        auto makeCand = [&](double bpm, double score, std::string tag) -> BpmCandidate {
            // Snap within 0.2 BPM of an integer for clean musical tempos
            double rounded = std::round(bpm * 2.0) * 0.5;
            if (std::fabs(rounded - std::round(rounded)) <= 0.2) {
                rounded = std::round(rounded);
            }
            rounded = std::clamp(rounded, 45.0, 220.0);
            int bars = computeCleanBars(phrase.durationSec, rounded, beatsPerBar);
            return BpmCandidate{rounded, bars, static_cast<double>(bars * beatsPerBar), score, std::move(tag)};
        };

        // 1. Cluster simultaneous chord notes (within 35ms) into rhythmic onsets.
        std::vector<double> onsets;
        for (const auto& n : phrase.notes) {
            if (onsets.empty() || (n.startSec - onsets.back()) > 0.035) {
                onsets.push_back(n.startSec);
            }
        }

        // Not enough rhythmic events to infer tempo -> offer Project BPM + half/double + 120.
        if (onsets.size() < 3) {
            double alt1 = (projectBpm >= 110.0) ? (projectBpm * 0.5) : (projectBpm * 2.0);
            double alt2 = (std::fabs(projectBpm - 120.0) >= 4.0) ? 120.0 : 100.0;
            return {
                makeCand(projectBpm, 1.0, "Project BPM"),
                makeCand(alt1, 0.7, (alt1 < projectBpm) ? "Half-time" : "Double-time"),
                makeCand(alt2, 0.5, "Standard")
            };
        }

        // 2. Collect pairwise inter-onset intervals (IOIs) for nearby notes.
        struct Ioi { double dt; double weight; };
        std::vector<Ioi> iois;
        iois.reserve(onsets.size() * 4);
        for (size_t i = 0; i < onsets.size(); ++i) {
            for (size_t j = i + 1; j < onsets.size() && j <= i + 5; ++j) {
                double dt = onsets[j] - onsets[i];
                if (dt >= 0.08 && dt <= 2.5) {
                    // Consecutive intervals carry strongest rhythmic weight
                    double w = 1.0 / static_cast<double>(j - i);
                    iois.push_back({dt, w});
                }
            }
        }

        // Score a candidate BPM using IOI beat-ratio alignment + onset grid fit + musical prior.
        auto scoreBpm = [&](double bpm) -> double {
            const double beatSec = 60.0 / bpm;

            // (a) IOI periodicity score
            double ioiScore = 0.0;
            double ioiWeightSum = 0.0;
            for (const auto& ioi : iois) {
                const double beats = ioi.dt / beatSec;
                // Check alignment to quarter (1, 2, 3, 4), eighth (0.5, 1.5, 2.5),
                // and sixteenth (0.25, 0.75) subdivisions.
                double qErr = std::fabs(beats - std::round(beats));
                double eErr = std::fabs(beats * 2.0 - std::round(beats * 2.0)) * 0.5;
                double sErr = std::fabs(beats * 4.0 - std::round(beats * 4.0)) * 0.25;

                double fit = 0.0;
                if (beats >= 0.85 && beats <= 4.25) {
                    fit = std::max(fit, 1.00 * std::exp(-(qErr * qErr) / (2.0 * 0.065 * 0.065)));
                }
                if (beats >= 0.38 && beats <= 3.65) {
                    fit = std::max(fit, 0.72 * std::exp(-(eErr * eErr) / (2.0 * 0.055 * 0.055)));
                }
                if (beats >= 0.18 && beats <= 2.25) {
                    fit = std::max(fit, 0.42 * std::exp(-(sErr * sErr) / (2.0 * 0.045 * 0.045)));
                }
                ioiScore += fit * ioi.weight;
                ioiWeightSum += ioi.weight;
            }
            if (ioiWeightSum > 0.0) ioiScore /= ioiWeightSum;

            // (b) Global phase-aligned beat-grid score (anchor on first onset)
            double gridScore = 0.0;
            const double t0 = onsets.front();
            for (double t : onsets) {
                double b = (t - t0) / beatSec;
                double qErr = std::fabs(b - std::round(b));
                double eErr = std::fabs(b * 2.0 - std::round(b * 2.0)) * 0.5;
                double sErr = std::fabs(b * 4.0 - std::round(b * 4.0)) * 0.25;
                double g = std::max({
                    1.00 * std::exp(-(qErr * qErr) / (2.0 * 0.075 * 0.075)),
                    0.82 * std::exp(-(eErr * eErr) / (2.0 * 0.060 * 0.060)),
                    0.55 * std::exp(-(sErr * sErr) / (2.0 * 0.045 * 0.045))
                });
                gridScore += g;
            }
            gridScore /= static_cast<double>(onsets.size());

            // (c) Gentle musical tempo prior centered around 116 BPM (log-normal)
            const double octDiff = std::log2(bpm / 116.0);
            const double prior = 0.78 + 0.22 * std::exp(-0.5 * (octDiff / 0.52) * (octDiff / 0.52));

            return (0.58 * ioiScore + 0.42 * gridScore) * prior;
        };

        // 3. Coarse scan [60..200] BPM in 0.5 BPM steps
        constexpr double kMinBpm = 60.0;
        constexpr double kMaxBpm = 200.0;
        constexpr double kStep   = 0.5;
        const int nBins = static_cast<int>((kMaxBpm - kMinBpm) / kStep) + 1;
        std::vector<double> scores(static_cast<size_t>(nBins), 0.0);

        for (int i = 0; i < nBins; ++i) {
            scores[static_cast<size_t>(i)] = scoreBpm(kMinBpm + i * kStep);
        }

        // Collect local peaks
        struct Peak { double bpm; double score; };
        std::vector<Peak> peaks;
        for (int i = 0; i < nBins; ++i) {
            double s = scores[static_cast<size_t>(i)];
            double sL = (i > 0) ? scores[static_cast<size_t>(i - 1)] : -1.0;
            double sR = (i + 1 < nBins) ? scores[static_cast<size_t>(i + 1)] : -1.0;
            if (s >= sL && s >= sR) {
                double baseBpm = kMinBpm + i * kStep;
                // Fine local refinement ±0.4 BPM
                double bestB = baseBpm;
                double bestS = s;
                for (double d = -0.4; d <= 0.401; d += 0.1) {
                    double candB = std::clamp(baseBpm + d, kMinBpm, kMaxBpm);
                    double candS = scoreBpm(candB);
                    if (candS > bestS) { bestS = candS; bestB = candB; }
                }
                peaks.push_back({bestB, bestS});
            }
        }

        std::sort(peaks.begin(), peaks.end(),
                  [](const Peak& a, const Peak& b) { return a.score > b.score; });

        const double primaryBpm   = peaks.empty() ? projectBpm : peaks[0].bpm;
        const double primaryScore = peaks.empty() ? 0.5 : peaks[0].score;
        BpmCandidate c1 = makeCand(primaryBpm, primaryScore, "Best match");

        // Option 2: Half-time or Double-time interpretation (classic Ableton Move workflow!)
        const bool useHalf = (c1.bpm >= 106.0);
        const double altTimeBpm = useHalf ? (c1.bpm * 0.5) : (c1.bpm * 2.0);
        BpmCandidate c2 = makeCand(altTimeBpm, scoreBpm(altTimeBpm),
                                   useHalf ? "Half-time" : "Double-time");

        // Option 3: Best distinct secondary peak (>= 5 BPM away from c1 and c2),
        // or Project BPM if it's distinct and reasonable.
        auto isDistinct = [&](double b) {
            return std::fabs(b - c1.bpm) >= 5.0 && std::fabs(b - c2.bpm) >= 5.0;
        };

        BpmCandidate c3;
        bool foundC3 = false;
        // Prefer Project BPM if distinct and scores reasonably well, or if no other strong peak
        const double projScore = scoreBpm(projectBpm);
        for (size_t i = 1; i < peaks.size(); ++i) {
            if (isDistinct(peaks[i].bpm)) {
                if (isDistinct(projectBpm) && projScore >= peaks[i].score * 0.88) {
                    c3 = makeCand(projectBpm, projScore, "Project BPM");
                } else {
                    c3 = makeCand(peaks[i].bpm, peaks[i].score, "Alt groove");
                }
                foundC3 = true;
                break;
            }
        }
        if (!foundC3) {
            if (isDistinct(projectBpm)) {
                c3 = makeCand(projectBpm, projScore, "Project BPM");
            } else {
                double fallback = (c1.bpm >= 100.0) ? (c1.bpm * 0.75) : (c1.bpm * 1.5);
                c3 = makeCand(fallback, scoreBpm(fallback), "Alt feel");
            }
        }

        return {c1, c2, c3};
    }

    // Build a playable MidiClip from the captured phrase using the chosen BPM candidate.
    // `quantizeDiv`: 0 = Off (preserve human timing), 2 = 1/8 note, 4 = 1/16 note.
    static std::unique_ptr<MidiClip> buildClip(const MidiCapturePhrase& phrase,
                                               const BpmCandidate& cand,
                                               int beatsPerBar = 4,
                                               int quantizeDiv = 0) {
        const double bpm = std::clamp(cand.bpm, 20.0, 300.0);
        const double lengthBeats = std::max(1.0, static_cast<double>(std::max(1, cand.bars) * std::max(1, beatsPerBar)));
        auto clip = std::make_unique<MidiClip>(lengthBeats);
        clip->setName("Captured");
        clip->setLoop(true);

        const double beatsPerSec = bpm / 60.0;
        for (const auto& n : phrase.notes) {
            double startBeat = std::max(0.0, n.startSec * beatsPerSec);
            if (quantizeDiv > 0) {
                const double grid = 1.0 / static_cast<double>(quantizeDiv);
                startBeat = std::round(startBeat / grid) * grid;
            }
            if (startBeat >= lengthBeats - 0.01) continue;
            double durBeats = std::max(0.0625, n.durationSec * beatsPerSec);
            if (startBeat + durBeats > lengthBeats) {
                durBeats = std::max(0.0625, lengthBeats - startBeat);
            }

            MidiNote mn;
            mn.startBeat = startBeat;
            mn.duration  = durBeats;
            mn.pitch     = n.pitch;
            mn.channel   = n.channel;
            mn.velocity  = Convert::vel7to16(n.velocity7);
            clip->addNote(mn);
        }
        return clip;
    }
};

} // namespace midi
} // namespace yawn
