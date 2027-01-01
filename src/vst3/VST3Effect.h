#pragma once

// VST3Effect — Wraps a VST3 audio effect plugin as a YAWN AudioEffect.
// Handles buffer format conversion (interleaved ↔ non-interleaved)
// and parameter mapping.

#ifdef YAWN_HAS_VST3

#include "effects/AudioEffect.h"
#include "vst3/VST3Host.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace yawn {
namespace vst3 {

class VST3Effect : public effects::AudioEffect {
public:
    VST3Effect(const std::string& modulePath, const std::string& classIDString);
    ~VST3Effect() override = default;

    void init(double sampleRate, int maxBlockSize) override;
    void reset() override;

    void process(float* buffer, int numFrames, int numChannels) override;

    const char* name() const override { return m_displayName.c_str(); }
    const char* id()   const override { return m_pluginID.c_str(); }

    int parameterCount() const override;
    const effects::ParameterInfo& parameterInfo(int index) const override;
    float getParameter(int index) const override;
    void  setParameter(int index, float value) override;

    // Plugin-reported latency. VST3's IAudioProcessor::getLatencySamples()
    // is documented as safe-to-call from any thread; most plugins
    // recompute this on parameter changes (e.g. lookahead-comp
    // toggling) and a host re-poll-per-frame is fine. Returns 0 if
    // the plugin or processor is missing — same fail-safe as the
    // process() path.
    int latencySamples() const override {
        if (m_instance) {
            if (auto* p = m_instance->processor()) {
                return static_cast<int>(p->getLatencySamples());
            }
        }
        return 0;
    }

    // Access to the underlying VST3 instance
    VST3PluginInstance* instance() const { return m_instance.get(); }

#ifdef YAWN_HAS_ARA
    bool isARABound() const { return m_instance && m_instance->isARABound(); }
    bool syncARAClips(const std::vector<ARAClipDescriptor>& clips, double bpm = 120.0);
#endif

    const std::string& modulePath() const { return m_modulePath; }
    const std::string& classIDString() const { return m_classIDString; }

private:
    void buildParameterInfoCache();

    std::string m_modulePath;
    std::string m_classIDString;
    std::string m_displayName;
    std::string m_pluginID;    // "vst3:<classID>"

    std::unique_ptr<VST3PluginInstance> m_instance;
    // Set when the plugin's process() reports failure on the audio
    // thread — the device hard-bypasses from then on (see process()).
    std::atomic<bool> m_pluginFailed{false};

    // Parameter cache
    std::vector<effects::ParameterInfo> m_paramInfos;
    std::vector<std::string> m_paramNames;
    std::vector<std::string> m_paramUnits;
    std::vector<Steinberg::Vst::ParamID> m_paramIDs;

    // Pre-allocated processing buffers (non-interleaved)
    std::vector<float> m_inLeft, m_inRight;
    std::vector<float> m_outLeft, m_outRight;

    // Pre-sized AudioBusBuffers arrays — resized in init() to match plugin layout.
    std::vector<Steinberg::Vst::AudioBusBuffers> m_outputBuses;
    std::vector<Steinberg::Vst::AudioBusBuffers> m_inputBuses;

    // Persistent parameter-change queues handed to the plugin each
    // block. Rebuilt in place (clearQueue keeps the allocations), so
    // the per-block drain neither constructs nor allocates on the
    // audio thread after warmup.
    Steinberg::Vst::ParameterChanges m_inParamChanges{64};
    Steinberg::Vst::ParameterChanges m_outParamChanges{16};

    static const effects::ParameterInfo s_emptyParam;
};

} // namespace vst3
} // namespace yawn

#endif // YAWN_HAS_VST3
