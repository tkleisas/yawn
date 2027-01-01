# ARA2 Hosting & Out-of-Process Pipe Bridge

YAWN supports **ARA2 (Audio Random Access 2)** for VST3 audio effect plugins (such as **BokontepVSingerVST**, Melodyne, VocAlign, and Synthesizer V Studio) via Celemony's Apache-2.0 `ARA_SDK`.

---

## Why ARA2 Is Needed

A standard VST3 audio effect only receives live audio blocks one buffer at a time inside `IAudioProcessor::process()`. It has no visibility into the DAW's timeline, clips, or audio ahead of the playhead — forcing pitch/time editors to rely on a manual **Transfer / Capture** pass where the user plays the entire track in real time just to copy audio into the plugin.

With **ARA2**, YAWN exposes a track's audio clips directly to the plugin:
- **Zero Transfer step:** Adding an ARA2 plugin to a track immediately hands its arrangement audio clips (or first session clip) to the plugin for analysis.
- **Timeline-locked rendering:** The plugin renders edited audio locked to YAWN's exact playback position (`PlaybackRegion`s).
- **Non-destructive archive persistence:** All vocal/pitch edits are serialized through ARA2 archiving (`storeObjectsToArchive` / `restoreObjectsFromArchive`).

---

## In-Process Host Architecture (`src/vst3/ARAHost.h/.cpp`)

1. **Detection & Spec-Compliant Binding (`VST3PluginInstance::create`):**
   - After `component->initialize()` and `initBusInfo()`, and **strictly before** `setupProcessing()` and `setActive(true)` (as required by the ARA2 VST3 specification), `ARAHost::tryBind()` queries `ARA::IPlugInEntryPoint` / `ARA::IPlugInEntryPoint2` on `IComponent`.
   - If present, YAWN initializes the `ARAFactory`, creates the plugin's `ARADocumentControllerInstance`, and binds the component with `PlaybackRenderer | EditorRenderer | EditorView` roles.
   - Non-ARA VST3 plugins return `nullptr` and continue loading normally.
   - `VST3Effect` appends `[ARA2]` to the device display name when bound.

2. **Host Interfaces Provided to Plugins:**
   - **`ARAAudioAccessControllerInterface`:** Serves planar 32-bit float or 64-bit double samples directly from YAWN's `audio::AudioBuffer`s on demand (`createAudioReaderForSource`, `readAudioSamples`, `destroyAudioReader`).
   - **`ARAArchivingControllerInterface`:** Reads and writes in-memory ARA2 archive blobs (`getArchiveSize`, `readBytesFromArchive`, `writeBytesToArchive`).

3. **Automatic Track Clip Sync (`App::syncARAEffectWithTrack`):**
   - Whenever an ARA2 `VST3Effect` is added to a track or its editor is opened, YAWN collects the track's `ArrangementClip::Type::Audio` clips (falling back to the first audio session clip if no arrangement clips exist) and calls `ARAHost::syncClips(clips, bpm)`.
   - Inside `beginEditing()` / `endEditing()`, `ARAHost` builds the ARA2 model graph (`MusicalContext` → `RegionSequence` → `AudioSource` → `AudioModification` → `PlaybackRegion`), enables sample access (`enableAudioSourceSamplesAccess`), and attaches each `PlaybackRegion` to the bound `PlaybackRenderer` and `EditorRenderer`.

---

## Why the Out-of-Process Pipe Bridge Is Needed

YAWN intentionally runs third-party VST3 native editor UIs in a separate subprocess (**`yawn_vst3_host`**) to isolate JUCE/Win32/X11 plugin message hooks from YAWN's SDL3 event loop.

Because the audio processor (`YAWN`) and the editor UI (`yawn_vst3_host`) live in **two separate OS processes**, they cannot share an in-memory `ARADocumentController` pointer directly. Without a bridge, edits made in the editor window would not reach the ARA2 `PlaybackRenderer` in YAWN's audio engine.

### Pipe Bridge Protocol (`VST3EditorWindow` ↔ `VST3EditorHost`)

Both `YAWN` and `yawn_vst3_host` link `src/vst3/ARAHost.cpp` and synchronize over the existing stdin/stdout IPC pipe:

1. **Host → Editor (on editor open, `VST3EditorWindow::sendInitialState`):**
   - For each synced clip in `ARAHost::syncedClips()`, YAWN writes the clip's planar float32 samples to a temporary `.yara` file (`ARAHost::writeRawClipFile`) to avoid hex-encoding multi-megabyte audio over the pipe.
   - Sends `ARACLIP <id> <sampleRate> <startSec> <durSec> <srcStartSec> <rawPath>\n` for each clip.
   - Sends `ARASYNC <bpm>\n`, triggering `g_araHost->syncClips(...)` in `yawn_vst3_host`.
   - Calls `storeArchive()` on YAWN's processor and sends `ARASTATE <hex>\n` so the editor opens with all existing pitch/time edits intact.
   - Temporary `.yara` files are automatically deleted when `VST3EditorWindow::close()` runs.

2. **Editor → Host (live edits & on close, `VST3EditorHost` → `VST3EditorWindow::processLine`):**
   - `yawn_vst3_host` binds its own `ARAHost` on the editor's `IComponent` before `createView()`.
   - Every ~250 ms (and once more before shutdown), `yawn_vst3_host` calls `g_araHost->storeArchive()`, diffs it against `g_lastSentAraState`, and whenever edits changed, sends `ARASTATE <hex>\n` back to YAWN.
   - `VST3EditorWindow::processLine()` decodes `ARASTATE` and calls `m_instance->araHost()->restoreArchive(data)` on YAWN's real audio processor so pitch/time/lyric edits take effect live in YAWN's audio engine.

---

## Build Configuration & Testing

- **CMake options** (in root `CMakeLists.txt`):
  - `YAWN_ARA` (`ON` by default when `YAWN_VST3` is `ON`) — defines `YAWN_HAS_ARA=1`.
  - `YAWN_ARA_SDK_DIR` — optional path to a local `Celemony/ARA_SDK` checkout; otherwise fetched automatically via `FetchContent` (`releases/2.2.0`).
- **Integration test:** `tests/test_ARAHost.cpp` (`ARAHostTest.BindSyncRenderAndArchiveBokontepVSinger`) loads `BokontepVSinger.vst3`, verifies ARA2 binding, clip sync, sample readback, archive round-trip, and live audio rendering:
  ```bash
  ./build/bin/yawn_tests --gtest_filter="ARAHostTest.*"
  ```
