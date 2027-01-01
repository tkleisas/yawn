#pragma once

// ARAHost — ARA2 (Audio Random Access 2) host binding for VST3 plugins in YAWN.
// Allows ARA2-capable VST3 plugins (such as BokontepVSingerVST, Melodyne, etc.)
// to read YAWN audio clips directly without a manual Transfer/Capture step,
// render edited audio locked to YAWN's timeline, and archive edits cleanly.

#if defined(YAWN_HAS_VST3) && defined(YAWN_HAS_ARA)

#include "audio/AudioBuffer.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "public.sdk/source/vst/hosting/module.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace yawn {
namespace vst3 {

// Optional host transport callbacks invoked by ARA2 plugins via ARAPlaybackControllerInterface
struct ARAPlaybackCallbacks {
    std::function<void()> onStartPlayback;
    std::function<void()> onStopPlayback;
    std::function<void(double timeSec)> onSetPlaybackPosition;
    std::function<void(double startSec, double durationSec)> onSetCycleRange;
    std::function<void(bool enable)> onEnableCycle;
};

// Descriptor for one YAWN audio clip to expose over ARA2.
struct ARAClipDescriptor {
    std::string persistentID;
    std::string name;
    std::shared_ptr<audio::AudioBuffer> buffer;
    double sourceSampleRate = 44100.0;
    double startInPlaybackSec = 0.0;
    double durationInPlaybackSec = 0.0;
    double startInSourceSec = 0.0;
};

class ARAHost {
public:
    ARAHost();
    ~ARAHost();

    ARAHost(const ARAHost&) = delete;
    ARAHost& operator=(const ARAHost&) = delete;

    // Inspects `module` + `component` for ARA2 support; if supported, initializes
    // the ARA factory, creates a document controller, and binds `component` with
    // PlaybackRenderer + EditorRenderer + EditorView roles.
    // MUST be called BEFORE component->setActive(true) and setupProcessing()!
    // Returns nullptr if the plugin does not support ARA2.
    static std::unique_ptr<ARAHost> tryBind(VST3::Hosting::Module::Ptr module,
                                            Steinberg::Vst::IComponent* component,
                                            const std::string& documentName = "YAWN Project");

    bool isBound() const;
    std::string factoryID() const;

    // Syncs a track's audio clips into the ARA2 document (creates AudioSources,
    // enables sample access, creates AudioModifications + PlaybackRegions, and
    // assigns them to the bound PlaybackRenderer).
    bool syncClips(const std::vector<ARAClipDescriptor>& clips, double bpm = 120.0);

    // ARA2 archive state persistence (for project save/load & editor sync)
    bool storeArchive(std::vector<uint8_t>& outData);
    bool restoreArchive(const std::vector<uint8_t>& data);

    // Clears all synced ARA regions/modifications/sources before teardown
    void clearDocument();

    // Access the last synced clips/BPM (used by VST3EditorWindow pipe bridge)
    const std::vector<ARAClipDescriptor>& syncedClips() const;
    double syncedBpm() const;

    // Register callbacks for ARA2 plugin-initiated transport requests
    void setPlaybackCallbacks(ARAPlaybackCallbacks callbacks);

    // Fast planar float32 temp-file helpers for passing clip audio to yawn_vst3_host
    static bool writeRawClipFile(const audio::AudioBuffer& buffer, double sampleRate,
                                 const std::string& filePath);
    static std::shared_ptr<audio::AudioBuffer> readRawClipFile(const std::string& filePath,
                                                               double& outSampleRate);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace vst3
} // namespace yawn

#endif // YAWN_HAS_VST3 && YAWN_HAS_ARA
