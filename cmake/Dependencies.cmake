include(FetchContent)

# ──────────────────────────────────────────────
# SDL3
# ──────────────────────────────────────────────
# Pinned to a specific commit (was: GIT_TAG main — every fresh clone
# built a different SDL, and the Linux/Windows CI caches could embed
# different SDL builds in the same release). Bump deliberately.
# NOTE: hash-pinned deps must keep GIT_SHALLOW FALSE — a shallow clone
# only holds the default-branch tip, so `git checkout <sha>` fails on
# fresh clones ("fatal: unable to read tree"). Applies to all four
# hash pins below (SDL3, stb, minimp3, eigen).
FetchContent_Declare(
    SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        8319d69f7286f40b3cacdb2c8216c8a6dd6a239c
    GIT_SHALLOW    FALSE
)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(SDL3)

# ──────────────────────────────────────────────
# glad (OpenGL 3.3 Core loader — glad2)
# Requires Python 3 + jinja2 on the build machine
# ──────────────────────────────────────────────
FetchContent_Declare(
    glad
    GIT_REPOSITORY https://github.com/Dav1dde/glad.git
    GIT_TAG        v2.0.8
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  cmake
)
FetchContent_MakeAvailable(glad)

glad_add_library(glad STATIC REPRODUCIBLE LOADER API gl:core=3.3)

