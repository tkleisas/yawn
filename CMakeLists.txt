cmake_minimum_required(VERSION 3.24)

# ── Version from git tag (configure-time) ─────────────────────────────
# Reads the latest 'vX.Y.Z' tag so the project version always matches
# the most recent release. Falls back to the hard-coded default when
# git isn't available or no tags exist (e.g. tarball builds).
set(YAWN_VERSION_DEFAULT "0.89.6")
set(YAWN_VERSION "${YAWN_VERSION_DEFAULT}")
execute_process(
    COMMAND git describe --tags --abbrev=0
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE YAWN_GIT_TAG
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE YAWN_GIT_RESULT
)
if(YAWN_GIT_RESULT EQUAL 0 AND YAWN_GIT_TAG MATCHES "^v?([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    set(YAWN_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
    message(STATUS "Version from git tag: ${YAWN_GIT_TAG} → ${YAWN_VERSION}")
else()
    message(STATUS "Version: ${YAWN_VERSION} (no matching git tag found)")
endif()

project(YAWN
    VERSION "${YAWN_VERSION}"
    DESCRIPTION "Yet Another Audio Workstation New"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

function(yawn_set_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4
            # ── Style/conversion noise we accept ──
            /wd4244    # conversion may lose data (float/double promotion noise)
            /wd4267    # size_t → int conversion (size() return values)
            /wd4100    # unreferenced formal parameter
            /wd4456    # declaration shadows previous local (vendored minimp3 etc.)
            /wd4996    # CRT secure-function deprecation (Microsoft-specific noise)
            /wd4324    # structure padded due to alignment specifier (informational)
            # ── Promote-to-error: silent-runtime-bug warnings ──
            # /we<N> turns warning N into an error. These are the warnings
            # whose payload is "this code is unconditionally broken" — not
            # style nits. Letting them sit in the build output is what hid
            # the recursive-on-all-paths fileNameFromPath stack overflow
            # for an unknown number of versions. If you trip one of these
            # during development, fix the code — don't add another /wd.
            /we4716    # function must return a value
            /we4715    # not all control paths return a value
            /we4717    # function will cause runtime stack overflow (always-recursive)
            /we4172    # returning address of local variable or temporary
            /we4533    # initialization of '<var>' skipped by 'goto'
            /we4701    # potentially uninitialized local variable used
        )
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra
            -Wno-unused-parameter
            # Counterpart promote-to-error set for gcc/clang.
            -Werror=return-type            # missing return value
            -Werror=return-local-addr      # returning addr of local
            -Werror=uninitialized          # potentially uninitialized local
        )
        # -Winfinite-recursion is Clang-only: GCC accepts the flag
        # without implementing the warning, so the "always-recursive →
        # error" gate was silently inert on the Linux (GCC) CI build.
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${target} PRIVATE
                -Werror=infinite-recursion) # always-recursive function
        endif()
        # A sanitizer build perturbs the optimizer enough to trip spurious
        # -Wmaybe-uninitialized in libstdc++ (<regex> / std::function), which
        # -Werror=uninitialized then promotes to an error. Relax just that
        # one warning when sanitizing so diagnostic builds compile. Appended
        # after the block above so it wins on the command line. No effect on
        # normal (non-sanitizer) builds.
        if(CMAKE_CXX_FLAGS MATCHES "fsanitize")
            target_compile_options(${target} PRIVATE -Wno-error=maybe-uninitialized)
        endif()
    endif()
endfunction()

# Workaround for older dependencies with outdated cmake_minimum_required
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "Minimum CMake policy version")

# Output directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# Fetch dependencies
include(cmake/Dependencies.cmake)

# Generate Version.h at build time (embeds git hash)
set(GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GENERATED_DIR}")
add_custom_target(generate_version ALL
    COMMAND ${CMAKE_COMMAND}
        -DVERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        -DVERSION_MINOR=${PROJECT_VERSION_MINOR}
        -DVERSION_PATCH=${PROJECT_VERSION_PATCH}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DOUTPUT_DIR=${GENERATED_DIR}
        -P ${CMAKE_SOURCE_DIR}/cmake/GenerateVersion.cmake
    COMMENT "Generating Version.h"
)

