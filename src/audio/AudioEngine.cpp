#ifdef YAWN_HAS_VST3
#include "vst3/VST3Transport.h"
#endif
#include "audio/AudioEngine.h"
#include "util/AudioThread.h"
#include "util/Logger.h"
#include "midi/LFO.h"
#include "visual/VisualModBus.h"
#include "visual/VisualNoteBus.h"
#include <cstring>
#include <cstdio>
#include <cmath>
#include <algorithm>
#include <thread>

// ── Denormal flushing on the audio thread ──────────────────────────
// Recursive DSP (NAM/WaveNet, filters, reverbs) produces denormal
// floats as signals decay into silence. Without flush-to-zero the CPU
// traps to microcode (~10–100× slower) on every denormal op, so the
// per-block cost creeps up during quiet passages until the callback
// overruns its deadline — heard as growing live-monitoring latency
// (the audio server enlarges its buffer to cope). MXCSR is per-thread,
// so this is set on the PortAudio callback thread (see paCallback).
// x86 (SSE2+) flushes via MXCSR, AArch64 via FPCR (FZ+DN); other
// arches no-op for now.
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64) \
    || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  #include <xmmintrin.h>  // _MM_SET_FLUSH_ZERO_MODE (SSE)
  #include <pmmintrin.h>  // _MM_SET_DENORMALS_ZERO_MODE (DAZ constants)
  #define YAWN_AUDIO_FLUSH_DENORMALS() do {               \
      _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);         \
      _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON); \
  } while (0)
#elif defined(__aarch64__)
  #include <cstdint> // uint64_t
  // ARM64 equivalent: FPCR.FZ (bit 24) flushes denormal RESULTS to
  // zero, FPCR.DN (bit 25) treats denormal INPUTS as zero. Same
  // per-thread semantics as MXCSR — set on the PA callback thread.
  // Measured on Cortex-A53 (Pi Zero 2W): subnormal assists are mild
  // here, so this is cheap insurance rather than a big win — it keeps
  // decaying DSP tails (reverb, filters) off the slow path for free.
  #define YAWN_AUDIO_FLUSH_DENORMALS() do {                  \
      uint64_t fpcr_;                                        \
      __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_));        \
      fpcr_ |= (1ull << 24) | (1ull << 25);                  \
      __asm__ volatile("msr fpcr, %0" :: "r"(fpcr_));        \
  } while (0)
#else
  #define YAWN_AUDIO_FLUSH_DENORMALS() ((void)0)
#endif

