#if defined(YAWN_HAS_VST3) && defined(YAWN_HAS_ARA)

#include "vst3/ARAHost.h"
#include "util/Logger.h"

#include "ARA_API/ARAInterface.h"
#include "ARA_API/ARAVST3.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <unordered_map>

// Define the ARA VST3 COM IIDs once in this translation unit
namespace ARA {
DEF_CLASS_IID(IMainFactory)
DEF_CLASS_IID(IPlugInEntryPoint)
DEF_CLASS_IID(IPlugInEntryPoint2)
} // namespace ARA

namespace yawn {
namespace vst3 {

namespace {

struct HostedAudioSource {
    std::string persistentID;
    std::string name;
    std::shared_ptr<audio::AudioBuffer> buffer;
    double sampleRate = 44100.0;
    ARA::ARAAudioSourceRef sourceRef = nullptr;
    ARA::ARAAudioModificationRef modRef = nullptr;
    ARA::ARAPlaybackRegionRef regionRef = nullptr;
};

struct HostedAudioReader {
    std::shared_ptr<audio::AudioBuffer> buffer;
    bool use64Bit = false;
};

struct HostedArchiveBuffer {
    std::vector<uint8_t> bytes;
};

} // namespace

struct ARAHost::Impl {
    VST3::Hosting::Module::Ptr module;
    Steinberg::IPtr<ARA::IMainFactory> mainFactory;
    const ARA::ARAFactory* factory = nullptr;
    const ARA::ARADocumentControllerInstance* dcInstance = nullptr;
    const ARA::ARAPlugInExtensionInstance* extInstance = nullptr;

    ARA::ARADocumentControllerHostInstance hostInstance{};
    ARA::ARAAudioAccessControllerInterface audioAccessIface{};
    ARA::ARAArchivingControllerInterface archivingIface{};
    ARA::ARAPlaybackControllerInterface playbackIface{};
    ARAPlaybackCallbacks playbackCallbacks;
    std::mutex playbackCbMutex;

    ARA::ARAMusicalContextRef musicalContextRef = nullptr;
    ARA::ARARegionSequenceRef regionSequenceRef = nullptr;
    std::vector<std::unique_ptr<HostedAudioSource>> sources;
    std::vector<ARAClipDescriptor> lastClips;
    double lastBpm = 120.0;
    std::mutex audioMutex;

    bool factoryInitialized = false;

    // ── ARAAudioAccessControllerInterface callbacks ──
    static ARA::ARAAudioReaderHostRef ARA_CALL createAudioReaderForSource(
        ARA::ARAAudioAccessControllerHostRef /*controllerHostRef*/,
        ARA::ARAAudioSourceHostRef audioSourceHostRef,
        ARA::ARABool use64BitSamples) {
        auto* src = reinterpret_cast<HostedAudioSource*>(audioSourceHostRef);
        if (!src || !src->buffer) return nullptr;
        auto* reader = new HostedAudioReader{src->buffer, use64BitSamples != ARA::kARAFalse};
        return reinterpret_cast<ARA::ARAAudioReaderHostRef>(reader);
    }

    static ARA::ARABool ARA_CALL readAudioSamples(
        ARA::ARAAudioAccessControllerHostRef /*controllerHostRef*/,
        ARA::ARAAudioReaderHostRef audioReaderHostRef,
        ARA::ARASamplePosition samplePosition,
        ARA::ARASampleCount samplesPerChannel,
        void* const buffers[]) {
        auto* reader = reinterpret_cast<HostedAudioReader*>(audioReaderHostRef);
        if (!reader || !reader->buffer || !buffers || samplesPerChannel <= 0)
            return ARA::kARAFalse;

        const auto& buf = *reader->buffer;
        const int numCh = buf.numChannels();
        const int64_t totalFrames = buf.numFrames();

        for (int ch = 0; ch < numCh; ++ch) {
            if (!buffers[ch]) continue;
            const float* srcCh = buf.channelData(ch);
            if (reader->use64Bit) {
                auto* dst = static_cast<double*>(buffers[ch]);
                for (ARA::ARASampleCount i = 0; i < samplesPerChannel; ++i) {
                    int64_t pos = static_cast<int64_t>(samplePosition) + static_cast<int64_t>(i);
                    dst[i] = (pos >= 0 && pos < totalFrames) ? static_cast<double>(srcCh[pos]) : 0.0;
                }
            } else {
                auto* dst = static_cast<float*>(buffers[ch]);
                for (ARA::ARASampleCount i = 0; i < samplesPerChannel; ++i) {
                    int64_t pos = static_cast<int64_t>(samplePosition) + static_cast<int64_t>(i);
                    dst[i] = (pos >= 0 && pos < totalFrames) ? srcCh[pos] : 0.0f;
                }
            }
        }
        return ARA::kARATrue;
    }

