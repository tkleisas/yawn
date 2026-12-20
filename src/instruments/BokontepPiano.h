#pragma once

// Bokontep Piano — YAWN-native physical-modeling modal piano instrument.
// Wraps the pure-C++ bokontep::PianoEngine (64-voice modal string/hammer,
// 88-key sympathetic harp, FDN soundboard enclosure, prepared piano &
// surreal extended exciters).

#include "instruments/Instrument.h"
#include "instruments/bokontep/PianoEngine.h"
#include "instruments/bokontep/Presets.h"

#include <array>
#include <atomic>
#include <vector>

namespace yawn {
namespace instruments {

class BokontepPiano : public Instrument {
public:
    enum Param {
        // Voicing & Hammer
        kModel = 0,          // 0=Grand, 1=Upright
        kHammer,             // [0..1] hammer hardness
        kBrightness,         // [0..1] tonal brightness
        kDecay,              // [0..1] decay sustain
        kStrikePos,          // [0.05..0.45] strike position along string
        kStiffness,          // [0..1] string inharmonicity
        kUnison,             // [0..1] unison detune
        kStretch,            // [0..1] Railsback stretch tuning
        // Resonance & Enclosure
        kSympathetic,        // [0..1] sympathetic harp resonance
        kSoundboard,         // [0..1] body resonance
        kLidPos,             // [0..1] lid / upright panel open amount
        kStereoWidth,        // [0..1] stereo width
        kMasterGain,         // [0..1.5] master gain
        // Surreal & Extended
        kExciterMode,        // 0=Hammer, 1=Plucked, 2=Bowed, 3=E-Bow
        kBoardMaterial,      // 0=Spruce, 1=Metal, 2=Glass
        kPianoScale,         // [0.25..4.0] physical size scale
        kInharmWarp,         // [-1..+1] inharmonicity warp
        kSympMode,           // 0=Natural, 1=Transpose, 2=5ths, 3=MajPent, 4=MinPent, 5=Sitar
        kSympDrone,          // [0..1] undamped harp drone
        kPrepProfile,        // 0=None, 1=Cage Bolts & Mutes, 2=Full Tack
        kParamCount
    };

    BokontepPiano();
    ~BokontepPiano() override = default;

    void init(double sampleRate, int maxBlockSize) override;
    void reset() override;
    void process(float* buffer, int numFrames, int numChannels,
                 const midi::MidiBuffer& midi) override;

    const char* name() const override { return "Bokontep Piano"; }
    const char* id()   const override { return "bokontep_piano"; }

    int parameterCount() const override { return kParamCount; }
    const InstrumentParameterInfo& parameterInfo(int index) const override;
    float getParameter(int index) const override;
    void  setParameter(int index, float value) override;

    // Apply one of the 10 curated Bokontep Piano factory presets (0..9).
    void applyFactoryPreset(int presetIndex);
    static int factoryPresetCount() {
        return static_cast<int>(bokontep::getFactoryPresets().size());
    }
    static const char* factoryPresetName(int presetIndex);

    // UI telemetry (safe to read from UI thread)
    int   activeVoices() const { return m_activeVoices.load(std::memory_order_relaxed); }
    float sustainAmount() const { return m_sustainAmt.load(std::memory_order_relaxed); }
    float outputLevel() const { return m_outputLevel.load(std::memory_order_relaxed); }
    void  fillSympatheticBands(std::array<float, 24>& out) const {
        for (size_t i = 0; i < 24; ++i)
            out[i] = m_visBands[i].load(std::memory_order_relaxed);
    }

private:
    void syncEngineParams();

    bokontep::PianoEngine m_engine;
    std::array<float, kParamCount> m_params{};
    std::vector<float> m_bufL;
    std::vector<float> m_bufR;

    // Lock-free UI telemetry
    std::atomic<int>   m_activeVoices{0};
    std::atomic<float> m_sustainAmt{0.0f};
    std::atomic<float> m_outputLevel{0.0f};
    std::array<std::atomic<float>, 24> m_visBands{};
};

} // namespace instruments
} // namespace yawn