#if defined(_WIN32)
// PortAudio WASAPI extensions (PaWasapi_IsLoopback for tagging
// loopback capture devices in enumerateDevices). Header lives in
// PortAudio's include/ root; CMake wires the include path via
// portaudio_static's PUBLIC includes.
#include <pa_win_wasapi.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace yawn {
namespace audio {

namespace {
// Next beat the transport will cross on the record-start grid. A
// position already sitting on the boundary resolves to itself so a
// punch-in at bar 1 doesn't wait a whole bar; floating-point dust from
// sample→beat conversion is absorbed by kEps.
double nextRecordGridBeat(double beat, QuantizeMode quantize, int beatsPerBar) {
    if (quantize == QuantizeMode::None) return beat;
    const double grid = (quantize == QuantizeMode::NextBar)
        ? static_cast<double>(std::max(1, beatsPerBar))
        : 1.0;
    // Snap to the boundary we're already on when the transport is on
    // it (float dust from sample→beat conversion) or only a hair past
    // it (UI/audio-callback latency). Without the late-snap window, a
    // Record press on the downbeat that reaches the audio thread a few
    // ms after the boundary would wait a whole bar — perceived as the
    // first bar being skipped. Using ceil(beat/grid) with a positive
    // epsilon would turn beat 0 into beat 4 in 4/4 for the same reason.
    constexpr double kLateSnap = 1.0 / 16.0;   // beats after a boundary
    const double q = beat / grid;
    const double floorQ = std::floor(q);
    const double pastBoundaryBeats = (q - floorQ) * grid;
    if (pastBoundaryBeats <= kLateSnap)
        return floorQ * grid;
    return (floorQ + 1.0) * grid;
}
} // namespace

AudioEngine::AudioEngine()
    : m_mixer(&m_retireList) {
    m_retireList.setHeartbeat(&m_rtSeq);
    for (auto& chain : m_midiEffectChains)
        chain.setRetireList(&m_retireList);
    m_schedNotes = std::make_unique<std::array<ScheduledNote, kMaxScheduledNotes>>();
}

AudioEngine::~AudioEngine() {
    shutdown();
}

std::vector<AudioDevice> AudioEngine::enumerateDevices() {
    std::vector<AudioDevice> devices;
    PaError err = Pa_Initialize();
    if (err != paNoError) return devices;
    int count = Pa_GetDeviceCount();
    for (int i = 0; i < count; ++i) {
        const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
        if (!info) continue;
        AudioDevice d;
        d.id = i;
        d.name = info->name ? info->name : "";
        if (const PaHostApiInfo* api = Pa_GetHostApiInfo(info->hostApi);
            api && api->name)
            d.hostApi = api->name;
        d.maxInputChannels = info->maxInputChannels;
        d.maxOutputChannels = info->maxOutputChannels;
        d.defaultSampleRate = info->defaultSampleRate;
#if defined(_WIN32)
        // PortAudio's WASAPI host enumerates synthetic loopback entries
        // (one per render endpoint, exposed as input devices). Flag
        // them so the UI can label them as "(loopback)" — picking one
        // captures whatever Windows is sending to that output, which
        // is exactly what the Auto-Sampler needs to record a software
        // synth like Microsoft GS Wavetable Synth without a virtual
        // audio cable.
        const int loopbackState = PaWasapi_IsLoopback(i);
        if (loopbackState == 1) {
            d.isLoopback = true;
        }
#endif
        devices.push_back(d);
    }
    return devices;
}

int AudioEngine::defaultOutputDevice() {
    Pa_Initialize();
    int dev = Pa_GetDefaultOutputDevice();
    return dev;
}

int AudioEngine::defaultInputDevice() {
    Pa_Initialize();
    int dev = Pa_GetDefaultInputDevice();
    return dev;
}

bool AudioEngine::init(const AudioEngineConfig& config) {
    m_config = config;

    PaError err = Pa_Initialize();
    if (err != paNoError) {
        LOG_ERROR("Audio", "PortAudio init failed: %s", Pa_GetErrorText(err));
        return false;
    }
    m_paInitialized = true;

    m_transport.setSampleRate(config.sampleRate);
    m_transport.reset();

    m_clipEngine.setTransport(&m_transport);
    m_clipEngine.setSampleRate(config.sampleRate);

    m_midiClipEngine.setTransport(&m_transport);
    m_midiClipEngine.setSampleRate(config.sampleRate);

    // Set up follow action callbacks — push events to UI thread
    auto followCb = [this](int trackIndex, int sceneIndex, FollowActionType action) {
        m_eventQueue.push(FollowActionTriggeredEvent{trackIndex, sceneIndex, action});
    };
    m_clipEngine.setFollowActionCallback(followCb);
    m_midiClipEngine.setFollowActionCallback(followCb);

    m_arrPlayback.setTransport(&m_transport);
    m_arrPlayback.setSampleRate(config.sampleRate);

    // Pre-allocate every time-stretcher (all modes, all tracks) here
    // on the UI thread — clip launches and arrangement stretch entries
    // must never allocate on the audio thread.
    m_clipEngine.preallocateStretchers(config.sampleRate,
                                       kMaxFramesPerBuffer);
    m_arrPlayback.preallocateStretchers(config.sampleRate,
                                        kMaxFramesPerBuffer);

    m_metronome.init(config.sampleRate, config.framesPerBuffer);

    // Preallocate per-track MIDI buffers on heap
    m_trackMidiBuffers.resize(kMaxTracks);
    m_liveInputMidi.resize(kMaxTracks);

    for (int t = 0; t < kMaxMidiTracks; ++t)
        m_midiEffectChains[t].init(config.sampleRate);

    // Allocate per-track scratch buffers on heap
    const int bufferStride = kMaxFramesPerBuffer * config.outputChannels;
    m_trackBufferHeap.resize(kMaxTracks * bufferStride, 0.0f);
    for (int t = 0; t < kMaxTracks; ++t) {
        m_trackBufferPtrs[t] = m_trackBufferHeap.data() + t * bufferStride;
        m_trackSidechainSource[t] = -1;
        m_trackResampleSource[t] = -1;
    }

    // Pre-reserve recording buffers to minimise audio-thread allocations
    for (int t = 0; t < kMaxTracks; ++t) {
        m_trackRecordStates[t].pendingNotes.reserve(128);
        m_trackRecordStates[t].recordedNotes.reserve(4096);
        m_trackRecordStates[t].recordedCCs.reserve(1024);
    }

    // Allocate input buffer for deinterleaving
    m_inputBufferHeap.resize(config.inputChannels * kMaxFramesPerBuffer, 0.0f);

    // Allocate the "live input as sidechain" scratch buffer at the
    // OUTPUT channel count. Instruments expect their sidechain buffer
    // interleaved with the same channel stride as the rendering buffer
    // they're processing into, so we map input → output here at the
    // start of each block (see processAudio).
    m_inputAsSidechainBuf.resize(config.outputChannels * kMaxFramesPerBuffer, 0.0f);

    // Open audio stream (full-duplex if input device available, output-only otherwise)
    PaStreamParameters outputParams;
    outputParams.device = (config.outputDevice >= 0)
        ? static_cast<PaDeviceIndex>(config.outputDevice)
        : Pa_GetDefaultOutputDevice();
    if (outputParams.device == paNoDevice) {
        LOG_ERROR("Audio", "No default audio output device found");
        return false;
    }

    outputParams.channelCount = config.outputChannels;
    outputParams.sampleFormat = paFloat32;
    outputParams.suggestedLatency =
        Pa_GetDeviceInfo(outputParams.device)->defaultLowOutputLatency;
    outputParams.hostApiSpecificStreamInfo = nullptr;

    // Try to open input device for full-duplex recording.
    // Value-init the struct: MSVC's flow analysis can't tell that
    // `inputParams.device` is only read after the conditional path
    // that fully initializes the struct (gated on m_hasInputDevice =
    // inputParamsPtr != nullptr), so leaving it uninitialized trips
    // C4701. Zero-fill keeps the contract self-evident.
    PaStreamParameters inputParams{};
    PaStreamParameters* inputParamsPtr = nullptr;
    PaDeviceIndex inputDev = (config.inputDevice >= 0)
        ? static_cast<PaDeviceIndex>(config.inputDevice)
        : Pa_GetDefaultInputDevice();

    if (inputDev != paNoDevice) {
        const PaDeviceInfo* inInfo = Pa_GetDeviceInfo(inputDev);
        if (!inInfo) {
            LOG_WARN("Audio",
                "Input device idx=%d returned null PaDeviceInfo — skipping",
                static_cast<int>(inputDev));
        } else if (inInfo->maxInputChannels < 1) {
            LOG_WARN("Audio",
                "Input device '%s' (idx=%d) reports maxInputChannels=0 — "
                "skipping. (Output-only endpoint mistakenly selected as "
                "input?)",
                inInfo->name ? inInfo->name : "?", static_cast<int>(inputDev));
        } else {
            // Be permissive: open with min(requested, max-available) so a
            // mono loopback or 1-channel hardware input still works
            // instead of getting silently dropped because we asked for 2
            // channels. The audio thread already handles per-channel
            // mixing for monitoring + capture, so a smaller actual input
            // count just means inputs[c >= 1] read as zeros.
            const int requested = config.inputChannels;
            const int actualCh =
                std::min(requested, inInfo->maxInputChannels);
            if (actualCh != requested) {
                LOG_INFO("Audio",
                    "Input '%s' has %d channel(s); requested %d. Opening "
                    "with %d (mismatch is fine — extra channels read silent).",
                    inInfo->name ? inInfo->name : "?",
                    inInfo->maxInputChannels, requested, actualCh);
            }
            inputParams.device = inputDev;
            inputParams.channelCount = actualCh;
            inputParams.sampleFormat = paFloat32;
            inputParams.suggestedLatency = inInfo->defaultLowInputLatency;
            inputParams.hostApiSpecificStreamInfo = nullptr;
            inputParamsPtr = &inputParams;
            // Reflect the actual channel count we'll feed downstream so
            // peak metering, monitoring, and private capture all see
            // consistent counts.
            m_config.inputChannels = actualCh;
        }
    } else {
        LOG_WARN("Audio",
            "No input device selected (config.inputDevice=%d, default=%d)",
            config.inputDevice, static_cast<int>(Pa_GetDefaultInputDevice()));
    }

    // ── Sample-rate override for WASAPI loopback ──
    // WASAPI shared-mode capture (which is how loopback runs) is locked
    // to the render endpoint's mix format — typically 48000 Hz on
    // modern Windows. If we open the stream at YAWN's configured rate
    // (default 44100), Pa_OpenStream returns paInvalidSampleRate and
    // we lose input entirely. Probe the input device's defaultSampleRate
    // and use that for the stream when it's a loopback. The transport,
    // mixer, clip engines etc. all read m_config.sampleRate, so we
    // update the engine's view to match — losing some rate-conversion
    // accuracy in the project's a/v clips is a far smaller cost than
    // not capturing at all.
    double streamSampleRate = config.sampleRate;
#if defined(_WIN32)
    if (inputParamsPtr) {
        const PaDeviceInfo* inInfo = Pa_GetDeviceInfo(inputParams.device);
        if (inInfo && PaWasapi_IsLoopback(inputParams.device) == 1) {
            const double devRate = inInfo->defaultSampleRate;
            if (devRate > 0.0 && std::abs(devRate - config.sampleRate) > 1.0) {
                LOG_INFO("Audio",
                    "WASAPI loopback '%s' requires %.0f Hz (shared-mode mix "
                    "format); overriding requested %.0f Hz for the stream.",
                    inInfo->name ? inInfo->name : "?",
                    devRate, config.sampleRate);
                streamSampleRate = devRate;
                m_config.sampleRate = devRate;
                m_transport.setSampleRate(devRate);
                m_clipEngine.setSampleRate(devRate);
                m_midiClipEngine.setSampleRate(devRate);
                m_arrPlayback.setSampleRate(devRate);
                m_metronome.init(devRate, config.framesPerBuffer);
                m_clipEngine.preallocateStretchers(devRate,
                                                   kMaxFramesPerBuffer);
                m_arrPlayback.preallocateStretchers(devRate,
                                                    kMaxFramesPerBuffer);
                for (int t = 0; t < kMaxMidiTracks; ++t)
                    m_midiEffectChains[t].init(devRate);
                // CRITICAL: also re-init instruments so their oscillator
                // phase increments, envelope timings and filter coeffs
                // match the new rate. Instruments cache m_sampleRate at
                // init() time; without this every note would play at
                // the wrong pitch (the original / new ratio off — a
                // 44.1→48 jump = ~147 cents sharp). Symptom is the
                // tuner reading off-by-most-of-a-semitone on every
                // synth, not just samplers.
                for (int t = 0; t < kMaxTracks; ++t) {
                    if (m_instruments[t])
                        m_instruments[t]->init(devRate,
                                                config.framesPerBuffer);
                }
            }
        }
    }
#endif

    err = Pa_OpenStream(
        &m_stream,
        inputParamsPtr,  // nullptr if no input device
        &outputParams,
        streamSampleRate,
        config.framesPerBuffer,
        paClipOff,
        &AudioEngine::paCallback,
        this
    );

    if (err != paNoError && inputParamsPtr) {
        // Full-duplex failed, fall back to output-only
        LOG_WARN("Audio", "Full-duplex failed (%s), falling back to output-only",
                     Pa_GetErrorText(err));
        inputParamsPtr = nullptr;
        err = Pa_OpenStream(
            &m_stream,
            nullptr,
            &outputParams,
            streamSampleRate,
            config.framesPerBuffer,
            paClipOff,
            &AudioEngine::paCallback,
            this
        );
    }

    if (err != paNoError) {
        LOG_ERROR("Audio", "PortAudio open stream failed: %s", Pa_GetErrorText(err));
        return false;
    }

    m_hasInputDevice = (inputParamsPtr != nullptr);

    // ── Stream-rate truth: Pa_GetStreamInfo wins ──
    // PortAudio's docs are explicit that the rate we *requested* via
    // Pa_OpenStream is only a hint; the actual stream rate may differ
    // (WASAPI shared-mode in particular forces the device's mix-format
    // rate, even when we asked for something else). If we don't pin
    // every downstream consumer (instruments, transport, clip engines)
    // to the actual rate, oscillators run at one rate while the
    // callback feeds them at another → ~147 cents of pitch error per
    // 44.1↔48 step. So query the truth here and re-init if needed.
    if (const PaStreamInfo* sinfo = Pa_GetStreamInfo(m_stream)) {
        const double actualRate = sinfo->sampleRate;
        if (actualRate > 0.0) {
            // Pin EVERY rate-cached subsystem to the stream's actual
            // rate, unconditionally. We can land here in three states:
            //   (a) actualRate == config.sampleRate          → no-op
            //   (b) actualRate matches the loopback override → effects
            //        weren't yet re-init'd in the override block
            //   (c) WASAPI shared-mode renegotiated silently  → nothing
            //        downstream has been told yet
            // Rather than compare-and-branch per case, just re-init
            // everything. Init is cheap, and one of the bugs that this
            // is fixing was exactly the "I think I'm at X but the
            // stream's actually at Y" class of error.
            //
            // Tuner is the canonical example for AUDIO effects:
            //   freq = sampleRate / detected_period_in_frames
            // so a stale 44100 cached here makes A4 (440 Hz) read at
            // 404 Hz = ~147 cents flat even when the synth is dead-on.
            // Filter coefficients, reverb tail timings, envelope
            // ballistics — all sample-rate-dependent in the same way.
            const bool changed =
                std::abs(actualRate - m_config.sampleRate) > 1.0;
            if (changed) {
                LOG_INFO("Audio",
                    "Stream opened at %.0f Hz (engine had %.0f Hz) — "
                    "re-syncing all rate-cached subsystems to truth.",
                    actualRate, m_config.sampleRate);
            }
            m_config.sampleRate = actualRate;
            m_transport.setSampleRate(actualRate);
            m_clipEngine.setSampleRate(actualRate);
            m_midiClipEngine.setSampleRate(actualRate);
            m_arrPlayback.setSampleRate(actualRate);
            m_metronome.init(actualRate, m_config.framesPerBuffer);
            m_clipEngine.preallocateStretchers(actualRate,
                                               kMaxFramesPerBuffer);
            m_arrPlayback.preallocateStretchers(actualRate,
                                                kMaxFramesPerBuffer);
            for (int t = 0; t < kMaxMidiTracks; ++t)
                m_midiEffectChains[t].init(actualRate);
            for (int t = 0; t < kMaxTracks; ++t) {
                if (m_instruments[t])
                    m_instruments[t]->init(actualRate, m_config.framesPerBuffer);
            }
            for (int t = 0; t < kMaxTracks; ++t)
                m_mixer.trackEffects(t).init(actualRate,
                                              m_config.framesPerBuffer);
            for (int b = 0; b < kMaxReturnBuses; ++b)
                m_mixer.returnEffects(b).init(actualRate,
                                               m_config.framesPerBuffer);
            m_mixer.masterEffects().init(actualRate,
                                          m_config.framesPerBuffer);
        }
    }

    const PaDeviceInfo* devInfo = Pa_GetDeviceInfo(outputParams.device);
    // Include the host API — on Windows the same interface exists as
    // ASIO / WASAPI / DirectSound entries with near-identical names,
    // and which one is in use is the first question for any latency
    // report.
    const PaHostApiInfo* outApi = Pa_GetHostApiInfo(devInfo->hostApi);
    LOG_INFO("Audio", "Output device: %s [%s]", devInfo->name,
             outApi && outApi->name ? outApi->name : "?");
    if (m_hasInputDevice) {
        const PaDeviceInfo* inDevInfo = Pa_GetDeviceInfo(inputParams.device);
#if defined(_WIN32)
        const bool isLoop = (PaWasapi_IsLoopback(inputParams.device) == 1);
#else
        const bool isLoop = false;
#endif
        LOG_INFO("Audio", "Input device: %s (%d ch%s)",
                 inDevInfo->name,
                 m_config.inputChannels,
                 isLoop ? ", WASAPI loopback" : "");
    } else {
        LOG_INFO("Audio", "No audio input device (recording disabled)");
    }

    // Different physical devices for input and output → independent
    // hardware clocks. Even at a matched nominal rate they drift, so
    // live-monitoring latency slowly grows over time (the OS bridges the
    // two clock domains with an adaptive resampler below us). Flag it so
    // the UI can warn; the drift-free setup is one device for both.
    m_inOutDevicesDiffer = m_hasInputDevice &&
                           (inputParams.device != outputParams.device);
    if (m_inOutDevicesDiffer) {
        LOG_WARN("Audio",
                 "Input and output are DIFFERENT devices (in='%s', out='%s') — "
                 "independent clocks drift, so monitoring latency can grow over "
                 "time. Use one device for both in+out to avoid it.",
                 Pa_GetDeviceInfo(inputParams.device)->name, devInfo->name);
    }

    // Read the post-truth rate (m_config.sampleRate, after Pa_GetStreamInfo
    // sync). Earlier this read config.sampleRate (the parameter) which
    // would lie when the override or the stream renegotiated the rate.
    LOG_INFO("Audio", "Sample rate: %.0f Hz, Buffer: %d frames, Channels: %d",
        m_config.sampleRate, m_config.framesPerBuffer, m_config.outputChannels);

    return true;
}

bool AudioEngine::start() {
    if (!m_stream) return false;

    PaError err = Pa_StartStream(m_stream);
    if (err != paNoError) {
        LOG_ERROR("Audio", "PortAudio start stream failed: %s", Pa_GetErrorText(err));
        return false;
    }

    m_running.store(true, std::memory_order_release);
    LOG_INFO("Audio", "Audio engine started");
    return true;
}

// ─── Private capture (auto-sampler side channel) ─────────────────────

bool AudioEngine::startPrivateCapture(PrivateCaptureRequest* req) {
    if (!req) return false;
    // Reset state in case the caller is reusing the struct.
    req->framesWritten.store(0, std::memory_order_relaxed);
    req->done.store(false,     std::memory_order_relaxed);
    req->aborted.store(false,  std::memory_order_relaxed);
    if (req->channels < 1) req->channels = 1;
    if (req->frames < 0)   req->frames = 0;
    if (static_cast<int64_t>(req->buffer.size()) <
        req->frames * req->channels) {
        req->buffer.resize(static_cast<size_t>(req->frames) * req->channels,
                           0.0f);
    }
    PrivateCaptureRequest* expected = nullptr;
    return m_privateCapture.compare_exchange_strong(
        expected, req,
        std::memory_order_release, std::memory_order_acquire);
}

void AudioEngine::abortPrivateCapture() {
    PrivateCaptureRequest* req =
        m_privateCapture.exchange(nullptr, std::memory_order_acq_rel);
    if (!req) return;
    req->aborted.store(true, std::memory_order_release);
    req->done.store(true,    std::memory_order_release);
}

void AudioEngine::stop() {
    m_running.store(false, std::memory_order_release);
    // Use PA's own active-state check rather than m_running, which
    // suspend() flips independently — calling Pa_StopStream on an
    // already-stopped (or never-started) stream returns an error but
    // nothing catastrophic.
    if (m_stream && Pa_IsStreamActive(m_stream) == 1) {
        Pa_StopStream(m_stream);
        LOG_INFO("Audio", "Audio engine stopped");
    }
}

void AudioEngine::shutdown() {
    stop();

    if (m_stream) {
        Pa_CloseStream(m_stream);
        m_stream = nullptr;
    }

    if (m_paInitialized) {
        Pa_Terminate();
        m_paInitialized = false;
    }
}

void AudioEngine::handleDeviceLost() {
    // Called from the UI thread when SDL reports the current audio
    // device disappeared. The PA stream is almost certainly in an
    // error state — stop and close it so a subsequent init() (with a
    // new device config from Preferences) can open fresh, without
    // leaving a dead stream behind. Leaves Pa_Initialize in place.
    m_running.store(false, std::memory_order_release);
    if (m_stream) {
        // Pa_StopStream may fail (stream already broken); ignore
        // errors — we're just trying to close cleanly.
        Pa_StopStream(m_stream);
        Pa_CloseStream(m_stream);
        m_stream = nullptr;
    }
    LOG_WARN("Audio", "Device lost — stream closed, engine suspended");
}

void AudioEngine::sendCommand(const AudioCommand& cmd) {
    if (m_commandQueue.push(cmd))
        m_cmdsProduced.fetch_add(1, std::memory_order_release);
}

void AudioEngine::quiesceCommands(std::chrono::milliseconds timeout) {
    using namespace std::chrono;

    // No live stream → no audio thread exists to race with.
    if (!m_stream || Pa_IsStreamActive(m_stream) == 0) return;

    const auto deadline = steady_clock::now() + timeout;

    if (!m_running.load(std::memory_order_acquire)) {
        // Suspended: the callback ticks the heartbeat but returns
        // silence without processCommands(), so the queue can't drain
        // and m_cmdsConsumed will never reach the target. The pending
        // commands are consumed by the first callback after resume,
        // BEFORE any rendering resumes, so it suffices to wait out any
        // callback that was already in flight when suspend() landed.
        const uint64_t s0 = m_rtSeq.load(std::memory_order_acquire);
        while (m_rtSeq.load(std::memory_order_acquire) == s0) {
            if (steady_clock::now() >= deadline) {
                LOG_WARN("Audio", "quiesceCommands: timed out (%lld ms) waiting "
                                  "for the suspended callback heartbeat",
                         static_cast<long long>(timeout.count()));
                break;
            }
            std::this_thread::yield();
        }
        return;
    }

    // Wait for a drain that started after our last send to finish.
    // processCommands() stores the produced-count it observed at the
    // START of the drain; consumed >= target therefore proves every
    // command enqueued before the target read was popped by that drain
    // (the produced RMWs form a release sequence, so observing their
    // count means the corresponding ring pushes happened-before the
    // drain's pops). No more sends can interleave: quiesceCommands runs
    // on the UI thread, the queue's only producer.
    const uint64_t target = m_cmdsProduced.load(std::memory_order_acquire);
    while (m_cmdsConsumed.load(std::memory_order_acquire) < target) {
        if (steady_clock::now() >= deadline) {
            LOG_WARN("Audio", "quiesceCommands: timed out (%lld ms) waiting for "
                              "the audio thread to consume %llu command(s)",
                     static_cast<long long>(timeout.count()),
                     static_cast<unsigned long long>(target));
            break;
        }
        std::this_thread::yield();
    }
}

bool AudioEngine::pollEvent(AudioEvent& event) {
    return m_eventQueue.pop(event);
}

// --- PortAudio callback (audio thread) ---

int AudioEngine::paCallback(
    const void* inputBuffer,
    void* outputBuffer,
    unsigned long framesPerBuffer,
    const PaStreamCallbackTimeInfo* timeInfo,
    PaStreamCallbackFlags statusFlags,
    void* userData)
{
    // Flush denormals to zero for the whole callback. Cheap (a couple of
    // MXCSR writes), idempotent, and must run on THIS (audio) thread —
    // see the YAWN_AUDIO_FLUSH_DENORMALS comment at the top of the file.
    YAWN_AUDIO_FLUSH_DENORMALS();

    auto* engine = static_cast<AudioEngine*>(userData);
    auto* output = static_cast<float*>(outputBuffer);
    auto* input = static_cast<const float*>(inputBuffer);

    // Fill helper — defensive, safe on null output (which can happen if
    // the device disappeared mid-stream on some PortAudio backends).
    auto fillSilence = [&]() {
        if (!output || !engine) return;
        const size_t n = static_cast<size_t>(framesPerBuffer)
                          * static_cast<size_t>(engine->m_config.outputChannels);
        std::memset(output, 0, n * sizeof(float));
    };

    // Nothing we can do without both the engine pointer and a writable
    // output buffer; ask PA to keep going rather than crash.
    if (!engine || !output) return paContinue;

    // Stash the measured ADC→DAC latency for this buffer (round-trip)
    // and the output-side latency. Cheap relaxed stores; pollLatencyLog
    // on the main thread reads + logs them periodically. If input and
    // output are different devices on independent clocks, round-trip
    // creeps up over time — this is how we see it.
    if (timeInfo) {
        engine->m_measuredRoundTripSec.store(
            timeInfo->outputBufferDacTime - timeInfo->inputBufferAdcTime,
            std::memory_order_relaxed);
        engine->m_measuredOutputLatencySec.store(
            timeInfo->outputBufferDacTime - timeInfo->currentTime,
            std::memory_order_relaxed);
    }

    // Record xrun / device-failure status flags so higher layers can
    // surface them (e.g. auto-suspend on repeated paOutputUnderflow).
    if (statusFlags != 0) {
        engine->m_callbackStatusFlags.fetch_or(static_cast<uint32_t>(statusFlags),
                                                std::memory_order_relaxed);
        // Count real under/overruns for the periodic latency log.
        if (statusFlags & (paInputOverflow | paOutputUnderflow))
            engine->m_xrunCount.fetch_add(1, std::memory_order_relaxed);
    }

    // Suspended: output silence and skip all processing. start()/stop()
    // toggle m_running; the flag is read with acquire ordering to pair
    // with the release store in start/stop.
    if (!engine->m_running.load(std::memory_order_acquire)) {
        // Keep the retirement heartbeat ticking while suspended so the
        // UI-side retire list's grace period still elapses (the
        // processAudio increment below is skipped on this path).
        engine->m_rtSeq.fetch_add(1, std::memory_order_relaxed);
        fillSilence();
        return paContinue;
    }

    try {
        engine->processAudio(input, output, framesPerBuffer);
    } catch (const std::exception& e) {
        LOG_ERROR("Audio", "CRASH in audio callback: %s", e.what());
        fillSilence();
        return paContinue;
    } catch (...) {
        LOG_ERROR("Audio", "CRASH in audio callback: unknown exception");
        fillSilence();
        return paContinue;
    }
    return paContinue;
}

void AudioEngine::prepareRecording(int track) {
    if (track < 0 || track >= kMaxTracks) return;

    // Audio pool — same sizing as the record-start path, so the
    // handler's resize becomes a no-op.
    auto& ars = m_audioRecordStates[track];
    constexpr int64_t kMaxRecSec = 300;
    const int64_t maxFrames = static_cast<int64_t>(
        m_config.sampleRate * kMaxRecSec);
    const int recCh = std::max({1, m_config.inputChannels, m_config.outputChannels});
    const size_t need = static_cast<size_t>(recCh) * maxFrames;
    if (ars.buffer.size() < need)
        ars.buffer.resize(need, 0.0f);

    // MIDI take vectors — first-take growth otherwise happens per
    // note on the audio thread. Reserve generously once here.
    auto& rs = m_trackRecordStates[track];
    if (rs.recordedNotes.capacity() < 4096) rs.recordedNotes.reserve(4096);
    if (rs.recordedCCs.capacity() < 2048)   rs.recordedCCs.reserve(2048);
    if (rs.pendingNotes.capacity() < 512)   rs.pendingNotes.reserve(512);
    if (rs.liveNotes.capacity() < TrackRecordState::kMaxLiveNotes)
        rs.liveNotes.reserve(TrackRecordState::kMaxLiveNotes);
}

void AudioEngine::releaseRecordedAudioBuffer(int track) {
    if (track < 0 || track >= kMaxTracks) return;
    auto& ars  = m_audioRecordStates[track];
    auto& xfer = m_recordedAudio[track];
    // A new recording may already have started on this track (the
    // start path re-filled ars.buffer) — never disturb it.
    if (ars.recording) {
        xfer.buffer.clear();
        xfer.strideFrames = 0;
        return;
    }
    if (ars.buffer.empty()) {
        // Pool round-trips back for the next take.
        ars.buffer.swap(xfer.buffer);
    } else {
        xfer.buffer.clear();
    }
    xfer.strideFrames = 0;
}

void AudioEngine::pollRetirements() {
    // No live stream → no audio callback can be running → safe to
    // destroy everything immediately (device lost, stop(), shutdown).
    if (!m_stream || Pa_IsStreamActive(m_stream) == 0) {
        m_retireList.clear();
        return;
    }
    m_retireList.purge();
}

void AudioEngine::pollLatencyLog() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    // First call logs immediately; thereafter throttle to ~2 s so the
    // log shows a readable time-series of monitoring latency.
    if (m_lastLatencyLog != steady_clock::time_point{} &&
        now - m_lastLatencyLog < seconds(2))
        return;
    m_lastLatencyLog = now;
    if (!m_stream) return;

