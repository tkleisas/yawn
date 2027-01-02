#include "app/App.h"
#include "Version.h"
#include "visual/LiveInputEnum.h"
#include "visual/VisualModBus.h"
#include "transcribe/AudioToMidi.h"
#include "ui/framework/v2/Fw2Painters.h"
#include "ui/framework/v2/Tooltip.h"
#include "ui/framework/v2/ContextMenu.h"
#include "ui/framework/v2/Dialog.h"
#include "ui/framework/v2/DropDown.h"
#include "ui/framework/v2/Theme.h"
#include "instruments/SubtractiveSynth.h"
#include "instruments/FMSynth.h"
#include "instruments/Sampler.h"
#include "instruments/DrumRack.h"
#include "instruments/DrumSlop.h"
#include "instruments/KarplusStrong.h"
#include "instruments/WavetableSynth.h"
#include "instruments/GranularSynth.h"
#include "instruments/Vocoder.h"
#include "instruments/Multisampler.h"
#include "instruments/InstrumentRack.h"
#include "effects/Reverb.h"
#include "effects/Delay.h"
#include "effects/EQ.h"
#include "effects/Compressor.h"
#include "effects/Limiter.h"
#include "effects/Filter.h"
#include "effects/Chorus.h"
#include "effects/Phaser.h"
#include "effects/Wah.h"
#include "effects/Distortion.h"
#include "effects/TapeEmulation.h"
#include "effects/AmpSimulator.h"
#include "effects/Oscilloscope.h"
#include "effects/SpectrumAnalyzer.h"
#include "effects/Tuner.h"
#include "effects/BeatRepeat.h"
#include "effects/BufferRepeat.h"
#include "effects/Resampler.h"
#include "effects/ClockDrift.h"
#include "effects/CDError.h"
#include "effects/AutoPanner.h"
#include "midi/Arpeggiator.h"
#include "midi/Chord.h"
#include "midi/Scale.h"
#include "midi/NoteLength.h"
#include "midi/VelocityEffect.h"
#include "midi/MidiRandom.h"
#include "midi/MidiPitch.h"
#include "midi/LFO.h"
#include "util/ProjectSerializer.h"
#include "util/Logger.h"
#include "util/FileIO.h"
#include "util/MidiFileIO.h"
#include "audio/OfflineRenderer.h"
#include "visual/VideoImporter.h"   // visual::runFFmpeg
#include "stb_image_write.h"
#include "presets/PresetGenerator.h"
#include "presets/MidiLoopManager.h"
#include "presets/DrumPatterns.h"
#include "presets/MelodicPatterns.h"
#include <glad/gl.h>
#include <SDL3/SDL.h>
#include <cinttypes>
#include <cstring>
#include <thread>
#include <chrono>

