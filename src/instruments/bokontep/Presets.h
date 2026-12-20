#pragma once

#include "PianoConstants.h"
#include "PianoParameters.h"

#include <algorithm>
#include <array>

namespace bokontep {

enum class PrepProfile {
    None,
    CageBoltsAndMutes,
    FullTack
};

struct FactoryPreset {
    const char* name;
    GlobalParams params;
    PrepProfile prepProfile = PrepProfile::None;
};

inline void populatePrepProfile(PrepProfile profile, std::array<KeyPrepSlot, kNumPianoKeys>& slots) {
    slots.fill(KeyPrepSlot{});
    if (profile == PrepProfile::CageBoltsAndMutes) {
        // Bass/low-mid: Metallic Bolts with rattle
        for (int n = 36; n <= 55; ++n) {
            slots[static_cast<size_t>(midiToKeyIndex(n))] = {
                PrepType::Bolt, 0.23f + 0.008f * static_cast<float>(n - 36), 0.72f, 0.40f
            };
        }
        // Mid register: Felt/Rubber Mutes
        for (int n = 56; n <= 67; ++n) {
            slots[static_cast<size_t>(midiToKeyIndex(n))] = {
                PrepType::FeltMute, 0.22f, 0.78f, 0.0f
            };
        }
        // Upper register: Crisp Tacks
        for (int n = 68; n <= 88; ++n) {
            slots[static_cast<size_t>(midiToKeyIndex(n))] = {
                PrepType::Tack, 0.15f, 0.80f, 0.18f
            };
        }
    } else if (profile == PrepProfile::FullTack) {
        for (int i = 0; i < kNumPianoKeys; ++i) {
            slots[static_cast<size_t>(i)] = {PrepType::Tack, 0.14f, 0.75f, 0.12f};
        }
    }
}

inline const std::array<FactoryPreset, 10>& getFactoryPresets() {
    static const std::array<FactoryPreset, 10> kPresets = [] {
        std::array<FactoryPreset, 10> p{};

        // 0: Concert Grand (Open Lid)
        {
            GlobalParams g;
            g.model = PianoModel::Grand;
            g.hammerHardness = 0.55f; g.brightness = 0.65f; g.decay = 0.72f;
            g.strikePosition = 0.125f; g.inharmonicity = 0.34f; g.unisonDetune = 0.32f;
            g.stretchTuning = 0.68f; g.sympathetic = 0.60f; g.bodyResonance = 0.64f;
            g.lidPosition = 0.92f; g.stereoWidth = 0.75f;
            p[0] = {"Concert Grand (Open Lid)", g, PrepProfile::None};
        }
        // 1: Intimate Grand (Half Lid)
        {
            GlobalParams g;
            g.model = PianoModel::Grand;
            g.hammerHardness = 0.36f; g.brightness = 0.48f; g.decay = 0.68f;
            g.strikePosition = 0.135f; g.inharmonicity = 0.30f; g.unisonDetune = 0.38f;
            g.stretchTuning = 0.62f; g.sympathetic = 0.52f; g.bodyResonance = 0.70f;
            g.lidPosition = 0.45f; g.stereoWidth = 0.60f;
            p[1] = {"Intimate Grand (Half Lid)", g, PrepProfile::None};
        }
        // 2: Studio Upright
        {
            GlobalParams g;
            g.model = PianoModel::Upright;
            g.hammerHardness = 0.58f; g.brightness = 0.56f; g.decay = 0.55f;
            g.strikePosition = 0.140f; g.inharmonicity = 0.48f; g.unisonDetune = 0.46f;
            g.stretchTuning = 0.75f; g.sympathetic = 0.40f; g.bodyResonance = 0.68f;
            g.lidPosition = 0.72f; g.stereoWidth = 0.52f;
            p[2] = {"Studio Upright", g, PrepProfile::None};
        }
        // 3: Mellow Felt Upright
        {
            GlobalParams g;
            g.model = PianoModel::Upright;
            g.hammerHardness = 0.18f; g.brightness = 0.28f; g.decay = 0.46f;
            g.strikePosition = 0.160f; g.inharmonicity = 0.42f; g.unisonDetune = 0.50f;
            g.stretchTuning = 0.65f; g.sympathetic = 0.32f; g.bodyResonance = 0.74f;
            g.lidPosition = 0.25f; g.stereoWidth = 0.48f;
            p[3] = {"Mellow Felt Upright", g, PrepProfile::None};
        }
        // 4: Prepared: Cage Bolts & Mutes
        {
            GlobalParams g;
            g.model = PianoModel::Grand;
            g.hammerHardness = 0.62f; g.brightness = 0.70f; g.decay = 0.75f;
            g.strikePosition = 0.125f; g.inharmonicity = 0.42f; g.unisonDetune = 0.42f;
            g.stretchTuning = 0.65f; g.sympathetic = 0.65f; g.bodyResonance = 0.66f;
            g.lidPosition = 0.90f; g.stereoWidth = 0.78f;
            p[4] = {"Prepared: Cage Bolts & Mutes", g, PrepProfile::CageBoltsAndMutes};
        }
        // 5: Prepared: Tack Upright
        {
            GlobalParams g;
            g.model = PianoModel::Upright;
            g.hammerHardness = 0.72f; g.brightness = 0.76f; g.decay = 0.58f;
            g.strikePosition = 0.130f; g.inharmonicity = 0.52f; g.unisonDetune = 0.62f;
            g.stretchTuning = 0.78f; g.sympathetic = 0.45f; g.bodyResonance = 0.70f;
            g.lidPosition = 0.85f; g.stereoWidth = 0.58f;
            p[5] = {"Prepared: Tack Upright", g, PrepProfile::FullTack};
        }
        // 6: Surreal: Leviathan 10m Grand
        {
            GlobalParams g;
            g.model = PianoModel::Grand;
            g.hammerHardness = 0.50f; g.brightness = 0.62f; g.decay = 0.90f;
            g.strikePosition = 0.115f; g.inharmonicity = 0.25f; g.unisonDetune = 0.42f;
            g.stretchTuning = 0.35f; g.sympathetic = 0.78f; g.bodyResonance = 0.80f;
            g.lidPosition = 0.95f; g.stereoWidth = 0.88f;
            g.pianoScale = 3.40f;
            p[6] = {"Surreal: Leviathan 10m Grand", g, PrepProfile::None};
        }
        // 7: Surreal: Sitar Drone Piano
        {
            GlobalParams g;
            g.model = PianoModel::Grand;
            g.exciterMode = ExciterMode::Plucked;
            g.hammerHardness = 0.72f; g.brightness = 0.78f; g.decay = 0.75f;
            g.strikePosition = 0.105f; g.inharmonicity = 0.40f; g.unisonDetune = 0.55f;
            g.stretchTuning = 0.40f; g.sympathetic = 0.92f; g.bodyResonance = 0.68f;
            g.lidPosition = 0.90f; g.stereoWidth = 0.80f;
            g.sympMode = SympatheticMode::SitarTaraf; g.sympRoot = 2; g.sympTranspose = 12; g.sympDrone = 0.82f;
            p[7] = {"Surreal: Sitar Drone Piano", g, PrepProfile::None};
        }
        // 8: Surreal: E-Bow Celestial Pad
        {
            GlobalParams g;
            g.model = PianoModel::Grand;
            g.exciterMode = ExciterMode::EBow;
            g.boardMaterial = BoardMaterial::GlassCrystal;
            g.hammerHardness = 0.35f; g.brightness = 0.70f; g.decay = 0.92f;
            g.unisonDetune = 0.52f; g.sympathetic = 0.88f; g.bodyResonance = 0.82f;
            g.lidPosition = 0.92f; g.stereoWidth = 0.92f; g.pianoScale = 2.20f;
            g.sympMode = SympatheticMode::OpenFifths; g.sympTranspose = 12; g.sympDrone = 0.75f;
            p[8] = {"Surreal: E-Bow Celestial Pad", g, PrepProfile::None};
        }
        // 9: Surreal: Bowed Alien Bells
        {
            GlobalParams g;
            g.model = PianoModel::Grand;
            g.exciterMode = ExciterMode::Bowed;
            g.boardMaterial = BoardMaterial::MetallicPlate;
            g.hammerHardness = 0.60f; g.brightness = 0.68f; g.decay = 0.86f;
            g.unisonDetune = 0.45f; g.sympathetic = 0.72f; g.bodyResonance = 0.78f;
            g.lidPosition = 0.85f; g.stereoWidth = 0.85f;
            g.pianoScale = 0.55f; g.inharmonicityWarp = -0.75f;
            g.sympMode = SympatheticMode::MinorPentatonic; g.sympDrone = 0.60f;
            p[9] = {"Surreal: Bowed Alien Bells", g, PrepProfile::None};
        }

        return p;
    }();
    return kPresets;
}

} // namespace bokontep