    static void ARA_CALL destroyAudioReader(
        ARA::ARAAudioAccessControllerHostRef /*controllerHostRef*/,
        ARA::ARAAudioReaderHostRef audioReaderHostRef) {
        delete reinterpret_cast<HostedAudioReader*>(audioReaderHostRef);
    }

    // ── ARAArchivingControllerInterface callbacks ──
    static ARA::ARASize ARA_CALL getArchiveSize(
        ARA::ARAArchivingControllerHostRef /*controllerHostRef*/,
        ARA::ARAArchiveReaderHostRef archiveReaderHostRef) {
        auto* ab = reinterpret_cast<HostedArchiveBuffer*>(archiveReaderHostRef);
        return ab ? static_cast<ARA::ARASize>(ab->bytes.size()) : 0;
    }

    static ARA::ARABool ARA_CALL readBytesFromArchive(
        ARA::ARAArchivingControllerHostRef /*controllerHostRef*/,
        ARA::ARAArchiveReaderHostRef archiveReaderHostRef,
        ARA::ARASize position,
        ARA::ARASize length,
        ARA::ARAByte buffer[]) {
        auto* ab = reinterpret_cast<HostedArchiveBuffer*>(archiveReaderHostRef);
        if (!ab || !buffer) return ARA::kARAFalse;
        if (position + length > ab->bytes.size()) return ARA::kARAFalse;
        if (length > 0) std::memcpy(buffer, ab->bytes.data() + position, length);
        return ARA::kARATrue;
    }

    static ARA::ARABool ARA_CALL writeBytesToArchive(
        ARA::ARAArchivingControllerHostRef /*controllerHostRef*/,
        ARA::ARAArchiveWriterHostRef archiveWriterHostRef,
        ARA::ARASize position,
        ARA::ARASize length,
        const ARA::ARAByte buffer[]) {
        auto* ab = reinterpret_cast<HostedArchiveBuffer*>(archiveWriterHostRef);
        if (!ab || !buffer) return ARA::kARAFalse;
        if (position + length > ab->bytes.size())
            ab->bytes.resize(position + length, 0);
        if (length > 0) std::memcpy(ab->bytes.data() + position, buffer, length);
        return ARA::kARATrue;
    }

    static void ARA_CALL notifyDocumentArchivingProgress(
        ARA::ARAArchivingControllerHostRef, float) {}

    static void ARA_CALL notifyDocumentUnarchivingProgress(
        ARA::ARAArchivingControllerHostRef, float) {}

    static ARA::ARAPersistentID ARA_CALL getDocumentArchiveID(
        ARA::ARAArchivingControllerHostRef /*controllerHostRef*/,
        ARA::ARAArchiveReaderHostRef /*archiveReaderHostRef*/) {
        return nullptr;
    }

    // ── ARAPlaybackControllerInterface callbacks ──
    static void ARA_CALL requestStartPlayback(
        ARA::ARAPlaybackControllerHostRef controllerHostRef) {
        auto* self = reinterpret_cast<Impl*>(controllerHostRef);
        if (!self) return;
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(self->playbackCbMutex);
            cb = self->playbackCallbacks.onStartPlayback;
        }
        if (cb) cb();
    }

    static void ARA_CALL requestStopPlayback(
        ARA::ARAPlaybackControllerHostRef controllerHostRef) {
        auto* self = reinterpret_cast<Impl*>(controllerHostRef);
        if (!self) return;
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(self->playbackCbMutex);
            cb = self->playbackCallbacks.onStopPlayback;
        }
        if (cb) cb();
    }