    const double cpuPct = Pa_GetStreamCpuLoad(m_stream) * 100.0;
    const uint64_t xruns = m_xrunCount.load(std::memory_order_relaxed);

    // Negotiated stream latency from PortAudio — real, non-negative, and
    // available on every backend. This is the baseline monitoring
    // latency (input + output). Use this rather than the per-callback
    // ADC/DAC timestamps, which the PulseAudio/PipeWire backend doesn't
    // populate meaningfully (it yields negative deltas).
    double inMs = 0.0, outMs = 0.0;
    if (const PaStreamInfo* si = Pa_GetStreamInfo(m_stream)) {
        inMs  = si->inputLatency  * 1000.0;
        outMs = si->outputLatency * 1000.0;
    }

    // Per-callback ADC→DAC round-trip — meaningful only on backends that
    // fill the time info (ALSA/CoreAudio/ASIO); show "n/a" where it's
    // unreliable (negative) instead of logging noise.
    const double cbMs = m_measuredRoundTripSec.load(std::memory_order_relaxed) * 1000.0;
    char cb[24];
    if (cbMs >= 0.0) std::snprintf(cb, sizeof cb, "%.2fms", cbMs);
    else             std::snprintf(cb, sizeof cb, "n/a");

    LOG_INFO("AudioLatency",
             "cpu=%.1f%% in=%.2fms out=%.2fms io=%.2fms cb=%s xruns=%llu sr=%.0f buf=%d",
             cpuPct, inMs, outMs, inMs + outMs, cb,
             static_cast<unsigned long long>(xruns),
             m_config.sampleRate,
             static_cast<int>(m_config.framesPerBuffer));
}