namespace yawn {

// ---------------------------------------------------------------------------

// Insert a new empty scene just below the currently selected one
// (Ableton convention). Shared by the Scene menu item and the
// Ctrl+I keyboard shortcut.
void App::insertSceneAtSelection() {
    const int insertAt = std::clamp(m_selectedScene + 1,
                                     0, m_project.numScenes());
    sceneInsert(insertAt);
    markDirty();
    m_undoManager.push({"Insert Scene",
        [this, insertAt]{ sceneDelete(insertAt); markDirty(); },
        [this, insertAt]{ sceneInsert(insertAt); markDirty(); },
        ""});
    // Move the selection to the new scene so repeated Ctrl+I keeps
    // stacking fresh scenes below.
    m_selectedScene = insertAt;
}

// Stop every launched clip immediately so the audio engine drops the
// per-slot pointers (ClipPlayState::clip / clipAutomation) it caches from
// LaunchClipMsg/LaunchMidiClipMsg, then QUIESCE: block until the audio
// thread has actually consumed those stops, so the structural edit that
// follows (Project::insertScene/deleteScene/duplicateScene reallocating
// the per-track clip-slot vectors) can never be observed by a callback
// still holding the old slots' pointers. Runs before structural scene
// edits.
//
// QuantizeMode::None makes the stop take effect on the engine's next
// command drain; quiesceCommands() then waits out that drain (typically
// one callback period). The automation lanes are boxed
// (ClipSlot::clipAutomation) and deleted slots' clips/boxes are
// graveyard-retired, so on a quiesce timeout the pointers still can't
// dangle — the graveyard TTL is a backstop, not the mechanism.
void App::stopAllClipsForSceneEdit() {
    for (int t = 0; t < m_project.numTracks(); ++t) {
        m_audioEngine.sendCommand(
            audio::StopClipMsg{t, audio::QuantizeMode::None});
        m_audioEngine.sendCommand(
            audio::StopMidiClipMsg{t, audio::QuantizeMode::None});
    }
    m_audioEngine.quiesceCommands(std::chrono::milliseconds(250));
}

void App::sceneInsert(int index) {
    stopAllClipsForSceneEdit();
    m_project.insertScene(index);
}

void App::sceneDelete(int index) {
    stopAllClipsForSceneEdit();
    m_project.deleteScene(index);
}

void App::sceneDuplicate(int index) {
    stopAllClipsForSceneEdit();
    m_project.duplicateScene(index);
}

void App::publishClipAutomation(int track, int scene) {
    auto* slot = m_project.getSlot(track, scene);
    if (!slot || !slot->clipAutomation) return;
    m_audioEngine.sendCommand(audio::UpdateClipAutomationMsg{
        track, scene, &slot->clipAutomation->lanes});
}

// Starter track mix for fresh / new projects. Leaves tracks created by
// Project::init() in place but renames + retypes the first few to
// "Audio 1/2 | MIDI 1/2 | Visual 1". MIDI slots get a stock
// SubtractiveSynth so they're audible out of the box. Engine sync is
// the caller's responsibility (syncTracksToEngine / startup flow).
void App::resetEngineState() {
    // Drop any cached pointers in the detail panel BEFORE we tear
    // down the instruments / effect chains they reference. The panel
    // caches raw pointers (m_lastInst, m_drumRackInst, m_lastFxChain)
    // for its tick-time fingerprint; without this clear, the next
    // tick after a project load would dereference freed instrument
    // memory in dynamic_cast and crash with a Windows EH exception.
    if (m_detailPanel) m_detailPanel->clear();

    for (int t = 0; t < kMaxTracks; ++t) {
        m_audioEngine.setInstrument(t, nullptr);
        m_audioEngine.midiEffectChain(t).clear();
        m_audioEngine.mixer().trackEffects(t).clear();
        m_audioEngine.mixer().setTrackVolume(t, 1.0f);
        m_audioEngine.mixer().setTrackPan(t, 0.0f);
        m_audioEngine.mixer().setTrackMute(t, false);
        m_audioEngine.mixer().setTrackSolo(t, false);
    }
    for (int r = 0; r < kMaxReturnBuses; ++r)
        m_audioEngine.mixer().returnEffects(r).clear();
    m_audioEngine.mixer().masterEffects().clear();
    m_audioEngine.mixer().setMasterVolume(1.0f);
    // Reset tempo synchronously, NOT via the command queue. On the load
    // path resetEngineState() runs before the project loader, which sets
    // BPM with a direct transport().setBPM(). A queued reset would be
    // drained by the audio thread AFTER that direct write and clobber the
    // loaded tempo back to 120 (the "project BPM doesn't load" bug). A
    // direct write here preserves ordering and matches every other reset
    // in this function.
    m_audioEngine.transport().setBPM(120.0);
}

void App::setupDefaultTracks() {
    struct Default { const char* name; Track::Type type; };
    static constexpr Default defaults[] = {
        {"Audio 1",  Track::Type::Audio},
        {"Audio 2",  Track::Type::Audio},
        {"MIDI 1",   Track::Type::Midi},
        {"MIDI 2",   Track::Type::Midi},
        {"Visual 1", Track::Type::Visual},
    };
    const int n = std::min(m_project.numTracks(),
                           static_cast<int>(std::size(defaults)));
    for (int i = 0; i < n; ++i) {
        m_project.track(i).name = defaults[i].name;
        m_project.track(i).type = defaults[i].type;
        if (defaults[i].type == Track::Type::Midi)
            m_audioEngine.setInstrument(i,
                std::make_unique<instruments::SubtractiveSynth>());
    }
}

void App::newProject() {
    LOG_INFO("User", "newProject");
    if (m_projectDirty) {
        ui::fw2::ConfirmDialog::prompt("Save changes before creating a new project?",
            [this]() {
                if (!m_projectPath.empty()) {
                    doSaveProject(m_projectPath);
                } else {
                    saveProjectAs();
                }
                doNewProject();
            });
    } else {
        doNewProject();
    }
}

void App::openProject() {
    LOG_INFO("User", "openProject (showing folder dialog)");
    auto doOpen = [this]() {
        SDL_ShowOpenFolderDialog(onOpenFolderResult, this,
                                m_mainWindow.getHandle(), nullptr, false);
    };

    if (m_projectDirty) {
        ui::fw2::ConfirmDialog::prompt("Save changes before opening another project?",
            [this, doOpen]() {
                if (!m_projectPath.empty()) {
                    doSaveProject(m_projectPath);
                }
                doOpen();
            });
    } else {
        doOpen();
    }
}

void App::saveProject() {
    LOG_INFO("User", "saveProject path='%s'", m_projectPath.string().c_str());
    if (m_projectPath.empty()) {
        saveProjectAs();
        return;
    }
    doSaveProject(m_projectPath);
}

// The actual project reset, factored out of newProject() so the UI
// command channel's `new` verb can reset state without tripping the
// dirty-check confirmation dialog (headless scripts can't answer it).
void App::doNewProject() {
    m_audioEngine.sendCommand(audio::TransportStopMsg{});

    // Reset project to defaults (keep the user's Preferences defaults)
    m_project = Project();
    m_project.setDefaultRecordQuantize(static_cast<audio::QuantizeMode>(
        std::clamp(m_settings.defaultRecordQuantize, 0, 2)));
    m_project.init();

    resetEngineState();

    setupDefaultTracks();
    syncTracksToEngine();

    m_projectPath.clear();
    m_projectDirty = false;
    // No project open → preset saves go to the global library only.
    PresetManager::setProjectRoot({});
    m_undoManager.clear();
    m_midiLearnManager.clearAll();
    m_selectedTrack = 0;
    m_detailTarget = DetailTarget::Track;
    m_detailReturnBus = -1;
    m_showDetailPanel = false;
    m_pianoRoll->close();
    updateWindowTitle();
    LOG_INFO("Project", "New project created");
}

void App::saveProjectAs() {
    LOG_INFO("User", "saveProjectAs");
    SDL_ShowSaveFileDialog(onSaveFolderResult, this,
                           m_mainWindow.getHandle(), nullptr, 0, "Untitled.yawn");
}

void App::doSaveProject(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    fs::path projectDir = path;
    // Ensure .yawn extension
    if (projectDir.extension() != ".yawn")
        projectDir += ".yawn";

    // Record live-code script defs (from the folder being saved to) so
    // autorun behaviour round-trips (docs/live-coding.md §6.1).
    m_project.setLiveCodeScripts(m_liveCode.scanProjectScripts(projectDir));

    if (ProjectSerializer::saveToFolder(projectDir, m_project, m_audioEngine, &m_midiLearnManager, &m_visualEngine)) {
        m_projectPath = projectDir;
        m_projectDirty = false;
        // Subsequent preset saves now mirror into <project>.yawn/presets/.
        PresetManager::setProjectRoot(m_projectPath);
        updateWindowTitle();
        LOG_INFO("Project", "Saved to: %s", projectDir.string().c_str());
        m_toastManager.show("Saved: " + projectDir.filename().string());
    } else {
        LOG_ERROR("Project", "Failed to save: %s", projectDir.string().c_str());
        m_toastManager.show("Save failed", 2.5f, ui::ToastManager::Severity::Error);
    }
}

void App::doOpenProject(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    fs::path projectDir = path;

    // Check for project.json inside the folder
    if (!fs::exists(projectDir / "project.json")) {
        LOG_ERROR("Project", "Not a valid project folder: %s",
                     projectDir.string().c_str());
        return;
    }

    m_audioEngine.sendCommand(audio::TransportStopMsg{});

    resetEngineState();

    // Backstop: the serializer is internally guarded per-entity, but a
    // corrupt project must never take the app down through this path
    // either (this runs from the frame loop — an escaping exception
    // would terminate the process).
    Project loadedProject;
    loadedProject.setDefaultRecordQuantize(static_cast<audio::QuantizeMode>(
        std::clamp(m_settings.defaultRecordQuantize, 0, 2)));
    bool loaded = false;
    try {
        loaded = ProjectSerializer::loadFromFolder(
            projectDir, loadedProject, m_audioEngine,
            &m_midiLearnManager, &m_visualEngine);
    } catch (const std::exception& e) {
        LOG_ERROR("Project", "Open failed for %s: %s",
                  projectDir.string().c_str(), e.what());
    } catch (...) {
        LOG_ERROR("Project", "Open failed for %s: unknown exception",
                  projectDir.string().c_str());
    }
    if (loaded) {
        m_project = std::move(loadedProject);
        // Defensive cleanup: a corrupt or maliciously crafted project
        // file could carry a cyclic sidechain graph that the engine
        // would refuse anyway, but having Project state inconsistent
        // with engine state is its own bug. Repair before syncing so
        // the engine sees a clean DAG.
        const int repaired = m_project.repairSidechainCycles();
        if (repaired > 0) {
            LOG_WARN("Sidechain",
                     "Project had %d sidechain cycle(s); cleared to -1",
                     repaired);
        }
        syncTracksToEngine();
        // Live-code scripts: queue autorun scripts recorded in the
        // project (phase 5). Runs are deferred to the frame loop.
        m_liveCode.onProjectOpened(projectDir, m_project);
        // effects in this project. ProjectSerializer's extra-state
        // hook preserves the file PATH (cheap, portable across
        // machines) but doesn't read the file itself — we do that
        // here on the UI thread, after the engine is wired up but
        // before audio starts touching the (currently empty) IR
        // engines.
        rehydrateConvolutionIRs();
        m_projectPath = projectDir;
        m_projectDirty = false;
        // Project-local preset folder (if any) is now visible to the
        // device Preset menu via PresetManager::listPresetsForDevice.
        PresetManager::setProjectRoot(m_projectPath);
        m_undoManager.clear();
        m_selectedTrack = 0;
        m_detailTarget = DetailTarget::Track;
        m_detailReturnBus = -1;
        m_showDetailPanel = false;
        m_pianoRoll->close();
        // Sync the UI to the restored view mode. ProjectSerializer only
        // sets the Project::viewMode() flag on load; without this call the
        // UI keeps whatever view was active before (typically Session),
        // leaving the flag and the visible panels inconsistent. That
        // mismatch silently broke view-gated input — e.g. the track-header
        // right-click menu (gated on viewMode()==Session) stopped working
        // after loading an Arrangement-saved project. switchToView swaps
        // the panels unconditionally, so it reliably reconciles both.
        switchToView(m_project.viewMode());
        updateWindowTitle();
        LOG_INFO("Project", "Loaded: %s", projectDir.string().c_str());
        m_toastManager.show("Loaded: " + projectDir.filename().string());
    } else {
        LOG_ERROR("Project", "Failed to load: %s",
                     projectDir.string().c_str());
        m_toastManager.show("Load failed", 2.5f, ui::ToastManager::Severity::Error);
    }
}

bool App::loadIRIntoConvReverb(effects::ConvolutionReverb* eff,
                                 const std::string& path) {
    if (!eff || path.empty()) return false;
    util::AudioFileInfo info;
    auto buf = util::loadAudioFile(path, &info);
    if (!buf || buf->numFrames() <= 0) {
        LOG_WARN("ConvReverb", "Failed to load IR: %s", path.c_str());
        return false;
    }
    // Resample to host rate if the IR was captured at a different
    // sample rate. Without this a 44.1 kHz IR on a 48 kHz host
    // plays ~9 % low and short; on the project-load path that
    // would silently corrupt restored sessions.
    const double hostRate = m_audioEngine.sampleRate();
    std::shared_ptr<audio::AudioBuffer> ir = buf;
    if (info.sampleRate > 0 &&
        static_cast<double>(info.sampleRate) != hostRate) {
        ir = util::resampleBuffer(*buf,
            static_cast<double>(info.sampleRate), hostRate);
    }
    // Mono-sum (channel-major non-interleaved layout).
    const int frames = ir->numFrames();
    const int ch     = ir->numChannels();
    std::vector<float> mono(frames, 0.0f);
    if (ch == 1) {
        std::memcpy(mono.data(), ir->channelData(0),
                     frames * sizeof(float));
    } else if (ch > 1) {
        const float invCh = 1.0f / static_cast<float>(ch);
        for (int c = 0; c < ch; ++c) {
            const float* src = ir->channelData(c);
            for (int i = 0; i < frames; ++i)
                mono[i] += src[i] * invCh;
        }
    }
    eff->loadIRMono(mono.data(),
                     static_cast<int>(mono.size()),
                     hostRate);
    eff->setIRPath(path);
    LOG_INFO("ConvReverb",
             "Loaded IR: %s (%d frames, %d ch, %d Hz src)",
             path.c_str(), frames, ch, info.sampleRate);
    return true;
}

void App::rehydrateConvolutionIRs() {
    // Walk every effect chain in the mixer (per-track + return
    // buses + master) and reload any ConvolutionReverb whose IR
    // path was preserved in extraState but whose engine is empty
    // (i.e. the file hasn't been re-read yet). Same loop also
    // catches NeuralAmp .nam paths — both effects use the
    // saveExtraState path-storage pattern; NAM's model load is
    // self-contained inside setModelPath so we don't need a
    // separate App-side helper for it.
    auto walk = [this](effects::EffectChain& chain) {
        for (int i = 0; i < chain.count(); ++i) {
            auto* fx = chain.effectAt(i);
            if (!fx) continue;
            const std::string fid = fx->id();
            if (fid == "convreverb") {
                auto* cr = static_cast<effects::ConvolutionReverb*>(fx);
                if (cr->hasIR()) continue;
                const std::string p = cr->irPath();
                if (p.empty()) continue;
                loadIRIntoConvReverb(cr, p);
            } else if (fid == "neuralamp") {
                auto* na = static_cast<effects::NeuralAmp*>(fx);
                if (na->hasModel()) continue;
                const std::string p = na->modelPath();
                if (p.empty()) continue;
                // NeuralAmp::setModelPath does the load + Reset +
                // prewarm internally. setModelPath is idempotent
                // for the path itself; the modelPath field already
                // got restored via loadExtraState, so we set it
                // again to trigger the actual file read.
                na->setModelPath(p);
            }
        }
    };
    auto& mixer = m_audioEngine.mixer();
    for (int t = 0; t < kMaxTracks; ++t) walk(mixer.trackEffects(t));
    for (int r = 0; r < kMaxReturnBuses; ++r) walk(mixer.returnEffects(r));
    walk(mixer.masterEffects());
}

void App::syncTracksToEngine() {
    for (int i = 0; i < m_project.numTracks(); ++i) {
        const auto& trk = m_project.track(i);
        uint8_t type = (trk.type == Track::Type::Audio)  ? 0
                      : (trk.type == Track::Type::Midi)   ? 1
                                                           : 2;  // Visual
        m_audioEngine.sendCommand(audio::SetTrackTypeMsg{i, type});
        m_audioEngine.sendCommand(audio::SetTrackArmedMsg{i, trk.armed});
        m_audioEngine.sendCommand(audio::SetTrackRecordQuantizeMsg{i, trk.recordQuantize});
        m_audioEngine.sendCommand(audio::SetTrackMonitorMsg{i, static_cast<uint8_t>(trk.monitorMode)});
        m_audioEngine.sendCommand(audio::SetTrackAudioInputChMsg{i, trk.audioInputCh});
        m_audioEngine.sendCommand(audio::SetTrackMonoMsg{i, trk.mono});
        m_audioEngine.sendCommand(audio::SetSidechainSourceMsg{i, trk.sidechainSource});
        m_audioEngine.sendCommand(audio::SetResampleSourceMsg{i, trk.resampleSource});
        m_audioEngine.sendCommand(audio::SetTrackVolumeMsg{i, trk.volume});
        m_audioEngine.sendCommand(audio::SetTrackMuteMsg{i, trk.muted});
        m_audioEngine.sendCommand(audio::SetTrackSoloMsg{i, trk.soloed});
        if (trk.midiOutputPort >= 0)
            m_audioEngine.sendCommand(audio::SetTrackMidiOutputMsg{i, trk.midiOutputPort, trk.midiOutputChannel});
    }
}

void App::updateWindowTitle() {
    std::string title = "Y.A.W.N";
    if (!m_projectPath.empty()) {
        title += " - " + m_projectPath.stem().string();
    } else {
        title += " - Untitled";
    }
    if (m_projectDirty) title += " *";
    SDL_SetWindowTitle(m_mainWindow.getHandle(), title.c_str());
}

void App::switchToView(ViewMode mode) {
    if (m_generatorOpen) {
        m_generatorOpen = false;
        if (m_generatorPanel) m_generatorPanel->setVisible(false);
    }
    m_project.setViewMode(mode);
    bool showArrangement = (mode == ViewMode::Arrangement);
    // ContentGrid and ArrangementPanel are both fw2 — swap the topLeft
    // slot between the two panels directly.
    m_sessionPanel->setVisible(!showArrangement);
    m_arrangementPanel->setVisible(showArrangement);
    m_contentGrid->setTopLeft(showArrangement
        ? static_cast<ui::fw2::Widget*>(m_arrangementPanel)
        : static_cast<ui::fw2::Widget*>(m_sessionPanel));
    m_arrangementPanel->setSelectedTrack(m_selectedTrack);

    // Activate/deactivate arrangement mode for all tracks
    for (int t = 0; t < m_project.numTracks(); ++t) {
        bool active = showArrangement && !m_project.track(t).arrangementClips.empty();
        m_project.track(t).arrangementActive = active;
        m_audioEngine.sendCommand(audio::SetTrackArrActiveMsg{t, active});
        if (active) syncArrangementClipsToEngine(t);
    }
}

void App::syncArrangementClipsToEngine(int trackIdx) {
    auto& track = m_project.track(trackIdx);
    std::vector<audio::ArrClipRef> refs;
    refs.reserve(track.arrangementClips.size());
    for (auto& ac : track.arrangementClips) {
        audio::ArrClipRef ref;
        ref.type = ac.type == ArrangementClip::Type::Audio
            ? audio::ArrClipRef::Type::Audio : audio::ArrClipRef::Type::Midi;
        ref.startBeat = ac.startBeat;
        ref.lengthBeats = ac.lengthBeats;
        ref.offsetBeats = ac.offsetBeats;
        ref.loop = ac.loop;
        ref.stretch = ac.stretch;
        ref.audioBuffer = ac.audioBuffer;
        ref.midiClip = ac.midiClip;
        refs.push_back(std::move(ref));
    }
    m_audioEngine.arrangementPlayback().submitTrackClips(trackIdx, std::move(refs));
}

// Drop a track back to a clean session-controlled state: empty its
// arrangement lane and stop any arrangement-driven playback. Used by the
// "Clear Arrangement" menu items; undoable.
void App::clearTrackArrangement(int trackIdx) {
    if (trackIdx < 0 || trackIdx >= m_project.numTracks()) return;
    auto& track = m_project.track(trackIdx);
    if (track.arrangementClips.empty() && !track.arrangementActive) return;

    // Snapshot for undo — ArrangementClip is copyable (visual clips deep-clone).
    auto oldClips = track.arrangementClips;
    const bool wasActive = track.arrangementActive;

    auto doClear = [this, trackIdx]() {
        auto& t = m_project.track(trackIdx);
        t.arrangementClips.clear();
        t.arrangementActive = false;   // back to session control
        m_audioEngine.sendCommand(audio::SetTrackArrActiveMsg{trackIdx, false});
        syncArrangementClipsToEngine(trackIdx);
        if (t.type == Track::Type::Visual) {
            m_visualEngine.clearLayer(trackIdx);
            m_visualController->resetArrangementTracking(trackIdx);
        }
        m_project.updateArrangementLength();
        markDirty();
    };
    doClear();

    m_undoManager.push({"Clear Arrangement",
        [this, trackIdx, oldClips, wasActive]() {
            auto& t = m_project.track(trackIdx);
            t.arrangementClips = oldClips;
            t.arrangementActive = wasActive;
            m_audioEngine.sendCommand(
                audio::SetTrackArrActiveMsg{trackIdx, wasActive});
            if (wasActive) syncArrangementClipsToEngine(trackIdx);
            m_project.updateArrangementLength();
            markDirty();
        },
        doClear});
}

// Clear every track's arrangement in one undoable step.
void App::clearAllArrangements() {
    const int n = m_project.numTracks();
    std::vector<std::pair<std::vector<ArrangementClip>, bool>> snapshot(n);
    bool anything = false;
    for (int t = 0; t < n; ++t) {
        auto& tr = m_project.track(t);
        snapshot[t] = {tr.arrangementClips, tr.arrangementActive};
        if (!tr.arrangementClips.empty() || tr.arrangementActive) anything = true;
    }
    if (!anything) return;

    auto doClear = [this, n]() {
        for (int t = 0; t < n; ++t) {
            auto& tr = m_project.track(t);
            tr.arrangementClips.clear();
            tr.arrangementActive = false;
            m_audioEngine.sendCommand(audio::SetTrackArrActiveMsg{t, false});
            syncArrangementClipsToEngine(t);
            if (tr.type == Track::Type::Visual) {
                m_visualEngine.clearLayer(t);
                m_visualController->resetArrangementTracking(t);
            }
        }
        m_project.updateArrangementLength();
        markDirty();
    };
    doClear();

    m_undoManager.push({"Clear All Arrangements",
        [this, snapshot]() {
            for (int t = 0; t < static_cast<int>(snapshot.size())
                              && t < m_project.numTracks(); ++t) {
                auto& tr = m_project.track(t);
                tr.arrangementClips = snapshot[t].first;
                tr.arrangementActive = snapshot[t].second;
                m_audioEngine.sendCommand(
                    audio::SetTrackArrActiveMsg{t, snapshot[t].second});
                if (snapshot[t].second) syncArrangementClipsToEngine(t);
            }
            m_project.updateArrangementLength();
            markDirty();
        },
        doClear});
}

// ── Record session → arrangement ───────────────────────────────────────────

int App::currentSessionScene(int track) {
    if (track < 0 || track >= m_project.numTracks()) return -1;
    // Type-agnostic: record whatever engine is actually playing on the
    // track (a MIDI clip can run under an Audio-typed track live, e.g.
    // drums on adopted default tracks; the declared type lies then).
    auto& midi = m_audioEngine.midiClipEngine();
    if (midi.isTrackPlaying(track))
        return midi.trackState(track).sceneIndex;
    auto& clips = m_audioEngine.clipEngine();
    const auto& st = clips.trackState(track);
    if (st.active) return st.sceneIndex;
    // Visual: the App tracks the launched session visual clip's scene
    // per track (set on launch, cleared to -1 on stop/follow-stop).
    return m_visualController->activeVisualScene(track);
}

void App::toggleArrangementRecord() {
    if (!m_arrRecording) {
        m_arrRecording   = true;
        if (m_transportPanel) m_transportPanel->setArrangementRecArmed(true);
        m_arrRecStartBeat = m_audioEngine.transport().positionInBeats();
        m_arrRecLastBeat  = m_arrRecStartBeat;
        for (int t = 0; t < kMaxTracks; ++t) {
            m_arrRecScene[t] = -1;
            m_arrRecStart[t] = 0.0;
            m_arrRecTake[t].clear();
        }
        m_toastManager.show("Arrangement record armed — play and trigger clips",
                            2.5f, ui::ToastManager::Severity::Info);
        return;
    }
    // Disarm: close any still-open intervals at the current beat, then offer
    // to commit the take.
    m_arrRecording = false;
    if (m_transportPanel) m_transportPanel->setArrangementRecArmed(false);
    // Close still-open intervals at the recording high-water beat, NOT the live
    // transport position — if the user pressed Stop before disarming, the live
    // position has reset to 0, which would close every open interval backwards
    // (stop < start) and silently drop it. Tracks whose clip looped on a single
    // scene (no follow-action scene change) have ONLY that one open interval, so
    // this is the difference between them capturing and vanishing entirely.
    const double beat = std::max(m_audioEngine.transport().positionInBeats(),
                                 m_arrRecLastBeat);
    int total = 0;
    for (int t = 0; t < kMaxTracks; ++t) {
        if (m_arrRecScene[t] >= 0) {
            m_arrRecTake[t].push_back({m_arrRecScene[t], m_arrRecStart[t], beat});
            m_arrRecScene[t] = -1;
        }
        total += static_cast<int>(m_arrRecTake[t].size());
    }
    if (total == 0) {
        m_toastManager.show("Arrangement record: nothing captured",
                            2.0f, ui::ToastManager::Severity::Info);
        return;
    }
    ui::fw2::ConfirmDialog::prompt(
        "Bounce " + std::to_string(total) + " captured clip(s) to the arrangement?",
        [this]() { commitArrangementTake(); });
}

void App::pollArrangementRecord() {
    if (!m_arrRecording) return;
    auto& transport = m_audioEngine.transport();
    if (!transport.isPlaying()) return;
    const double beat = transport.positionInBeats();
    m_arrRecLastBeat = beat;   // high-water mark for closing intervals on disarm
    const int n = std::min(m_project.numTracks(), kMaxTracks);
    for (int t = 0; t < n; ++t) {
        const int scene = currentSessionScene(t);
        if (scene == m_arrRecScene[t]) continue;   // no transition
        if (m_arrRecScene[t] >= 0)                  // close the previous interval
            m_arrRecTake[t].push_back({m_arrRecScene[t], m_arrRecStart[t], beat});
        m_arrRecScene[t] = scene;                   // open new (or gap)
        m_arrRecStart[t] = beat;
    }
}

void App::commitArrangementTake() {
    // Launches are bar/beat-quantized, so the ~1-frame poll latency rounds
    // back to the boundary — snap interval edges to the nearest beat.
    auto snap = [](double b) { return std::round(b); };
    const int n = m_project.numTracks();

    // Normalize the take to the arrangement origin: shift everything so the
    // earliest captured content lands on beat 0. When you press Play and then
    // launch clips, they come in on the next quantize boundary (e.g. bar 2),
    // so the raw capture begins with a bar of silence — the user expects the
    // bounce to start at the first downbeat instead. Relative timing between
    // tracks is preserved (every clip shifts by the same amount).
    double ofs = 1e18;
    for (int t = 0; t < n && t < kMaxTracks; ++t)
        for (const auto& iv : m_arrRecTake[t])
            ofs = std::min(ofs, snap(iv.startBeat));
    if (ofs >= 1e17) ofs = 0.0;             // nothing captured

    int written = 0;
    for (int t = 0; t < n && t < kMaxTracks; ++t) {
        if (m_arrRecTake[t].empty()) continue;
        auto& track = m_project.track(t);
        auto& clips = track.arrangementClips;

        // Punch range = the span this track's take covers (origin-normalized).
        double pStart = 1e18, pEnd = -1e18;
        for (const auto& iv : m_arrRecTake[t]) {
            pStart = std::min(pStart, snap(iv.startBeat) - ofs);
            pEnd   = std::max(pEnd,   snap(iv.stopBeat)  - ofs);
        }
        // Punch-overwrite: drop existing clips overlapping that range.
        clips.erase(std::remove_if(clips.begin(), clips.end(),
            [&](const ArrangementClip& ac){ return ac.overlaps(pStart, pEnd); }),
            clips.end());

        // One arrangement clip per captured interval, referencing the slot.
        for (const auto& iv : m_arrRecTake[t]) {
            const double s = snap(iv.startBeat) - ofs, e = snap(iv.stopBeat) - ofs;
            if (e - s < 0.25) continue;             // skip sub-beat blips
            auto* slot = m_project.getSlot(t, iv.scene);
            if (!slot) continue;
            ArrangementClip ac;
            ac.startBeat   = s;
            ac.lengthBeats = e - s;
            ac.colorIndex  = track.colorIndex;
            if (slot->audioClip && slot->audioClip->buffer) {
                ac.type        = ArrangementClip::Type::Audio;
                ac.audioBuffer = slot->audioClip->buffer;
                ac.loop        = slot->audioClip->looping;
                ac.name        = slot->audioClip->name.empty()
                                 ? "audio" : slot->audioClip->name;
            } else if (slot->midiClip) {
                ac.type        = ArrangementClip::Type::Midi;
                ac.midiClip    = std::shared_ptr<midi::MidiClip>(
                                     slot->midiClip->clone().release());
                ac.name        = slot->midiClip->name().empty()
                                 ? "midi" : slot->midiClip->name();
            } else if (slot->visualClip) {
                ac.type        = ArrangementClip::Type::Visual;
                ac.visualClip  = slot->visualClip->clone();
                ac.stretch     = slot->visualClip->tempoSync;
                ac.name        = slot->visualClip->name.empty()
                                 ? "visual" : slot->visualClip->name;
            } else {
                continue;
            }
            clips.push_back(std::move(ac));
            ++written;
        }
        track.sortArrangementClips();
        if (!track.arrangementActive) {
            track.arrangementActive = true;
            m_audioEngine.sendCommand(audio::SetTrackArrActiveMsg{t, true});
        }
        syncArrangementClipsToEngine(t);
        m_arrRecTake[t].clear();
    }
    m_project.updateArrangementLength();
    markDirty();
    m_toastManager.show("Bounced " + std::to_string(written) + " clip(s) to arrangement",
                        2.5f, ui::ToastManager::Severity::Info);
}

midi::MidiClip* App::setMidiClipLive(int track, int scene,
                                     std::unique_ptr<midi::MidiClip> newClip) {
    const midi::MidiClip* oldPtr = m_project.getMidiClip(track, scene);
    midi::MidiClip* np = m_project.setMidiClip(track, scene, std::move(newClip));
    if (oldPtr && np)
        m_audioEngine.sendCommand(audio::SwapMidiClipMsg{track, oldPtr, np});
    return np;
}

midi::MidiClip* App::replaceEditedMidiClip(const midi::MidiClip* oldClip,
                                           std::unique_ptr<midi::MidiClip> newClip) {
    if (!oldClip || !newClip) return nullptr;

    // Session slots — setMidiClip graveyards the previous clip (so the
    // audio thread's cached pointer stays valid until it processes the
    // swap), then SwapMidiClipMsg re-points a playing/pending track.
    for (int t = 0; t < m_project.numTracks(); ++t) {
        for (int s = 0; s < m_project.numScenes(); ++s) {
            if (m_project.getMidiClip(t, s) != oldClip) continue;
            midi::MidiClip* np = m_project.setMidiClip(t, s, std::move(newClip));
            m_audioEngine.sendCommand(audio::SwapMidiClipMsg{t, oldClip, np});
            markDirty();
            return np;
        }
    }

    // Arrangement clips — playback holds shared_ptr copies submitted via
    // a mutex-guarded queue, so swapping the shared_ptr and re-submitting
    // keeps the old data alive for the audio thread until it adopts the
    // new list.
    for (int t = 0; t < m_project.numTracks(); ++t) {
        for (auto& ac : m_project.track(t).arrangementClips) {
            if (ac.midiClip.get() != oldClip) continue;
            ac.midiClip = std::shared_ptr<midi::MidiClip>(std::move(newClip));
            if (m_project.track(t).arrangementActive)
                syncArrangementClipsToEngine(t);
            markDirty();
            return ac.midiClip.get();
        }
    }

    return nullptr;
}

void App::pushMidiClipUndo(const std::string& description,
                           const midi::MidiClip* liveClip,
                           std::unique_ptr<midi::MidiClip> beforeSnapshot) {
    if (!liveClip || !beforeSnapshot) return;

    auto before = std::shared_ptr<midi::MidiClip>(std::move(beforeSnapshot));
    auto after  = std::shared_ptr<midi::MidiClip>(liveClip->clone());

    // Locate the clip by its stable container coordinates (session slot or
    // arrangement clip index) so chained undo/redo steps work even as each
    // step swaps in a fresh MidiClip instance via the graveyard.
    for (int t = 0; t < m_project.numTracks(); ++t) {
        for (int s = 0; s < m_project.numScenes(); ++s) {
            if (m_project.getMidiClip(t, s) != liveClip) continue;
            auto apply = [this, t, s](const std::shared_ptr<midi::MidiClip>& snap) {
                if (t < 0 || t >= m_project.numTracks() ||
                    s < 0 || s >= m_project.numScenes()) return;
                const midi::MidiClip* oldPtr = m_project.getMidiClip(t, s);
                midi::MidiClip* newPtr = m_project.setMidiClip(t, s, snap->clone());
                if (oldPtr)
                    m_audioEngine.sendCommand(audio::SwapMidiClipMsg{t, oldPtr, newPtr});
                if (m_pianoRoll && m_pianoRoll->clip() == oldPtr)
                    m_pianoRoll->refreshClipPointer(newPtr);
                markDirty();
            };
            m_undoManager.push({
                description,
                [apply, before]() { apply(before); },
                [apply, after]()  { apply(after); }
            });
            markDirty();
            return;
        }
    }

    for (int t = 0; t < m_project.numTracks(); ++t) {
        auto& arr = m_project.track(t).arrangementClips;
        for (size_t idx = 0; idx < arr.size(); ++idx) {
            if (arr[idx].midiClip.get() != liveClip) continue;
            auto apply = [this, t, idx](const std::shared_ptr<midi::MidiClip>& snap) {
                if (t < 0 || t >= m_project.numTracks()) return;
                auto& clips = m_project.track(t).arrangementClips;
                if (idx >= clips.size()) return;
                const midi::MidiClip* oldPtr = clips[idx].midiClip.get();
                clips[idx].midiClip = std::shared_ptr<midi::MidiClip>(snap->clone());
                if (m_project.track(t).arrangementActive)
                    syncArrangementClipsToEngine(t);
                if (m_pianoRoll && m_pianoRoll->clip() == oldPtr)
                    m_pianoRoll->refreshClipPointer(clips[idx].midiClip.get());
                markDirty();
            };
            m_undoManager.push({
                description,
                [apply, before]() { apply(before); },
                [apply, after]()  { apply(after); }
            });
            markDirty();
            return;
        }
    }
}

void SDLCALL App::onOpenFolderResult(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* app = static_cast<App*>(userdata);
    if (!filelist || !filelist[0]) return;

    std::lock_guard<std::mutex> lock(app->m_dialogMutex);
    app->m_pendingOpenPath = filelist[0];
}

void SDLCALL App::onSaveFolderResult(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* app = static_cast<App*>(userdata);
    if (!filelist || !filelist[0]) return;

    std::lock_guard<std::mutex> lock(app->m_dialogMutex);
    app->m_pendingSavePath = filelist[0];
}

void SDLCALL App::onExportSaveResult(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* app = static_cast<App*>(userdata);
    if (!filelist || !filelist[0]) return;

    std::lock_guard<std::mutex> lock(app->m_dialogMutex);
    app->m_pendingExportPath = filelist[0];
}

// ---------------------------------------------------------------------------
// Export Video (offline arrangement render → mp4)
// ---------------------------------------------------------------------------

void SDLCALL App::onVideoExportSaveResult(void* userdata, const char* const* filelist, int) {
    auto* app = static_cast<App*>(userdata);
    if (!filelist || !filelist[0]) return;
    std::lock_guard<std::mutex> lock(app->m_dialogMutex);
    app->m_pendingVideoExportPath = filelist[0];
}

void App::openVideoExportDialog() {
    static const SDL_DialogFileFilter filter = { "Video (*.mp4)", "mp4" };
    SDL_ShowSaveFileDialog(onVideoExportSaveResult, this,
                           m_mainWindow.getHandle(), &filter, 1, "export.mp4");
}

// Offline render of the arrangement to an mp4. Frame-driven state machine:
// the GL frame render stays on the MAIN thread but is sliced across UI frames
// (so the window never freezes and the progress bar animates); the non-GL
// phases — the audio bounce and the ffmpeg encode — run on a worker thread so
// they don't block the UI either. 640×360 @ 30 fps, H.264 + AAC.
void App::exportVideo(const std::string& filePath) {
    namespace fs = std::filesystem;
    if (m_videoExport) {
        m_toastManager.show("Video export already in progress…",
                            2.0f, ui::ToastManager::Severity::Info);
        return;
    }
    const double bpm        = std::max(1.0, m_audioEngine.transport().bpm());
    const double sampleRate = std::max(1.0, m_audioEngine.sampleRate());
    // Stop at the last actual clip; arrangementLength() includes a
    // 16-beat tail so generated/captured songs don't cut off effects.
    // Rendering that tail as video is pure dead air.
    double lengthBeats = m_project.arrangementContentEnd();
    if (lengthBeats <= 0.0) lengthBeats = m_project.arrangementLength();
    if (lengthBeats <= 0.0) {
        m_toastManager.show("Nothing on the arrangement timeline to export",
                            2.5f, ui::ToastManager::Severity::Info);
        return;
    }
    constexpr int kFps = 30;
    const double lengthSec = lengthBeats * 60.0 / bpm;
    const int totalFrames = std::max(1, static_cast<int>(std::ceil(lengthSec * kFps)));

    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path() /
        ("yawn_vexport_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    std::string outPath = filePath;
    if (outPath.size() < 4 || outPath.substr(outPath.size() - 4) != ".mp4")
        outPath += ".mp4";
    LOG_INFO("VideoExport", "Rendering %d frames (%.1fs @ %d fps) → %s",
             totalFrames, lengthSec, kFps, outPath.c_str());

    // Force arrangement playback on for the bounce (engine, for audio; project
    // flag, which the visual poller reads). Remember prior state to restore.
    const int nTracks = m_project.numTracks();
    std::vector<uint8_t> restoreArr(static_cast<size_t>(nTracks), 0);
    for (int t = 0; t < nTracks; ++t) {
        restoreArr[t] = m_project.track(t).arrangementActive ? 1 : 0;
        const bool hasArr = !m_project.track(t).arrangementClips.empty();
        m_project.track(t).arrangementActive = hasArr;
        m_audioEngine.sendCommand(audio::SetTrackArrActiveMsg{t, hasArr});
        if (hasArr) syncArrangementClipsToEngine(t);
    }

    // Open the (shared) export dialog in render mode for the progress bar.
    ui::fw2::FwExportDialog::Config cfg;
    cfg.arrangementLengthBeats = lengthBeats;
    m_exportDialog.open(cfg);          // resets the progress atomics
    m_exportDialog.setRendering(true);

    // Build the job; pollVideoExport() drives it from here (audio worker first).
    auto& transport = m_audioEngine.transport();
    m_videoExport = std::make_unique<VideoExportJob>();
    auto& j = *m_videoExport;
    j.phase        = VideoExportJob::Phase::Audio;
    j.outPath      = outPath;
    j.tmpDir       = tmp;
    j.wavPath      = tmp / "audio.wav";
    j.frame        = 0;
    j.totalFrames  = totalFrames;
    j.fps          = kFps;
    j.bpm          = bpm;
    j.sampleRate   = sampleRate;
    j.lengthBeats  = lengthBeats;
    j.savedPos     = transport.positionInSamples();
    j.savedPlaying = transport.isPlaying();
    j.restoreArr   = std::move(restoreArr);

    // Hide the live visual output while offline-rendering: otherwise the
    // preview window visibly flashes through every scene/shader switch
    // while the export dialog (behind it) appears stalled.
    j.savedOutputVisible = m_visualEngine.isOutputVisible();
    m_visualEngine.setOutputVisible(false);
}

// Main-thread state machine, called once per frame while a job is live.
// Audio bounce (worker) → frame render (main thread, sliced) → ffmpeg (worker).
void App::pollVideoExport() {
    namespace fs = std::filesystem;
    if (!m_videoExport) return;
    VideoExportJob& j = *m_videoExport;
    audio::RenderProgress& progress = m_exportDialog.progress();
    const bool cancel = progress.cancelled.load();

    switch (j.phase) {
    // ── Phase 1: bounce the arrangement audio on a worker thread ──────────
    case VideoExportJob::Phase::Audio: {
        if (!j.workerLaunched) {
            j.workerLaunched = true;
            j.workerDone.store(false);
            VideoExportJob* job = &j;
            j.worker = std::thread([this, job]() {
                audio::RenderConfig rc;
                rc.startBeat = 0.0; rc.endBeat = job->lengthBeats;
                rc.targetSampleRate = static_cast<int>(job->sampleRate);
                rc.channels = 2;
                // Drive macro/LFO modulation per render block so the bounced
                // audio carries the same modulation as live playback.
                const double bpm = job->bpm;
                auto buf = audio::OfflineRenderer::render(m_audioEngine, rc, job->audioProg,
                    [this, bpm](double beat) {
                        applyAudioMacroModulation(beat, beat * 60.0 / bpm);
                    });
                job->haveAudio = buf && !job->audioProg.cancelled.load() &&
                    util::saveAudioBuffer(job->wavPath.string(), *buf,
                                          static_cast<int>(job->sampleRate));
                job->workerDone.store(true);
            });
        }
        // Forward cancellation into the bounce; map its 0–1 into the first 10%.
        j.audioProg.cancelled.store(cancel);
        if (!j.workerDone.load()) {
            progress.fraction.store(0.10f * j.audioProg.fraction.load());
            break;
        }
        if (j.worker.joinable()) j.worker.join();
        j.workerLaunched = false;
        if (cancel) { finalizeVideoExport(false, true); break; }

        // Hand off to the frame render (main thread owns the GL from here).
        auto& transport = m_audioEngine.transport();
        transport.stop();   // we set the position per frame; don't advance it
        m_visualController->resetAllArrangementTracking();
        m_visualEngine.beginOfflineRender();
        j.w = m_visualEngine.compositeWidth();
        j.h = m_visualEngine.compositeHeight();

        // Start ffmpeg reading raw RGBA frames from stdin (+ the bounced WAV
        // for audio). Encoding now overlaps the frame render — no PNG sequence,
        // no separate encode pass.
        {
            char sizeBuf[32];
            std::snprintf(sizeBuf, sizeof(sizeBuf), "%dx%d", j.w, j.h);
            std::vector<std::string> args = {
                "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
                "-f", "rawvideo", "-pixel_format", "rgba",
                "-video_size", sizeBuf, "-framerate", std::to_string(j.fps),
                "-i", "-",
            };
            if (j.haveAudio) { args.push_back("-i"); args.push_back(j.wavPath.string()); }
            args.insert(args.end(), { "-c:v", "libx264", "-pix_fmt", "yuv420p",
                                      "-preset", "veryfast", "-crf", "21" });
            if (j.haveAudio) args.insert(args.end(), { "-c:a", "aac", "-shortest" });
            args.push_back(j.outPath);
            if (!j.pipe.start(args)) {
                m_visualEngine.endOfflineRender();
                finalizeVideoExport(false, false);   // ffmpeg failed to launch
                break;
            }
        }
        j.phase = VideoExportJob::Phase::Frames;
        break;
    }

    // ── Phase 2: render frames on the main thread, sliced by wall-clock ───
    case VideoExportJob::Phase::Frames: {
        if (cancel) {
            m_visualEngine.endOfflineRender();
            j.pipe.finish();
            finalizeVideoExport(false, true);
            break;
        }
        auto& transport = m_audioEngine.transport();
        const auto budgetStart = std::chrono::steady_clock::now();
        static auto lastFrameLog = std::chrono::steady_clock::now();
        const size_t frameBytes = static_cast<size_t>(j.w) * j.h * 4;
        bool pipeBroke = false;
        // Render a slice this UI frame, streaming each frame straight into
        // ffmpeg, then yield so the window stays live.
        while (j.frame < j.totalFrames) {
            const double sec  = static_cast<double>(j.frame) / j.fps;
            const double beat = sec * j.bpm / 60.0;
            transport.setPositionInSamples(static_cast<int64_t>(sec * j.sampleRate));
            pollArrangementVisualPlayback();
            // Re-apply the per-frame visual modulation the main update() loop
            // is skipping during export (it's gated on isVideoExporting): the
            // visual-knob automation lanes and the macro/LFO → shader/chain
            // param mappings. Without these the exported video is frozen at
            // base values (no modulation). Sampled at this frame's synthetic
            // transport position.
            pollVisualKnobAutomation();
            applyMacroMappings();
            m_visualEngine.tick(sec, beat, /*playing*/true);
            if (m_visualEngine.readComposite(j.rgba) &&
                !j.pipe.write(j.rgba.data(), frameBytes)) {
                pipeBroke = true;          // ffmpeg died early
                break;
            }
            ++j.frame;
            // Update per frame, not just per 12 ms slice: a slow shader
            // must not leave the dialog frozen at the phase boundary.
            progress.fraction.store(0.10f + 0.78f *
                static_cast<float>(j.frame) / static_cast<float>(j.totalFrames));
            if ((j.frame % 60) == 0) {
                const auto now = std::chrono::steady_clock::now();
                const double msPerFrame =
                    std::chrono::duration<double, std::milli>(
                        now - lastFrameLog).count() / 60.0;
                lastFrameLog = now;
                LOG_INFO("VideoExport",
                         "  frame %d / %d (%.1f ms/frame)",
                         j.frame, j.totalFrames, msPerFrame);
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - budgetStart).count();
            if (elapsed >= 12) break;   // ~12 ms/frame → keep the UI at speed
        }
        progress.fraction.store(0.10f + 0.78f *
            static_cast<float>(j.frame) / static_cast<float>(j.totalFrames));
        if (pipeBroke) {
            m_visualEngine.endOfflineRender();
            j.pipe.finish();
            finalizeVideoExport(false, false);
            break;
        }
        if (j.frame >= j.totalFrames) {
            m_visualEngine.endOfflineRender();
            j.phase = VideoExportJob::Phase::Encode;
        }
        break;
    }

    // ── Phase 3: close ffmpeg's stdin and let it drain the last frames ────
    // Encoding overlapped the render, so this is just the tail flush. Done on
    // a worker so the wait never blocks the UI.
    case VideoExportJob::Phase::Encode: {
        if (!j.workerLaunched) {
            j.workerLaunched = true;
            j.workerDone.store(false);
            progress.fraction.store(0.90f);
            VideoExportJob* job = &j;
            j.worker = std::thread([job]() {
                const bool ok = job->pipe.finish();   // close stdin + wait
                job->workerOk.store(ok);
                job->workerDone.store(true);
            });
        }
        if (!j.workerDone.load()) { progress.fraction.store(0.96f); break; }
        if (j.worker.joinable()) j.worker.join();
        finalizeVideoExport(j.workerOk.load(), false);
        break;
    }
    }
}

// Restore engine/transport state, clean up, close the dialog and report.
void App::finalizeVideoExport(bool ok, bool cancelled) {
    namespace fs = std::filesystem;
    if (!m_videoExport) return;
    VideoExportJob& j = *m_videoExport;
    if (j.worker.joinable()) j.worker.join();

    // Make sure offline mode is off even if we aborted mid-frame-render.
    m_visualEngine.endOfflineRender();
    std::error_code ec;
    fs::remove_all(j.tmpDir, ec);
    if (!ok || cancelled) fs::remove(j.outPath, ec);   // drop partial output

    // Restore transport + arrangement-active state + visual transitions.
    auto& transport = m_audioEngine.transport();
    transport.setPositionInSamples(j.savedPos);
    if (j.savedPlaying) transport.play();
    const int nTracks = m_project.numTracks();
    for (int t = 0; t < nTracks && t < static_cast<int>(j.restoreArr.size()); ++t) {
        m_project.track(t).arrangementActive = (j.restoreArr[t] != 0);
        m_audioEngine.sendCommand(audio::SetTrackArrActiveMsg{t, j.restoreArr[t] != 0});
    }
    m_visualController->resetAllArrangementTracking();
    m_visualEngine.setOutputVisible(j.savedOutputVisible);

    const std::string fname = fs::path(j.outPath).filename().string();
    m_exportDialog.setRendering(false);
    m_exportDialog.forceClose();
    updateWindowTitle();
    m_videoExport.reset();

    if (cancelled)
        m_toastManager.show("Video export cancelled", 2.5f,
                            ui::ToastManager::Severity::Info);
    else if (ok)
        m_toastManager.show("Exported video: " + fname, 3.5f,
                            ui::ToastManager::Severity::Info);
    else
        m_toastManager.show("Video export failed (is ffmpeg installed?)", 3.5f,
                            ui::ToastManager::Severity::Error);
}

// ---------------------------------------------------------------------------
// Export Audio
// ---------------------------------------------------------------------------

void App::openExportDialog() {
    ui::fw2::FwExportDialog::Config cfg;
    cfg.arrangementLengthBeats = m_project.arrangementLength();
    cfg.loopEnabled = m_audioEngine.transport().isLoopEnabled();
    cfg.loopStartBeats = m_audioEngine.transport().loopStartBeats();
    cfg.loopEndBeats = m_audioEngine.transport().loopEndBeats();
    cfg.sampleRate = static_cast<int>(m_audioEngine.sampleRate());

    m_exportDialog.setOnResult([this](ui::fw2::ExportResult result) {
        if (result == ui::fw2::ExportResult::OK) {
            // Show native save file dialog
            auto& cfg = m_exportDialog.config();
            const char* ext = util::formatExtension(cfg.format);
            LOG_INFO("Export", "Dialog OK, showing save dialog (format: %s)", ext);

            // Store filter data as members so they survive until async callback
            // SDL pattern wants just the extension without dot (e.g. "wav" not "*.wav")
            m_exportFilterDesc = "Audio Files (*";
            m_exportFilterDesc += ext;
            m_exportFilterDesc += ")";
            m_exportFilterPattern = ext + 1; // skip leading dot
            m_exportDefaultName = "export";
            m_exportDefaultName += ext;

            m_exportFilter.name = m_exportFilterDesc.c_str();
            m_exportFilter.pattern = m_exportFilterPattern.c_str();

            SDL_ShowSaveFileDialog(onExportSaveResult, this,
                                   m_mainWindow.getHandle(),
                                   &m_exportFilter, 1, m_exportDefaultName.c_str());
            const char* err = SDL_GetError();
            if (err && err[0])
                LOG_INFO("Export", "SDL_ShowSaveFileDialog error: %s", err);
        }
    });

    m_exportDialog.open(cfg);
}

void App::startExportRender(const std::string& filePath) {
    auto& cfg = m_exportDialog.config();

    // Determine render range
    double startBeat = 0.0;
    double endBeat = m_project.arrangementLength();
    if (cfg.scope == 1) {
        startBeat = cfg.loopStartBeats;
        endBeat = cfg.loopEndBeats;
    }

    // Build render config
    audio::RenderConfig renderCfg;
    renderCfg.startBeat = startBeat;
    renderCfg.endBeat = endBeat;
    renderCfg.targetSampleRate = cfg.sampleRate;
    renderCfg.channels = 2;

    // Ensure file has correct extension
    std::string outPath = filePath;
    const char* ext = util::formatExtension(cfg.format);
    if (outPath.size() < 4 || outPath.substr(outPath.size() - std::strlen(ext)) != ext) {
        outPath += ext;
    }

    // Copy format settings for the thread
    util::ExportFormat format = cfg.format;
    util::BitDepth bitDepth = cfg.bitDepth;
    int sampleRate = cfg.sampleRate;

    // Re-open the dialog in rendering mode
    m_exportDialog.open(m_exportDialog.config());
    m_exportDialog.setRendering(true);

    auto& progress = m_exportDialog.progress();

    // Export is an arrangement bounce. In Session view the arrangement tracks
    // are inactive (processAudio plays the clip launcher instead), so the
    // render would be silent. Force arrangement playback on for the bounce
    // and restore each track's prior state once it's done. We capture the
    // restore flags by value so the render thread only re-sends them (no
    // project reads off the UI thread).
    const int nTracks = m_project.numTracks();
    std::vector<uint8_t> restoreArrActive(static_cast<size_t>(nTracks), 0);
    for (int t = 0; t < nTracks; ++t) {
        restoreArrActive[t] = m_project.track(t).arrangementActive ? 1 : 0;
        const bool hasArr = !m_project.track(t).arrangementClips.empty();
        m_audioEngine.sendCommand(audio::SetTrackArrActiveMsg{t, hasArr});
        if (hasArr) syncArrangementClipsToEngine(t);
    }

    // Launch render on a detached thread. (No per-block macro hook here: this
    // path leaves the main update() loop running applyMacroMappings, so a
    // worker-side push would race it. The blocking video export gates that
    // loop and drives macros from the worker instead — see pollVideoExport.)
    std::thread([this, renderCfg, outPath, format, bitDepth, sampleRate,
                 nTracks, restoreArrActive, &progress]() {
        auto buffer = audio::OfflineRenderer::render(m_audioEngine, renderCfg, progress);

        // Restore each track's arrangement-active state.
        for (int t = 0; t < nTracks; ++t)
            m_audioEngine.sendCommand(
                audio::SetTrackArrActiveMsg{t, restoreArrActive[t] != 0});

        if (buffer && !progress.cancelled.load()) {
            bool ok = util::saveAudioBuffer(outPath, *buffer, sampleRate, format, bitDepth);
            if (!ok) {
                LOG_ERROR("Export", "Failed to write: %s", outPath.c_str());
                progress.failed.store(true);
            } else {
                LOG_INFO("Export", "Written: %s", outPath.c_str());
            }
        }
        progress.done.store(true);
    }).detach();
}

void App::startStemSeparation(int trackIndex, int sceneIndex) {
    if (!transcribe::stemSeparationAvailable()) return;
    if (m_pendingStem && m_pendingStem->active.load() && !m_pendingStem->done.load()) {
        m_toastManager.show("Stem separation already running…", 2.0f,
                            ui::ToastManager::Severity::Info);
        return;
    }
    auto* slot = m_project.getSlot(trackIndex, sceneIndex);
    if (!slot || !slot->audioClip || !slot->audioClip->buffer) return;

    // Keep the source buffer alive for the worker via shared_ptr; both the
    // engine and the worker only READ it, so concurrent access is safe.
    std::shared_ptr<audio::AudioBuffer> buf = slot->audioClip->buffer;
    const double sr = m_audioEngine.sampleRate();
    const std::string base = slot->audioClip->name.empty()
                             ? "Audio" : slot->audioClip->name;

    m_pendingStem = std::make_unique<PendingStem>();
    m_pendingStem->active.store(true);
    m_pendingStem->trackIndex = trackIndex;
    m_pendingStem->sceneIndex = sceneIndex;
    m_pendingStem->baseName   = base;
    PendingStem* ps = m_pendingStem.get();

    m_toastManager.show(
        transcribe::stemModelPresent()
            ? "Stem separation started (a few minutes on CPU; Esc to cancel)…"
            : "Stem separation: downloading model (~170 MB), then separating…",
        4.0f, ui::ToastManager::Severity::Info);

    std::thread([this, ps, buf, sr]() {
        transcribe::StemProgress prog =
            [ps](const std::string& phase, float frac) {
                ps->phase.store(phase == "download" ? 0 : 1);
                ps->fraction.store(frac);
            };
        transcribe::StemOutput out =
            transcribe::separateStems(*buf, sr, prog, ps->cancel);
        ps->output = std::move(out);
        ps->done.store(true, std::memory_order_release);
    }).detach();
}

void App::applyStemResult() {
    if (!m_pendingStem) return;
    PendingStem& ps = *m_pendingStem;
    const transcribe::StemOutput& out = ps.output;

    if (out.cancelled) {
        m_toastManager.show("Stem separation cancelled", 2.5f,
                            ui::ToastManager::Severity::Info);
    } else if (!out.ok) {
        m_toastManager.show(
            "Stem separation failed: " +
                (out.error.empty() ? std::string("unknown") : out.error),
            4.0f, ui::ToastManager::Severity::Warn);
    } else {
        // Snapshot the stems (shared_ptr buffers) so undo/redo can recreate
        // the tracks. createTracks appends one audio track per stem with
        // the stem buffer as its scene clip.
        auto buffers = std::make_shared<std::vector<std::shared_ptr<audio::AudioBuffer>>>();
        auto names   = std::make_shared<std::vector<std::string>>();
        for (size_t s = 0; s < out.stems.size(); ++s) {
            if (!out.stems[s]) continue;
            buffers->push_back(out.stems[s]);
            names->push_back(out.names[s]);
        }
        const std::string base  = ps.baseName;
        const int         scene = ps.sceneIndex;
        const int         count = static_cast<int>(buffers->size());

        auto createTracks = [this, buffers, names, base, scene]() {
            for (size_t s = 0; s < buffers->size(); ++s) {
                const int idx = m_project.numTracks();
                const std::string name = base + " " + (*names)[s];
                m_project.addTrack(name, Track::Type::Audio);
                m_audioEngine.sendCommand(audio::SetTrackTypeMsg{idx, 0});
                auto clip = std::make_unique<audio::Clip>();
                clip->name   = name;
                clip->buffer = (*buffers)[s];
                m_project.setClip(idx, scene, std::move(clip));
            }
            syncTracksToEngine();   // engine learns the new tracks + clips
            markDirty();
        };

        createTracks();

        // Undoable: drop the `count` tracks we appended (they're the last
        // N — same assumption as the Add-Track undo). Redo recreates them.
        m_undoManager.push({
            "Separate Stems",
            [this, count]() {
                for (int i = 0; i < count && m_project.numTracks() > 0; ++i)
                    m_project.removeLastTrack();
                syncTracksToEngine();
                markDirty();
            },
            createTracks,
            ""});

        m_toastManager.show(
            "Stems ready: " + std::to_string(count) + " new tracks (" + base + ")",
            4.0f, ui::ToastManager::Severity::Info);
    }
    m_pendingStem.reset();
}

void App::startPresetGeneration(float alienRatio, bool selectedDeviceOnly) {
    using namespace yawn::presets;
    if (m_genRunning.load()) {
        m_toastManager.show("Preset generation already running…", 2.0f,
                            ui::ToastManager::Severity::Info);
        return;
    }

    GenOptions opt;
    opt.alienNameRatio = alienRatio;
    opt.validate = true;
    opt.sampleRate = m_audioEngine.sampleRate();

    std::vector<GenSpec> catalog;
    if (selectedDeviceOnly) {
        auto* inst = m_audioEngine.instrument(m_selectedTrack);
        if (!inst || !PresetGenerator::isSupported(inst->id())) {
            m_toastManager.show(
                "Selected track's instrument can't be auto-generated",
                3.0f, ui::ToastManager::Severity::Warn);
            return;
        }
        std::string id = inst->id();
        catalog.push_back({id, PresetGenerator::kindOf(id),
                           id == "instrack" ? 40 : 30});
    } else {
        catalog = PresetGenerator::defaultCatalog();
    }

    m_genRunning.store(true);
    m_genFinished.store(false);
    m_toastManager.show("Generating presets… (this takes a few seconds)",
                        2.5f, ui::ToastManager::Severity::Info);

    // Detached worker — the generator builds its OWN device instances
    // via Factory, so it shares no state with the live audio thread.
    // Capture opt/catalog by value so nothing dangles.
    std::thread([this, opt, catalog]() {
        PresetGenerator gen(opt);
        std::vector<GeneratedPreset> results = gen.generateBatch(catalog);
        int valid = 0;
        for (const auto& r : results) if (r.valid) ++valid;
        m_genCount.store(static_cast<int>(results.size()));
        m_genValid.store(valid);
        m_genRunning.store(false);
        m_genFinished.store(true);  // publish last → update() reads counts
    }).detach();
}

#ifdef YAWN_HAS_VST3
#ifdef YAWN_HAS_ARA
void App::syncARAEffectWithTrack(vst3::VST3Effect* fx, int trackIndex) {
    if (!fx || !fx->isARABound()) return;
    if (trackIndex < 0 || trackIndex >= m_project.numTracks()) return;

    const auto& track = m_project.track(trackIndex);
    const double bpm = std::max(20.0, m_audioEngine.transport().bpm());
    const double secPerBeat = 60.0 / bpm;
    const double sr = m_audioEngine.sampleRate();

    std::vector<vst3::ARAClipDescriptor> clips;
    for (size_t i = 0; i < track.arrangementClips.size(); ++i) {
        const auto& ac = track.arrangementClips[i];
        if (ac.type != ArrangementClip::Type::Audio || !ac.audioBuffer) continue;
        vst3::ARAClipDescriptor desc;
        desc.persistentID = "track_" + std::to_string(trackIndex) + "_arr_" + std::to_string(i);
        desc.name = ac.name.empty() ? ("Clip " + std::to_string(i + 1)) : ac.name;
        desc.buffer = ac.audioBuffer;
        desc.sourceSampleRate = sr;
        desc.startInPlaybackSec = ac.startBeat * secPerBeat;
        desc.durationInPlaybackSec = ac.lengthBeats * secPerBeat;
        desc.startInSourceSec = ac.offsetBeats * secPerBeat;
        clips.push_back(std::move(desc));
    }

    // Fallback: if no arrangement clips yet, expose the first audio session clip at t=0
    if (clips.empty()) {
        for (int s = 0; s < m_project.numScenes(); ++s) {
            const auto* slot = m_project.getSlot(trackIndex, s);
            if (slot && slot->audioClip && slot->audioClip->buffer) {
                vst3::ARAClipDescriptor desc;
                desc.persistentID = "track_" + std::to_string(trackIndex) + "_slot_" + std::to_string(s);
                desc.name = slot->audioClip->name.empty() ? "Session Clip" : slot->audioClip->name;
                desc.buffer = slot->audioClip->buffer;
                desc.sourceSampleRate = sr;
                desc.startInPlaybackSec = 0.0;
                desc.durationInPlaybackSec =
                    static_cast<double>(slot->audioClip->buffer->numFrames()) / std::max(1.0, sr);
                desc.startInSourceSec = 0.0;
                clips.push_back(std::move(desc));
                break;
            }
        }
    }

    if (!clips.empty()) {
        fx->syncARAClips(clips, bpm);
    }
}
#endif

void App::openVST3Editor(vst3::VST3PluginInstance* instance,
                         const std::string& modulePath,
                         const std::string& classID,
                         const std::string& title) {
    if (!instance) {
        LOG_WARN("VST3", "openVST3Editor: null instance");
        return;
    }
    for (auto& ed : m_vst3Editors) {
        if (ed && ed->isOpen() && ed->instance() == instance) {
            LOG_INFO("VST3", "Editor already open for '%s'", title.c_str());
            return;
        }
    }
    LOG_INFO("VST3", "Opening editor for '%s'", title.c_str());
    auto editor = std::make_unique<vst3::VST3EditorWindow>();
    editor->onTransportPlay = [this]() {
        m_audioEngine.sendCommand(audio::TransportPlayMsg{});
    };
    editor->onTransportStop = [this]() {
        m_audioEngine.sendCommand(audio::TransportStopMsg{});
    };
    editor->onTransportSeek = [this](double timeSec) {
        int64_t samples = static_cast<int64_t>(
            std::max(0.0, timeSec) * m_audioEngine.sampleRate());
        m_audioEngine.sendCommand(audio::TransportSetPositionMsg{samples});
    };
    if (editor->open(instance, modulePath, classID, title)) {
        m_vst3Editors.push_back(std::move(editor));
    } else {
        LOG_ERROR("VST3", "Failed to open editor for '%s'", title.c_str());
    }
}
#endif

} // namespace yawn