    static void ARA_CALL requestSetPlaybackPosition(
        ARA::ARAPlaybackControllerHostRef controllerHostRef,
        ARA::ARATimePosition timePosition) {
        auto* self = reinterpret_cast<Impl*>(controllerHostRef);
        if (!self) return;
        std::function<void(double)> cb;
        {
            std::lock_guard<std::mutex> lock(self->playbackCbMutex);
            cb = self->playbackCallbacks.onSetPlaybackPosition;
        }
        if (cb) cb(static_cast<double>(timePosition));
    }

    static void ARA_CALL requestSetCycleRange(
        ARA::ARAPlaybackControllerHostRef controllerHostRef,
        ARA::ARATimePosition startTime,
        ARA::ARATimeDuration duration) {
        auto* self = reinterpret_cast<Impl*>(controllerHostRef);
        if (!self) return;
        std::function<void(double, double)> cb;
        {
            std::lock_guard<std::mutex> lock(self->playbackCbMutex);
            cb = self->playbackCallbacks.onSetCycleRange;
        }
        if (cb) cb(static_cast<double>(startTime), static_cast<double>(duration));
    }

    static void ARA_CALL requestEnableCycle(
        ARA::ARAPlaybackControllerHostRef controllerHostRef,
        ARA::ARABool enable) {
        auto* self = reinterpret_cast<Impl*>(controllerHostRef);
        if (!self) return;
        std::function<void(bool)> cb;
        {
            std::lock_guard<std::mutex> lock(self->playbackCbMutex);
            cb = self->playbackCallbacks.onEnableCycle;
        }
        if (cb) cb(enable != ARA::kARAFalse);
    }
};

ARAHost::ARAHost() : m_impl(std::make_unique<Impl>()) {}

ARAHost::~ARAHost() {
    clearDocument();
    if (m_impl && m_impl->dcInstance && m_impl->dcInstance->documentControllerInterface) {
        m_impl->dcInstance->documentControllerInterface->destroyDocumentController(
            m_impl->dcInstance->documentControllerRef);
        m_impl->dcInstance = nullptr;
    }
    if (m_impl && m_impl->factoryInitialized && m_impl->factory && m_impl->factory->uninitializeARA) {
        m_impl->factory->uninitializeARA();
        m_impl->factoryInitialized = false;
    }
}