void AudioEngine::processAudio(const float* input, float* output, unsigned long numFrames) {
    // Mark this thread as the realtime thread for the whole block so
    // deep code (VST3 param handoff, …) can pick lock-free paths.
    rt::AudioThreadScope rtScope;

    // Retirement heartbeat — exactly one tick per processAudio call
    // (suspended callbacks tick separately in paCallback). The UI-side
    // retire list frees swapped-out objects once this advances past
    // the grace window; relaxed is fine because only the relative
    // count matters, not data visibility (publish uses acq_rel).
    m_rtSeq.fetch_add(1, std::memory_order_relaxed);

    // Process any pending commands from the UI thread
    // (also populates m_liveInputMidi for virtual keyboard MIDI)
    for (int t = 0; t < kMaxTracks; ++t) m_liveInputMidi[t].clear();
    // The command handlers classify at-beat messages against THIS block's
    // beat window — publish the block size before draining.
    m_blockFrames = static_cast<int>(numFrames);
    // Snapshot the transport BPM BEFORE processing commands so we can
    // tell whether the queue carried a local tempo edit. The flag is
    // forwarded into LinkManager so a UI-driven change isn't clobbered
    // by the Link session-tempo read on the same buffer (race that
    // made the BPM box behave as read-only when peers were connected).
    const double bpmBeforeCmds = m_transport.bpm();
    processCommands();
    const bool localTempoChanged = (m_transport.bpm() != bpmBeforeCmds);

    // Ableton Link: sync tempo and beat position from network peers
    {
        double bpm = m_transport.bpm();
        double beat = m_transport.positionInBeats();
        bool playing = m_transport.isPlaying() && !m_transport.isCountingIn();
        m_linkManager.onAudioCallback(bpm, beat, playing, localTempoChanged);
        if (m_linkManager.enabled() && m_linkManager.numPeers() > 0) {
            m_transport.setBPM(bpm);
            if (!playing) {
                double spb = m_config.sampleRate * 60.0 / bpm;
                m_transport.setPositionInSamples(static_cast<int64_t>(beat * spb));
            }
        }
    }

#ifdef YAWN_HAS_VST3
    vst3::TransportScope pluginTransport(m_transport, m_pluginContinuousSamples);
    m_pluginContinuousSamples += static_cast<int64_t>(numFrames);
#endif

    int nc = m_config.outputChannels;
    int nf = static_cast<int>(numFrames);
    int inCh = m_config.inputChannels;

    // ── Input level metering ──
    // Scan input once per block and CAS-merge each channel's peak into
    // the atomic array. The UI thread (e.g. AutoSampleDialog) reads
    // these via consumeInputPeak(ch) which atomically swaps to zero,
    // so the next poll sees only "peak since last poll" — exactly
    // what a VU/peak meter wants.
    if (input && inCh > 0) {
        const int peakCh = std::min(inCh, kMaxInputPeakChannels);
        for (int c = 0; c < peakCh; ++c) {
            float blockPeak = 0.0f;
            for (int f = 0; f < nf; ++f) {
                const float s = std::abs(input[f * inCh + c]);
                if (s > blockPeak) blockPeak = s;
            }
            // CAS-update: replace stored peak only if our block's peak
            // is higher. Avoids the lost-update if the UI raced an
            // exchange in between (which would just mean the current
            // poll sees this block's peak, fine).
            float prev = m_inputPeak[c].load(std::memory_order_relaxed);
            while (blockPeak > prev) {
                if (m_inputPeak[c].compare_exchange_weak(prev, blockPeak,
                        std::memory_order_release,
                        std::memory_order_relaxed))
                    break;
            }
        }
    }

    // ── Live input → sidechain scratch ──
    // Map the interleaved PortAudio input (inCh-wide) into our
    // output-shaped scratch buffer (nc-wide) so any track using the
    // "Live Input" sidechain sentinel (-2) sees a buffer whose stride
    // matches the rendering buffer it's mixed against. Cheap; runs
    // unconditionally so the scratch is always coherent the moment a
    // track switches to sentinel -2 (no per-track conditional on the
    // hot path of the per-track loop).
    //   * mono input → duplicate to both output channels
    //   * stereo input → direct copy
    //   * multi-channel input → first two channels (the first stereo
    //     pair); higher pairs aren't reachable from the single Vocoder
    //     dropdown today, but if/when we add a per-track input-channel
    //     selector this is the place to consult m_trackAudioInputCh.
    if (input && inCh > 0) {
        const int copyCh = std::min(nc, std::max(1, inCh));
        for (int f = 0; f < nf; ++f) {
            const float* src = input + f * inCh;
            float* dst = m_inputAsSidechainBuf.data() + f * nc;
            if (inCh == 1) {
                const float v = src[0];
                for (int c = 0; c < nc; ++c) dst[c] = v;
            } else {
                for (int c = 0; c < copyCh; ++c) dst[c] = src[c];
                // If output is wider than input (rare), pad by mirroring
                // the last copied channel rather than leaving silence.
                for (int c = copyCh; c < nc; ++c) dst[c] = src[copyCh - 1];
            }
        }
    } else {
        std::memset(m_inputAsSidechainBuf.data(), 0,
                    nf * nc * sizeof(float));
    }

    // Clear per-track buffers (pointers already set up in init)
    for (int t = 0; t < kMaxTracks; ++t) {
        std::memset(m_trackBufferPtrs[t], 0, nf * nc * sizeof(float));
    }

    // Route audio input to monitored tracks (add to track buffer for monitoring)
    // MonitorMode: 0=Auto (only when armed), 1=In (always), 2=Off (never)
    if (input && m_hasInputDevice) {
        for (int t = 0; t < kMaxTracks; ++t) {
            if (m_trackType[t] != 0) continue;
            bool shouldMonitor = (m_trackMonitorMode[t] == 1) ||
                                 (m_trackMonitorMode[t] == 0 && m_trackArmed[t]);
            if (!shouldMonitor) continue;
            int inputCh = m_trackAudioInputCh[t];
            if (inputCh <= 0) continue;
            float* dst = m_trackBufferPtrs[t];
            for (int f = 0; f < nf; ++f) {
                if (m_trackMono[t]) {
                    int srcIdx = ((inputCh - 1) / 2) * 2;
                    if (srcIdx >= inCh) srcIdx = 0;
                    float mono = (input[f * inCh + srcIdx] +
                                  (srcIdx + 1 < inCh ? input[f * inCh + srcIdx + 1] : input[f * inCh + srcIdx])) * 0.5f;
                    dst[f * nc + 0] += mono;
                    dst[f * nc + 1] += mono;
                } else if (inputCh % 2 == 1 && inputCh >= 3) {
                    int ch0 = inputCh - 2;
                    int ch1 = inputCh - 1;
                    if (ch0 < inCh) dst[f * nc + 0] += input[f * inCh + ch0];
                    if (ch1 < inCh) dst[f * nc + (nc > 1 ? 1 : 0)] += input[f * inCh + ch1];
                } else {
                    int ch0 = (inputCh - 1) < inCh ? (inputCh - 1) : 0;
                    int ch1 = inputCh < inCh ? inputCh : ch0;
                    dst[f * nc + 0] += input[f * inCh + ch0];
                    if (nc > 1) dst[f * nc + 1] += input[f * inCh + ch1];
                }
            }
        }
    }

    // ── Private audio capture (auto-sampler / sample tools) ──
    //
    // Independent of transport state — runs whenever a request is in
    // flight. Single-slot lock-free SPSC: load the pointer, write
    // up to `frames` worth of input into the caller's interleaved
    // buffer, signal done when filled, release the slot.
    if (auto* req = m_privateCapture.load(std::memory_order_acquire)) {
        const int64_t alreadyWritten =
            req->framesWritten.load(std::memory_order_relaxed);
        const int64_t remaining = req->frames - alreadyWritten;
        if (remaining <= 0) {
            // Already complete — release slot defensively. (Shouldn't
            // happen: we usually clear the slot in the same iteration
            // that fills it. But a UI thread that submits a frames=0
            // request would land here.)
            req->done.store(true, std::memory_order_release);
            m_privateCapture.store(nullptr, std::memory_order_release);
        } else {
            const int64_t toCopy = std::min<int64_t>(nf, remaining);
            const int reqCh = req->channels;
            const int srcBase = std::max(0, std::min(req->inputChannel, inCh - 1));
            const float* src = input;   // null-safe path below
            float* dstBase = req->buffer.data() + alreadyWritten * reqCh;
            for (int64_t f = 0; f < toCopy; ++f) {
                for (int c = 0; c < reqCh; ++c) {
                    const int sc = std::min(srcBase + c, std::max(0, inCh - 1));
                    dstBase[f * reqCh + c] =
                        (src && inCh > 0) ? src[f * inCh + sc] : 0.0f;
                }
            }
            const int64_t newWritten = alreadyWritten + toCopy;
            req->framesWritten.store(newWritten, std::memory_order_release);
            if (newWritten >= req->frames) {
                req->done.store(true, std::memory_order_release);
                m_privateCapture.store(nullptr, std::memory_order_release);
            }
        }
    }

    // Count-in / record-grid waits resolve BEFORE capture so a punch-in
    // that lands mid-block starts at the exact beat, not at the next
    // callback boundary.
    resolvePendingRecordStarts(nf);

    // Capture audio for recording from hardware input
    // (resample recording happens later, after track buffers are fully rendered)
    if (m_transport.isRecording() && !m_transport.isCountingIn() && input && m_hasInputDevice) {
        const double blockStartBeat = m_transport.positionInBeats();
        const double spb = m_transport.samplesPerBeat();
        for (int t = 0; t < kMaxTracks; ++t) {
            if (m_trackType[t] != 0) continue;
            if (m_trackResampleSource[t] >= 0) continue; // handled after rendering
            auto& ars = m_audioRecordStates[t];
            if (!ars.recording || ars.pendingStart || !m_trackArmed[t]) continue;

            // When the take starts on a grid beat inside this block,
            // drop the leading frames that belong to the pre-roll so
            // sample 0 of the take is the punch-in point.
            int64_t startOffset = 0;
            if (spb > 0.0) {
                const double rel = ars.recordStartBeat - blockStartBeat;
                if (rel > 0.0)
                    startOffset = std::min<int64_t>(
                        nf, static_cast<int64_t>(std::llround(rel * spb)));
            }
            if (startOffset >= nf) continue;

            int64_t remaining = ars.maxFrames - ars.recordedFrames;
            if (remaining <= 0) {
                RecordBufferFullEvent bfe;
                bfe.trackIndex = t;
                bfe.sceneIndex = ars.targetScene;
                bfe.frameCount = ars.recordedFrames;
                m_eventQueue.push(bfe);
                finalizeAudioRecord(t);
                continue;
            }
            int64_t framesToCopy = std::min(nf - startOffset, remaining);

            // Deinterleave input into non-interleaved record buffer
            for (int ch = 0; ch < ars.channels; ++ch) {
                int srcCh = (ch < inCh) ? ch : (inCh - 1);
                float* dst = ars.buffer.data() + ch * ars.maxFrames + ars.recordedFrames;
                for (int64_t f = 0; f < framesToCopy; ++f) {
                    dst[f] = input[(f + startOffset) * inCh + srcCh];
                }
            }
            ars.recordedFrames += framesToCopy;
        }
    }

    // Detect count-in → play transition. When count-in just ended,
    // any clip launches that were scheduled with NextBar/NextBeat
    // quantize while count-in was running need their boundary
    // detection re-armed. Without this, the per-engine
    // m_lastQuantizeCheck (set to 0 every block during count-in
    // because position doesn't advance) makes the first post-
    // count-in block's "are we at a new bar?" check return false,
    // and the launch waits one extra bar — symptom: scene-clicked
    // tracks come in 1 bar late on the armed-track-with-count-in
    // gesture.
    {
        const bool nowCountingIn = m_transport.isCountingIn();
        if (m_prevWasCountingIn && !nowCountingIn) {
            m_clipEngine.resetQuantizeCheck();
            m_midiClipEngine.resetQuantizeCheck();
            // Trigger an explicit downbeat click — see metronome
            // header for the why. Without this the user hears
            // 4 count-in clicks → silence → beat-1-of-play click
            // and naturally interprets the beat-1 click as "start
            // playing now," recording their performance one bar
            // late inside the captured clip.
            m_metronome.triggerDownbeatClick();
        }
        m_prevWasCountingIn = nowCountingIn;
    }

    // Render each track's clip into its own buffer
    m_arrPlayback.applyPendingClips();
    m_clipEngine.checkAndFirePending();
    // Audio follow actions: the clip engine is driven per-track via
    // processTrackToBuffer() below (not process()), so its bar-counting /
    // follow-action check must be invoked here explicitly. The MIDI engine
    // does this inside its process() call further down.
    m_clipEngine.checkFollowActions();
    m_midiClipEngine.checkAndFirePending();
    checkPendingRecordStops(nf);
    for (int t = 0; t < kMaxTracks; ++t) {
        if (m_arrPlayback.isTrackActive(t)) {
            // Arrangement mode: play from timeline
            m_arrPlayback.processAudioTrack(t, m_trackBufferPtrs[t], nf, nc);
            m_arrPlayback.processMidiTrack(t, m_trackMidiBuffers[t], nf);
        } else {
            // Session mode: play from clip slots
            m_clipEngine.processTrackToBuffer(t, m_trackBufferPtrs[t], nf, nc);
        }
    }
    // Generate MIDI from session MIDI clips (only for non-arrangement tracks)
    m_midiClipEngine.process(m_trackMidiBuffers.data(), nf);

    // For recording tracks, clear clip MIDI so only live input goes through
    // effects and gets recorded (standard DAW behavior: clip playback is
    // suspended on the recording track).
    if (m_transport.isRecording()) {
        for (int t = 0; t < kMaxTracks; ++t) {
            if (m_trackType[t] == 1 && m_trackRecordStates[t].recording
                && m_trackArmed[t])
                m_trackMidiBuffers[t].clear();
        }
    }

    // Merge live MIDI input into track MIDI buffers
    // (hardware MIDI from MidiEngine + virtual keyboard from m_liveInputMidi)
    if (m_midiEngine) {
        m_midiEngine->process(nf);
        for (int t = 0; t < kMaxTracks; ++t) {
            const auto& liveBuf = m_midiEngine->trackBuffer(t);
            for (int i = 0; i < liveBuf.count(); ++i)
                m_trackMidiBuffers[t].addMessage(liveBuf[i]);
        }
    }
    for (int t = 0; t < kMaxTracks; ++t) {
        const auto& vkBuf = m_liveInputMidi[t];
        for (int i = 0; i < vkBuf.count(); ++i)
            m_trackMidiBuffers[t].addMessage(vkBuf[i]);
    }

    // Drain the live-code scheduled-note queue: entries whose atBeat falls
    // inside this block's beat window are inserted with sub-block frame
    // offsets (sample-accurate); late entries follow the late policy.
    drainScheduledNotes(nf);

    // Capture pre-effect MIDI for recording (raw input: held chords, etc.)
    // Recording pre-effect means the clip stores your actual key presses.
    // On playback, MIDI effects (arpeggiator, etc.) re-process them.
    if (m_transport.isRecording() && !m_transport.isCountingIn()) {
        for (int t = 0; t < kMaxTracks; ++t) {
            if (m_trackType[t] != 1 || !m_trackRecordStates[t].recording
                || m_trackRecordStates[t].pendingStart || !m_trackArmed[t])
                continue;
            auto& rs = m_trackRecordStates[t];
            double currentBeat = m_transport.positionInBeats();
            const auto& buf = m_trackMidiBuffers[t];
            for (int i = 0; i < buf.count(); ++i) {
                const auto& msg = buf[i];
                double msgBeat = currentBeat +
                    (static_cast<double>(msg.frameOffset) / m_config.sampleRate) *
                    (m_transport.bpm() / 60.0);
                double relBeat = msgBeat - rs.recordStartBeat;
                // Events before the punch-in point (possible when the
                // start grid beat falls inside this block) belong to
                // the pre-roll — don't fold them onto beat 0.
                if (relBeat < -1e-9) continue;
                if (relBeat < 0.0) relBeat = 0.0;

                if (msg.type == midi::MidiMessage::Type::NoteOn && msg.velocity > 0) {
                    TrackRecordState::PendingNote pn;
                    pn.pitch = msg.note;
                    pn.channel = msg.channel;
                    pn.velocity = msg.velocity;
                    pn.startBeat = relBeat;
                    // Publish to the live-view array as a held note
                    // (endBeat < 0). Write the fields, THEN bump the
                    // count with release so the UI never sees a slot
                    // before it's fully written.
                    int li = rs.liveNoteCount.load(std::memory_order_relaxed);
                    if (li < static_cast<int>(rs.liveNotes.size())) {
                        rs.liveNotes[li].startBeat = static_cast<float>(relBeat);
                        rs.liveNotes[li].endBeat   = -1.0f;
                        rs.liveNotes[li].pitch     = msg.note;
                        pn.liveIndex = li;
                        rs.liveNoteCount.store(li + 1, std::memory_order_release);
                    }
                    rs.pendingNotes.push_back(pn);
                }
                else if (msg.type == midi::MidiMessage::Type::NoteOff ||
                         (msg.type == midi::MidiMessage::Type::NoteOn && msg.velocity == 0)) {
                    for (auto it = rs.pendingNotes.begin(); it != rs.pendingNotes.end(); ++it) {
                        if (it->pitch == msg.note && it->channel == msg.channel) {
                            midi::MidiNote note;
                            note.startBeat = it->startBeat;
                            note.duration = std::max(0.01, relBeat - it->startBeat);
                            note.pitch = it->pitch;
                            note.channel = it->channel;
                            note.velocity = static_cast<uint16_t>(it->velocity * 512);
                            if (note.velocity == 0) note.velocity = 1;
                            rs.recordedNotes.push_back(note);
                            // Close the held live note so the UI stops
                            // extending it to the playhead. Plain store
                            // to an already-published slot — a torn read
                            // is cosmetic for one block.
                            if (it->liveIndex >= 0 &&
                                it->liveIndex < static_cast<int>(rs.liveNotes.size()))
                                rs.liveNotes[it->liveIndex].endBeat =
                                    static_cast<float>(relBeat);
                            rs.pendingNotes.erase(it);
                            break;
                        }
                    }
                }
                else if (msg.type == midi::MidiMessage::Type::ControlChange) {
                    midi::MidiCCEvent cc;
                    cc.beat = relBeat;
                    cc.ccNumber = msg.ccNumber;
                    cc.value = static_cast<uint32_t>(msg.value) << 25;
                    cc.channel = msg.channel;
                    rs.recordedCCs.push_back(cc);
                }
            }
        }
    }

    // Route resampling: copy source track's buffer into destination track's buffer.
    // Source track buffers already contain clip audio rendered above.
    // For instrument tracks that also have resampling, this adds the source audio
    // to the buffer before the instrument processes (instrument output adds on top).
    for (int t = 0; t < kMaxTracks; ++t) {
        int src = m_trackResampleSource[t];
        if (src < 0 || src >= kMaxTracks || src == t) continue;
        const float* srcBuf = m_trackBufferPtrs[src];
        float* dstBuf = m_trackBufferPtrs[t];
        for (int f = 0; f < nf * nc; ++f)
            dstBuf[f] += srcBuf[f];
    }

    // Process instruments: MIDI effects → instrument
    for (int t = 0; t < kMaxTracks; ++t) {
        // Read the atomic published slot, not the owning unique_ptr —
        // the UI may swap instruments mid-callback via setInstrument;
        // the retired old object stays alive past this block.
        auto* inst = m_instrumentsPub[t].load(std::memory_order_acquire);
        if (!inst) {
            m_trackMidiBuffers[t].clear();
            continue;
        }

        // Set sidechain input from designated source track.
        //   -1  → none (clear)
        //   -2  → live audio input (mapped to output layout above)
        //   0..kMaxTracks-1 → that track's pre-mixer rendered buffer
        // The -2 path goes through m_inputAsSidechainBuf which has
        // already been filled at the top of processAudio() with the
        // PortAudio input mapped to the output channel count.
        int scSrc = m_trackSidechainSource[t];
        const float* scBuf = nullptr;
        if (scSrc == -2)
            scBuf = m_inputAsSidechainBuf.data();
        else if (scSrc >= 0 && scSrc < kMaxTracks && scSrc != t)
            scBuf = m_trackBufferPtrs[scSrc];
        inst->setSidechainInput(scBuf);
        // Same routing for the track's audio-effect chain — the
        // sidechain-aware effects (Noise Gate, Envelope Follower,
        // future sidechain-compressor) consume it the same way the
        // instrument does. Cheap fan-out — the chain just forwards
        // the pointer to each slot.
        m_mixer.trackEffects(t).setSidechainInput(scBuf);

        // Run MIDI effect chain on this track's MIDI buffer
        if (m_midiEffectChains[t].count() > 0) {
            midi::TransportInfo ti;
            ti.bpm = m_transport.bpm();
            ti.positionInBeats = m_transport.positionInBeats();
            ti.positionInSamples = m_transport.positionInSamples();
            ti.sampleRate = m_config.sampleRate;
            ti.samplesPerBeat = ti.sampleRate * 60.0 / ti.bpm;
            ti.playing = m_transport.isPlaying() && !m_transport.isCountingIn();
            ti.beatsPerBar = m_transport.beatsPerBar();
            ti.beatDenominator = m_transport.denominator();
            m_midiEffectChains[t].process(m_trackMidiBuffers[t], nf, ti);
        }

        // Publish note-ons to the visual note bus (lock-free) so scene
        // scripts can react to what this track is playing — post MIDI-FX
        // so arpeggiator/chord-generated notes are included. Cheap; the
        // visual thread drains it each frame (see VisualEngine::tick).
        {
            const auto& mb = m_trackMidiBuffers[t];
            for (int i = 0; i < mb.count(); ++i) {
                const auto& msg = mb[i];
                if (msg.isNoteOn())
                    visual::VisualNoteBus::instance().push(
                        static_cast<uint8_t>(t), msg.channel, msg.note,
                        msg.velocity7());
            }
        }

        // Render instrument into track buffer (adds to existing audio)
        if (!inst->bypassed()) {
            inst->process(m_trackBufferPtrs[t], nf, nc,
                          m_trackMidiBuffers[t]);
        }
        m_trackMidiBuffers[t].clear();
    }

    // Apply automation envelopes to parameters before mixer runs
    {
        automation::AutomationEngine::Context actx;
        actx.positionInBeats = m_transport.positionInBeats();
        actx.isPlaying = m_transport.isPlaying() && !m_transport.isCountingIn();
        actx.mixer = &m_mixer;
        for (int t = 0; t < kMaxTracks; ++t) {
            actx.instruments[t] = m_instrumentsPub[t].load(std::memory_order_acquire);
            actx.trackFx[t] = &m_mixer.trackEffects(t);
            actx.midiEffectChains[t] = &m_midiEffectChains[t];
            actx.trackLanes[t] = &m_trackAutoLanes[t];

            // Audio clip automation
            const auto& audioState = m_clipEngine.trackState(t);
            if (audioState.active && audioState.clip && audioState.clipAutomation) {
                actx.clips[t].playing = true;
                // Convert frame position to beats
                double spb = m_transport.samplesPerBeat();
                actx.clips[t].clipLocalBeat = (spb > 0.0) ?
                    static_cast<double>(audioState.playPosition - audioState.clip->loopStart) / spb : 0.0;
                actx.clips[t].clipLengthBeats = (spb > 0.0) ?
                    static_cast<double>(audioState.clip->lengthInFrames()) / spb : 0.0;
                actx.clips[t].clipLanes = audioState.clipAutomation;
            }

            // MIDI clip automation (overrides audio clip if both active)
            const auto& midiState = m_midiClipEngine.trackState(t);
            if (midiState.active && midiState.clip && midiState.clipAutomation) {
                actx.clips[t].playing = true;
                actx.clips[t].clipLocalBeat = midiState.playPositionBeats;
                actx.clips[t].clipLengthBeats = midiState.clip->lengthBeats();
                actx.clips[t].clipLanes = midiState.clipAutomation;
            }
            // Per-clip auto-rec override flows through the side
            // channel mirrored on LaunchClipMsg / LaunchMidiClipMsg
            // / SetClipAutoRecordDisabledMsg. Only set when the
            // track has a playing clip — touch values without an
            // active clip flow through the standard track-level
            // arming logic.
            if (actx.clips[t].playing)
                actx.clips[t].autoRecordDisabled = m_clipAutoRecordDisabled[t];
        }
        m_automationEngine.process(actx);
    }

    // Resolve LFO phase links: linked LFOs recompute output using leader's base phase
    for (int t = 0; t < kMaxTracks; ++t) {
        auto& chain = m_midiEffectChains[t];
        const auto* snap = chain.rtSnapshot();
        if (!snap) continue;
        for (int e = 0; e < snap->count; ++e) {
            auto* fx = snap->ptrs[e];
            if (!fx || fx->bypassed() || !fx->isLinkedToSource()) continue;

            uint32_t targetId = fx->linkSourceId();
            if (targetId == fx->instanceId()) continue; // no self-link

            // Scan all chains for leader with matching instanceId
            midi::MidiEffect* leader = nullptr;
            for (int lt = 0; lt < kMaxTracks && !leader; ++lt) {
                const auto* lsnap = m_midiEffectChains[lt].rtSnapshot();
                if (!lsnap) continue;
                for (int le = 0; le < lsnap->count; ++le) {
                    auto* lfx = lsnap->ptrs[le];
                    if (lfx && lfx->instanceId() == targetId) {
                        leader = lfx;
                        break;
                    }
                }
            }
            if (leader && !leader->bypassed())
                fx->overridePhase(leader->currentPhase());
        }
    }

    // Apply LFO modulation offsets (after automation sets base values)
    for (int t = 0; t < kMaxTracks; ++t) {
        auto& chain = m_midiEffectChains[t];
        const auto* snap = chain.rtSnapshot();
        if (!snap) continue;
        for (int e = 0; e < snap->count; ++e) {
            auto* fx = snap->ptrs[e];
            if (!fx) continue;

            // Visual targets (types 4/5) can't be applied here — the visual
            // layer lives on the UI thread (GL context). Publish the LFO's
            // output to VisualModBus keyed by this (track, slot); the UI
            // frame loop composes it onto the layer. Writing 0 when
            // bypassed/idle lets the UI relax the offset (auto-undo).
            if (fx->modulationTargetType() >= midi::LFO::TgtVisualKnob) {
                const float mv = (fx->bypassed() || !fx->hasModulationOutput())
                                     ? 0.0f : fx->modulationValue();
                visual::VisualModBus::instance().write(t, e, mv);
                continue;
            }

            // When an LFO stops modulating (bypassed / depth+bias=0),
            // undo the offset it last applied so the user's base value
            // isn't left frozen at the last modulation position.
            if (fx->bypassed() || !fx->hasModulationOutput()) {
                const float prev = fx->lastAppliedOffset();
                if (prev != 0.0f) {
                    const int ttype  = fx->modulationTargetType();
                    const int tchain = fx->modulationTargetChain();
                    const int tparam = fx->modulationTargetParam();
                    switch (ttype) {
                    case 0:
                        if (auto* i2 = m_instrumentsPub[t].load(std::memory_order_acquire))
                            i2->setParameter(
                                tparam, i2->getParameter(tparam) - prev);
                        break;
                    case 1:
                        if (auto* afx = m_mixer.trackEffects(t).effectAtRt(tchain))
                            afx->setParameter(tparam, afx->getParameter(tparam) - prev);
                        break;
                    case 2:
                        if (auto* mfx = chain.effectRt(tchain); mfx && tchain != e)
                            mfx->setParameter(tparam, mfx->getParameter(tparam) - prev);
                        break;
                    case 3: {
                        const auto& ch = m_mixer.trackChannel(t);
                        if (tparam == 0)
                            m_mixer.setTrackVolume(t, std::clamp(ch.volume - prev, 0.0f, 2.0f));
                        else if (tparam == 1)
                            m_mixer.setTrackPan(t, std::clamp(ch.pan - prev, -1.0f, 1.0f));
                        else if (tparam >= 3 && tparam <= 10)
                            m_mixer.setSendLevel(t, tparam - 3,
                                std::clamp(ch.sends[tparam - 3].level - prev, 0.0f, 1.0f));
                        break;
                    }
                    }
                    fx->setLastAppliedOffset(0.0f);
                }
                continue;
            }

            float modVal = fx->modulationValue();
            int tgtType  = fx->modulationTargetType();
            int tgtChain = fx->modulationTargetChain();
            int tgtParam = fx->modulationTargetParam();
            // Undo last frame's offset before applying new one — the
            // engine stashes it per-LFO so the effective base value
            // stays stable across frames (otherwise the previous offset
            // bakes in and modulation accumulates to the clamp limit).
            const float prevOffset = fx->lastAppliedOffset();

            // Apply modulation as offset on current parameter value
            switch (tgtType) {
            case 0: // Instrument
                if (auto* i2 = m_instrumentsPub[t].load(std::memory_order_acquire)) {
                    auto info = i2->parameterInfo(tgtParam);
                    float range = info.maxValue - info.minValue;
                    float offset = modVal * range;
                    float base = i2->getParameter(tgtParam) - prevOffset;
                    float newVal = std::clamp(base + offset, info.minValue, info.maxValue);
                    i2->setParameter(tgtParam, newVal);
                    fx->setLastAppliedOffset(newVal - base);
                }
                break;
            case 1: { // Audio effect
                auto* afx = m_mixer.trackEffects(t).effectAtRt(tgtChain);
                if (afx) {
                    auto info = afx->parameterInfo(tgtParam);
                    float range = info.maxValue - info.minValue;
                    float offset = modVal * range;
                    float base = afx->getParameter(tgtParam) - prevOffset;
                    float newVal = std::clamp(base + offset, info.minValue, info.maxValue);
                    afx->setParameter(tgtParam, newVal);
                    fx->setLastAppliedOffset(newVal - base);
                }
                break;
            }
            case 2: { // MIDI effect (on same track, different slot)
                auto* mfx = chain.effectRt(tgtChain);
                if (mfx && tgtChain != e) { // don't self-modulate
                    auto info = mfx->parameterInfo(tgtParam);
                    float range = info.maxValue - info.minValue;
                    float offset = modVal * range;
                    float base = mfx->getParameter(tgtParam) - prevOffset;
                    float newVal = std::clamp(base + offset, info.minValue, info.maxValue);
                    mfx->setParameter(tgtParam, newVal);
                    fx->setLastAppliedOffset(newVal - base);
                }
                break;
            }
            case 3: { // Mixer
                // tgtParam maps to MixerParam enum: 0=Volume, 1=Pan, 2=Mute, 3-10=SendLevel0-7
                const auto& ch = m_mixer.trackChannel(t);
                if (tgtParam == 0) { // Volume
                    const float offset = modVal * 2.0f;
                    const float base = ch.volume - prevOffset;
                    const float newVal = std::clamp(base + offset, 0.0f, 2.0f);
                    m_mixer.setTrackVolume(t, newVal);
                    fx->setLastAppliedOffset(newVal - base);
                } else if (tgtParam == 1) { // Pan
                    const float offset = modVal * 2.0f;
                    const float base = ch.pan - prevOffset;
                    const float newVal = std::clamp(base + offset, -1.0f, 1.0f);
                    m_mixer.setTrackPan(t, newVal);
                    fx->setLastAppliedOffset(newVal - base);
                } else if (tgtParam >= 3 && tgtParam <= 10) { // Send levels
                    int sendIdx = tgtParam - 3;
                    const float offset = modVal;
                    const float base = ch.sends[sendIdx].level - prevOffset;
                    const float newVal = std::clamp(base + offset, 0.0f, 1.0f);
                    m_mixer.setSendLevel(t, sendIdx, newVal);
                    fx->setLastAppliedOffset(newVal - base);
                }
                break;
            }
            }
        }
    }

    // Push the host tempo to every effect chain before the mixer runs
    // them, so tempo-synced effects (Beat Repeat, Delay sync, …) line up
    // with the transport this block.
    m_mixer.setChainsTempo(m_transport.bpm(),
                           m_transport.positionInBeats(),
                           m_transport.isPlaying() && !m_transport.isCountingIn());

    // Run mixer: per-track insert FX, fader/pan/mute/solo, sends→returns, master
    // Mixer clears output before writing
    m_mixer.process(m_trackBufferPtrs, kMaxTracks, output, nf, nc);

    // Capture resample recording AFTER mixer insert FX so resampling records
    // the source track's post-FX output (including VST3/ARA2 effects).
    if (m_transport.isRecording() && !m_transport.isCountingIn()) {
        for (int t = 0; t < kMaxTracks; ++t) {
            if (m_trackType[t] != 0) continue;
            int src = m_trackResampleSource[t];
            if (src < 0 || src >= kMaxTracks) continue;
            auto& ars = m_audioRecordStates[t];
            if (!ars.recording || ars.pendingStart || !m_trackArmed[t]) continue;

            int64_t remaining = ars.maxFrames - ars.recordedFrames;
            if (remaining <= 0) {
                RecordBufferFullEvent bfe;
                bfe.trackIndex = t;
                bfe.sceneIndex = ars.targetScene;
                bfe.frameCount = ars.recordedFrames;
                m_eventQueue.push(bfe);
                finalizeAudioRecord(t);
                continue;
            }
            int64_t framesToCopy = std::min(static_cast<int64_t>(nf), remaining);

            // Record from source track's post-FX interleaved stereo buffer
            const float* srcBuf = m_trackBufferPtrs[src];
            for (int ch = 0; ch < ars.channels && ch < nc; ++ch) {
                float* dst = ars.buffer.data() + ch * ars.maxFrames + ars.recordedFrames;
                for (int64_t f = 0; f < framesToCopy; ++f) {
                    dst[f] = srcBuf[f * nc + ch];
                }
            }
            ars.recordedFrames += framesToCopy;
        }
    }

    // Metronome: add click directly to master output (bypasses mixer routing)
    // During count-in, use the count-in elapsed position so the metronome
    // clicks on every beat of the count-in bar(s).
    {
        int64_t metroPos = m_transport.isCountingIn()
            ? m_transport.countInElapsedSamples()
            : m_transport.positionInSamples();
        m_metronome.process(output, nf, nc,
                            m_transport.bpm(),
                            metroPos,
                            m_transport.isPlaying(),
                            m_transport.isRecording());
    }

    // Add test tone on top of mixer output (bypasses mixer routing)
    if (m_testTone.enabled) {
        double phaseInc = 2.0 * M_PI * m_testTone.frequency / m_config.sampleRate;
        for (int i = 0; i < nf; ++i) {
            float sample = static_cast<float>(std::sin(m_testTone.phase)) * 0.3f;
            for (int ch = 0; ch < nc; ++ch) {
                output[i * nc + ch] += sample;
            }
            m_testTone.phase += phaseInc;
            if (m_testTone.phase >= 2.0 * M_PI) {
                m_testTone.phase -= 2.0 * M_PI;
            }
        }
    }

    // Advance transport
    m_transport.advance(nf);

    // Reset arrangement playback state when loop wraps
    if (m_transport.didLoopWrap()) {
        m_arrPlayback.resetAllTracks();
        // Beats restarted at the loop start — parked at-beat notes beyond
        // the old end are musically stale (docs/live-coding.md §3.2).
        flushScheduledNotes();
    }

    // Periodically send position updates to the UI (~30 Hz)
    m_posUpdateCounter += nf;
    int updateInterval = static_cast<int>(m_config.sampleRate / 30.0);
    if (m_posUpdateCounter >= updateInterval) {
        m_posUpdateCounter -= updateInterval;
        emitPositionUpdate();
        emitClipStates();
        emitMeterUpdates();
    }
}