# ──────────────────────────────────────────────
# PortAudio
# ──────────────────────────────────────────────
FetchContent_Declare(
    portaudio
    GIT_REPOSITORY https://github.com/PortAudio/portaudio.git
    # v19.7.0 (Feb 2020) predates WASAPI-loopback support in the
    # upstream WASAPI host. This commit (post-loopback-PR master) ships
    # synthetic loopback capture devices alongside regular devices —
    # Pa_GetDeviceCount enumerates them with maxInputChannels > 0 and
    # PaWasapi_IsLoopback(idx) flags which entries are loopback render
    # endpoints. Lets YAWN capture system playback on Windows for the
    # Auto-Sampler with no third-party drivers (VB-CABLE, Stereo Mix).
    # Pinned to a specific hash for reproducible builds — bump
    # explicitly if upstream regressions need to be picked up.
    GIT_TAG        375345a752822e795bf6daeaa8e9ba981389c0ca
)
set(PA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
# Static: PortAudio is FetchContent-built, so a shared build emits a
# libportaudio.so.2 DT_NEEDED that no packaging step knows to bundle —
# the v0.87.5 AppImage failed to launch on the appimage.github.io test
# rig for exactly that ("error while loading shared libraries:
# libportaudio.so.2"). Static keeps YAWN self-contained. Flip OFF only
# if a PortAudio debug session needs the shared lib.
set(PA_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
if(WIN32)
    # Steinberg ASIO host support — the path to low (~5-10 ms round
    # trip) latency on Windows audio interfaces (WASAPI shared mode
    # adds 30 ms+). PortAudio's CMake downloads the ASIO SDK from
    # Steinberg at configure time; the SDK is used at build time only
    # and is NOT redistributed (per its license — see NOTICES.md).
    # ASIO devices then show up in Pa_GetDeviceCount enumeration
    # alongside WASAPI/DirectSound ones, tagged with their host API in
    # the Preferences device pickers.
    set(PA_USE_ASIO ON CACHE BOOL "" FORCE)
endif()
FetchContent_MakeAvailable(portaudio)

# Steinberg's ASIO SDK 2.3.5+ uses `#include "host/pc/asiolist.h"`,
# `"host/asiodrivers.h"`, and `"common/iasiodrv.h"` relative to the ASIOSDK
# root, and switched ASIO callback/API integer types from `long` to
# `ASIOInt32` (PortAudio PR #1210). Patch both so Windows builds succeed
# with both ASIO SDK 2.3.3 and 2.3.5+.
if(WIN32 AND PA_USE_ASIO)
    set(_pa_asio_root "${portaudio_BINARY_DIR}/ASIOSDK")
    if(DEFINED ASIOSDK_ROOT_DIR AND EXISTS "${ASIOSDK_ROOT_DIR}")
        set(_pa_asio_root "${ASIOSDK_ROOT_DIR}")
    endif()
    if(EXISTS "${_pa_asio_root}")
        foreach(_pa_target portaudio portaudio_static)
            if(TARGET ${_pa_target})
                target_include_directories(${_pa_target} PRIVATE "${_pa_asio_root}")
            endif()
        endforeach()

        set(_pa_asio_has_int32 FALSE)
        foreach(_asio_hdr "${_pa_asio_root}/common/asio.h" "${_pa_asio_root}/common/asiosys.h")
            if(EXISTS "${_asio_hdr}")
                file(READ "${_asio_hdr}" _asio_hdr_txt)
                if(_asio_hdr_txt MATCHES "ASIOInt32")
                    set(_pa_asio_has_int32 TRUE)
                endif()
            endif()
        endforeach()

        set(_pa_asio_cpp "${portaudio_SOURCE_DIR}/src/hostapi/asio/pa_asio.cpp")
        if(_pa_asio_has_int32 AND EXISTS "${_pa_asio_cpp}")
            file(READ "${_pa_asio_cpp}" _pa_asio_txt)
            if(NOT _pa_asio_txt MATCHES "ASIOInt32")
                string(REPLACE
                    "static void bufferSwitch(long index, ASIOBool processNow);"
                    "static void bufferSwitch(ASIOInt32 index, ASIOBool processNow);"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "static ASIOTime *bufferSwitchTimeInfo(ASIOTime *timeInfo, long index, ASIOBool processNow);"
                    "static ASIOTime *bufferSwitchTimeInfo(ASIOTime *timeInfo, ASIOInt32 index, ASIOBool processNow);"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "static long asioMessages(long selector, long value, void* message, double* opt);"
                    "static ASIOInt32 asioMessages(ASIOInt32 selector, ASIOInt32 value, void* message, double* opt);"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "ASIODriverInfo asioDriverInfo;\n    long inputChannelCount, outputChannelCount;\n    long bufferMinSize, bufferMaxSize, bufferPreferredSize, bufferGranularity;"
                    "ASIODriverInfo asioDriverInfo;\n    ASIOInt32 inputChannelCount, outputChannelCount;\n    ASIOInt32 bufferMinSize, bufferMaxSize, bufferPreferredSize, bufferGranularity;"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "long asioInputLatencyFrames, asioOutputLatencyFrames;"
                    "ASIOInt32 asioInputLatencyFrames, asioOutputLatencyFrames;"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "long numSources=32;"
                    "ASIOInt32 numSources=32;"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "static void bufferSwitch(long index, ASIOBool directProcess)"
                    "static void bufferSwitch(ASIOInt32 index, ASIOBool directProcess)"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "static ASIOTime *bufferSwitchTimeInfo( ASIOTime *timeInfo, long index, ASIOBool directProcess )"
                    "static ASIOTime *bufferSwitchTimeInfo( ASIOTime *timeInfo, ASIOInt32 index, ASIOBool directProcess )"
                    _pa_asio_txt "${_pa_asio_txt}")
                string(REPLACE
                    "static long asioMessages(long selector, long value, void* message, double* opt)"
                    "static ASIOInt32 asioMessages(ASIOInt32 selector, ASIOInt32 value, void* message, double* opt)"
                    _pa_asio_txt "${_pa_asio_txt}")
                file(WRITE "${_pa_asio_cpp}" "${_pa_asio_txt}")
                message(STATUS "Patched PortAudio pa_asio.cpp for ASIO SDK 2.3.5+ (ASIOInt32)")
            endif()
        endif()
    endif()
endif()

# PortAudio target name varies; create an alias. With the static build
# above, portaudio_static exists on every platform.
if(TARGET portaudio_static)
    add_library(PortAudio ALIAS portaudio_static)
elseif(TARGET portaudio)
    add_library(PortAudio ALIAS portaudio)
endif()

# ──────────────────────────────────────────────
# Ogg, Vorbis, FLAC (for direct FLAC/OGG export, not through libsndfile)
# ──────────────────────────────────────────────
FetchContent_Declare(
    Ogg
    GIT_REPOSITORY https://github.com/xiph/ogg.git
    GIT_TAG        v1.3.5
    GIT_SHALLOW    TRUE
    OVERRIDE_FIND_PACKAGE
)
FetchContent_MakeAvailable(Ogg)
if(NOT TARGET Ogg::ogg)
    add_library(Ogg::ogg ALIAS ogg)
endif()

FetchContent_Declare(
    Vorbis
    GIT_REPOSITORY https://github.com/xiph/vorbis.git
    GIT_TAG        v1.3.7
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(Vorbis)

set(BUILD_CXXLIBS OFF CACHE BOOL "" FORCE)
set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(INSTALL_MANPAGES OFF CACHE BOOL "" FORCE)
set(WITH_OGG ON CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    FLAC
    GIT_REPOSITORY https://github.com/xiph/flac.git
    GIT_TAG        1.4.3
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(FLAC)

# ──────────────────────────────────────────────
# libsndfile (audio file I/O: WAV reading/writing, other format reading)
# ──────────────────────────────────────────────
FetchContent_Declare(
    libsndfile
    GIT_REPOSITORY https://github.com/libsndfile/libsndfile.git
    GIT_TAG        1.2.2
    GIT_SHALLOW    TRUE
)
set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_EXTERNAL_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_REGTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(libsndfile)

# ──────────────────────────────────────────────
# stb (stb_truetype for font rendering)
# ──────────────────────────────────────────────
FetchContent_Declare(
    stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    # Pinned commit (was: master — floating). Bump deliberately.
    GIT_TAG        31c1ad37456438565541f4919958214b6e762fb4
    GIT_SHALLOW    FALSE
)
FetchContent_MakeAvailable(stb)

# ──────────────────────────────────────────────
# RtMidi (cross-platform MIDI I/O)
# ──────────────────────────────────────────────
FetchContent_Declare(
    rtmidi
    GIT_REPOSITORY https://github.com/thestk/rtmidi.git
    GIT_TAG        6.0.0
    GIT_SHALLOW    TRUE
)
set(RTMIDI_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(RTMIDI_BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(RTMIDI_TARGETNAME_UNINSTALL "rtmidi_uninstall" CACHE STRING "" FORCE)
FetchContent_MakeAvailable(rtmidi)

# ──────────────────────────────────────────────
# Google Test (for unit testing)
# ──────────────────────────────────────────────
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
    GIT_SHALLOW    TRUE
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# ──────────────────────────────────────────────
# minimp3 (header-only MP3 decoder)
# ──────────────────────────────────────────────
FetchContent_Declare(
    minimp3
    GIT_REPOSITORY https://github.com/lieff/minimp3.git
    # Pinned commit (was: master — floating). Bump deliberately.
    GIT_TAG        7b590fdcfa5a79c033e76eacc05d0c3e4c79f536
    GIT_SHALLOW    FALSE
)
FetchContent_MakeAvailable(minimp3)

# ──────────────────────────────────────────────
# nlohmann/json (header-only JSON library)
# ──────────────────────────────────────────────
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.11.3
    GIT_SHALLOW    TRUE
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

# ──────────────────────────────────────────────
# tinygltf (glTF 2.0 loader — optional, 3D models)
# Header-only. We provide a single translation unit (tinygltf_impl.cpp)
# that defines TINYGLTF_IMPLEMENTATION and configures it to reuse our
# existing stb_image + nlohmann/json rather than the bundled copies.
# ──────────────────────────────────────────────
option(YAWN_HAS_MODEL3D "Enable 3D model loading via tinygltf" ON)
if(YAWN_HAS_MODEL3D)
    FetchContent_Declare(
        tinygltf
        GIT_REPOSITORY https://github.com/syoyo/tinygltf.git
        GIT_TAG        v2.9.3
        GIT_SHALLOW    TRUE
    )
    # Avoid tinygltf building its loader_example / tests / installs.
    set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(TINYGLTF_BUILD_GL_EXAMPLES    OFF CACHE BOOL "" FORCE)
    set(TINYGLTF_BUILD_VALIDATOR_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(TINYGLTF_BUILD_BUILDER_EXAMPLE   OFF CACHE BOOL "" FORCE)
    set(TINYGLTF_HEADER_ONLY ON CACHE BOOL "" FORCE)
    set(TINYGLTF_INSTALL     OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(tinygltf)
endif()

# ──────────────────────────────────────────────
# VST3 SDK (plugin hosting — optional)
# ──────────────────────────────────────────────
option(YAWN_VST3 "Enable VST3 plugin hosting support" ON)
if(YAWN_VST3)
    include(${CMAKE_CURRENT_LIST_DIR}/VST3Hosting.cmake)
endif()

# ──────────────────────────────────────────────
# Ableton Link (network beat/tempo sync — optional)
# ──────────────────────────────────────────────
option(YAWN_HAS_LINK "Enable Ableton Link support (network beat/tempo sync)" ON)

# ──────────────────────────────────────────────
# Neural Amp Modeler Core (.nam model inference) — optional
# ──────────────────────────────────────────────
# NAM bundles Eigen as a git submodule; FetchContent doesn't pull
# submodules, so we fetch Eigen separately and tell NAM where to
# find it via a custom include path on the static-library target
# we build below. Same trick for nlohmann::json — NAM expects a
# bundled "json.hpp" but we already have nlohmann::json fetched
# (line above), so a one-line shim in third_party/nam_shim/json.hpp
# pulls in the version YAWN uses everywhere else.
#
# NAM requires C++20. We ONLY apply the C++20 standard to the nam
# library target itself; the rest of YAWN stays on C++17. Public
# headers of nam are NOT exposed to YAWN code — the NeuralAmp
# effect uses a PIMPL so its .cpp (compiled as C++20) is the only
# translation unit that sees NAM's headers. The .h stays clean
# C++17 so it can be included from anywhere in YAWN.
option(YAWN_HAS_NAM "Enable Neural Amp Modeler (.nam) inference" ON)
# Audio-to-MIDI via Spotify's Basic Pitch (ONNX Runtime). Off by default
# — it pulls a prebuilt ONNX Runtime (Linux x64 only for now). See the
# basicpitch static lib in CMakeLists.txt and third_party/basicpitch/.
option(YAWN_HAS_BASIC_PITCH "Enable Basic Pitch audio-to-MIDI (ONNX Runtime, Linux x64)" OFF)
# Stem separation via Demucs v4 (ONNX Runtime). Off by default; shares the
# prebuilt ONNX Runtime + Eigen with Basic Pitch. Model is downloaded on
# demand (not bundled). See the demucs static lib + third_party/demucs/.
option(YAWN_HAS_STEM_SEPARATION "Enable Demucs v4 stem separation (ONNX Runtime)" OFF)

# Eigen — shared by NAM, Basic Pitch, and stem separation. NAM uses
# placeholders::lastN (Eigen master, not 3.4.0); the ONNX features also use
# the unsupported Tensor module. Fetch the headers once if any is on.
if(YAWN_HAS_NAM OR YAWN_HAS_BASIC_PITCH OR YAWN_HAS_STEM_SEPARATION)
    FetchContent_Declare(
        eigen
        GIT_REPOSITORY https://gitlab.com/libeigen/eigen.git
        # Eigen 3.4.0 (2021) lacks placeholders::lastN which NAM
        # uses in lstm.h, and there's no recent tagged release with
        # it — so we pin a specific master commit known to work
        # (was: master — floating; bump deliberately).
        GIT_TAG        e0f18b799e2cc7d416fdb0aec2075dceebbc8295
        GIT_SHALLOW    FALSE
    )
    FetchContent_GetProperties(eigen)
    if(NOT eigen_POPULATED)
        # Eigen's own CMake is heavy and triggers a full Doxygen
        # build by default. We only need the headers, so use
        # FetchContent_Populate (no add_subdirectory) and reference
        # the populated source directory directly via include path.
        FetchContent_Populate(eigen)
    endif()
endif()

if(YAWN_HAS_NAM)
    # Pinned to v0.5.3 (the release that introduced the A2 architecture:
    # wavenet/a2_fast, slimmable, and SlimmableContainer). Pinning a tag
    # instead of tracking the moving `main` keeps A2 support locked in and
    # makes clean/CI builds reproducible. This core is a superset loader:
    # it parses both A1 captures (generic WaveNet/LSTM/…) and A2 captures
    # (A2-shaped WaveNet → optimised A2FastModel via NAM_ENABLE_A2_FAST).
    # Bump deliberately when adopting a newer NAM release.
    FetchContent_Declare(
        neural_amp_modeler_core
        GIT_REPOSITORY https://github.com/sdatkinson/NeuralAmpModelerCore.git
        GIT_TAG        v0.5.3
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(neural_amp_modeler_core)
    if(NOT neural_amp_modeler_core_POPULATED)
        FetchContent_Populate(neural_amp_modeler_core)
    endif()
endif()

# ONNX Runtime (prebuilt) — inference engine shared by Basic Pitch and
# Demucs stem separation. We fetch Microsoft's official NuGet package,
# which ships the C/C++ headers plus native binaries for every platform.
#
# (The GitHub release tarballs used before were removed when
# microsoft/onnxruntime went 404 in November 2026. NuGet is the same
# signed 1.20.1 build, distributed by Microsoft, and is still available.)
#   * Linux x64 : runtimes/linux-x64/native/libonnxruntime.so (rpath).
#   * Windows x64: runtimes/win-x64/native/onnxruntime.lib + .dll (copied
#                  next to the exe — Windows has no rpath).
# macOS is intentionally not wired (no test machine) — disable there.
if(YAWN_HAS_BASIC_PITCH OR YAWN_HAS_STEM_SEPARATION)
    if(APPLE)
        message(WARNING "ONNX features (Basic Pitch / stem separation): macOS "
                        "is not wired/tested — disabling on this platform.")
        set(YAWN_HAS_BASIC_PITCH OFF CACHE BOOL "" FORCE)
        set(YAWN_HAS_STEM_SEPARATION OFF CACHE BOOL "" FORCE)
    else()
        set(_ort_ver 1.20.1)
        set(_ort_url https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${_ort_ver}/microsoft.ml.onnxruntime.${_ort_ver}.nupkg)
        set(_ort_sha256 9c32108e9a1c78b090a95c2a219f244dd5f067d4caf68fb0f967103f3f20839c)
        if(WIN32)
            set(_ort_platform win-x64)
        else()
            set(_ort_platform linux-x64)
        endif()
        # Integrity-pinned: without a hash, a silently corrupted or
        # swapped archive would unpack straight into the build. CMake
        # extracts by extension, so give the .nupkg a .zip download name.
        FetchContent_Declare(onnxruntime
            URL ${_ort_url}
            URL_HASH SHA256=${_ort_sha256}
            DOWNLOAD_NAME onnxruntime-${_ort_ver}.zip)
        FetchContent_GetProperties(onnxruntime)
        if(NOT onnxruntime_POPULATED)
            FetchContent_Populate(onnxruntime)
        endif()

        set(_ort_include_dir ${onnxruntime_SOURCE_DIR}/build/native/include)
        set(_ort_native_dir ${onnxruntime_SOURCE_DIR}/runtimes/${_ort_platform}/native)
        if(WIN32)
            set(ORT_SHARED_LIB ${_ort_native_dir}/onnxruntime.lib)
            set(ORT_RUNTIME_LIB ${_ort_native_dir}/onnxruntime.dll)
        else()
            set(ORT_SHARED_LIB ${_ort_native_dir}/libonnxruntime.so)
            set(ORT_RUNTIME_LIB ${ORT_SHARED_LIB})
            # NuGet ships the unversioned .so only, but its SONAME is
            # libonnxruntime.so.1. Add the matching soname link so both
            # build-tree runs and release packaging resolve the library.
            if(EXISTS "${ORT_SHARED_LIB}" AND
               NOT EXISTS "${_ort_native_dir}/libonnxruntime.so.1")
                file(CREATE_LINK libonnxruntime.so
                     "${_ort_native_dir}/libonnxruntime.so.1" SYMBOLIC)
            endif()
        endif()

        if(EXISTS "${_ort_include_dir}/onnxruntime_cxx_api.h" AND
           EXISTS "${ORT_SHARED_LIB}" AND EXISTS "${ORT_RUNTIME_LIB}")
            set(ORT_INCLUDE_DIR "${_ort_include_dir}")
            set(ORT_LIB_DIR "${_ort_native_dir}")
            message(STATUS "ONNX Runtime at ${ORT_LIB_DIR} (NuGet ${_ort_ver})")
        else()
            message(WARNING "ONNX feature on but ONNX Runtime headers/lib not "
                            "found under ${onnxruntime_SOURCE_DIR} — disabling.")
            set(YAWN_HAS_BASIC_PITCH OFF CACHE BOOL "" FORCE)
            set(YAWN_HAS_STEM_SEPARATION OFF CACHE BOOL "" FORCE)
        endif()
    endif()
endif()

if(YAWN_HAS_LINK)
    # ASIO standalone (header-only networking, needed by Link)
    FetchContent_Declare(
        asio_headers
        GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
        GIT_TAG asio-1-28-0
    )
    FetchContent_GetProperties(asio_headers)
    if(NOT asio_headers_POPULATED)
        FetchContent_Populate(asio_headers)
    endif()

    # Ableton Link (header-only C++ library)
    FetchContent_Declare(
        ableton_link
        GIT_REPOSITORY https://github.com/Ableton/link.git
        GIT_TAG Link-3.1.5
    )
    FetchContent_GetProperties(ableton_link)
    if(NOT ableton_link_POPULATED)
        FetchContent_Populate(ableton_link)
    endif()
endif()