std::unique_ptr<ARAHost> ARAHost::tryBind(VST3::Hosting::Module::Ptr module,
                                          Steinberg::Vst::IComponent* component,
                                          const std::string& documentName) {
    if (!module || !component) return nullptr;

    // 1. Query IPlugInEntryPoint / IPlugInEntryPoint2 on the VST3 component
    Steinberg::IPtr<ARA::IPlugInEntryPoint> entryPoint;
    Steinberg::IPtr<ARA::IPlugInEntryPoint2> entryPoint2;

    if (component->queryInterface(ARA::IPlugInEntryPoint::iid,
                                  reinterpret_cast<void**>(&entryPoint)) != Steinberg::kResultOk) {
        return nullptr; // Normal non-ARA VST3 plugin
    }
    component->queryInterface(ARA::IPlugInEntryPoint2::iid,
                              reinterpret_cast<void**>(&entryPoint2));

    const ARA::ARAFactory* factory = entryPoint->getFactory();
    if (!factory || factory->highestSupportedApiGeneration < ARA::kARAAPIGeneration_2_0_Final) {
        return nullptr;
    }

    auto host = std::unique_ptr<ARAHost>(new ARAHost());
    auto& impl = *host->m_impl;
    impl.module = std::move(module);
    impl.factory = factory;

    // 2. Initialize ARA2 factory
    ARA::ARAInterfaceConfiguration ifaceCfg{};
    ifaceCfg.structSize = sizeof(ARA::ARAInterfaceConfiguration);
    ifaceCfg.desiredApiGeneration = ARA::kARAAPIGeneration_2_0_Final;
    ifaceCfg.assertFunctionAddress = nullptr;
    if (factory->initializeARAWithConfiguration) {
        factory->initializeARAWithConfiguration(&ifaceCfg);
        impl.factoryInitialized = true;
    }

    // 3. Setup host interface tables
    impl.audioAccessIface.structSize = sizeof(ARA::ARAAudioAccessControllerInterface);
    impl.audioAccessIface.createAudioReaderForSource = &Impl::createAudioReaderForSource;
    impl.audioAccessIface.readAudioSamples = &Impl::readAudioSamples;
    impl.audioAccessIface.destroyAudioReader = &Impl::destroyAudioReader;

    impl.archivingIface.structSize = sizeof(ARA::ARAArchivingControllerInterface);
    impl.archivingIface.getArchiveSize = &Impl::getArchiveSize;
    impl.archivingIface.readBytesFromArchive = &Impl::readBytesFromArchive;
    impl.archivingIface.writeBytesToArchive = &Impl::writeBytesToArchive;
    impl.archivingIface.notifyDocumentArchivingProgress = &Impl::notifyDocumentArchivingProgress;
    impl.archivingIface.notifyDocumentUnarchivingProgress = &Impl::notifyDocumentUnarchivingProgress;
    impl.archivingIface.getDocumentArchiveID = &Impl::getDocumentArchiveID;

    impl.playbackIface.structSize = sizeof(ARA::ARAPlaybackControllerInterface);
    impl.playbackIface.requestStartPlayback = &Impl::requestStartPlayback;
    impl.playbackIface.requestStopPlayback = &Impl::requestStopPlayback;
    impl.playbackIface.requestSetPlaybackPosition = &Impl::requestSetPlaybackPosition;
    impl.playbackIface.requestSetCycleRange = &Impl::requestSetCycleRange;
    impl.playbackIface.requestEnableCycle = &Impl::requestEnableCycle;

    impl.hostInstance.structSize = sizeof(ARA::ARADocumentControllerHostInstance);
    impl.hostInstance.audioAccessControllerHostRef = reinterpret_cast<ARA::ARAAudioAccessControllerHostRef>(&impl);
    impl.hostInstance.audioAccessControllerInterface = &impl.audioAccessIface;
    impl.hostInstance.archivingControllerHostRef = reinterpret_cast<ARA::ARAArchivingControllerHostRef>(&impl);
    impl.hostInstance.archivingControllerInterface = &impl.archivingIface;
    impl.hostInstance.playbackControllerHostRef = reinterpret_cast<ARA::ARAPlaybackControllerHostRef>(&impl);
    impl.hostInstance.playbackControllerInterface = &impl.playbackIface;

    // 4. Create the plugin's ARADocumentController
    ARA::ARADocumentProperties docProps{};
    docProps.structSize = sizeof(ARA::ARADocumentProperties);
    docProps.name = documentName.c_str();

    impl.dcInstance = factory->createDocumentControllerWithDocument(&impl.hostInstance, &docProps);
    if (!impl.dcInstance || !impl.dcInstance->documentControllerInterface) {
        LOG_WARN("ARA", "Failed to create ARA2 document controller for '%s'",
                 factory->plugInName ? factory->plugInName : "unknown");
        return nullptr;
    }

    // 5. Bind the VST3 component to the ARA2 document controller
    const ARA::ARAPlugInInstanceRoleFlags roles =
        ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole;
    if (entryPoint2) {
        impl.extInstance = entryPoint2->bindToDocumentControllerWithRoles(
            impl.dcInstance->documentControllerRef, roles, roles);
    } else {
        impl.extInstance = entryPoint->bindToDocumentController(
            impl.dcInstance->documentControllerRef);
    }

    if (!impl.extInstance) {
        LOG_WARN("ARA", "bindToDocumentController failed for '%s'",
                 factory->plugInName ? factory->plugInName : "unknown");
        return nullptr;
    }

    LOG_INFO("ARA", "Bound ARA2 plugin '%s' (factoryID=%s)",
             factory->plugInName ? factory->plugInName : "unknown",
             factory->factoryID ? factory->factoryID : "");
    return host;
}