# SQLite3 amalgamation (vendored)
add_library(sqlite3 STATIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3/sqlite3.c)
target_include_directories(sqlite3 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3)
if(MSVC)
    target_compile_definitions(sqlite3 PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# ── FFmpeg (video playback) ──────────────────────────────────────────────
#
# Two detection routes:
#   1) pkg-config — typical on Linux. Produces PkgConfig::FFMPEG
#      (libavcodec/avformat/avutil/swscale). On POSIX the libraries are
#      NOT linked: src/visual/FfmpegShim.cpp dlopen()s them at runtime by
#      soname family, so the binary starts on hosts with a different (or
#      no) FFmpeg. pkg-config supplies headers only in that case.
#   2) Manual detection fallback — picks up prebuilt FFmpeg via FFMPEG_ROOT.
#      Linked at build time (Windows; DLLs are bundled in the release).
#
# YAWN_HAS_VIDEO / YAWN_HAS_AVDEVICE gate the video code paths so builds
# without ffmpeg headers still work; on POSIX the same features degrade at
# RUNTIME (toast + graceful failure) when the libraries aren't loadable.
# The manual fallback (2) matches the BtbN prebuilt layout used in CI.
set(YAWN_HAS_VIDEO 0)
set(YAWN_HAS_AVDEVICE 0)
set(YAWN_FFMPEG_TARGET "")
set(YAWN_FFMPEG_AVDEVICE_TARGET "")

find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET
        libavcodec libavformat libavutil libswscale)
    if(FFMPEG_FOUND)
        set(YAWN_HAS_VIDEO 1)
        set(YAWN_FFMPEG_TARGET PkgConfig::FFMPEG)
        message(STATUS "FFmpeg found via pkg-config — video track support enabled")
    endif()
    # libavdevice is optional — without it, network URLs (rtsp/http) still
    # work but OS capture URLs (v4l2, avfoundation, dshow) don't resolve.
    pkg_check_modules(FFMPEG_AVDEVICE QUIET IMPORTED_TARGET libavdevice)
    if(FFMPEG_AVDEVICE_FOUND)
        set(YAWN_HAS_AVDEVICE 1)
        set(YAWN_FFMPEG_AVDEVICE_TARGET PkgConfig::FFMPEG_AVDEVICE)
        message(STATUS "libavdevice found via pkg-config — live device capture enabled")
    endif()
endif()

# Manual detection fallback — picks up prebuilt FFmpeg via FFMPEG_ROOT.
if(NOT YAWN_HAS_VIDEO)
    if(NOT DEFINED FFMPEG_ROOT AND DEFINED ENV{FFMPEG_ROOT})
        set(FFMPEG_ROOT "$ENV{FFMPEG_ROOT}" CACHE PATH "FFmpeg install root")
    endif()
    if(FFMPEG_ROOT)
        find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h
            HINTS ${FFMPEG_ROOT}
            PATH_SUFFIXES include
            NO_DEFAULT_PATH)
        find_library(FFMPEG_avcodec  NAMES avcodec  HINTS ${FFMPEG_ROOT} PATH_SUFFIXES lib NO_DEFAULT_PATH)
        find_library(FFMPEG_avformat NAMES avformat HINTS ${FFMPEG_ROOT} PATH_SUFFIXES lib NO_DEFAULT_PATH)
        find_library(FFMPEG_avutil   NAMES avutil   HINTS ${FFMPEG_ROOT} PATH_SUFFIXES lib NO_DEFAULT_PATH)
        find_library(FFMPEG_swscale  NAMES swscale  HINTS ${FFMPEG_ROOT} PATH_SUFFIXES lib NO_DEFAULT_PATH)
        if(FFMPEG_INCLUDE_DIR AND FFMPEG_avcodec AND FFMPEG_avformat
           AND FFMPEG_avutil AND FFMPEG_swscale)
            add_library(yawn_ffmpeg INTERFACE)
            target_include_directories(yawn_ffmpeg INTERFACE ${FFMPEG_INCLUDE_DIR})
            target_link_libraries(yawn_ffmpeg INTERFACE
                ${FFMPEG_avcodec} ${FFMPEG_avformat}
                ${FFMPEG_avutil}  ${FFMPEG_swscale})
            set(YAWN_HAS_VIDEO 1)
            set(YAWN_FFMPEG_TARGET yawn_ffmpeg)
            message(STATUS "FFmpeg found via FFMPEG_ROOT=${FFMPEG_ROOT} — video track support enabled")

            # libavdevice is a separate component.
            find_library(FFMPEG_avdevice NAMES avdevice
                HINTS ${FFMPEG_ROOT} PATH_SUFFIXES lib NO_DEFAULT_PATH)
            if(FFMPEG_avdevice)
                add_library(yawn_ffmpeg_avdevice INTERFACE)
                target_link_libraries(yawn_ffmpeg_avdevice INTERFACE ${FFMPEG_avdevice})
                set(YAWN_HAS_AVDEVICE 1)
                set(YAWN_FFMPEG_AVDEVICE_TARGET yawn_ffmpeg_avdevice)
                message(STATUS "libavdevice found via FFMPEG_ROOT — live device capture enabled")
            endif()
        else()
            message(WARNING "FFMPEG_ROOT=${FFMPEG_ROOT} set but headers/libs not found")
        endif()
    endif()
endif()

