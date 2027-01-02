#include "instruments/DrumSlop.h"
#include "util/FileIO.h"
#include "util/Logger.h"

#include <filesystem>
#include <system_error>

namespace yawn {
namespace instruments {

namespace fs = std::filesystem;
using nlohmann::json;

void DrumSlop::init(double sampleRate, int maxBlockSize) {
    m_sampleRate   = sampleRate;
    m_maxBlockSize = maxBlockSize;
    for (auto& p : m_pads) {
        p.env.setSampleRate(sampleRate);
        p.effects.init(sampleRate, maxBlockSize);
    }
    m_padBuffer.resize(maxBlockSize * 2, 0.0f);
    applyDefaults();
}

void DrumSlop::reset() {
    for (auto& p : m_pads) {
        p.playing = false;
        p.choking = false;
        p.chokeGain = 1.0f;
        p.env.reset();
        p.filterLowL = p.filterBandL = 0.0f;
        p.filterLowR = p.filterBandR = 0.0f;
        p.effects.reset();
    }
}

void DrumSlop::process(float* buffer, int numFrames, int numChannels,
                        const midi::MidiBuffer& midi) {
    auto loop = std::atomic_load_explicit(&m_loop, std::memory_order_acquire);
    if (!loop || loop->frames <= 0) return;

    const int    loopFrames   = loop->frames;
    const int    loopChannels = loop->channels;
    const float* loopData     = loop->samples.data();

    for (int i = 0; i < midi.count(); ++i) {
        const auto& msg = midi[i];
        if (msg.isNoteOn()) {
            int padIdx = (msg.note & 0x7F) - m_baseNote;
            if (padIdx >= 0 && padIdx < kNumPads && padIdx < m_sliceCount) {
                m_selectedPad = padIdx;
                if (m_chokeAll) {
                    for (int other = 0; other < m_sliceCount; ++other) {
                        if (other != padIdx && m_pads[other].playing)
                            m_pads[other].choking = true;
                    }
                }
                triggerPad(padIdx, msg.velocity);
            }
        } else if (msg.isNoteOff()) {
            int padIdx = (msg.note & 0x7F) - m_baseNote;
            if (padIdx >= 0 && padIdx < kNumPads && padIdx < m_sliceCount)
                releasePad(padIdx);
        }
    }

    const float chokeStep = 1.0f / std::max(1.0f, static_cast<float>(0.0025 * m_sampleRate));
    const double edgeFadeFrames = std::max(1.0, 0.0015 * m_sampleRate);

    for (int pi = 0; pi < m_sliceCount; ++pi) {
        auto& pad = m_pads[pi];
        if (!pad.playing && pad.env.isIdle()) continue;

        int64_t sliceLen = pad.sliceEnd - pad.sliceStart;
        if (sliceLen <= 0) continue;

        std::fill(m_padBuffer.begin(),
                  m_padBuffer.begin() + numFrames * numChannels, 0.0f);

        float angle = (pad.pan + 1.0f) * 0.25f * (float)M_PI;
        float gL = std::cos(angle);
        float gR = std::sin(angle);

        const bool useFilter = (pad.filterCutoff < 19900.0f) || (pad.filterReso > 0.001f);
        const float f = std::min(2.0f * std::sin(static_cast<float>(M_PI) *
            std::min(pad.filterCutoff, static_cast<float>(m_sampleRate * 0.44)) /
            static_cast<float>(m_sampleRate)), 1.95f);
        const float q = std::max(0.05f, 1.0f - pad.filterReso * 0.92f);

        for (int i = 0; i < numFrames; ++i) {
            float env = pad.env.process();
            if (pad.env.isIdle()) { pad.playing = false; pad.choking = false; break; }

            float cGain = 1.0f;
            if (pad.choking) {
                pad.chokeGain -= chokeStep;
                if (pad.chokeGain <= 0.0f) {
                    pad.playing = false;
                    pad.choking = false;
                    pad.env.reset();
                    break;
                }
                cGain = pad.chokeGain;
            }

            int64_t pos0 = static_cast<int64_t>(std::floor(pad.playPos));

            if (!pad.reverse && pos0 >= pad.sliceEnd) {
                pad.playing = false;
                pad.env.gate(false);
                continue;
            }
            if (pad.reverse && pos0 < pad.sliceStart) {
                pad.playing = false;
                pad.env.gate(false);
                continue;
            }

            // 1.5 ms slice-edge anti-click fade at start and end of slice
            float edgeGain = 1.0f;
            const double distFromStart = pad.playPos - static_cast<double>(pad.sliceStart);
            const double distFromEnd   = static_cast<double>(pad.sliceEnd) - pad.playPos;
            const double minEdge = std::min(distFromStart, distFromEnd);
            if (minEdge < edgeFadeFrames)
                edgeGain = static_cast<float>(std::clamp(minEdge / edgeFadeFrames, 0.0, 1.0));

            pos0 = std::clamp(pos0, (int64_t)0, (int64_t)(loopFrames - 1));
            int64_t pos1 = std::clamp(pos0 + (pad.reverse ? -1 : 1),
                                      (int64_t)0, (int64_t)(loopFrames - 1));
            float frac = (float)(pad.playPos - (double)pos0);
            if (frac < 0) frac = -frac;

            float sL = loopData[pos0 * loopChannels] * (1.0f - frac)
                     + loopData[pos1 * loopChannels] * frac;
            float sR = sL;
            if (loopChannels > 1) {
                sR = loopData[pos0 * loopChannels + 1] * (1.0f - frac)
                   + loopData[pos1 * loopChannels + 1] * frac;
            }

            if (useFilter) {
                float highL = sL - pad.filterLowL - q * pad.filterBandL;
                pad.filterBandL += f * highL;
                pad.filterLowL  += f * pad.filterBandL;
                sL = pad.filterLowL;

                float highR = sR - pad.filterLowR - q * pad.filterBandR;
                pad.filterBandR += f * highR;
                pad.filterLowR  += f * pad.filterBandR;
                sR = pad.filterLowR;
            }

            float gain = env * cGain * edgeGain * pad.velocity * pad.volume * m_volume;
            m_padBuffer[i * numChannels + 0] = sL * gain * gL;
            if (numChannels > 1)
                m_padBuffer[i * numChannels + 1] = sR * gain * gR;

            pad.playPos += pad.reverse ? -pad.playSpeed : pad.playSpeed;
        }

        if (!pad.effects.empty())
            pad.effects.process(m_padBuffer.data(), numFrames, numChannels);

        for (int s = 0; s < numFrames * numChannels; ++s)
            buffer[s] += m_padBuffer[s];
    }
}

void DrumSlop::loadLoop(const float* data, int numFrames, int numChannels) {
    if (!data || numFrames <= 0) return;
    auto sd = std::make_shared<SampleData>();
    sd->samples.assign(data, data + static_cast<size_t>(numFrames) * numChannels);
    sd->frames   = numFrames;
    sd->channels = numChannels;
    auto old = std::atomic_exchange_explicit(
        &m_loop, std::shared_ptr<const SampleData>(std::move(sd)),
        std::memory_order_acq_rel);
    if (old) retireObject(std::move(old));
    sliceLoop();
}

void DrumSlop::clearLoop() {
    auto old = std::atomic_exchange_explicit(
        &m_loop, std::shared_ptr<const SampleData>{},
        std::memory_order_acq_rel);
    if (old) retireObject(std::move(old));
}

int64_t DrumSlop::sliceBoundary(int idx) const {
    if (idx < 0 || idx > m_sliceCount) return 0;
    if (idx < m_sliceCount) return m_pads[idx].sliceStart;
    return loopFrames();
}

void DrumSlop::sliceLoop() {
    if (loopFrames() == 0) return;
    if (m_sliceMode == Auto) sliceAuto();
    else sliceEven();
}

void DrumSlop::setSliceBoundary(int sliceIdx, int64_t frame) {
    if (sliceIdx < 0 || sliceIdx >= m_sliceCount) return;
    frame = std::clamp(frame, (int64_t)0, (int64_t)loopFrames());
    m_pads[sliceIdx].sliceStart = frame;
    if (sliceIdx > 0)
        m_pads[sliceIdx - 1].sliceEnd = frame;
}

void DrumSlop::triggerPad(int idx, uint16_t vel16) {
    auto& pad = m_pads[idx];
    int64_t sliceLen = pad.sliceEnd - pad.sliceStart;
    if (sliceLen <= 0) return;

    pad.playing   = true;
    pad.choking   = false;
    pad.chokeGain = 1.0f;
    pad.velocity  = velocityToGain(vel16);
    pad.playSpeed = std::pow(2.0, pad.pitch / 12.0);

    int64_t offset = (int64_t)(pad.startOffset * sliceLen);

    if (pad.reverse)
        pad.playPos = (double)(pad.sliceEnd - 1 + offset);
    else
        pad.playPos = (double)(pad.sliceStart + offset);

    pad.filterLowL = pad.filterBandL = 0.0f;
    pad.filterLowR = pad.filterBandR = 0.0f;
    pad.env.setADSR(pad.attack, pad.decay, pad.sustain, pad.release);
    pad.env.gate(true);
}

void DrumSlop::releasePad(int idx) {
    m_pads[idx].env.gate(false);
}

void DrumSlop::sliceEven() {
    const int lf = loopFrames();
    if (lf <= 0) return;
    int64_t sliceLen = lf / m_sliceCount;
    for (int i = 0; i < m_sliceCount; ++i) {
        m_pads[i].sliceStart = i * sliceLen;
        m_pads[i].sliceEnd   = (i == m_sliceCount - 1)
                               ? lf
                               : (i + 1) * sliceLen;
    }
}

void DrumSlop::sliceAuto() {
    auto loop = m_loop;
    if (!loop || loop->frames <= 0) return;
    const int lf = loop->frames;
    const int lc = loop->channels;
    audio::AudioBuffer abuf(lc, lf);
    for (int ch = 0; ch < lc; ++ch) {
        float* dst = abuf.channelData(ch);
        for (int f = 0; f < lf; ++f)
            dst[f] = loop->samples[static_cast<size_t>(f) * lc + ch];
    }

    audio::TransientDetector::Config cfg;
    cfg.sampleRate = m_sampleRate;
    cfg.sensitivity = 0.5f;
    auto transients = audio::TransientDetector::detect(abuf, cfg);

    if ((int)transients.size() < m_sliceCount - 1) {
        sliceEven();
        return;
    }

    m_pads[0].sliceStart = 0;
    for (int i = 1; i < m_sliceCount; ++i) {
        int64_t boundary = (i - 1 < (int)transients.size())
                           ? transients[i - 1] : lf;
        m_pads[i].sliceStart     = boundary;
        m_pads[i - 1].sliceEnd   = boundary;
    }
    m_pads[m_sliceCount - 1].sliceEnd = lf;
}

void DrumSlop::applyDefaults() {
    for (int i = 0; i < kNumParams; ++i)
        setParameter(i, parameterInfo(i).defaultValue);
}

json DrumSlop::saveExtraState(const fs::path& assetDir) const {
    std::error_code ec;
    fs::create_directories(assetDir, ec);

    json out;
    out["sliceCount"]  = m_sliceCount;
    out["sliceMode"]   = static_cast<int>(m_sliceMode);
    out["originalBPM"] = m_originalBPM;
    out["baseNote"]    = m_baseNote;
    out["swing"]       = m_swing;
    out["volume"]      = m_volume;
    out["chokeMode"]   = m_chokeAll;

    if (m_loop && m_loop->frames > 0) {
        const fs::path loopPath = assetDir / "loop.wav";
        if (util::saveAudioFile(loopPath.string(),
                                m_loop->samples.data(),
                                m_loop->frames, m_loop->channels,
                                static_cast<int>(m_sampleRate))) {
            out["loopFile"] = "loop.wav";
        } else {
            LOG_WARN("Preset", "DrumSlop: failed to write '%s'", loopPath.string().c_str());
        }
    }

    json pads = json::array();
    for (int i = 0; i < m_sliceCount; ++i) {
        const auto& p = m_pads[i];
        json pj;
        pj["index"]      = i;
        pj["sliceStart"] = p.sliceStart;
        pj["sliceEnd"]   = p.sliceEnd;
        if (std::abs(p.volume - 1.0f) > 1e-4f)       pj["volume"] = p.volume;
        if (std::abs(p.pan) > 1e-4f)                 pj["pan"]    = p.pan;
        if (std::abs(p.pitch) > 1e-4f)               pj["pitch"]  = p.pitch;
        if (p.reverse)                               pj["reverse"] = true;
        if (p.filterCutoff < 19999.0f)               pj["filterCutoff"] = p.filterCutoff;
        if (p.filterReso > 0.001f)                   pj["filterReso"]   = p.filterReso;
        if (std::abs(p.attack - 0.001f) > 1e-5f)     pj["attack"]  = p.attack;
        if (std::abs(p.decay - 0.05f) > 1e-4f)       pj["decay"]   = p.decay;
        if (std::abs(p.sustain - 1.0f) > 1e-4f)      pj["sustain"] = p.sustain;
        if (std::abs(p.release - 0.05f) > 1e-4f)     pj["release"] = p.release;
        pads.push_back(pj);
    }
    out["pads"] = std::move(pads);
    return out;
}

void DrumSlop::loadExtraState(const json& state, const fs::path& assetDir) {
    reset();
    clearLoop();

    m_sliceCount  = std::clamp(state.value("sliceCount", 8), 2, kNumPads);
    m_sliceMode   = static_cast<SliceMode>(std::clamp(state.value("sliceMode", 0), 0, 2));
    m_originalBPM = std::clamp(state.value("originalBPM", 120.0f), 30.0f, 300.0f);
    m_baseNote    = std::clamp(state.value("baseNote", 36), 0, 112);
    m_swing       = std::clamp(state.value("swing", 0.0f), 0.0f, 1.0f);
    m_volume      = std::clamp(state.value("volume", 0.8f), 0.0f, 1.0f);
    m_chokeAll    = state.value("chokeMode", false);

    // Reset per-pad params to defaults before loading
    for (int i = 0; i < kNumPads; ++i) {
        m_pads[i].volume       = 1.0f;
        m_pads[i].pan          = 0.0f;
        m_pads[i].pitch        = 0.0f;
        m_pads[i].reverse      = false;
        m_pads[i].filterCutoff = 20000.0f;
        m_pads[i].filterReso   = 0.0f;
        m_pads[i].attack       = 0.001f;
        m_pads[i].decay        = 0.05f;
        m_pads[i].sustain      = 1.0f;
        m_pads[i].release      = 0.05f;
        m_pads[i].sliceStart   = 0;
        m_pads[i].sliceEnd     = 0;
    }

    const std::string loopFile = state.value("loopFile", "");
    if (!loopFile.empty()) {
        const fs::path loopPath = assetDir / loopFile;
        auto buf = util::loadAudioFile(loopPath.string());
        if (buf && buf->numFrames() > 0) {
            const int nf = buf->numFrames();
            const int nc = buf->numChannels();
            std::vector<float> il(static_cast<size_t>(nf) * nc);
            for (int ch = 0; ch < nc; ++ch) {
                const float* src = buf->channelData(ch);
                for (int f = 0; f < nf; ++f)
                    il[static_cast<size_t>(f) * nc + ch] = src[f];
            }
            loadLoop(il.data(), nf, nc);
        } else {
            LOG_WARN("Preset", "DrumSlop: loop file missing: %s", loopPath.string().c_str());
        }
    }

    if (state.contains("pads") && state["pads"].is_array()) {
        const int lf = loopFrames();
        for (const auto& pj : state["pads"]) {
            int i = pj.value("index", -1);
            if (i < 0 || i >= kNumPads) continue;
            if (pj.contains("sliceStart"))
                m_pads[i].sliceStart = std::clamp<int64_t>(pj["sliceStart"].get<int64_t>(), 0, lf);
            if (pj.contains("sliceEnd"))
                m_pads[i].sliceEnd = std::clamp<int64_t>(pj["sliceEnd"].get<int64_t>(), 0, lf);
            if (pj.contains("volume"))       setPadVolume(i, pj["volume"].get<float>());
            if (pj.contains("pan"))          setPadPan(i, pj["pan"].get<float>());
            if (pj.contains("pitch"))        setPadPitch(i, pj["pitch"].get<float>());
            if (pj.contains("reverse"))      setPadReverse(i, pj["reverse"].get<bool>());
            if (pj.contains("filterCutoff")) setPadFilterCutoff(i, pj["filterCutoff"].get<float>());
            if (pj.contains("filterReso"))   setPadFilterReso(i, pj["filterReso"].get<float>());
            if (pj.contains("attack"))       setPadAttack(i, pj["attack"].get<float>());
            if (pj.contains("decay"))        setPadDecay(i, pj["decay"].get<float>());
            if (pj.contains("sustain"))      setPadSustain(i, pj["sustain"].get<float>());
            if (pj.contains("release"))      setPadRelease(i, pj["release"].get<float>());
        }
    }
}

} // namespace instruments
} // namespace yawn
