#include "instruments/BokontepPiano.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace yawn {
namespace instruments {

namespace {

void fmtModel(float v, char* buf, int n) {
    std::snprintf(buf, n, "%s", (v >= 0.5f) ? "Upright" : "Grand");
}
void fmtExciter(float v, char* buf, int n) {
    static const char* kNames[] = {"Hammer", "Pluck", "Bowed", "E-Bow"};
    int idx = std::clamp(static_cast<int>(std::round(v)), 0, 3);
    std::snprintf(buf, n, "%s", kNames[idx]);
}
void fmtBoard(float v, char* buf, int n) {
    static const char* kNames[] = {"Spruce", "Metal", "Glass"};
    int idx = std::clamp(static_cast<int>(std::round(v)), 0, 2);
    std::snprintf(buf, n, "%s", kNames[idx]);
}
void fmtSympMode(float v, char* buf, int n) {
    static const char* kNames[] = {"Natural", "Transp", "5ths", "MajPent", "MinPent", "Sitar"};
    int idx = std::clamp(static_cast<int>(std::round(v)), 0, 5);
    std::snprintf(buf, n, "%s", kNames[idx]);
}
void fmtScale(float v, char* buf, int n) {
    std::snprintf(buf, n, "%.2fx", v);
}
void fmtPrep(float v, char* buf, int n) {
    static const char* kNames[] = {"None", "CageBolt", "Tack"};
    int idx = std::clamp(static_cast<int>(std::round(v)), 0, 2);
    std::snprintf(buf, n, "%s", kNames[idx]);
}

const std::array<InstrumentParameterInfo, BokontepPiano::kParamCount>& paramTable() {
    static constexpr const char* kModelLabels[]   = {"Grand", "Upright"};
    static constexpr const char* kExciterLabels[] = {"Hammer", "Pluck", "Bowed", "E-Bow"};
    static constexpr const char* kBoardLabels[]   = {"Spruce", "Metal", "Glass"};
    static constexpr const char* kSympLabels[]    = {"Natural", "Transp", "5ths", "MajPent", "MinPent", "Sitar"};
    static constexpr const char* kPrepLabels[]    = {"None", "CageBolt", "Tack"};
    static const std::array<InstrumentParameterInfo, BokontepPiano::kParamCount> kTable = {{
        {"Model",      0.0f,  1.0f,  0.0f,   "",  false, false, WidgetHint::StepSelector, kModelLabels,   2, fmtModel},
        {"Hammer",     0.0f,  1.0f,  0.55f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Brightness", 0.0f,  1.0f,  0.65f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Decay",      0.0f,  1.0f,  0.72f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Strike Pos", 0.05f, 0.45f, 0.125f, "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Stiffness",  0.0f,  1.0f,  0.34f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Unison",     0.0f,  1.0f,  0.32f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Stretch",    0.0f,  1.0f,  0.68f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},

        {"Sympathetic",0.0f,  1.0f,  0.60f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Soundboard", 0.0f,  1.0f,  0.64f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Lid / Panel",0.0f,  1.0f,  0.90f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Width",      0.0f,  1.0f,  0.75f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Master",     0.0f,  1.5f,  0.85f,  "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},

        {"Exciter",    0.0f,  3.0f,  0.0f,   "",  false, false, WidgetHint::StepSelector, kExciterLabels, 4, fmtExciter},
        {"Board",      0.0f,  2.0f,  0.0f,   "",  false, false, WidgetHint::StepSelector, kBoardLabels,   3, fmtBoard},
        {"Scale",      0.25f, 4.0f,  1.0f,   "x", false, false, WidgetHint::Knob,         nullptr,        0, fmtScale},
        {"Warp",      -1.0f,  1.0f,  0.0f,   "",  false, false, WidgetHint::DentedKnob,   nullptr,        0, nullptr},
        {"Harp Mode",  0.0f,  5.0f,  0.0f,   "",  false, false, WidgetHint::StepSelector, kSympLabels,    6, fmtSympMode},
        {"Drone",      0.0f,  1.0f,  0.0f,   "",  false, false, WidgetHint::Knob,         nullptr,        0, nullptr},
        {"Prepared",   0.0f,  2.0f,  0.0f,   "",  false, false, WidgetHint::StepSelector, kPrepLabels,    3, fmtPrep},
    }};
    return kTable;
}

} // anon

BokontepPiano::BokontepPiano() {
    const auto& tbl = paramTable();
    for (int i = 0; i < kParamCount; ++i) {
        m_params[i] = tbl[i].defaultValue;
    }
    for (auto& b : m_visBands) b.store(0.0f, std::memory_order_relaxed);
    m_engine.prepare(m_sampleRate);
    syncEngineParams();
}

void BokontepPiano::init(double sampleRate, int maxBlockSize) {
    m_sampleRate   = sampleRate > 0.0 ? sampleRate : kDefaultSampleRate;
    m_maxBlockSize = std::max(64, maxBlockSize);
    m_bufL.assign(static_cast<size_t>(m_maxBlockSize), 0.0f);
    m_bufR.assign(static_cast<size_t>(m_maxBlockSize), 0.0f);
    m_engine.prepare(m_sampleRate);
    syncEngineParams();
}

void BokontepPiano::reset() {
    m_engine.reset();
    m_activeVoices.store(0, std::memory_order_relaxed);
    m_sustainAmt.store(0.0f, std::memory_order_relaxed);
    m_outputLevel.store(0.0f, std::memory_order_relaxed);
    for (auto& b : m_visBands) b.store(0.0f, std::memory_order_relaxed);
}

const InstrumentParameterInfo& BokontepPiano::parameterInfo(int index) const {
    const auto& tbl = paramTable();
    const int clamped = std::clamp(index, 0, kParamCount - 1);
    return tbl[clamped];
}

float BokontepPiano::getParameter(int index) const {
    if (index < 0 || index >= kParamCount) return 0.0f;
    return m_params[index];
}

void BokontepPiano::setParameter(int index, float value) {
    if (index < 0 || index >= kParamCount) return;
    const auto& info = paramTable()[index];
    m_params[index] = std::clamp(value, info.minValue, info.maxValue);
    syncEngineParams();
}

void BokontepPiano::syncEngineParams() {
    bokontep::GlobalParams gp{};
    gp.model            = (m_params[kModel] >= 0.5f) ? bokontep::PianoModel::Upright
                                                      : bokontep::PianoModel::Grand;
    gp.hammerHardness   = m_params[kHammer];
    gp.brightness       = m_params[kBrightness];
    gp.decay            = m_params[kDecay];
    gp.strikePosition   = m_params[kStrikePos];
    gp.inharmonicity    = m_params[kStiffness];
    gp.unisonDetune     = m_params[kUnison];
    gp.stretchTuning    = m_params[kStretch];
    gp.sympathetic      = m_params[kSympathetic];
    gp.bodyResonance    = m_params[kSoundboard];
    gp.lidPosition      = m_params[kLidPos];
    gp.stereoWidth      = m_params[kStereoWidth];
    gp.masterGain       = m_params[kMasterGain];
    gp.exciterMode      = static_cast<bokontep::ExciterMode>(
                              std::clamp(static_cast<int>(std::round(m_params[kExciterMode])), 0, 3));
    gp.boardMaterial    = static_cast<bokontep::BoardMaterial>(
                              std::clamp(static_cast<int>(std::round(m_params[kBoardMaterial])), 0, 2));
    gp.pianoScale       = m_params[kPianoScale];
    gp.inharmonicityWarp = m_params[kInharmWarp];
    gp.sympMode         = static_cast<bokontep::SympatheticMode>(
                              std::clamp(static_cast<int>(std::round(m_params[kSympMode])), 0, 5));
    gp.sympDrone        = m_params[kSympDrone];
    m_engine.setGlobalParams(gp);

    const auto prof = static_cast<bokontep::PrepProfile>(
        std::clamp(static_cast<int>(std::round(m_params[kPrepProfile])), 0, 2));
    std::array<bokontep::KeyPrepSlot, bokontep::kNumPianoKeys> slots{};
    bokontep::populatePrepProfile(prof, slots);
    m_engine.setAllPrepSlots(slots);
}

const char* BokontepPiano::factoryPresetName(int presetIndex) {
    const auto& presets = bokontep::getFactoryPresets();
    if (presetIndex < 0 || presetIndex >= static_cast<int>(presets.size())) return "";
    return presets[static_cast<size_t>(presetIndex)].name;
}

void BokontepPiano::applyFactoryPreset(int presetIndex) {
    const auto& presets = bokontep::getFactoryPresets();
    if (presetIndex < 0 || presetIndex >= static_cast<int>(presets.size())) return;
    const auto& fp = presets[static_cast<size_t>(presetIndex)];
    const auto& g = fp.params;
    m_params[kModel]         = (g.model == bokontep::PianoModel::Upright) ? 1.0f : 0.0f;
    m_params[kHammer]        = g.hammerHardness;
    m_params[kBrightness]    = g.brightness;
    m_params[kDecay]         = g.decay;
    m_params[kStrikePos]     = g.strikePosition;
    m_params[kStiffness]     = g.inharmonicity;
    m_params[kUnison]        = g.unisonDetune;
    m_params[kStretch]       = g.stretchTuning;
    m_params[kSympathetic]   = g.sympathetic;
    m_params[kSoundboard]    = g.bodyResonance;
    m_params[kLidPos]        = g.lidPosition;
    m_params[kStereoWidth]   = g.stereoWidth;
    m_params[kMasterGain]    = g.masterGain;
    m_params[kExciterMode]   = static_cast<float>(static_cast<int>(g.exciterMode));
    m_params[kBoardMaterial] = static_cast<float>(static_cast<int>(g.boardMaterial));
    m_params[kPianoScale]    = g.pianoScale;
    m_params[kInharmWarp]    = g.inharmonicityWarp;
    m_params[kSympMode]      = static_cast<float>(static_cast<int>(g.sympMode));
    m_params[kSympDrone]     = g.sympDrone;
    m_params[kPrepProfile]   = static_cast<float>(static_cast<int>(fp.prepProfile));
    setCurrentPresetName(fp.name);
    syncEngineParams();
}

void BokontepPiano::process(float* buffer, int numFrames, int numChannels,
                            const midi::MidiBuffer& midi) {
    if (m_bypassed || numFrames <= 0 || numChannels <= 0) return;
    if (static_cast<int>(m_bufL.size()) < numFrames) {
        // Fallback if caller passes a block larger than init()'s maxBlockSize.
        m_bufL.resize(static_cast<size_t>(numFrames), 0.0f);
        m_bufR.resize(static_cast<size_t>(numFrames), 0.0f);
    }

    // Sub-block MIDI rendering for sample-accurate note/pedal timing.
    int curFrame = 0;
    const int nMsgs = midi.count();
    for (int m = 0; m < nMsgs; ++m) {
        const auto& msg = midi[m];
        const int evFrame = std::clamp(msg.frameOffset, curFrame, numFrames);
        const int segLen = evFrame - curFrame;
        if (segLen > 0) {
            m_engine.processBlock(m_bufL.data() + curFrame, m_bufR.data() + curFrame, segLen);
            curFrame = evFrame;
        }
        switch (msg.type) {
            case midi::MidiMessage::Type::NoteOn: {
                const float vel = velocityToGain(msg.velocity);
                if (vel > 0.0f) m_engine.noteOn(msg.note, vel);
                else            m_engine.noteOff(msg.note);
                break;
            }
            case midi::MidiMessage::Type::NoteOff:
                m_engine.noteOff(msg.note);
                break;
            case midi::MidiMessage::Type::ControlChange: {
                // Convert 32-bit CC back to 0..127 for Bokontep pedal state.
                const int cc7 = std::clamp(static_cast<int>(msg.value >> 25), 0, 127);
                m_engine.handleControlChange(msg.ccNumber, cc7);
                break;
            }
            default:
                break;
        }
    }

    if (curFrame < numFrames) {
        m_engine.processBlock(m_bufL.data() + curFrame, m_bufR.data() + curFrame,
                              numFrames - curFrame);
    }

    // Add rendered stereo signal into YAWN's interleaved output buffer.
    float peak = 0.0f;
    for (int i = 0; i < numFrames; ++i) {
        const float l = m_bufL[i];
        const float r = m_bufR[i];
        peak = std::max(peak, std::max(std::abs(l), std::abs(r)));
        buffer[i * numChannels] += l;
        if (numChannels > 1) {
            buffer[i * numChannels + 1] += r;
        }
    }

    // Update lock-free UI telemetry.
    m_activeVoices.store(m_engine.getActiveVoiceCount(), std::memory_order_relaxed);
    m_sustainAmt.store(m_engine.getPedalState().getSustain(), std::memory_order_relaxed);
    m_outputLevel.store(peak, std::memory_order_relaxed);

    std::array<float, bokontep::SympatheticHarp::kVisBands> bands{};
    m_engine.fillSympatheticVisualBands(bands);
    for (size_t i = 0; i < 24 && i < bands.size(); ++i) {
        m_visBands[i].store(bands[i], std::memory_order_relaxed);
    }
}

} // namespace instruments
} // namespace yawn
