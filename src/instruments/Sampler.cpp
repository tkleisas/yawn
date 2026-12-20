#include "instruments/Sampler.h"

namespace yawn {
namespace instruments {

void Sampler::init(double sampleRate, int maxBlockSize) {
    m_sampleRate = sampleRate;
    m_maxBlockSize = maxBlockSize;
    for (auto& v : m_voices) v.env.setSampleRate(sampleRate);
    applyDefaults();
}

void Sampler::reset() {
    for (auto& v : m_voices) {
        v.active = false; v.env.reset();
        v.filterLow = v.filterBand = 0.0f;
    }
    m_lfo.reset();
    m_modWheel = 0.0f;
    m_voiceCounter = 0;
}

void Sampler::publishSample(std::shared_ptr<const SampleData> sd) {
    // Publish first, then retire the previous owner — the audio thread
    // always sees a valid buffer (old or new), and the retired one
    // outlives any in-flight block.
    m_rtSample.store(sd.get(), std::memory_order_release);
    auto old = std::move(m_uiSample);
    m_uiSample = std::move(sd);
    if (old) retireObject(std::move(old));
}

void Sampler::loadSample(const float* data, int numFrames, int numChannels,
                int rootNote) {
    auto sd = std::make_shared<SampleData>();
    sd->samples.assign(data, data + numFrames * numChannels);
    sd->frames = numFrames;
    sd->channels = numChannels;
    publishSample(std::move(sd));
    m_rootNote = rootNote;
    m_loopStart = 0.0f;
    m_loopEnd = 1.0f;
}

void Sampler::clearSample() {
    publishSample(nullptr);
}

void Sampler::process(float* buffer, int numFrames, int numChannels,
             const midi::MidiBuffer& midi) {
    // Load the published buffer once per block; voices read through
    // this local for the whole block, so a UI-side swap can't change
    // (or free) the data mid-render.
    const SampleData* sd = m_rtSample.load(std::memory_order_acquire);
    if (!sd || sd->frames == 0) return;
    const int sampleFrames = sd->frames;
    const int sampleChannels = sd->channels;
    const float* sampleData = sd->samples.data();

    for (int i = 0; i < midi.count(); ++i) {
        const auto& msg = midi[i];
        if (msg.isNoteOn()) noteOn(msg.note, msg.velocity, msg.channel, sampleFrames);
        else if (msg.isNoteOff()) noteOff(msg.note, msg.channel);
        else if (msg.isCC()) {
            if (msg.ccNumber == 1) {
                m_modWheel = static_cast<float>(msg.value >> 25) / 127.0f;
            } else if (msg.ccNumber == 123) {
                for (auto& v : m_voices)
                    if (v.active) { v.env.gate(false); }
            }
        }
    }

    // Compute loop boundaries in frames
    int loopStartFrame = static_cast<int>(m_loopStart * sampleFrames);
    int loopEndFrame   = static_cast<int>(m_loopEnd * sampleFrames);
    if (loopEndFrame <= loopStartFrame) loopEndFrame = sampleFrames;
    const bool pingPong = (m_loopMode == 2);
    const bool looping  = (m_loopMode >= 1) || (m_loopStart > 0.001f || m_loopEnd < 0.999f);
    const double tuneMult = std::pow(2.0, (m_transpose + m_fineTune * 0.01) / 12.0);

    // Advance shared LFO once per block (per-sample rate scaled by numFrames)
    const float lfoVal = m_lfo.process(m_sampleRate / std::max(1, numFrames), m_lfoRate, m_lfoShape);

    for (int v = 0; v < kMaxVoices; ++v) {
        auto& voice = m_voices[v];
        if (!voice.active) continue;

        ModInputs modIn{};
        modIn.lfo      = lfoVal;
        modIn.velocity = voice.velocity;
        modIn.keytrack = std::clamp((static_cast<float>(voice.note) - 60.0f) / 48.0f, -1.0f, 1.0f);
        modIn.modWheel = m_modWheel;
        modIn.env      = voice.env.level();
        const ModOutputs mod = evalModMatrix(m_modSlots, modIn);

        const float effCutoffNorm = std::clamp(m_filterCutoff + mod.cutoff, 0.0f, 1.0f);
        const float effReso       = std::clamp(m_filterResonance + mod.resonance, 0.0f, 1.0f);
        const double pitchModMult = std::pow(2.0, static_cast<double>(mod.pitchSemi) / 12.0);
        const double stepSpeed    = voice.playSpeed * tuneMult * pitchModMult;
        const float ampMod        = std::clamp(1.0f + mod.amp, 0.0f, 2.0f);
        const float pan           = std::clamp(mod.pan, -1.0f, 1.0f);
        const float panL          = std::sqrt(0.5f * (1.0f - pan));
        const float panR          = std::sqrt(0.5f * (1.0f + pan));

        const float cutoffHz = cutoffNormToHz(effCutoffNorm);
        const float f = std::min(2.0f * cutoffHz / (float)m_sampleRate, 0.99f);
        const float q = 1.0f - effReso * 0.98f;

        for (int i = 0; i < numFrames; ++i) {
            int pos0 = (int)voice.playPos;
            const int dir = pingPong ? voice.playDir : (m_reverse ? -1 : 1);

            // Handle loop/end boundaries
            if (looping) {
                if (dir > 0 && pos0 >= loopEndFrame) {
                    if (pingPong) {
                        voice.playDir = -1;
                        voice.playPos = loopEndFrame - 1;
                        pos0 = loopEndFrame - 1;
                    } else {
                        voice.playPos = loopStartFrame;
                        pos0 = loopStartFrame;
                    }
                } else if (dir < 0 && pos0 < loopStartFrame) {
                    if (pingPong) {
                        voice.playDir = 1;
                        voice.playPos = loopStartFrame;
                        pos0 = loopStartFrame;
                    } else {
                        voice.playPos = loopEndFrame - 1;
                        pos0 = loopEndFrame - 1;
                    }
                }
            } else {
                if (dir > 0 && pos0 >= sampleFrames) {
                    voice.active = false; break;
                } else if (dir < 0 && pos0 < 0) {
                    voice.active = false; break;
                }
            }

            pos0 = std::clamp(pos0, 0, sampleFrames - 1);
            int pos1 = std::clamp(pos0 + dir, 0, sampleFrames - 1);
            float frac = (float)(voice.playPos - pos0);
            if (frac < 0) frac = -frac;

            // Linear interpolation
            float sL = sampleData[pos0 * sampleChannels] * (1.0f - frac)
                     + sampleData[pos1 * sampleChannels] * frac;
            float sR = sL;
            if (sampleChannels > 1) {
                sR = sampleData[pos0 * sampleChannels + 1] * (1.0f - frac)
                   + sampleData[pos1 * sampleChannels + 1] * frac;
            }

            // Apply sample gain
            sL *= m_sampleGain;
            sR *= m_sampleGain;

            // Multimode SVF filter (LP / HP / BP)
            float highL = sL - voice.filterLow - q * voice.filterBand;
            voice.filterBand += f * highL;
            voice.filterLow  += f * voice.filterBand;
            float filteredL = voice.filterLow;
            if (m_filterType == 1)      filteredL = highL;
            else if (m_filterType == 2) filteredL = voice.filterBand;
            if (sampleChannels > 1) {
                float filterRatio = (std::abs(sL) > 0.0001f) ? filteredL / sL : 1.0f;
                sR *= filterRatio;
            } else {
                sR = filteredL;
            }
            sL = filteredL;

            float env = voice.env.process();
            float gain = env * voice.velocity * m_volume * ampMod;

            buffer[i * numChannels + 0] += sL * gain * panL * 1.41421356f;
            if (numChannels > 1)
                buffer[i * numChannels + 1] += sR * gain * panR * 1.41421356f;

            voice.playPos += (dir > 0) ? stepSpeed : -stepSpeed;
        }

        if (voice.env.isIdle())
            voice.active = false;
    }
}

void Sampler::noteOn(uint8_t note, uint16_t vel16, uint8_t ch, int sampleFrames) {
    int slot = findFreeVoice();
    auto& v = m_voices[slot];
    v.active = true;
    v.note = note; v.channel = ch;
    v.velocity = velocityToGain(vel16);
    // Start from loop end if reversed, loop start otherwise
    if (m_reverse)
        v.playPos = static_cast<double>(m_loopEnd * sampleFrames) - 1.0;
    else
        v.playPos = static_cast<double>(m_loopStart * sampleFrames);
    v.playSpeed = std::pow(2.0, ((int)note - m_rootNote) / 12.0);
    v.playDir = m_reverse ? -1 : 1;
    v.startOrder = m_voiceCounter++;
    v.filterLow = v.filterBand = 0.0f;
    v.env.setADSR(m_attack, m_decay, m_sustain, m_release);
    v.env.gate(true);
}

void Sampler::noteOff(uint8_t note, uint8_t ch) {
    for (auto& v : m_voices)
        if (v.active && v.note == note && v.channel == ch)
            v.env.gate(false);
}

int Sampler::findFreeVoice() {
    for (int i = 0; i < kMaxVoices; ++i)
        if (!m_voices[i].active) return i;
    int oldest = 0;
    for (int i = 1; i < kMaxVoices; ++i)
        if (m_voices[i].startOrder < m_voices[oldest].startOrder)
            oldest = i;
    return oldest;
}

void Sampler::applyDefaults() {
    for (int i = 0; i < kNumParams; ++i)
        setParameter(i, parameterInfo(i).defaultValue);
}

} // namespace instruments
} // namespace yawn