bool ARAHost::isBound() const {
    return m_impl && m_impl->dcInstance && m_impl->extInstance;
}

std::string ARAHost::factoryID() const {
    if (!m_impl || !m_impl->factory || !m_impl->factory->factoryID) return {};
    return m_impl->factory->factoryID;
}

void ARAHost::clearDocument() {
    if (!isBound()) return;
    auto* dcIface = m_impl->dcInstance->documentControllerInterface;
    auto dcRef = m_impl->dcInstance->documentControllerRef;

    dcIface->beginEditing(dcRef);

    for (auto& src : m_impl->sources) {
        if (src->regionRef) {
            if (m_impl->extInstance->playbackRendererInterface &&
                m_impl->extInstance->playbackRendererRef) {
                m_impl->extInstance->playbackRendererInterface->removePlaybackRegion(
                    m_impl->extInstance->playbackRendererRef, src->regionRef);
            }
            if (m_impl->extInstance->editorRendererInterface &&
                m_impl->extInstance->editorRendererRef) {
                m_impl->extInstance->editorRendererInterface->removePlaybackRegion(
                    m_impl->extInstance->editorRendererRef, src->regionRef);
            }
            dcIface->destroyPlaybackRegion(dcRef, src->regionRef);
        }
        if (src->modRef) dcIface->destroyAudioModification(dcRef, src->modRef);
        if (src->sourceRef) {
            dcIface->enableAudioSourceSamplesAccess(dcRef, src->sourceRef, ARA::kARAFalse);
            dcIface->destroyAudioSource(dcRef, src->sourceRef);
        }
    }
    m_impl->sources.clear();

    if (m_impl->regionSequenceRef) {
        dcIface->destroyRegionSequence(dcRef, m_impl->regionSequenceRef);
        m_impl->regionSequenceRef = nullptr;
    }
    if (m_impl->musicalContextRef) {
        dcIface->destroyMusicalContext(dcRef, m_impl->musicalContextRef);
        m_impl->musicalContextRef = nullptr;
    }

    dcIface->endEditing(dcRef);
}