void AudioEngine::startMidiRecord(int trackIndex, int sceneIndex, bool overdub,
                                  int recordLengthBars, QuantizeMode quantize) {
    if (trackIndex < 0 || trackIndex >= kMaxTracks || m_trackType[trackIndex] != 1)
        return;

    // ── Stop anything currently playing on this track ──
    // Only one clip per track can play OR record at a time. Immediate
    // stop: the previous clip should end when the take is armed. Flush
    // held notes so they don't sustain into the recording.
    m_clipEngine.scheduleStop(trackIndex, QuantizeMode::None);
    m_midiClipEngine.scheduleStop(trackIndex, QuantizeMode::None);
    for (uint8_t n = 0; n < 128; ++n) {
        m_trackMidiBuffers[trackIndex].addMessage(
            midi::MidiMessage::noteOff(0, n, 0, 0));
    }

    auto& rs = m_trackRecordStates[trackIndex];
    rs.reset();
    // Allocate the live-view note buffer once (reused on subsequent
    // records). Sized before `recording` is published so the UI never
    // sees a recording track with an empty buffer.
    if (static_cast<int>(rs.liveNotes.size()) != TrackRecordState::kMaxLiveNotes)
        rs.liveNotes.resize(TrackRecordState::kMaxLiveNotes);
    rs.recording = true;
    rs.targetScene = sceneIndex;
    rs.overdub = overdub;
    rs.targetLengthBars = recordLengthBars;
    rs.usedCountIn = true;

    const double now = m_transport.positionInBeats();
    const bool wasPlaying = m_transport.isPlaying();
    if (!m_transport.isRecording())
        m_transport.startRecording();

    // Record quantize applies whether the transport is already rolling
    // or this message starts it. From stop, target 0/bar-boundary is
    // immediate; a mid-bar position waits for the next grid boundary
    // (after the count-in, if one is configured).
    const double target =
        nextRecordGridBeat(now, quantize, m_transport.beatsPerBar());
    rs.startTargetBeat = target;
    rs.recordStartBeat = target;
    rs.pendingStart = target > now + 1e-9;

    if (!wasPlaying) {
        if (m_transport.countInBars() > 0) {
            m_transport.beginCountIn();
            rs.pendingStart = true;
            rs.startAfterCountIn = true;
            m_transport.play();
        } else {
            m_transport.play();
            m_clipEngine.resetQuantizeCheck();
            m_midiClipEngine.resetQuantizeCheck();
        }
    } else if (m_transport.isCountingIn()) {
        // Another track armed the count-in; wait for it to finish,
        // then for the record grid if the target is still ahead.
        rs.pendingStart = true;
        rs.startAfterCountIn = true;
    }

    LOG_INFO("Audio",
             "startMidiRecord: track=%d scene=%d quantize=%d wasPlaying=%d pending=%d target=%.3f",
             trackIndex, sceneIndex, static_cast<int>(quantize),
             wasPlaying ? 1 : 0, rs.pendingStart ? 1 : 0, rs.startTargetBeat);
}

void AudioEngine::startAudioRecord(int trackIndex, int sceneIndex, bool overdub,
                                   int recordLengthBars, QuantizeMode quantize) {
    if (trackIndex < 0 || trackIndex >= kMaxTracks || m_trackType[trackIndex] != 0)
        return;

    m_clipEngine.scheduleStop(trackIndex, QuantizeMode::None);
    m_midiClipEngine.scheduleStop(trackIndex, QuantizeMode::None);

    auto& ars = m_audioRecordStates[trackIndex];
    ars.reset();
    ars.targetScene = sceneIndex;
    ars.overdub = overdub;
    ars.targetLengthBars = recordLengthBars;
    ars.channels = (m_trackResampleSource[trackIndex] >= 0)
                       ? std::max(1, m_config.outputChannels)
                       : std::max(1, m_config.inputChannels);
    // Buffer sized BEFORE recording=true so the UI thread, which polls
    // liveAudioRecording() each frame, never sees recording==true while
    // ars.buffer is mid-resize. Allocates only as a fallback — App calls
    // prepareRecording() on the UI thread first.
    static constexpr int64_t kMaxRecordSec = 300;
    ars.maxFrames = static_cast<int64_t>(m_config.sampleRate * kMaxRecordSec);
    const size_t need = static_cast<size_t>(ars.channels) * ars.maxFrames;
    if (ars.buffer.size() < need)
        ars.buffer.resize(need, 0.0f);
    ars.recordedFrames = 0;
    ars.recording = true;   // publish — UI may now read
    ars.usedCountIn = true;

    const double now = m_transport.positionInBeats();
    const bool wasPlaying = m_transport.isPlaying();
    if (!m_transport.isRecording())
        m_transport.startRecording();

    const double target =
        nextRecordGridBeat(now, quantize, m_transport.beatsPerBar());
    ars.startTargetBeat = target;
    ars.recordStartBeat = target;
    ars.pendingStart = target > now + 1e-9;

    if (!wasPlaying) {
        if (m_transport.countInBars() > 0) {
            m_transport.beginCountIn();
            ars.pendingStart = true;
            ars.startAfterCountIn = true;
            m_transport.play();
        } else {
            m_transport.play();
            m_clipEngine.resetQuantizeCheck();
            m_midiClipEngine.resetQuantizeCheck();
        }
    } else if (m_transport.isCountingIn()) {
        ars.pendingStart = true;
        ars.startAfterCountIn = true;
    }

    LOG_INFO("Audio",
             "startAudioRecord: track=%d scene=%d quantize=%d wasPlaying=%d pending=%d target=%.3f",
             trackIndex, sceneIndex, static_cast<int>(quantize),
             wasPlaying ? 1 : 0, ars.pendingStart ? 1 : 0, ars.startTargetBeat);
}

void AudioEngine::resolvePendingRecordStarts(int bufferSize) {
    if (!m_transport.isPlaying() || m_transport.isCountingIn())
        return;

    const double blockStartBeat = m_transport.positionInBeats();
    const double spb = m_transport.samplesPerBeat();
    const double blockEndBeat = blockStartBeat +
        (spb > 0.0 ? static_cast<double>(bufferSize) / spb : 0.0);
    constexpr double kEps = 1e-9;

    auto resolve = [&](auto& state, const char* kind, int t) {
        if (!state.recording || !state.pendingStart) return;
        const double target = state.startTargetBeat;
        if (state.startAfterCountIn) {
            state.startAfterCountIn = false;
            if (target <= blockStartBeat + kEps) {
                // The count-in ended at/after the target beat (the usual
                // start-at-bar case). Position already includes the
                // leftover frames from the count-in block, so capture
                // begins at this block — not at the older target.
                state.recordStartBeat = blockStartBeat;
                state.pendingStart = false;
                LOG_INFO("Audio", "%s record start resolved after count-in: track=%d atBeat=%.3f",
                         kind, t, state.recordStartBeat);
                return;
            }
            // Count-in finished before the grid beat — keep waiting.
        }
        if (blockStartBeat + kEps >= target) {
            state.recordStartBeat = target;
            state.pendingStart = false;
            LOG_INFO("Audio", "%s record start resolved: track=%d atBeat=%.3f",
                     kind, t, state.recordStartBeat);
        } else if (blockEndBeat > target + kEps) {
            // Boundary falls inside this block — start mid-block. MIDI
            // capture rejects events before target; audio capture skips
            // the matching leading frames.
            state.recordStartBeat = target;
            state.pendingStart = false;
            LOG_INFO("Audio", "%s record start resolved mid-block: track=%d atBeat=%.3f",
                     kind, t, state.recordStartBeat);
        }
    };

    for (int t = 0; t < kMaxTracks; ++t) {
        resolve(m_trackRecordStates[t], "MIDI", t);
        resolve(m_audioRecordStates[t], "Audio", t);
    }
}

