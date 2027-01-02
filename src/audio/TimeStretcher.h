#pragma once

#include <vector>
#include <cmath>
#include <cstring>
#include <algorithm>
#include <complex>
#include <memory>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace yawn {
namespace audio {

// TimeStretcher: real-time audio time-stretching using WSOLA, Phase Vocoder
// (with Laroche-Dolson Identity Phase Locking + transient phase reset), or
// PGHI (Phase Gradient Heap Integration). Supports both mono and stereo-linked
// processing. All buffers pre-allocated; zero allocations in process().
class TimeStretcher {
public:
    enum class Algorithm {
        WSOLA,             // Waveform Similarity Overlap-Add (rhythmic)
        PhaseVocoder,      // Identity Phase-Locked PV + transient reset
        PhaseVocoderPGHI,  // Phase Gradient Heap Integration (Prusa & Holighaus 2017)
        Complex,           // Signalsmith Stretch (stereo-linked, transient-aware)
    };

    TimeStretcher();
    ~TimeStretcher();
    TimeStretcher(TimeStretcher&&) noexcept;
    TimeStretcher& operator=(TimeStretcher&&) noexcept;
    TimeStretcher(const TimeStretcher&) = delete;
    TimeStretcher& operator=(const TimeStretcher&) = delete;

    void init(double sampleRate, int maxBlockSize, Algorithm algo = Algorithm::WSOLA);

    // Allocate every buffer for every algorithm up-front (UI thread,
    // engine init / sample-rate change). Sizes depend only on sample
    // rate and maxBlockSize, never on the clip — after this call,
    // init() is allocation-free and safe on the audio thread at clip
    // launch / warp-mode change.
    void preallocate(double sampleRate, int maxBlockSize);

    void setSpeedRatio(double ratio) {
        m_speedRatio = std::max(0.25, std::min(4.0, ratio));
    }

    double speedRatio() const { return m_speedRatio; }

    // Mono process: reads from input at variable rate, writes to output.
    // Returns number of output frames actually written.
    int process(const float* input, int inputAvailable,
                float* output, int maxOutputFrames,
                int& inputConsumed);

    // Stereo-linked process: keeps L and R phase-coherent (same WSOLA offset
    // from mono sum; same PV/PGHI phase rotation Δφ applied to both L and R).
    int processStereo(const float* inL, const float* inR, int inputAvailable,
                      float* outL, float* outR, int maxOutputFrames,
                      int& inputConsumed);

    void reset();

    // Reset input position tracking without clearing overlap/phase/OLA state.
    // Call before each process() when providing a new input buffer starting at offset 0.
    void resetInputPosition() {
        m_wsolaInputPos = 0.0;
        m_pvInputPos = 0.0;
    }

    // Minimum output frames needed for the stretcher to produce a single block.
    int minOutputFrames() const {
        if (m_algorithm == Algorithm::WSOLA)
            return m_wsolaWindowSize;
        return kPVHopSize;
    }

    Algorithm algorithm() const { return m_algorithm; }

    // Simple radix-2 FFT (Cooley-Tukey). Public for testing.
    static void fft(float* real, float* imag, int n, bool inverse);

private:
    // ==================== WSOLA ====================
    static constexpr int kWsolaWindowMs  = 32;  // 32ms window (clean low-end)
    static constexpr int kWsolaOverlapMs = 16;  // 50% raised-cosine overlap
    static constexpr int kWsolaSearchMs  = 10;  // ±10ms symmetric search

    int m_wsolaWindowSize  = 0;
    int m_wsolaOverlapSize = 0;
    int m_wsolaSearchRange = 0;
    std::vector<float> m_wsolaFadeIn;       // raised-cosine crossfade table
    std::vector<float> m_overlapBuffer;     // overlap-add tail (L / mono)
    std::vector<float> m_overlapBufferR;    // overlap-add tail (R)
    double m_wsolaInputPos = 0.0;
    int    m_wsolaOutputWritten = 0;

    void initWSOLA(int maxBlockSize);
    int  processWSOLA(const float* input, int inputAvailable,
                      float* output, int maxOutputFrames,
                      int& inputConsumed);
    int  processWSOLAStereo(const float* inL, const float* inR, int inputAvailable,
                            float* outL, float* outR, int maxOutputFrames,
                            int& inputConsumed);
    int  findBestOverlap(const float* input, int inputAvailable, int nominalPos);
    int  findBestOverlapStereo(const float* inL, const float* inR,
                               int inputAvailable, int nominalPos);