bool ARAHost::syncClips(const std::vector<ARAClipDescriptor>& clips, double bpm) {
    if (!isBound()) return false;

    m_impl->lastClips = clips;
    m_impl->lastBpm = bpm;

    clearDocument();
    if (clips.empty()) return true;

    auto* dcIface = m_impl->dcInstance->documentControllerInterface;
    auto dcRef = m_impl->dcInstance->documentControllerRef;

    dcIface->beginEditing(dcRef);

    // Create a musical context (required by JUCE ARA2 before creating region sequences)
    ARA::ARAMusicalContextProperties mcProps{};
    mcProps.structSize = sizeof(ARA::ARAMusicalContextProperties);
    mcProps.name = "Main";
    mcProps.orderIndex = 0;
    mcProps.color = nullptr;
    m_impl->musicalContextRef = dcIface->createMusicalContext(
        dcRef, reinterpret_cast<ARA::ARAMusicalContextHostRef>(1), &mcProps);

    // Create a single region sequence representing this track
    ARA::ARARegionSequenceProperties seqProps{};
    seqProps.structSize = sizeof(ARA::ARARegionSequenceProperties);
    seqProps.name = "Track";
    seqProps.orderIndex = 0;
    seqProps.musicalContextRef = m_impl->musicalContextRef;
    seqProps.color = nullptr;
    m_impl->regionSequenceRef = dcIface->createRegionSequence(
        dcRef, reinterpret_cast<ARA::ARARegionSequenceHostRef>(1), &seqProps);

    for (size_t i = 0; i < clips.size(); ++i) {
        const auto& c = clips[i];
        if (!c.buffer || c.buffer->numFrames() <= 0 || c.sourceSampleRate <= 0.0)
            continue;

        auto src = std::make_unique<HostedAudioSource>();
        src->persistentID = c.persistentID.empty() ? ("clip_" + std::to_string(i)) : c.persistentID;
        src->name = c.name.empty() ? ("Clip " + std::to_string(i + 1)) : c.name;
        src->buffer = c.buffer;
        src->sampleRate = c.sourceSampleRate;

        ARA::ARAAudioSourceProperties srcProps{};
        srcProps.structSize = sizeof(ARA::ARAAudioSourceProperties);
        srcProps.name = src->name.c_str();
        srcProps.persistentID = src->persistentID.c_str();
        srcProps.sampleCount = static_cast<ARA::ARASampleCount>(src->buffer->numFrames());
        srcProps.sampleRate = src->sampleRate;
        srcProps.channelCount = static_cast<ARA::ARAChannelCount>(src->buffer->numChannels());
        srcProps.merits64BitSamples = ARA::kARAFalse;

        src->sourceRef = dcIface->createAudioSource(
            dcRef, reinterpret_cast<ARA::ARAAudioSourceHostRef>(src.get()), &srcProps);
        if (!src->sourceRef) continue;

        ARA::ARAAudioModificationProperties modProps{};
        modProps.structSize = sizeof(ARA::ARAAudioModificationProperties);
        modProps.name = src->name.c_str();
        modProps.persistentID = (src->persistentID + "_mod").c_str();

        src->modRef = dcIface->createAudioModification(
            dcRef, src->sourceRef,
            reinterpret_cast<ARA::ARAAudioModificationHostRef>(src.get()), &modProps);
        if (!src->modRef) continue;

        const double durSec = c.durationInPlaybackSec > 0.0
                                  ? c.durationInPlaybackSec
                                  : static_cast<double>(src->buffer->numFrames()) / src->sampleRate;

        ARA::ARAPlaybackRegionProperties regProps{};
        regProps.structSize = sizeof(ARA::ARAPlaybackRegionProperties);
        regProps.transformationFlags = ARA::kARAPlaybackTransformationNoChanges;
        regProps.startInModificationTime = c.startInSourceSec;
        regProps.durationInModificationTime = durSec;
        regProps.startInPlaybackTime = c.startInPlaybackSec;
        regProps.durationInPlaybackTime = durSec;
        regProps.musicalContextRef = m_impl->musicalContextRef;
        regProps.regionSequenceRef = m_impl->regionSequenceRef;
        regProps.name = src->name.c_str();
        regProps.color = nullptr;

        src->regionRef = dcIface->createPlaybackRegion(
            dcRef, src->modRef,
            reinterpret_cast<ARA::ARAPlaybackRegionHostRef>(src.get()), &regProps);

        // Enable sample access so the plugin can immediately read & analyze the clip
        dcIface->enableAudioSourceSamplesAccess(dcRef, src->sourceRef, ARA::kARATrue);

        if (src->regionRef) {
            if (m_impl->extInstance->playbackRendererInterface &&
                m_impl->extInstance->playbackRendererRef) {
                m_impl->extInstance->playbackRendererInterface->addPlaybackRegion(
                    m_impl->extInstance->playbackRendererRef, src->regionRef);
            }
            if (m_impl->extInstance->editorRendererInterface &&
                m_impl->extInstance->editorRendererRef) {
                m_impl->extInstance->editorRendererInterface->addPlaybackRegion(
                    m_impl->extInstance->editorRendererRef, src->regionRef);
            }
        }

        m_impl->sources.push_back(std::move(src));
    }

    dcIface->endEditing(dcRef);
    LOG_INFO("ARA", "Synced %zu clip(s) to ARA2 plugin", m_impl->sources.size());
    return true;
}

bool ARAHost::storeArchive(std::vector<uint8_t>& outData) {
    if (!isBound()) return false;
    auto* dcIface = m_impl->dcInstance->documentControllerInterface;
    auto dcRef = m_impl->dcInstance->documentControllerRef;
    if (!dcIface->storeObjectsToArchive) return false;

    HostedArchiveBuffer buf;
    ARA::ARAStoreObjectsFilter filter{};
    filter.structSize = sizeof(ARA::ARAStoreObjectsFilter);
    filter.documentData = ARA::kARATrue;

    std::vector<ARA::ARAAudioModificationRef> modRefs;
    for (const auto& s : m_impl->sources)
        if (s->modRef) modRefs.push_back(s->modRef);

    filter.audioModificationRefsCount = static_cast<ARA::ARASize>(modRefs.size());
    filter.audioModificationRefs = modRefs.empty() ? nullptr : modRefs.data();

    ARA::ARABool ok = dcIface->storeObjectsToArchive(
        dcRef, reinterpret_cast<ARA::ARAArchiveWriterHostRef>(&buf), &filter);
    if (ok == ARA::kARAFalse) return false;
    outData = std::move(buf.bytes);
    return true;
}