void AudioEngine::processCommands() {
    // Snapshot the produced counter BEFORE draining: quiesceCommands()    // on the UI thread treats consumed >= target as proof that every
    // command produced up to `target` was popped. Storing the
    // start-of-drain observation (rather than an end-of-drain one)
    // keeps that implication exact — a command produced after the
    // snapshot was either popped by this drain (it was already in the
    // ring) or isn't covered by this drain's consumed marker.
    const uint64_t producedAtStart =
        m_cmdsProduced.load(std::memory_order_acquire);

    AudioCommand cmd;
    while (m_commandQueue.pop(cmd)) {
        std::visit([this](auto&& msg) {
            using T = std::decay_t<decltype(msg)>;

            if constexpr (std::is_same_v<T, TransportPlayMsg>) {
                m_transport.play();
                // Re-arm quantize-boundary detection at play-start. Otherwise
                // m_lastQuantizeCheck carries a stale value from the previous
                // playback, and the first post-play block's "are we at a new
                // bar?" test can fail to recognize the current position as a
                // boundary — so a clip launched/queued as part of the Play
                // gesture waits an extra bar before its audio starts (it
                // trails the transport playhead). Same re-arm the count-in →
                // play transition already does.
                m_clipEngine.resetQuantizeCheck();
                m_midiClipEngine.resetQuantizeCheck();
            }
            else if constexpr (std::is_same_v<T, TransportStopMsg>) {
                // Finalize all active recordings before stopping transport
                for (int t = 0; t < kMaxTracks; ++t) {
                    if (m_trackRecordStates[t].recording)
                        finalizeMidiRecord(t);
                    if (m_audioRecordStates[t].recording)
                        finalizeAudioRecord(t);
                }
                m_transport.stop();
                // Stop all playing clips (audio and MIDI)
                for (int t = 0; t < kMaxTracks; ++t) {
                    m_clipEngine.scheduleStop(t, QuantizeMode::None);
                    if (m_midiClipEngine.isTrackPlaying(t)) {
                        m_midiClipEngine.scheduleStop(t, QuantizeMode::None);
                        for (uint8_t n = 0; n < 128; ++n) {
                            m_trackMidiBuffers[t].addMessage(
                                midi::MidiMessage::noteOff(0, n, 0, 0));
                        }
                    }
                }
            }
            else if constexpr (std::is_same_v<T, TransportSetBPMMsg>) {
                m_transport.setBPM(msg.bpm);
            }
            else if constexpr (std::is_same_v<T, TransportSetTimeSignatureMsg>) {
                m_transport.setTimeSignature(msg.numerator, msg.denominator);
                m_metronome.setBeatsPerBar(msg.numerator);
            }
            else if constexpr (std::is_same_v<T, TransportSetPositionMsg>) {
                m_transport.setPositionInSamples(msg.positionInSamples);
                m_arrPlayback.resetAllTracks();
                // A seek makes every parked at-beat note musically stale —
                // drop them (docs/live-coding.md §3.2 transport rules).
                flushScheduledNotes();
                // If any track is recording and waiting on a future quantized
                // startTargetBeat, seeking backwards would stall capture until
                // that old beat is reached again — punch in immediately from
                // the new seek position instead.
                const double seekBeat = m_transport.positionInBeats();
                for (int t = 0; t < kMaxTracks; ++t) {
                    if (m_audioRecordStates[t].recording &&
                        m_audioRecordStates[t].pendingStart &&
                        !m_audioRecordStates[t].startAfterCountIn &&
                        seekBeat < m_audioRecordStates[t].startTargetBeat) {
                        m_audioRecordStates[t].pendingStart = false;
                        m_audioRecordStates[t].recordStartBeat = seekBeat;
                    }
                    if (m_trackRecordStates[t].recording &&
                        m_trackRecordStates[t].pendingStart &&
                        !m_trackRecordStates[t].startAfterCountIn &&
                        seekBeat < m_trackRecordStates[t].startTargetBeat) {
                        m_trackRecordStates[t].pendingStart = false;
                        m_trackRecordStates[t].recordStartBeat = seekBeat;
                    }
                }
            }
            else if constexpr (std::is_same_v<T, TestToneMsg>) {
                m_testTone.enabled = msg.enabled;
                m_testTone.frequency = msg.frequency;
                m_testTone.phase = 0.0;
            }
            else if constexpr (std::is_same_v<T, LaunchClipMsg>) {
                m_clipEngine.scheduleClip(msg.trackIndex, msg.sceneIndex, msg.clip, msg.quantize, msg.clipAutomation, msg.followAction);
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks)
                    m_clipAutoRecordDisabled[msg.trackIndex] = msg.autoRecordDisabled;
                if (!m_transport.isPlaying()) {
                    m_transport.play();
                    // Re-arm quantize-boundary detection on stopped → play so
                    // quantized clips start immediately on bar 1 alongside
                    // transport-synced plugins (instead of waiting for bar 2).
                    m_clipEngine.resetQuantizeCheck();
                    m_midiClipEngine.resetQuantizeCheck();
                }
            }
            else if constexpr (std::is_same_v<T, StopClipMsg>) {
                m_clipEngine.scheduleStop(msg.trackIndex, msg.quantize);
            }
            else if constexpr (std::is_same_v<T, UpdateClipAutomationMsg>) {
                m_clipEngine.updateClipAutomation(msg.trackIndex, msg.sceneIndex,
                                                  msg.clipAutomation);
                m_midiClipEngine.updateClipAutomation(msg.trackIndex, msg.sceneIndex,
                                                      msg.clipAutomation);
            }
            else if constexpr (std::is_same_v<T, SetQuantizeMsg>) {
                m_clipEngine.setQuantizeMode(msg.mode);
            }
            else if constexpr (std::is_same_v<T, SetTrackVolumeMsg>) {
                m_mixer.setTrackVolume(msg.trackIndex, msg.volume);
            }
            else if constexpr (std::is_same_v<T, SetTrackPanMsg>) {
                m_mixer.setTrackPan(msg.trackIndex, msg.pan);
            }
            else if constexpr (std::is_same_v<T, SetTrackMuteMsg>) {
                m_mixer.setTrackMute(msg.trackIndex, msg.muted);
            }
            else if constexpr (std::is_same_v<T, SetTrackSoloMsg>) {
                m_mixer.setTrackSolo(msg.trackIndex, msg.soloed);
            }
            else if constexpr (std::is_same_v<T, SetMasterVolumeMsg>) {
                m_mixer.setMasterVolume(msg.volume);
            }
            else if constexpr (std::is_same_v<T, SetSendLevelMsg>) {
                m_mixer.setSendLevel(msg.trackIndex, msg.sendIndex, msg.level);
            }
            else if constexpr (std::is_same_v<T, SetSendModeMsg>) {
                m_mixer.setSendMode(msg.trackIndex, msg.sendIndex,
                    msg.mode == 0 ? SendMode::PreFader : SendMode::PostFader);
            }
            else if constexpr (std::is_same_v<T, SetSendEnabledMsg>) {
                m_mixer.setSendEnabled(msg.trackIndex, msg.sendIndex, msg.enabled);
            }
            else if constexpr (std::is_same_v<T, SetReturnVolumeMsg>) {
                m_mixer.setReturnVolume(msg.busIndex, msg.volume);
            }
            else if constexpr (std::is_same_v<T, SetReturnPanMsg>) {
                m_mixer.setReturnPan(msg.busIndex, msg.pan);
            }
            else if constexpr (std::is_same_v<T, SetReturnMuteMsg>) {
                m_mixer.setReturnMute(msg.busIndex, msg.muted);
            }
            else if constexpr (std::is_same_v<T, MetronomeToggleMsg>) {
                m_metronome.setEnabled(msg.enabled);
            }
            else if constexpr (std::is_same_v<T, MetronomeSetVolumeMsg>) {
                m_metronome.setVolume(msg.volume);
            }
            else if constexpr (std::is_same_v<T, MetronomeSetBeatsPerBarMsg>) {
                m_metronome.setBeatsPerBar(msg.beatsPerBar);
            }
            else if constexpr (std::is_same_v<T, MetronomeSetModeMsg>) {
                m_metronome.setMode(static_cast<MetronomeMode>(msg.mode));
            }
            else if constexpr (std::is_same_v<T, SendMidiToTrackMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    midi::MidiMessage m{};
                    m.type = static_cast<midi::MidiMessage::Type>(msg.type);
                    m.channel = msg.channel;
                    m.note = msg.note;
                    m.velocity = msg.velocity;
                    m.value = msg.value;
                    m.ccNumber = msg.ccNumber;

                    if (msg.atBeat > 0.0) {
                        // Beat-anchored scheduling (live-code at_beat).
                        // Block window: [blockStart, blockStart + block).
                        const double blockStartBeat =
                            m_transport.positionInBeats();
                        const double blockEndBeat = blockStartBeat +
                            (m_config.sampleRate > 0
                                ? (static_cast<double>(m_blockFrames) /
                                   m_config.sampleRate) *
                                  (m_transport.bpm() / 60.0)
                                : 0.0);
                        if (msg.atBeat > blockEndBeat) {
                            // Future — park until its block arrives.
                            enqueueScheduledNote(msg, msg.atBeat);
                            return;   // from the visit lambda
                        }
                        if (msg.atBeat < blockStartBeat) {
                            // Missed its window (UI hitch) — late policy.
                            if (m_schedLateDrop.load(std::memory_order_relaxed)) {
                                m_schedLateDropped.fetch_add(1, std::memory_order_relaxed);
                                return;
                            }
                            m.frameOffset = 0;   // play now
                        } else {
                            // Inside this block — sub-block placement.
                            const double spb = m_transport.samplesPerBeat();
                            int32_t frame = 0;
                            if (spb > 0.0) {
                                frame = static_cast<int32_t>(
                                    (msg.atBeat - blockStartBeat) * spb + 0.5);
                            }
                            m.frameOffset = std::clamp(frame, 0,
                                std::max(m_blockFrames - 1, 1));
                        }
                    }
                    // Store in live input buffer (merged into track buffer later)
                    m_liveInputMidi[msg.trackIndex].addMessage(m);
                    if (m.isNoteOn())
                        LOG_DEBUG("MIDI", "NoteOn track=%d note=%d vel=%d inst=%s",
                                    msg.trackIndex, msg.note, msg.velocity,
                                    m_instrumentsPub[msg.trackIndex].load(std::memory_order_acquire)
                                        ? m_instrumentsPub[msg.trackIndex].load(std::memory_order_relaxed)->name() : "NONE");
                }
            }
            else if constexpr (std::is_same_v<T, LaunchMidiClipMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    LOG_DEBUG("MIDI", "LaunchMidiClip track=%d scene=%d clip=%p len=%.2f",
                                msg.trackIndex, msg.sceneIndex, (const void*)msg.clip,
                                msg.clip ? msg.clip->lengthBeats() : 0.0);
                    m_midiClipEngine.scheduleClip(msg.trackIndex, msg.sceneIndex, msg.clip, msg.quantize, msg.clipAutomation, msg.followAction);
                    m_clipAutoRecordDisabled[msg.trackIndex] = msg.autoRecordDisabled;
                    // Auto-start transport if not playing
                    if (!m_transport.isPlaying()) {
                        m_transport.play();
                        m_clipEngine.resetQuantizeCheck();
                        m_midiClipEngine.resetQuantizeCheck();
                    }
                }
            }
            else if constexpr (std::is_same_v<T, SetClipAutoRecordDisabledMsg>) {
                // Honour an in-flight toggle on the currently-playing
                // clip — only takes effect if it's still the one we
                // launched (matching trackIndex; sceneIndex isn't
                // strictly required since side-channel state is
                // per-track). The clip's slot scene is checked as a
                // sanity gate so a stale toggle from a since-stopped
                // clip doesn't flip a freshly-launched different one.
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    const auto& aState = m_clipEngine.trackState(msg.trackIndex);
                    const auto& mState = m_midiClipEngine.trackState(msg.trackIndex);
                    const bool sceneMatches =
                        (aState.active && aState.sceneIndex == msg.sceneIndex) ||
                        (mState.active && mState.sceneIndex == msg.sceneIndex);
                    if (sceneMatches)
                        m_clipAutoRecordDisabled[msg.trackIndex] = msg.disabled;
                }
            }
            else if constexpr (std::is_same_v<T, SwapMidiClipMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks)
                    m_midiClipEngine.swapClip(msg.trackIndex, msg.oldClip, msg.newClip,
                                              m_trackMidiBuffers[msg.trackIndex]);
            }
            else if constexpr (std::is_same_v<T, StopMidiClipMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    m_midiClipEngine.scheduleStop(msg.trackIndex, msg.quantize);
                    // Send all-notes-off to clean up any held notes
                    for (uint8_t n = 0; n < 128; ++n) {
                        m_trackMidiBuffers[msg.trackIndex].addMessage(
                            midi::MidiMessage::noteOff(0, n, 0, 0));
                    }
                }
            }
            else if constexpr (std::is_same_v<T, TransportRecordMsg>) {
                if (msg.arm) {
                    m_transport.startRecording();
                    if (m_transport.countInBars() > 0 && !m_transport.isPlaying()) {
                        m_transport.beginCountIn();
                        m_transport.play();
                    } else if (!m_transport.isPlaying()) {
                        m_transport.play();
                        m_clipEngine.resetQuantizeCheck();
                        m_midiClipEngine.resetQuantizeCheck();
                    }
                    // Auto-start per-track recording for all armed
                    // tracks. The explicit Start*RecordMsg path (App,
                    // SessionPanel, Lua start_record) normally got here
                    // first and already marked these tracks recording;
                    // this fallback covers the bare TransportRecordMsg
                    // paths (MIDI mapping / Lua set_recording).
                    for (int t = 0; t < kMaxTracks; ++t) {
                        if (!m_trackArmed[t]) continue;
                        const QuantizeMode q = m_trackRecordQuantize[t];
                        if (m_trackType[t] == 1 && !m_trackRecordStates[t].recording)
                            startMidiRecord(t, msg.sceneIndex, false, 0, q);
                        else if (m_trackType[t] == 0 && !m_audioRecordStates[t].recording)
                            startAudioRecord(t, msg.sceneIndex, false, 0, q);
                    }
                } else {
                    // Gracefully stop all active recordings respecting per-track quantize
                    for (int t = 0; t < kMaxTracks; ++t) {
                        if (m_trackRecordStates[t].recording) {
                            if (m_trackRecordStates[t].pendingStopQuantize == QuantizeMode::None) {
                                // No pending stop yet — finalize immediately
                                finalizeMidiRecord(t);
                            }
                            // else: already has a pending quantized stop, let it complete naturally
                        }
                        if (m_audioRecordStates[t].recording) {
                            if (m_audioRecordStates[t].pendingStopQuantize == QuantizeMode::None) {
                                finalizeAudioRecord(t);
                            }
                        }
                    }
                    const bool wasCountingIn = m_transport.isCountingIn();
                    m_transport.stopRecording();
                    if (wasCountingIn) m_transport.stop();
                }
            }
            else if constexpr (std::is_same_v<T, TransportSetCountInMsg>) {
                m_transport.setCountInBars(msg.bars);
            }
            else if constexpr (std::is_same_v<T, SetTrackRecordQuantizeMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks)
                    m_trackRecordQuantize[msg.trackIndex] = msg.quantize;
            }
            else if constexpr (std::is_same_v<T, SetTrackArmedMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    m_trackArmed[msg.trackIndex] = msg.armed;
                    if (m_midiEngine) m_midiEngine->setTrackArmed(msg.trackIndex, msg.armed);
                }
            }
            else if constexpr (std::is_same_v<T, SetTrackMonitorMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    m_trackMonitorMode[msg.trackIndex] = msg.mode;
                }
            }
            else if constexpr (std::is_same_v<T, StartMidiRecordMsg>) {
                startMidiRecord(msg.trackIndex, msg.sceneIndex, msg.overdub,
                                msg.recordLengthBars, msg.quantize);
            }
            else if constexpr (std::is_same_v<T, StopMidiRecordMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    auto& rs = m_trackRecordStates[msg.trackIndex];
                    if (rs.recording) {
                        if (msg.quantize == QuantizeMode::None) {
                            finalizeMidiRecord(msg.trackIndex);
                        } else {
                            rs.pendingStopQuantize = msg.quantize;
                        }
                    }
                }
            }
            else if constexpr (std::is_same_v<T, StartAudioRecordMsg>) {
                startAudioRecord(msg.trackIndex, msg.sceneIndex, msg.overdub,
                                 msg.recordLengthBars, msg.quantize);
            }
            else if constexpr (std::is_same_v<T, StopAudioRecordMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    auto& ars = m_audioRecordStates[msg.trackIndex];
                    if (ars.recording) {
                        if (msg.quantize == QuantizeMode::None) {
                            finalizeAudioRecord(msg.trackIndex);
                        } else {
                            ars.pendingStopQuantize = msg.quantize;
                        }
                    }
                }
            }
            else if constexpr (std::is_same_v<T, SetTrackTypeMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    int t = msg.trackIndex;
                    // Auto-stop any active recording when type changes
                    if (m_audioRecordStates[t].recording)
                        finalizeAudioRecord(t);
                    if (m_trackRecordStates[t].recording)
                        finalizeMidiRecord(t);
                    m_trackType[t] = msg.type;
                }
            }
            else if constexpr (std::is_same_v<T, SetTrackAudioInputChMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    m_trackAudioInputCh[msg.trackIndex] = msg.channel;
                }
            }
            else if constexpr (std::is_same_v<T, SetTrackMonoMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    m_trackMono[msg.trackIndex] = msg.mono;
                }
            }
            else if constexpr (std::is_same_v<T, SetSidechainSourceMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    const int dst = msg.trackIndex;
                    const int src = msg.sourceTrack;
                    // Cycle defense-in-depth. The UI threads (App,
                    // Mixer) already check Project::wouldCreateSidechain-
                    // Cycle before sending this message, but a malformed
                    // project load, a Lua script, or an OSC/automation
                    // path could in theory hand us a cyclic graph. Walk
                    // forward from src; if we land on dst within
                    // kMaxTracks hops the proposed edge dst→src would
                    // close a cycle. Negative `src` (-1=none, -2=live
                    // input) is always safe — those aren't track edges.
                    bool wouldCycle = false;
                    if (src == dst) {
                        wouldCycle = true;
                    } else if (src >= 0 && src < kMaxTracks) {
                        int cur = src;
                        for (int hops = 0; hops <= kMaxTracks; ++hops) {
                            if (cur == dst) { wouldCycle = true; break; }
                            const int next = m_trackSidechainSource[cur];
                            if (next < 0 || next >= kMaxTracks) break;
                            cur = next;
                        }
                    }
                    if (!wouldCycle) {
                        m_trackSidechainSource[dst] = src;
                    }
                    // On reject we leave the previous routing in place;
                    // no log here (audio thread). The UI side already
                    // emits LOG_WARN before sending — getting here means
                    // someone else (script, automation) bypassed that.
                }
            }
            else if constexpr (std::is_same_v<T, SetResampleSourceMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    m_trackResampleSource[msg.trackIndex] = msg.sourceTrack;
                }
            }
            else if constexpr (std::is_same_v<T, SetSchedLatePolicyMsg>) {
                m_schedLateDrop.store(msg.drop, std::memory_order_relaxed);
            }
            else if constexpr (std::is_same_v<T, FlushScheduledNotesMsg>) {
                flushScheduledNotes();
            }
            else if constexpr (std::is_same_v<T, SetTrackMidiOutputMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    m_trackMidiOutPort[msg.trackIndex] = msg.portIndex;
                    m_trackMidiOutCh[msg.trackIndex] = msg.channel;
                }
            }
            else if constexpr (std::is_same_v<T, ResetMidiEffectChainMsg>) {
                if (msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    // Send all-notes-off to avoid stuck notes after reorder
                    if (auto* inst = m_instrumentsPub[msg.trackIndex].load(std::memory_order_acquire)) {
                        midi::MidiBuffer killBuf;
                        midi::MidiMessage allOff{};
                        allOff.type = midi::MidiMessage::Type::ControlChange;
                        allOff.ccNumber = 123;
                        allOff.value = 0;
                        allOff.channel = 0;
                        killBuf.addMessage(allOff);
                        float silence[512] = {};
                        inst->process(silence, 1, 2, killBuf);
                    }
                    // Reset all MIDI effects on this track to clear stale state
                    m_midiEffectChains[msg.trackIndex].reset();
                }
            }
            else if constexpr (std::is_same_v<T, SetAutoModeMsg>) {
                const auto newMode = static_cast<automation::AutoMode>(msg.mode);
                m_automationEngine.setTrackAutoMode(msg.trackIndex, newMode);
                // Arming Touch/Latch: preallocate this track's
                // recording storage so the take itself doesn't
                // allocate per breakpoint on the audio thread. Runs
                // once per arm gesture (button click), never
                // per-buffer.
                if ((newMode == automation::AutoMode::Touch ||
                     newMode == automation::AutoMode::Latch) &&
                    msg.trackIndex >= 0 && msg.trackIndex < kMaxTracks) {
                    auto& lanes = m_trackAutoLanes[msg.trackIndex];
                    lanes.reserve(lanes.size() + 16);
                    for (auto& lane : lanes) {
                        const size_t want =
                            static_cast<size_t>(lane.envelope.pointCount()) +
                            automation::AutomationEngine::kRecordPointReserve;
                        if (lane.envelope.pointCapacity() < want)
                            lane.envelope.reservePoints(want);
                    }
                }
            }
            else if constexpr (std::is_same_v<T, SetGlobalAutoRecordMsg>) {
                m_automationEngine.setGlobalAutoRecord(msg.armed);
            }
            else if constexpr (std::is_same_v<T, AutoParamTouchMsg>) {
                automation::AutomationTarget target;
                target.type       = static_cast<automation::TargetType>(msg.targetType);
                target.trackIndex = msg.trackIndex;
                target.chainIndex = msg.chainIndex;
                target.paramIndex = msg.paramIndex;
                m_automationEngine.handleParamTouch(msg.trackIndex, target, msg.value, msg.touching);
            }
            else if constexpr (std::is_same_v<T, SetEffectParamMsg>) {
                if (msg.isAudioEffect) {
                    auto* afx = m_mixer.trackEffects(msg.trackIndex).effectAtRt(msg.chainIndex);
                    if (afx && msg.paramIndex < afx->parameterCount())
                        afx->setParameter(msg.paramIndex, msg.value);
                } else {
                    auto* mfx = m_midiEffectChains[msg.trackIndex].effectRt(msg.chainIndex);
                    if (mfx && msg.paramIndex < mfx->parameterCount())
                        mfx->setParameter(msg.paramIndex, msg.value);
                }
            }
            else if constexpr (std::is_same_v<T, SetTrackArrActiveMsg>) {
                m_arrPlayback.setTrackActive(msg.trackIndex, msg.active);
            }
            else if constexpr (std::is_same_v<T, TransportSetLoopEnabledMsg>) {
                m_transport.setLoopEnabled(msg.enabled);
            }
            else if constexpr (std::is_same_v<T, TransportSetLoopRangeMsg>) {
                m_transport.setLoopRange(msg.startBeats, msg.endBeats);
            }
        }, cmd);
    }

    // Publish what this drain covered (see the producedAtStart snapshot
    // above). Release so a UI-thread acquire of m_cmdsConsumed that
    // observes >= its target also sees every side effect of the popped
    // commands.
    m_cmdsConsumed.store(producedAtStart, std::memory_order_release);
}

