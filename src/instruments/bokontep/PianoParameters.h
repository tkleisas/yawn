#pragma once

#include "PianoConstants.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace bokontep {

enum class PianoModel : int {
    Grand = 0,
    Upright = 1
};

enum class ExciterMode : int {
    Hammer = 0,
    Plucked = 1,
    Bowed = 2,
    EBow = 3
};

enum class BoardMaterial : int {
    SpruceWood = 0,
    MetallicPlate = 1,
    GlassCrystal = 2
};

enum class SympatheticMode : int {
    Natural = 0,
    Transpose = 1,
    OpenFifths = 2,
    MajorPentatonic = 3,
    MinorPentatonic = 4,
    SitarTaraf = 5
};

enum class PrepType : int {
    None = 0,
    FeltMute = 1,
    Bolt = 2,
    Tack = 3
};

struct KeyPrepSlot {
    PrepType type = PrepType::None;
    float position = 0.25f;   // Fractional position along string [0.05, 0.50]
    float intensity = 0.5f;   // Damping / mass / hardness intensity [0.0, 1.0]
    float rattle = 0.0f;      // Nonlinear buzz / rattle amount [0.0, 1.0]
};

struct GlobalParams {
    PianoModel model = PianoModel::Grand;
    float masterGain = 0.85f;      // [0.0, 1.5]
    float hammerHardness = 0.50f;  // [0.0, 1.0]
    float brightness = 0.60f;      // [0.0, 1.0]
    float decay = 0.65f;           // [0.0, 1.0]
    float strikePosition = 0.125f; // [0.05, 0.45]
    float inharmonicity = 0.35f;   // [0.0, 1.0]
    float unisonDetune = 0.35f;    // [0.0, 1.0]
    float stretchTuning = 0.65f;   // [0.0, 1.0]
    float sympathetic = 0.55f;     // [0.0, 1.0]
    float bodyResonance = 0.60f;   // [0.0, 1.0]
    float lidPosition = 0.85f;     // [0.0, 1.0] (Grand lid / Upright panel)
    float stereoWidth = 0.70f;     // [0.0, 1.0]

    // Extended / Surreal physical modeling parameters (v0.2.0)
    ExciterMode exciterMode = ExciterMode::Hammer;
    BoardMaterial boardMaterial = BoardMaterial::SpruceWood;
    float pianoScale = 1.0f;           // [0.25, 4.0] (0.25x Micro -> 1.0x Concert -> 4.0x Giant)
    float inharmonicityWarp = 0.0f;    // [-1.0, +1.0] (-1: alien flat, 0: natural, +1: extreme bell)
    SympatheticMode sympMode = SympatheticMode::Natural;
    int sympRoot = 0;                  // [0..11] C..B
    int sympTranspose = 0;             // [-24..+24] semitones
    float sympDrone = 0.0f;            // [0.0, 1.0] undamped drone resonance for tuned harp
};

struct KeyPhysics {
    float fundamentalHz = 440.0f;
    float stringImpedance = 1.0f;  // Normalized wave impedance Z0
    float hammerMass = 0.008f;     // Effective hammer mass (kg)
    float hammerStiffness = 1.0e8f;// Nonlinear felt stiffness K
    float hammerExponent = 2.5f;   // Felt nonlinearity exponent p
    float baseDecaySeconds = 6.0f; // Natural undamped decay time
    float dispersionCoeff = 0.0f;  // Allpass dispersion coefficient
    float unisonDetuneCents = 0.8f;// Max unison spread in cents
    bool hasDamper = true;         // Top treble notes (> MIDI 88) have no dampers
    int numStrings = 3;            // 1 (bass), 2 (tenor), 3 (treble)
};

// Railsback stretch tuning offset in cents for an 88-key piano.
inline float computeRailsbackCents(int midiNote, bool isUpright, float stretchAmount) {
    const float n = static_cast<float>(std::clamp(midiNote, kFirstMidiNote, kLastMidiNote));
    const float x = (n - 60.0f) / 48.0f;
    const float baseCents = (x < 0.0f) ? (26.0f * x * x * x) : (30.0f * x * x * x);
    const float uprightScale = isUpright ? 1.18f : 1.0f;
    return baseCents * uprightScale * std::clamp(stretchAmount, 0.0f, 1.0f);
}

inline KeyPhysics computeKeyPhysics(int midiNote, const GlobalParams& params) {
    KeyPhysics kp;
    const int clampedNote = std::clamp(midiNote, kFirstMidiNote, kLastMidiNote);
    const float keyPos = midiToKeyPos01(clampedNote);
    const bool isUpright = (params.model == PianoModel::Upright);
    const float scale = std::clamp(params.pianoScale, 0.25f, 4.0f);

    // Equal temperament + Railsback stretch tuning
    const float stretchCents = computeRailsbackCents(clampedNote, isUpright, params.stretchTuning);
    const float totalSemitones = (static_cast<float>(clampedNote) - 69.0f) + (stretchCents / 100.0f);
    kp.fundamentalHz = 440.0f * std::pow(2.0f, totalSemitones / 12.0f);

    if (clampedNote < 31) {
        kp.numStrings = 1;
    } else if (clampedNote < 43) {
        kp.numStrings = 2;
    } else {
        kp.numStrings = 3;
    }

    kp.hasDamper = (clampedNote <= kLastDampedKey);

    const float detuneNorm = std::clamp(params.unisonDetune, 0.0f, 1.0f);
    kp.unisonDetuneCents = (0.45f + 3.2f * detuneNorm) * (0.85f + 0.45f * keyPos) * (isUpright ? 1.18f : 1.0f);

    kp.stringImpedance = 1.6f * std::pow(0.45f, keyPos);
    kp.hammerMass = (0.010f * std::pow(0.40f, keyPos)) * (isUpright ? 0.90f : 1.0f);

    const float h = std::clamp(params.hammerHardness, 0.0f, 1.0f);
    const float baseK = isUpright ? 1.4e9f : 1.8e9f;
    kp.hammerStiffness = baseK * std::pow(14.0f, h) * std::pow(2.4f, keyPos);
    kp.hammerExponent = 2.2f + 0.9f * h;

    // Larger pianoScale -> longer, grander sustain; smaller micro scale -> snappier decay
    const float decayScale = 0.4f + 1.2f * std::clamp(params.decay, 0.0f, 1.0f);
    const float modelDecay = isUpright ? 0.78f : 1.0f;
    const float scaleDecay = std::pow(scale, 0.65f);
    kp.baseDecaySeconds = (15.0f * std::pow(0.08f, keyPos) + 0.70f) * decayScale * modelDecay * scaleDecay;

    const float inharm = std::clamp(params.inharmonicity, 0.0f, 1.0f);
    const float uprightFactor = isUpright ? 1.30f : 1.0f;
    kp.dispersionCoeff = std::clamp(0.075f * inharm * uprightFactor * (0.35f + 0.95f * keyPos * keyPos), 0.0f, 0.48f);

    return kp;
}

} // namespace bokontep