bool ARAHost::restoreArchive(const std::vector<uint8_t>& data) {
    if (!isBound() || data.empty()) return false;
    auto* dcIface = m_impl->dcInstance->documentControllerInterface;
    auto dcRef = m_impl->dcInstance->documentControllerRef;
    if (!dcIface->restoreObjectsFromArchive) return false;

    HostedArchiveBuffer buf{data};
    ARA::ARARestoreObjectsFilter filter{};
    filter.structSize = sizeof(ARA::ARARestoreObjectsFilter);
    filter.documentData = ARA::kARATrue;

    dcIface->beginEditing(dcRef);
    ARA::ARABool ok = dcIface->restoreObjectsFromArchive(
        dcRef, reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&buf), &filter);
    dcIface->endEditing(dcRef);
    return ok != ARA::kARAFalse;
}

const std::vector<ARAClipDescriptor>& ARAHost::syncedClips() const {
    static const std::vector<ARAClipDescriptor> kEmpty;
    return m_impl ? m_impl->lastClips : kEmpty;
}

double ARAHost::syncedBpm() const {
    return m_impl ? m_impl->lastBpm : 120.0;
}

void ARAHost::setPlaybackCallbacks(ARAPlaybackCallbacks callbacks) {
    if (!m_impl) return;
    std::lock_guard<std::mutex> lock(m_impl->playbackCbMutex);
    m_impl->playbackCallbacks = std::move(callbacks);
}

bool ARAHost::writeRawClipFile(const audio::AudioBuffer& buffer, double sampleRate,
                               const std::string& filePath) {
    std::ofstream ofs(filePath, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    uint32_t magic = 0x59415241; // "YARA"
    int32_t numCh = buffer.numChannels();
    int64_t numFrames = buffer.numFrames();
    ofs.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
    ofs.write(reinterpret_cast<const char*>(&numCh), sizeof(numCh));
    ofs.write(reinterpret_cast<const char*>(&numFrames), sizeof(numFrames));
    ofs.write(reinterpret_cast<const char*>(&sampleRate), sizeof(sampleRate));
    for (int ch = 0; ch < numCh; ++ch) {
        if (numFrames > 0) {
            ofs.write(reinterpret_cast<const char*>(buffer.channelData(ch)),
                      static_cast<std::streamsize>(numFrames * sizeof(float)));
        }
    }
    return ofs.good();
}

std::shared_ptr<audio::AudioBuffer> ARAHost::readRawClipFile(const std::string& filePath,
                                                             double& outSampleRate) {
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs) return nullptr;
    uint32_t magic = 0;
    int32_t numCh = 0;
    int64_t numFrames = 0;
    double sr = 44100.0;
    ifs.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    ifs.read(reinterpret_cast<char*>(&numCh), sizeof(numCh));
    ifs.read(reinterpret_cast<char*>(&numFrames), sizeof(numFrames));
    ifs.read(reinterpret_cast<char*>(&sr), sizeof(sr));
    if (!ifs || magic != 0x59415241 || numCh <= 0 || numCh > 16 ||
        numFrames <= 0 || numFrames > 48000 * 600) {
        return nullptr;
    }
    auto buf = std::make_shared<audio::AudioBuffer>(numCh, static_cast<int>(numFrames));
    for (int ch = 0; ch < numCh; ++ch) {
        ifs.read(reinterpret_cast<char*>(buf->channelData(ch)),
                 static_cast<std::streamsize>(numFrames * sizeof(float)));
    }
    if (!ifs) return nullptr;
    outSampleRate = sr;
    return buf;
}

} // namespace vst3
} // namespace yawn

#endif // YAWN_HAS_VST3 && YAWN_HAS_ARA