if(NOT YAWN_HAS_VIDEO)
    message(STATUS "FFmpeg NOT found — video track support disabled")
endif()
if(NOT YAWN_HAS_AVDEVICE)
    message(STATUS "libavdevice NOT found — live capture disabled "
                   "(network URLs still work)")
endif()

# Lua 5.4 (vendored)
file(GLOB LUA54_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua54/*.c)
list(FILTER LUA54_SOURCES EXCLUDE REGEX "(lua|luac)\\.c$")
add_library(lua54 STATIC ${LUA54_SOURCES})
target_include_directories(lua54 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua54)
if(MSVC)
    target_compile_definitions(lua54 PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# ────────────────────────────────────────────────────────────────────
# NAM (Neural Amp Modeler Core) — wrapped as a YAWN-built static lib.
# NAM's own CMake doesn't expose a clean library target (its tools/
# subdirectory builds executables that link the source files directly)
# so we glob the .cpp files ourselves and apply the include paths /
# compile flags it needs:
#   * Eigen headers from the separate FetchContent above
#   * json.hpp shim (third_party/nam_shim/) so NAM's `#include
#     "json.hpp"` lands on YAWN's nlohmann::json
#   * NAM's own NAM/ root (so `#include "activations.h"` etc. resolve)
#   * C++20 (NAM uses C++20 features; YAWN's default is C++17 — we
#     scope the C++20 to this target only, the rest of the build
#     stays on C++17)
#   * NAM_ENABLE_A2_FAST defined per upstream default
# ────────────────────────────────────────────────────────────────────
if(YAWN_HAS_NAM)
    file(GLOB NAM_SOURCES
        ${neural_amp_modeler_core_SOURCE_DIR}/NAM/*.cpp
        ${neural_amp_modeler_core_SOURCE_DIR}/NAM/wavenet/*.cpp
    )
    if(NAM_SOURCES)
        add_library(nam STATIC ${NAM_SOURCES})
        set_target_properties(nam PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED YES
            CXX_EXTENSIONS NO
        )
        target_include_directories(nam PUBLIC
            ${neural_amp_modeler_core_SOURCE_DIR}
            ${neural_amp_modeler_core_SOURCE_DIR}/NAM
            ${eigen_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nam_shim
        )
        target_link_libraries(nam PUBLIC nlohmann_json::nlohmann_json)
        # NAM_SAMPLE_FLOAT switches NAM_SAMPLE typedef from double
        # to float. YAWN audio is float; using float natively
        # avoids per-block double↔float conversion in the
        # NeuralAmp::process hot loop.
        target_compile_definitions(nam PUBLIC NAM_ENABLE_A2_FAST NAM_SAMPLE_FLOAT)
        if(WIN32)
            target_compile_definitions(nam PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        endif()
        if(MSVC)
            # NAM has lots of conversion / signed-vs-unsigned noise
            # under /W4. Keep it from polluting YAWN's warning gate.
            target_compile_options(nam PRIVATE /W0)
        endif()
    else()
        message(WARNING "YAWN_HAS_NAM is ON but no NAM sources found "
                "(${neural_amp_modeler_core_SOURCE_DIR}/NAM/*.cpp empty). "
                "Disabling NAM support.")
        set(YAWN_HAS_NAM OFF CACHE BOOL "" FORCE)
    endif()
endif()

# Basic Pitch (Spotify) audio-to-MIDI — vendored MIT C++ port adapted
# from sevagh/basicpitch.cpp (third_party/basicpitch/). Built as its own
# C++20 static lib: it uses <ranges> + Eigen's unsupported Tensor module
# + ONNX Runtime. A plain-struct facade (bp_api.h) keeps all of that out
# of the rest of YAWN (which stays C++17), mirroring the NAM split. The
# 226 KB ONNX model is embedded (basic_pitch_model.h) so there's no
# runtime asset path to resolve.
if(YAWN_HAS_BASIC_PITCH)
    add_library(basicpitch STATIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/basicpitch/ort_inference.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/basicpitch/midi_notes.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/basicpitch/bp_api.cpp)
    set_target_properties(basicpitch PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON)
    target_include_directories(basicpitch
        PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/basicpitch
        PRIVATE ${eigen_SOURCE_DIR} ${ORT_INCLUDE_DIR})
    target_link_libraries(basicpitch PRIVATE ${ORT_SHARED_LIB})
    # Vendored third-party code — silence its warnings. /bigobj on MSVC:
    # the embedded 230 KB model array + Eigen Tensor TUs blow the default
    # object-section limit (the main exe already uses it).
    if(MSVC)
        # /W0 matches the `nam` lib's treatment of vendored code; /bigobj
        # for the embedded model array + Eigen Tensor TUs.
        target_compile_options(basicpitch PRIVATE /W0 /bigobj)
    else()
        target_compile_options(basicpitch PRIVATE -w)
    endif()
endif()

# Demucs v4 stem separation — vendored MIT C++ port adapted from
# sevagh/demucs.onnx (third_party/demucs/). C++17 static lib (Eigen +
# ONNX Runtime); a plain-struct facade (demucs_api.h) keeps Eigen/ORT out
# of the rest of YAWN. The ~170 MB model is NOT bundled — it's downloaded
# on demand at runtime (see src/transcribe/StemSeparation.cpp).
if(YAWN_HAS_STEM_SEPARATION)
    add_library(demucs STATIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/demucs/dsp.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/demucs/model_apply.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/demucs/model_inference.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/demucs/demucs_api.cpp)
    set_target_properties(demucs PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON)
    target_include_directories(demucs
        PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/demucs
        PRIVATE ${eigen_SOURCE_DIR} ${ORT_INCLUDE_DIR})
    target_link_libraries(demucs PRIVATE ${ORT_SHARED_LIB})
    if(MSVC)
        target_compile_options(demucs PRIVATE /W0 /bigobj)
    else()
        target_compile_options(demucs PRIVATE -w)
    endif()
endif()

# Collect sources (CONFIGURE_DEPENDS: re-glob on build so a newly
# added .cpp is picked up without a manual re-configure)
file(GLOB_RECURSE YAWN_SOURCES CONFIGURE_DEPENDS
    src/*.cpp
    src/*.c
)

# Core library — non-UI code (audio, midi, instruments, effects, util)
# Linked by both main executable and test executable
set(YAWN_CORE_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/AudioEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/ArrangementPlayback.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/AutoSampler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/ClipEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/Mixer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/MidiClipEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/OfflineRenderer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/Prerender.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/util/FileIO.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/util/MidiFileIO.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/util/ProjectSerializer.cpp
    # Line-based TCP server (UI command channel) — UI-free, loopback
    # only, so tests can drive it over real sockets.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/util/TcpLineServer.cpp
    # stb_image single-TU implementation. Lives in yawn_core so every
    # downstream binary (main exe, tests, tinygltf impl) resolves the
    # stbi_* symbols without needing its own dedicated TU.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/util/stb_image_impl.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/presets/PresetManager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/presets/PresetGenerator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/presets/PresetNameGenerator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/presets/MidiLoopManager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/presets/DrumPatterns.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/presets/MelodicPatterns.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/presets/DrumKits.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/library/LibraryDatabase.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/library/LibraryScanner.cpp
    # Slim-API stub — delegates to the main exe's VisualEngine when
    # linked into YAWN, safely no-ops in the test binary.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/VisualEngineAPI.cpp
    # Video import logic (POSIX fork+exec ffmpeg). Windows gets a stub
    # inside the .cpp. No SDL/GL deps, safe for yawn_core.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/VideoImporter.cpp
    # UI framework v2 — design-doc-driven rewrite; coexists with v1.
    # No GL deps in these TUs — pure layout/measure/event/cache logic.
    # Widgets that do paint link against the renderer in the main exe
    # (see Fw2Painters.cpp, below, added to YAWN only).
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/UIContext.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Theme.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Widget.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Fader.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/FlexBox.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Label.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Button.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Painter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/LayerStack.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/DropDown.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Tooltip.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/ContextMenu.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Dialog.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/DragManager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Toggle.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Checkbox.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Knob.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Pan.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/StepSelector.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Crossfader.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/ScrollBar.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Meter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/NumberInput.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/TextInput.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/MenuBar.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/ProgressBar.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/RadioGroup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/Stack.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/FwGrid.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/ScrollView.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/TabView.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/framework/v2/SplitView.cpp
    # Instruments (implementations split from headers)
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/GranularSynth.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/DrumSlop.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/Vocoder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/WavetableSynth.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/SubtractiveSynth.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/KarplusStrong.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/Sampler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/FMSynth.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/InstrumentRack.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/DrumRack.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/Multisampler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/DrumSynth.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/StringMachine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/DrawbarOrgan.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/ElectricPiano.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/PolivoksSynth.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/instruments/BokontepPiano.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/NeuralAmp.cpp
    # Audio effects (implementations split from headers)
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Reverb.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/PlateReverb.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/MultiReverb.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Delay.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/MultiDelay.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/EQ.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Compressor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Filter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Chorus.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Distortion.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/TapeEmulation.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/AmpSimulator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Tuner.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Oscilloscope.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/SpectrumAnalyzer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/effects/Limiter.cpp
    # MIDI effects (implementations split from headers)
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/Arpeggiator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/Chord.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/Scale.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/NoteLength.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/VelocityEffect.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/MidiRandom.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/MidiPitch.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/LFO.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/MidiEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/RtpMidiReceiver.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/MidiMapping.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi/MidiMonitorBuffer.cpp
    # Automation engine (implementation split from header)
    ${CMAKE_CURRENT_SOURCE_DIR}/src/automation/AutomationEngine.cpp
    # Live-coding layer (docs/live-coding.md): scheduler, Lua engine,
    # manager, declarative song layer. Lua-link is unconditional below —
    # no GL/SDL deps here.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/livecode/LiveCodeScheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/livecode/LiveCodeEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/livecode/LiveCodeManager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/livecode/LiveCodeSong.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/livecode/PatternParse.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/livecode/LiveCodeBuffers.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/livecode/PrerenderManager.cpp
    # Generative song layer — sandboxed Lua composition host + validation.
    # Lua is linked unconditionally below; no GL/audio deps here.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/generate/GeneratorEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/generate/GeneratorParamBus.h
    ${CMAKE_CURRENT_SOURCE_DIR}/src/generate/SongCommitter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/generate/GeneratorPreset.cpp
    # Audio subsystem (implementations split from headers)
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/TimeStretcher.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/Transport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/Metronome.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/TransientDetector.cpp
)
# VST3 hosting sources (conditional)
if(YAWN_VST3)
    list(APPEND YAWN_CORE_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vst3/VST3Host.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vst3/VST3Scanner.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vst3/VST3Instrument.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vst3/VST3Effect.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vst3/VST3EditorWindow.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vst3/ARAHost.cpp
    )
endif()
# 3D model loader (tinygltf single-TU impl). No GL deps — safe for
# yawn_core; M3DRenderer (G.3) lives in the main exe with the GL code.
if(YAWN_HAS_MODEL3D)
    list(APPEND YAWN_CORE_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/gltf/tinygltf_impl.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/gltf/M3DModel.cpp
        # Lua scene-script glue. No GL deps; just Lua + stdlib.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/gltf/M3DSceneScript.cpp
    )
endif()

# Ableton Link source
if(YAWN_HAS_LINK)
    list(APPEND YAWN_CORE_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/link/LinkManager.cpp
    )
endif()

add_library(yawn_core STATIC ${YAWN_CORE_SOURCES})
yawn_set_warnings(yawn_core)
target_precompile_headers(yawn_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/pch/yawn_core_pch.h)
target_include_directories(yawn_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/signalsmith-stretch
    ${minimp3_SOURCE_DIR}
    # stb lives in yawn_core now so stb_image_impl.cpp (and any
    # consumer) can find stb_image.h without platform-specific paths.
    ${stb_SOURCE_DIR}
)
target_compile_definitions(yawn_core PUBLIC YAWN_CORE_BUILD)

# Lua 5.4 — the live-coding layer (src/livecode) uses it unconditionally
# (the controller layer links from the exe; M3DSceneScript under MODEL3D).
target_link_libraries(yawn_core PUBLIC lua54)

# TcpLineServer uses winsock2 on Windows; PUBLIC so the test binary
# (which links yawn_core and opens its own client sockets) gets it too.
if(WIN32)
    target_link_libraries(yawn_core PUBLIC ws2_32)
endif()

target_link_libraries(yawn_core PUBLIC
    PortAudio
    sndfile
    rtmidi
    nlohmann_json::nlohmann_json
    sqlite3
    FLAC
    ogg
    vorbis
    vorbisenc
)

# VST3 hosting support (conditional)
if(YAWN_VST3)
    target_link_libraries(yawn_core PUBLIC vst3_hosting)
    target_compile_definitions(yawn_core PUBLIC YAWN_HAS_VST3=1)

    option(YAWN_ARA "Enable ARA2 hosting for VST3 plugins" ON)
    if(YAWN_ARA)
        set(_DEFAULT_YAWN_ARA_SDK "${CMAKE_CURRENT_SOURCE_DIR}/../BokontepVSingerVST/build/_deps/ara_sdk-src")
        if(NOT EXISTS "${_DEFAULT_YAWN_ARA_SDK}/ARA_API/ARAInterface.h")
            set(_DEFAULT_YAWN_ARA_SDK "")
        endif()
        set(YAWN_ARA_SDK_DIR "${_DEFAULT_YAWN_ARA_SDK}" CACHE PATH "Path to Celemony ARA_SDK")
        if(NOT YAWN_ARA_SDK_DIR OR NOT EXISTS "${YAWN_ARA_SDK_DIR}/ARA_API/ARAInterface.h")
            FetchContent_Declare(
                yawn_ara_sdk
                GIT_REPOSITORY https://github.com/Celemony/ARA_SDK.git
                GIT_TAG releases/2.2.0
                GIT_SHALLOW TRUE
            )
            FetchContent_MakeAvailable(yawn_ara_sdk)
            set(YAWN_ARA_SDK_DIR "${yawn_ara_sdk_SOURCE_DIR}")
        endif()
        message(STATUS "YAWN: ARA2 hosting enabled (ARA_SDK = ${YAWN_ARA_SDK_DIR})")
        target_include_directories(yawn_core PUBLIC "${YAWN_ARA_SDK_DIR}")
        target_compile_definitions(yawn_core PUBLIC YAWN_HAS_ARA=1)
    endif()
endif()

# NAM (Neural Amp Modeler) link — only when YAWN_HAS_NAM resolved.
# NeuralAmp.cpp is the only TU that includes <NAM/...> headers.
# Compile JUST that file as C++20 (NAM requires C++20; the rest of
# yawn_core stays C++17). PUBLIC YAWN_HAS_NAM define lets the
# header & the .cpp branch on the feature without leaking NAM
# headers anywhere else in the build.
if(YAWN_HAS_NAM AND TARGET nam)
    # Force-link the whole nam library — MSVC's function-level
    # dead-code-elimination strips nam::get_dsp even when
    # NeuralAmp.obj clearly references it (only anonymous-namespace
    # internals get pulled in, leaving the public API silently
    # missing). gcc/clang's --gc-sections behaviour is less
    # aggressive but for cross-platform consistency we apply
    # WHOLE_ARCHIVE everywhere via CMake 3.24's portable
    # $<LINK_LIBRARY:WHOLE_ARCHIVE,...> generator expression — it
    # expands to /WHOLEARCHIVE:nam.lib on MSVC and
    # -Wl,--whole-archive ... -Wl,--no-whole-archive on
    # gcc/clang. Cost is ~6 MB of binary regardless of platform.
    target_link_libraries(yawn_core PUBLIC
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,nam>")
    target_compile_definitions(yawn_core PUBLIC YAWN_HAS_NAM=1)
    # NeuralAmp.cpp does NOT need a per-file C++20 standard — even
    # though NAM itself requires C++20, the headers that consumer
    # code (= NeuralAmp.cpp) actually includes (<NAM/dsp.h>,
    # <NAM/get_dsp.h>) compile cleanly at C++17. Verified locally:
    # all 97 yawn_core TUs build at /std:c++17 including
    # NeuralAmp.cpp, and the resulting object file links against
    # nam.lib (which IS built at C++20) without ABI issues — the
    # ABI surface is just std::filesystem::path + std::unique_ptr,
    # both stable across the standards.
    #
    # An earlier version of this CMake set CXX_STANDARD 20 on
    # NeuralAmp.cpp via set_source_files_properties. That collided
    # with yawn_core's precompiled header (built at C++17): MSVC /
    # MSBuild rejects a TU whose standard differs from the PCH
    # it's force-included into. Local incremental builds silently
    # ignored the property; clean CI builds caught the conflict
    # and failed compilation. Removing the property is the right
    # fix — the PIMPL split in NeuralAmp.h means no other TU ever
    # sees a NAM header, so C++17 throughout is fine.
endif()

# Ableton Link include paths and platform defines
if(YAWN_HAS_LINK)
    target_include_directories(yawn_core PUBLIC
        ${ableton_link_SOURCE_DIR}/include
        ${asio_headers_SOURCE_DIR}/asio/include
    )
    target_compile_definitions(yawn_core PUBLIC YAWN_HAS_LINK=1)
    if(WIN32)
        target_compile_definitions(yawn_core PUBLIC LINK_PLATFORM_WINDOWS=1)
    else()
        target_compile_definitions(yawn_core PUBLIC LINK_PLATFORM_LINUX=1)
        target_link_libraries(yawn_core PUBLIC atomic pthread)
    endif()
endif()

# 3D model loader (tinygltf). Header-only: include path + feature flag.
# Lua is also needed here for the scene-script layer (M3DSceneScript).
if(YAWN_HAS_MODEL3D)
    target_include_directories(yawn_core PUBLIC
        ${tinygltf_SOURCE_DIR}
    )
    target_link_libraries(yawn_core PUBLIC lua54)
    target_compile_definitions(yawn_core PUBLIC YAWN_HAS_MODEL3D=1)
endif()

# Remove core sources from main exe (they're in yawn_core now)
list(REMOVE_ITEM YAWN_SOURCES ${YAWN_CORE_SOURCES})

# Remove standalone editor host (it's its own executable)
list(FILTER YAWN_SOURCES EXCLUDE REGEX "VST3EditorHost\\.cpp$")

# Remove the visual look-iteration harness (it's its own executable)
list(FILTER YAWN_SOURCES EXCLUDE REGEX "VisualProbe\\.cpp$")

add_executable(${PROJECT_NAME} ${YAWN_SOURCES})

yawn_set_warnings(${PROJECT_NAME})
target_precompile_headers(${PROJECT_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/pch/yawn_pch.h)

if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /bigobj)
    # Emit PDBs even in Release so the in-process crash handler
    # (src/util/CrashHandler.cpp — uses dbghelp's SymFromAddr) can
    # symbolicate stack frames. Without /Zi every frame in the
    # crash log resolves to the nearest exported symbol, which is
    # almost always RtMidiIn::getPortName regardless of where the
    # fault was — useless for triage. The cost is build dir size
    # (~80 MB more in build/bin/Release); no perf impact.
    target_compile_options(${PROJECT_NAME} PRIVATE /Zi)
    target_link_options(${PROJECT_NAME} PRIVATE /DEBUG)

    # GUI subsystem in Release builds — suppresses the second
    # console window that would otherwise pop up next to the YAWN
    # main window. We keep `int main(argc, argv)` rather than
    # WinMain (cross-platform source), and tell the linker to use
    # the Windows-subsystem CRT entry point that funnels into our
    # main(). Debug builds keep the console subsystem so stdout /
    # stderr from logging + asserts is visible during dev.
    target_link_options(${PROJECT_NAME} PRIVATE
        $<$<CONFIG:Release>:/SUBSYSTEM:WINDOWS>
        $<$<CONFIG:Release>:/ENTRY:mainCRTStartup>
        $<$<CONFIG:RelWithDebInfo>:/SUBSYSTEM:WINDOWS>
        $<$<CONFIG:RelWithDebInfo>:/ENTRY:mainCRTStartup>
    )
endif()

# NAM force-link is handled above via $<LINK_LIBRARY:WHOLE_ARCHIVE,nam>
# on yawn_core, which propagates here through transitive linkage.
# This block intentionally left empty — the generator expression
# is the cross-platform replacement for the MSVC-specific
# /WHOLEARCHIVE:nam.lib that lived here previously.

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${stb_SOURCE_DIR}
    ${GENERATED_DIR}
)

add_dependencies(${PROJECT_NAME} generate_version)

# Link dependencies — yawn_core provides audio/midi/json libs
target_link_libraries(${PROJECT_NAME} PRIVATE
    yawn_core
    SDL3::SDL3
    glad
    lua54
)

# ── Visual look-iteration harness ─────────────────────────────────────
# Renders shaders/layer recipes/post chains to PNG frames through the
# PRODUCTION compile path with a seed image on iChannel2 — the tool we
# use to tune the visual shader family without launching the app.
# Dev tool; not part of the release bundle.
add_executable(yawn_visual_probe
    ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/VisualProbe.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/ShaderTestKernel.cpp
)
yawn_set_warnings(yawn_visual_probe)
target_include_directories(yawn_visual_probe PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${stb_SOURCE_DIR}
)
target_link_libraries(yawn_visual_probe PRIVATE
    yawn_core
    SDL3::SDL3
    glad
)
# 3D look iteration: --model renders a glTF into the layer's iChannel2
# through the engine's M3DRenderer.
if(YAWN_HAS_MODEL3D)
    target_sources(yawn_visual_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/visual/gltf/M3DRenderer.cpp)
endif()

# ONNX features (Basic Pitch audio-to-MIDI + Demucs stem separation) —
# link each feature's static lib under its own flag, then wire the shared
# ONNX Runtime once.
if(YAWN_HAS_BASIC_PITCH)
    target_link_libraries(${PROJECT_NAME} PRIVATE basicpitch)
    target_compile_definitions(${PROJECT_NAME} PRIVATE YAWN_HAS_BASIC_PITCH=1)
endif()
if(YAWN_HAS_STEM_SEPARATION)
    target_link_libraries(${PROJECT_NAME} PRIVATE demucs)
    target_compile_definitions(${PROJECT_NAME} PRIVATE YAWN_HAS_STEM_SEPARATION=1)
endif()
if(YAWN_HAS_BASIC_PITCH OR YAWN_HAS_STEM_SEPARATION)
    target_link_libraries(${PROJECT_NAME} PRIVATE ${ORT_SHARED_LIB})
    if(WIN32)
        # Windows has no rpath — the ONNX Runtime DLL must sit next to the
        # exe. Copy it post-build (works for the multi-config VS layout).
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${ORT_RUNTIME_LIB}" "$<TARGET_FILE_DIR:${PROJECT_NAME}>"
            VERBATIM)
    else()
        # Dev builds run from the build tree (find the fetched .so via its
        # absolute path); the release package ships libonnxruntime.so beside
        # the binary, so $ORIGIN lets the packaged binary find it there too.
        set_target_properties(${PROJECT_NAME} PROPERTIES
            BUILD_RPATH "${ORT_LIB_DIR};$ORIGIN")
    endif()
endif()

if(YAWN_HAS_VIDEO)
    if(WIN32)
        # Linked at build time; the DLLs are bundled in the release.
        target_link_libraries(${PROJECT_NAME} PRIVATE ${YAWN_FFMPEG_TARGET})
    else()
        # POSIX: runtime dlopen via src/visual/FfmpegShim.cpp — headers
        # only, no DT_NEEDED, so the binary starts on any host regardless
        # of which FFmpeg soname major (or none) is installed.
        target_include_directories(${PROJECT_NAME} PRIVATE
            ${FFMPEG_INCLUDE_DIRS} ${FFMPEG_INCLUDE_DIR})
        target_link_libraries(${PROJECT_NAME} PRIVATE ${CMAKE_DL_LIBS})
    endif()
    target_compile_definitions(${PROJECT_NAME} PRIVATE YAWN_HAS_VIDEO=1)
endif()
if(YAWN_HAS_AVDEVICE)
    if(WIN32)
        target_link_libraries(${PROJECT_NAME} PRIVATE ${YAWN_FFMPEG_AVDEVICE_TARGET})
    else()
        target_include_directories(${PROJECT_NAME} PRIVATE
            ${FFMPEG_AVDEVICE_INCLUDE_DIRS})
    endif()
    target_compile_definitions(${PROJECT_NAME} PRIVATE YAWN_HAS_AVDEVICE=1)
endif()

# Windows: shared FFmpeg ships .dlls in <FFMPEG_ROOT>/bin. Copy them
# next to YAWN.exe after each link so launching from the build tree
# Just Works (no PATH munging required). No-op if FFMPEG_ROOT/bin
# doesn't exist (system-installed FFmpeg, or non-Windows builds).
if(WIN32 AND YAWN_HAS_VIDEO AND FFMPEG_ROOT AND
   EXISTS "${FFMPEG_ROOT}/bin")
    file(GLOB YAWN_FFMPEG_DLLS "${FFMPEG_ROOT}/bin/*.dll")
    if(YAWN_FFMPEG_DLLS)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${YAWN_FFMPEG_DLLS} $<TARGET_FILE_DIR:${PROJECT_NAME}>
            COMMENT "Copying FFmpeg DLLs next to YAWN.exe")
    endif()
endif()

# Platform-specific
if(WIN32)
    target_link_libraries(${PROJECT_NAME} PRIVATE opengl32)
elseif(UNIX AND NOT APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(${PROJECT_NAME} PRIVATE OpenGL::GL)
endif()

# Copy assets to build directory
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
    ${CMAKE_CURRENT_SOURCE_DIR}/assets
    $<TARGET_FILE_DIR:${PROJECT_NAME}>/assets
)

# Copy controller scripts to build directory
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts
    $<TARGET_FILE_DIR:${PROJECT_NAME}>/scripts
)

# VST3 editor host — separate process to isolate plugin UI from SDL
if(YAWN_VST3 AND (WIN32 OR (UNIX AND NOT APPLE)))
    set(_YAWN_EDITOR_HOST_SOURCES src/vst3/VST3EditorHost.cpp)
    if(YAWN_ARA)
        list(APPEND _YAWN_EDITOR_HOST_SOURCES src/vst3/ARAHost.cpp)
    endif()
    add_executable(yawn_vst3_host ${_YAWN_EDITOR_HOST_SOURCES})
    # This process loads third-party plugin UI code — it needs the
    # same warning gate as everything else (it previously escaped it).
    yawn_set_warnings(yawn_vst3_host)
    target_include_directories(yawn_vst3_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(yawn_vst3_host PRIVATE vst3_hosting)
    target_compile_definitions(yawn_vst3_host PRIVATE YAWN_HAS_VST3=1)
    if(YAWN_ARA)
        target_include_directories(yawn_vst3_host PRIVATE "${YAWN_ARA_SDK_DIR}")
        target_compile_definitions(yawn_vst3_host PRIVATE YAWN_HAS_ARA=1)
    endif()
    set_target_properties(yawn_vst3_host PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    )
    if(WIN32)
        target_link_libraries(yawn_vst3_host PRIVATE ole32 oleaut32)
    elseif(UNIX AND NOT APPLE)
        find_package(X11 REQUIRED)
        target_link_libraries(yawn_vst3_host PRIVATE X11::X11)
    endif()
    if(MSVC)
        target_compile_options(yawn_vst3_host PRIVATE /bigobj)
        # Match the main exe — emit PDBs even in Release so plugin
        # crashes inside the host process produce symbolicated stack
        # traces in the crash log instead of bare addresses.
        target_compile_options(yawn_vst3_host PRIVATE /Zi)
        target_link_options(yawn_vst3_host PRIVATE /DEBUG)
    endif()
endif()

# Testing
enable_testing()
add_subdirectory(tests)