// ── Scheduled-note pending queue (live-code at_beat) ─────────────────────

void AudioEngine::enqueueScheduledNote(const SendMidiToTrackMsg& msg, double atBeat) {
    if (m_schedCount >= kMaxScheduledNotes) {
        m_schedOverflowCount.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const int idx = (m_schedHead + m_schedCount) % kMaxScheduledNotes;
    (*m_schedNotes)[idx] = ScheduledNote{atBeat, msg};
    m_schedCount++;
}

void AudioEngine::drainScheduledNotes(int nf) {
    if (m_schedCount == 0) return;

    const double bpm = m_transport.bpm();
    const double blockStartBeat = m_transport.positionInBeats();
    const double blockEndBeat = blockStartBeat +
        (m_config.sampleRate > 0
            ? (static_cast<double>(nf) / m_config.sampleRate) * (bpm / 60.0)
            : 0.0);
    const bool lateDrop = m_schedLateDrop.load(std::memory_order_relaxed);

    int write = 0;
    for (int read = 0; read < m_schedCount; ++read) {
        const int idx = (m_schedHead + read) % kMaxScheduledNotes;
        ScheduledNote& sn = (*m_schedNotes)[idx];

        if (sn.atBeat > blockEndBeat) {
            // Still in the future — keep parked. Compact forward.
            if (write != read) {
                (*m_schedNotes)[(m_schedHead + write) % kMaxScheduledNotes] = sn;
            }
            ++write;
            continue;
        }

        // Due (or late) — place into the track's live-input buffer.
        midi::MidiMessage m{};
        m.type = static_cast<midi::MidiMessage::Type>(sn.msg.type);
        m.channel = sn.msg.channel;
        m.note = sn.msg.note;
        m.velocity = sn.msg.velocity;
        m.value = sn.msg.value;
        m.ccNumber = sn.msg.ccNumber;
        if (sn.atBeat >= blockStartBeat) {
            const double spb = m_transport.samplesPerBeat();
            int32_t frame = 0;
            if (spb > 0.0) {
                frame = static_cast<int32_t>(
                    (sn.atBeat - blockStartBeat) * spb + 0.5);
            }
            m.frameOffset = std::clamp(frame, 0, std::max(nf - 1, 1));
        } else {
            // Late — missed window (UI hitch longer than lookahead).
            if (lateDrop) {
                m_schedLateDropped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            m.frameOffset = 0;   // play now
        }
        if (sn.msg.trackIndex >= 0 && sn.msg.trackIndex < kMaxTracks)
            m_liveInputMidi[sn.msg.trackIndex].addMessage(m);
    }
    m_schedCount = write;
}

int AudioEngine::flushScheduledNotes() {
    const int n = m_schedCount;
    m_schedCount = 0;
    if (n > 0)
        m_schedFlushedTotal.fetch_add(n, std::memory_order_relaxed);
    return n;
}

void AudioEngine::checkPendingRecordStops(int bufferSize) {
    if (!m_transport.isPlaying()) return;

    int64_t pos = m_transport.positionInSamples();
    int64_t prevPos = pos - bufferSize;
    double spb = m_transport.samplesPerBar();
    double spBeat = m_transport.samplesPerBeat();

    double currentBeat = m_transport.positionInBeats();
    int bpb = m_transport.beatsPerBar();

    for (int t = 0; t < kMaxTracks; ++t) {
        auto& rs = m_trackRecordStates[t];
        // Skip auto-stop checks while waiting for count-in / record grid
        if (rs.pendingStart) continue;
        // Fixed-duration auto-stop (MIDI)
        if (rs.recording && rs.targetLengthBars > 0 && rs.pendingStopQuantize == QuantizeMode::None) {
            double targetBeats = rs.targetLengthBars * bpb;
            double elapsed = currentBeat - rs.recordStartBeat;
            if (elapsed >= targetBeats) {
                finalizeMidiRecord(t);
                continue;
            }
        }
        if (rs.recording && rs.pendingStopQuantize != QuantizeMode::None) {
            double interval = (rs.pendingStopQuantize == QuantizeMode::NextBar) ? spb : spBeat;
            if (interval <= 0.0) continue;
            int64_t iInterval = static_cast<int64_t>(interval);
            if (iInterval <= 0) continue;
            if ((pos / iInterval) != (prevPos / iInterval)) {
                finalizeMidiRecord(t);
            }
        }

        auto& ars = m_audioRecordStates[t];
        // Skip auto-stop checks while waiting for count-in / record grid
        if (ars.pendingStart) continue;
        // Fixed-duration auto-stop (audio)
        if (ars.recording && ars.targetLengthBars > 0 && ars.pendingStopQuantize == QuantizeMode::None) {
            double targetBeats = ars.targetLengthBars * bpb;
            double elapsed = currentBeat - ars.recordStartBeat;
            if (elapsed >= targetBeats) {
                finalizeAudioRecord(t);
                continue;
            }
        }
        if (ars.recording && ars.pendingStopQuantize != QuantizeMode::None) {
            double interval = (ars.pendingStopQuantize == QuantizeMode::NextBar) ? spb : spBeat;
            if (interval <= 0.0) continue;
            int64_t iInterval = static_cast<int64_t>(interval);
            if (iInterval <= 0) continue;
            if ((pos / iInterval) != (prevPos / iInterval)) {
                finalizeAudioRecord(t);
            }
        }
    }
}

AudioEngine::LiveMidiRecording AudioEngine::liveMidiRecording(int track) const {
    if (track < 0 || track >= kMaxTracks) return {};
    const auto& rs = m_trackRecordStates[track];
    if (!rs.recording) return {};
    LiveMidiRecording out;
    out.active       = true;
    out.sceneIndex   = rs.targetScene;
    out.notes        = rs.liveNotes.empty() ? nullptr : rs.liveNotes.data();
    out.noteCount    = std::min(rs.liveNoteCount.load(std::memory_order_acquire),
                                static_cast<int>(rs.liveNotes.size()));
    out.pendingStart = rs.pendingStart;
    // While a take is pending (count-in / record grid) no notes are
    // captured, so report a zero playhead.
    const double cur = m_transport.positionInBeats();
    out.currentBeatRel = rs.pendingStart
                       ? 0.0
                       : std::max(0.0, cur - rs.recordStartBeat);
    // X-axis display length. A fixed-length recording uses its bar
    // target so notes land in their final positions immediately; an
    // unlimited recording grows the length to the next whole bar past
    // the playhead (min one bar) so the view extends in bar-sized
    // chunks rather than sliding continuously.
    const double beatsPerBar = std::max(1, m_transport.beatsPerBar());
    if (rs.targetLengthBars > 0) {
        out.lengthBeats = static_cast<double>(rs.targetLengthBars) * beatsPerBar;
    } else {
        double bars = std::ceil((out.currentBeatRel + 1e-6) / beatsPerBar);
        if (bars < 1.0) bars = 1.0;
        out.lengthBeats = bars * beatsPerBar;
    }
    return out;
}

void AudioEngine::finalizeMidiRecord(int trackIndex) {
    auto& rs = m_trackRecordStates[trackIndex];
    if (!rs.recording) return;

    double endBeat = m_transport.positionInBeats() - rs.recordStartBeat;
    for (auto& pn : rs.pendingNotes) {
        midi::MidiNote note;
        note.startBeat = pn.startBeat;
        note.duration = std::max(0.01, endBeat - pn.startBeat);
        note.pitch = pn.pitch;
        note.channel = pn.channel;
        note.velocity = static_cast<uint16_t>(pn.velocity * 512);
        if (note.velocity == 0) note.velocity = 1;
        rs.recordedNotes.push_back(note);
    }
    rs.pendingNotes.clear();

    // Reset MIDI effect chain to clear arpeggiator state and prevent stuck notes
    m_midiEffectChains[trackIndex].reset();

    // Send all-notes-off to the instrument to silence any lingering arp notes
    if (auto* inst = m_instrumentsPub[trackIndex].load(std::memory_order_acquire)) {
        midi::MidiBuffer killBuf;
        midi::MidiMessage allOff{};
        allOff.type = midi::MidiMessage::Type::ControlChange;
        allOff.ccNumber = 123; // All Notes Off
        allOff.value = 0;
        allOff.channel = 0;
        killBuf.addMessage(allOff);
        float silence[512] = {};
        inst->process(silence, 1, 2, killBuf);
    }

    // Trim leading bars equal to count-in duration (only for arrangement recording
    // where count-in was handled externally; session recording with pendingStart
    // already sets recordStartBeat after count-in, so notes are already correct)
    if (!rs.usedCountIn) {
        int countInBars = m_transport.countInBars();
        if (countInBars > 0) {
            int bpb = m_transport.beatsPerBar();
            double trimBeats = static_cast<double>(countInBars) * bpb;
            for (auto& n : rs.recordedNotes)
                n.startBeat -= trimBeats;
            for (auto& cc : rs.recordedCCs)
                cc.beat -= trimBeats;
            rs.recordStartBeat += trimBeats;
            // Remove any events that ended up before beat 0
            rs.recordedNotes.erase(
                std::remove_if(rs.recordedNotes.begin(), rs.recordedNotes.end(),
                    [](const midi::MidiNote& n) { return n.startBeat + n.duration < 0.0; }),
                rs.recordedNotes.end());
            for (auto& n : rs.recordedNotes)
                if (n.startBeat < 0.0) n.startBeat = 0.0;
            rs.recordedCCs.erase(
                std::remove_if(rs.recordedCCs.begin(), rs.recordedCCs.end(),
                    [](const midi::MidiCCEvent& cc) { return cc.beat < 0.0; }),
                rs.recordedCCs.end());
        }
    }

    // Discard empty MIDI recordings (no notes and no CCs)
    if (rs.recordedNotes.empty() && rs.recordedCCs.empty()) {
        // Emit event with noteCount=0 so UI clears recording state
        auto& xfer = m_recordedMidi[trackIndex];
        xfer.trackIndex = trackIndex;
        xfer.sceneIndex = rs.targetScene;
        xfer.notes.clear();
        xfer.ccs.clear();
        xfer.lengthBeats = 0.0;
        xfer.autoStopped = false;
        xfer.ready.store(true, std::memory_order_release);

        MidiRecordCompleteEvent evt;
        evt.trackIndex = trackIndex;
        evt.sceneIndex = rs.targetScene;
        evt.noteCount = 0;
        m_eventQueue.push(evt);

        rs.recording = false;
        rs.pendingStopQuantize = QuantizeMode::None;
        maybeStopTransportRecording();
        return;
    }

    auto& xfer = m_recordedMidi[trackIndex];
    // Move the take out (no per-note copy on the audio thread); the
    // record state's vectors are re-reserved by the UI-side
    // prepareRecording() before the next take.
    const int noteCount = static_cast<int>(rs.recordedNotes.size());
    xfer.notes = std::move(rs.recordedNotes);
    xfer.ccs = std::move(rs.recordedCCs);
    xfer.trackIndex = trackIndex;
    xfer.sceneIndex = rs.targetScene;
    xfer.overdub = rs.overdub;
    xfer.autoStopped = (rs.targetLengthBars > 0);
    double rawLen = m_transport.positionInBeats() - rs.recordStartBeat;
    int bpb = m_transport.beatsPerBar();
    double bars = (rs.targetLengthBars > 0)
        ? static_cast<double>(rs.targetLengthBars)
        : std::ceil(rawLen / bpb);
    xfer.lengthBeats = bars * bpb;
    LOG_INFO("Audio", "finalizeMidiRecord: track=%d targetLengthBars=%d rawLen=%.3f bars=%.1f lengthBeats=%.1f recordStartBeat=%.3f usedCountIn=%d",
        trackIndex, rs.targetLengthBars, rawLen, bars, xfer.lengthBeats, rs.recordStartBeat, rs.usedCountIn ? 1 : 0);
    xfer.ready.store(true, std::memory_order_release);

    MidiRecordCompleteEvent evt;
    evt.trackIndex = trackIndex;
    evt.sceneIndex = rs.targetScene;
    evt.noteCount = noteCount;
    m_eventQueue.push(evt);

    rs.recording = false;
    rs.pendingStopQuantize = QuantizeMode::None;
    maybeStopTransportRecording();
}

void AudioEngine::finalizeAudioRecord(int trackIndex) {
    auto& ars = m_audioRecordStates[trackIndex];
    // Minimum ~50ms at any sample rate
    static constexpr int64_t kMinRecordFrames = 2048;
    if (!ars.recording || ars.recordedFrames < kMinRecordFrames) {
        // Emit event with frameCount=0 so UI clears recording state
        auto& xfer = m_recordedAudio[trackIndex];
        xfer.trackIndex = trackIndex;
        xfer.sceneIndex = ars.targetScene;
        xfer.frameCount = 0;
        xfer.buffer.clear();
        xfer.ready.store(true, std::memory_order_release);

        AudioRecordCompleteEvent evt;
        evt.trackIndex = trackIndex;
        evt.sceneIndex = ars.targetScene;
        evt.frameCount = 0;
        m_eventQueue.push(evt);

        // Set recording=false BEFORE clearing — actually we now SKIP
        // the clear/shrink_to_fit entirely. Two reasons:
        //   1. clear() + shrink_to_fit() is allocator work on the
        //      audio thread — violates the no-RT-allocation rule.
        //   2. UI thread reads ars.buffer.data() each frame for the
        //      live-waveform preview while ars.recording is true.
        //      Even with the recording=false flip, a clear() racing
        //      with the UI's data() read could segfault.
        // The buffer stays allocated and is reused on the next
        // StartAudioRecord (resize to same size = no-op).
        ars.recording = false;
        ars.pendingStopQuantize = QuantizeMode::None;
        maybeStopTransportRecording();
        return;
    }

    // Trim leading bars equal to count-in duration (only for arrangement recording;
    // session recording with usedCountIn sets recordStartBeat after count-in)
    int64_t framesPerBar = static_cast<int64_t>(m_transport.samplesPerBar());
    int64_t trimFrames = 0;
    if (!ars.usedCountIn) {
        int countInBars = m_transport.countInBars();
        if (countInBars > 0 && framesPerBar > 0) {
            trimFrames = static_cast<int64_t>(countInBars) * framesPerBar;
            if (trimFrames >= ars.recordedFrames)
                trimFrames = 0;  // safety: don't trim everything
        }
    }
    int64_t effectiveFrames = ars.recordedFrames - trimFrames;

    // Clamp to exact target length when fixed-duration recording
    if (ars.targetLengthBars > 0 && framesPerBar > 0) {
        int64_t targetFrames = static_cast<int64_t>(ars.targetLengthBars) * framesPerBar;
        if (effectiveFrames > targetFrames)
            effectiveFrames = targetFrames;
    }

    auto& xfer = m_recordedAudio[trackIndex];
    xfer.channels = ars.channels;
    xfer.frameCount = effectiveFrames;
    xfer.trackIndex = trackIndex;
    xfer.sceneIndex = ars.targetScene;
    xfer.overdub = ars.overdub;
    xfer.autoStopped = (ars.targetLengthBars > 0);
    if (trimFrames == 0 && effectiveFrames == ars.recordedFrames) {
        // Zero-copy handoff (the common session-record path): swap the
        // whole pool into the transfer slot with its native stride
        // instead of memcpy'ing up to ~115 MB on the audio thread.
        // The UI consumes with strideFrames and returns the buffer via
        // releaseRecordedAudioBuffer() for the next take.
        xfer.strideFrames = ars.maxFrames;
        xfer.buffer.swap(ars.buffer);
    } else {
        // Trim/clamp path: the take doesn't start at pool offset 0, so
        // compact-copy it (stride == frameCount).
        xfer.strideFrames = 0;
        xfer.buffer.resize(ars.channels * effectiveFrames);
        for (int ch = 0; ch < ars.channels; ++ch) {
            std::memcpy(
                xfer.buffer.data() + ch * effectiveFrames,
                ars.buffer.data() + ch * ars.maxFrames + trimFrames,
                effectiveFrames * sizeof(float));
        }
    }
    xfer.ready.store(true, std::memory_order_release);

    AudioRecordCompleteEvent evt;
    evt.trackIndex = trackIndex;
    evt.sceneIndex = ars.targetScene;
    evt.frameCount = effectiveFrames;
    evt.overdub = ars.overdub;
    m_eventQueue.push(evt);

    // Pool note: on the zero-copy path ars.buffer is now the
    // transfer slot's previous (empty) vector; the UI returns the
    // take buffer via releaseRecordedAudioBuffer(), restoring the
    // pool for the next take. prepareRecording() re-sizes it either
    // way before the next start.
    ars.recording = false;
    ars.pendingStopQuantize = QuantizeMode::None;
    maybeStopTransportRecording();
}

void AudioEngine::emitPositionUpdate() {
    TransportPositionUpdate update;
    update.positionInSamples = m_transport.positionInSamples();
    update.positionInBeats = m_transport.positionInBeats();
    update.isPlaying = m_transport.isPlaying();
    m_eventQueue.push(update);

    // Also emit record state
    if (m_transport.isRecording() || m_transport.isCountingIn()) {
        TransportRecordStateUpdate rsu;
        rsu.recording = m_transport.isRecording();
        rsu.countingIn = m_transport.isCountingIn();
        rsu.countInProgress = m_transport.countInProgress();
        rsu.countInBeats = m_transport.isCountingIn()
            ? static_cast<double>(m_transport.countInElapsedSamples()) / m_transport.samplesPerBeat()
            : 0.0;
        m_eventQueue.push(rsu);
    }
}

void AudioEngine::maybeStopTransportRecording() {
    if (!m_transport.isRecording()) return;
    for (int t = 0; t < kMaxTracks; ++t) {
        if (m_trackRecordStates[t].recording || m_audioRecordStates[t].recording)
            return; // At least one track still recording
    }
    m_transport.stopRecording();
}

void AudioEngine::emitClipStates() {
    for (int t = 0; t < kMaxTracks; ++t) {
        // The "recording" flag goes true immediately when the
        // StartMidi/AudioRecordMsg arrives — well before count-in
        // ends. We do NOT want the session-cell red indicator to
        // light up during count-in: users see it and play through
        // count-in, captured notes go into the post-count-in clip
        // starting at relBeat 0, but the user thought they were
        // already recording during count-in → reads as "first bar
        // empty" / "recording started before count-in finished".
        // Gate the UI signal on `!pendingStart` so the indicator
        // only lights when actual capture begins (after count-in).
        bool midiRec  = m_trackRecordStates[t].recording &&
                          !m_trackRecordStates[t].pendingStart;
        bool audioRec = m_audioRecordStates[t].recording &&
                          !m_audioRecordStates[t].pendingStart;

        // Safety: only one recording type should be active per track
        if (midiRec && audioRec) {
            LOG_ERROR("Audio", "Track %d has BOTH midi and audio recording!", t);
            if (m_trackType[t] == 1)
                { finalizeAudioRecord(t); audioRec = false; }
            else
                { finalizeMidiRecord(t); midiRec = false; }
        }

        const int midiRecScene  = midiRec  ? m_trackRecordStates[t].targetScene  : -1;
        const int audioRecScene = audioRec ? m_audioRecordStates[t].targetScene  : -1;

        // ── Snapshot current per-track state ──
        const auto& aState = m_clipEngine.trackState(t);
        const auto& mState = m_midiClipEngine.trackState(t);
        const bool audioPlaying = aState.active;
        const int  audioPlayScene = audioPlaying ? aState.sceneIndex : -1;
        const bool midiPlaying  = mState.active;
        const int  midiPlayScene  = midiPlaying ? mState.sceneIndex : -1;
        auto& last = m_lastEmittedClipState[t];

        // ── Audio update — emit on EVERY transition, including the
        // Recording / Playing → Idle case. The previous emitter
        // gated on `state.clip || audioRec`, which silently dropped
        // the final "all clear" message and left UI cells stuck.
        // Now we compare the fresh values against the last emitted
        // values and fire a message whenever any of them changed.
        // Per-frame ClipStateUpdates for active playback (where
        // playPosition advances every block) keep flowing because
        // the "any field changed" check picks up the position step.
        const bool audioChanged =
            audioPlaying    != last.audioPlaying    ||
            audioPlayScene  != last.audioPlayScene  ||
            audioRec        != last.audioRecording  ||
            audioRecScene   != last.audioRecScene   ||
            audioPlaying;   // streaming updates while playing
        if (audioChanged) {
            ClipStateUpdate csu;
            csu.trackIndex     = t;
            csu.playing        = audioPlaying;
            csu.playPosition   = aState.playPosition;
            csu.playingScene   = audioPlayScene;
            csu.recording      = audioRec;
            csu.recordingScene = audioRecScene;
            m_eventQueue.push(csu);
            last.audioPlaying    = audioPlaying;
            last.audioPlayScene  = audioPlayScene;
            last.audioRecording  = audioRec;
            last.audioRecScene   = audioRecScene;
        }

        // ── MIDI update — same change-detection pattern.
        const bool midiChanged =
            midiPlaying    != last.midiPlaying    ||
            midiPlayScene  != last.midiPlayScene  ||
            midiRec        != last.midiRecording  ||
            midiRecScene   != last.midiRecScene   ||
            midiPlaying;   // streaming updates while playing
        if (midiChanged) {
            ClipStateUpdate csu;
            csu.trackIndex      = t;
            csu.playing         = midiPlaying;
            csu.playPosition    = static_cast<int64_t>(mState.playPositionBeats * 1000000.0);
            csu.playingScene    = midiPlayScene;
            csu.isMidi          = true;
            csu.clipLengthBeats = mState.clip ? mState.clip->lengthBeats() : 0.0;
            csu.recording       = midiRec;
            csu.recordingScene  = midiRecScene;
            m_eventQueue.push(csu);
            last.midiPlaying    = midiPlaying;
            last.midiPlayScene  = midiPlayScene;
            last.midiRecording  = midiRec;
            last.midiRecScene   = midiRecScene;
        }
    }
}

void AudioEngine::emitMeterUpdates() {
    // Track meters (only emit for tracks with non-trivial peaks)
    for (int t = 0; t < kMaxTracks; ++t) {
        const auto& ch = m_mixer.trackChannel(t);
        if (ch.peakL > 0.001f || ch.peakR > 0.001f) {
            m_eventQueue.push(MeterUpdate{t, ch.peakL, ch.peakR});
        }
    }

    // Return bus meters: encoded as -2..-5
    for (int r = 0; r < kMaxReturnBuses; ++r) {
        const auto& rb = m_mixer.returnBus(r);
        if (rb.peakL > 0.001f || rb.peakR > 0.001f) {
            m_eventQueue.push(MeterUpdate{-(r + 2), rb.peakL, rb.peakR});
        }
    }

    // Master meter: encoded as -1
    const auto& master = m_mixer.master();
    if (master.peakL > 0.001f || master.peakR > 0.001f) {
        m_eventQueue.push(MeterUpdate{-1, master.peakL, master.peakR});
    }
}

} // namespace audio
} // namespace yawn