    // ==================== Phase Vocoder (Fixed Hs, Persistent OLA) ====================
    static constexpr int   kPVFFTSize      = 2048;
    static constexpr int   kPVHopSize      = 512;  // fixed synthesis hop Hs = N/4
    static constexpr int   kPVOversampling = kPVFFTSize / kPVHopSize; // 4x
    // Exact squared-Hann COLA gain for 4x overlap: sum_m w^2 = 1.5 -> 1/1.5 = 2/3
    static constexpr float kPVOlaGain      = 2.0f / 3.0f;

    std::vector<float> m_pvWindow;          // Hann window (length N)
    std::vector<float> m_phaseAccum;        // synthesized phase per bin
    std::vector<float> m_lastPhase;         // previous analysis phase per bin
    std::vector<float> m_lastMag;           // previous magnitude (for transient flux)
    float              m_lastEnergy = 0.0f;
    bool               m_pvHasPrev  = false;
    int                m_pvPendingHa = kPVHopSize; // exact Ha across chunk boundaries

    // Persistent OLA tail buffers (size N) — carry Hann tails across calls!
    std::vector<float> m_pvOutputAccum;
    std::vector<float> m_pvOutputAccumR;

    // FFT workspaces (L/mono and R)
    std::vector<float> m_fftReal;
    std::vector<float> m_fftImag;
    std::vector<float> m_fftRealR;
    std::vector<float> m_fftImagR;

    // Identity Phase Locking scratch (pre-allocated)
    std::vector<float> m_iplMag;
    std::vector<float> m_iplAnaPhase;
    std::vector<float> m_iplSynPhase;
    std::vector<int>   m_iplPeaks;

    double m_pvInputPos = 0.0;
    int    m_pvOutputAccumSize = 0;
    bool   m_preallocated = false;

    void initPhaseVocoder(int maxBlockSize);
    int  processPhaseVocoder(const float* input, int inputAvailable,
                             float* output, int maxOutputFrames,
                             int& inputConsumed);
    int  processPhaseVocoderStereo(const float* inL, const float* inR, int inputAvailable,
                                   float* outL, float* outR, int maxOutputFrames,
                                   int& inputConsumed);
    void computeIPLPhases(int actualHa, int Hs, bool& outTransient);

    // ==================== Phase Vocoder — PGHI variant ====================
    static constexpr float kPghiHannGammaCoef  = 0.25645f;
    static constexpr float kPghiMagToleranceDb = -60.0f;

    struct PghiHeapEntry {
        float mag;
        int   bin;
    };

    std::vector<float>         m_pghiPrevMag;
    std::vector<float>         m_pghiPrevAnaPhase;
    std::vector<float>         m_pghiPrevSynPhase;
    std::vector<float>         m_pghiPrevPhaseT;
    float                      m_pghiPrevEnergy = 0.0f;
    bool                       m_pghiHasPrev = false;

    std::vector<float>         m_pghiCurMag;
    std::vector<float>         m_pghiCurAnaPhase;
    std::vector<float>         m_pghiCurPhaseT;
    std::vector<float>         m_pghiCurPhaseW;
    std::vector<float>         m_pghiCurSynPhase;
    std::vector<unsigned char> m_pghiVisited;
    std::vector<PghiHeapEntry> m_pghiHeap; // pre-allocated RT-safe max-heap

    void initPhaseVocoderPGHI(int maxBlockSize);
    int  processPhaseVocoderPGHI(const float* input, int inputAvailable,
                                 float* output, int maxOutputFrames,
                                 int& inputConsumed);
    int  processPhaseVocoderPGHIStereo(const float* inL, const float* inR, int inputAvailable,
                                       float* outL, float* outR, int maxOutputFrames,
                                       int& inputConsumed);
    void computePGHIPhases(int actualHa, int Hs);

    // ==================== Complex (Signalsmith Stretch, PIMPL) ====================
    struct ComplexImpl;
    std::unique_ptr<ComplexImpl> m_complex;
    void initComplex();
    int  processComplex(const float* input, int inputAvailable,
                        float* output, int maxOutputFrames,
                        int& inputConsumed);
    int  processComplexStereo(const float* inL, const float* inR, int inputAvailable,
                              float* outL, float* outR, int maxOutputFrames,
                              int& inputConsumed);

    // ==================== Common ====================
    double    m_sampleRate = 48000.0;
    double    m_speedRatio = 1.0;
    Algorithm m_algorithm  = Algorithm::WSOLA;
};

} // namespace audio
} // namespace yawn
