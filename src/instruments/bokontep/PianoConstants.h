#pragma once

#include <algorithm>

namespace bokontep {

inline constexpr int kFirstMidiNote = 21; // A0
inline constexpr int kLastMidiNote  = 108; // C8
inline constexpr int kNumPianoKeys  = 88;
inline constexpr int kLastDampedKey = 88; // Above E6, real pianos have no dampers

inline constexpr float kPi    = 3.14159265358979323846f;
inline constexpr float kTwoPi = 6.28318530717958647692f;
inline constexpr double kTwoPiD = 6.28318530717958647692;

inline constexpr int midiToKeyIndex(int midiNote) {
    return std::clamp(midiNote - kFirstMidiNote, 0, kNumPianoKeys - 1);
}

inline constexpr float midiToKeyPos01(int midiNote) {
    return static_cast<float>(midiToKeyIndex(midiNote)) / static_cast<float>(kNumPianoKeys - 1);
}

} // namespace bokontep
