#include "audio/TimeStretcher.h"
#include "signalsmith-stretch.h"

namespace yawn {
namespace audio {

struct TimeStretcher::ComplexImpl {
    signalsmith::stretch::SignalsmithStretch<float> mono;
    signalsmith::stretch::SignalsmithStretch<float> stereo;
    bool ready = false;
};

TimeStretcher::TimeStretcher() = default;
TimeStretcher::~TimeStretcher() = default;
TimeStretcher::TimeStretcher(TimeStretcher&&) noexcept = default;
TimeStretcher& TimeStretcher::operator=(TimeStretcher&&) noexcept = default;

namespace {

inline float wrapPi(float x) {
    constexpr float kTwoPi = 2.0f * static_cast<float>(M_PI);
    return x - kTwoPi * std::round(x / kTwoPi);
}

enum class PghiSource { None, TimeFromPrev, FreqFromLeft, FreqFromRight };

} // namespace

void TimeStretcher::init(double sampleRate, int maxBlockSize, Algorithm algo) {
    preallocate(sampleRate, maxBlockSize);
    m_sampleRate = sampleRate;
    m_algorithm = algo;
    reset();
}

void TimeStretcher::preallocate(double sampleRate, int maxBlockSize) {
    if (m_preallocated && m_sampleRate == sampleRate &&
        maxBlockSize * 4 <= m_pvOutputAccumSize)
        return;
    m_sampleRate = sampleRate;
    initWSOLA(maxBlockSize);
    initPhaseVocoder(maxBlockSize);
    initPhaseVocoderPGHI(maxBlockSize);
    initComplex();
    m_preallocated = true;
}

void TimeStretcher::reset() {
    m_wsolaInputPos = 0.0;
    m_wsolaOutputWritten = 0;
    std::fill(m_overlapBuffer.begin(), m_overlapBuffer.end(), 0.0f);
    std::fill(m_overlapBufferR.begin(), m_overlapBufferR.end(), 0.0f);

    std::fill(m_phaseAccum.begin(), m_phaseAccum.end(), 0.0f);
    std::fill(m_lastPhase.begin(), m_lastPhase.end(), 0.0f);
    std::fill(m_lastMag.begin(), m_lastMag.end(), 0.0f);
    std::fill(m_pvOutputAccum.begin(), m_pvOutputAccum.end(), 0.0f);
    std::fill(m_pvOutputAccumR.begin(), m_pvOutputAccumR.end(), 0.0f);
    m_lastEnergy = 0.0f;
    m_pvHasPrev = false;
    m_pvPendingHa = kPVHopSize;
    m_pvInputPos = 0.0;

    m_pghiHasPrev = false;
    m_pghiPrevEnergy = 0.0f;
    std::fill(m_pghiPrevMag.begin(), m_pghiPrevMag.end(), 0.0f);
    std::fill(m_pghiPrevAnaPhase.begin(), m_pghiPrevAnaPhase.end(), 0.0f);
    std::fill(m_pghiPrevSynPhase.begin(), m_pghiPrevSynPhase.end(), 0.0f);
    std::fill(m_pghiPrevPhaseT.begin(), m_pghiPrevPhaseT.end(), 0.0f);

    if (m_complex && m_complex->ready) {
        m_complex->mono.reset();
        m_complex->stereo.reset();
    }
}

int TimeStretcher::process(const float* input, int inputAvailable,
                           float* output, int maxOutputFrames,
                           int& inputConsumed) {
    switch (m_algorithm) {
        case Algorithm::WSOLA:
            return processWSOLA(input, inputAvailable, output, maxOutputFrames, inputConsumed);
        case Algorithm::PhaseVocoder:
            return processPhaseVocoder(input, inputAvailable, output, maxOutputFrames, inputConsumed);
        case Algorithm::PhaseVocoderPGHI:
            return processPhaseVocoderPGHI(input, inputAvailable, output, maxOutputFrames, inputConsumed);
        case Algorithm::Complex:
            return processComplex(input, inputAvailable, output, maxOutputFrames, inputConsumed);
    }
    return 0;
}

int TimeStretcher::processStereo(const float* inL, const float* inR, int inputAvailable,
                                 float* outL, float* outR, int maxOutputFrames,
                                 int& inputConsumed) {
    switch (m_algorithm) {
        case Algorithm::WSOLA:
            return processWSOLAStereo(inL, inR, inputAvailable, outL, outR, maxOutputFrames, inputConsumed);
        case Algorithm::PhaseVocoder:
            return processPhaseVocoderStereo(inL, inR, inputAvailable, outL, outR, maxOutputFrames, inputConsumed);
        case Algorithm::PhaseVocoderPGHI:
            return processPhaseVocoderPGHIStereo(inL, inR, inputAvailable, outL, outR, maxOutputFrames, inputConsumed);
        case Algorithm::Complex:
            return processComplexStereo(inL, inR, inputAvailable, outL, outR, maxOutputFrames, inputConsumed);
    }
    return 0;
}

// ==================== FFT ====================

void TimeStretcher::fft(float* real, float* imag, int n, bool inverse) {
    int bits = 0;
    for (int i = n; i > 1; i >>= 1) ++bits;
    for (int i = 0; i < n; ++i) {
        int j = 0;
        for (int b = 0; b < bits; ++b) {
            if (i & (1 << b)) j |= (1 << (bits - 1 - b));
        }
        if (j > i) {
            std::swap(real[i], real[j]);
            std::swap(imag[i], imag[j]);
        }
    }

    float sign = inverse ? 1.0f : -1.0f;
    for (int size = 2; size <= n; size *= 2) {
        int halfSize = size / 2;
        float angle = sign * 2.0f * static_cast<float>(M_PI) / size;
        float wReal = std::cos(angle);
        float wImag = std::sin(angle);

        for (int i = 0; i < n; i += size) {
            float tReal = 1.0f, tImag = 0.0f;
            for (int j = 0; j < halfSize; ++j) {
                int a = i + j;
                int b = a + halfSize;
                float bReal = real[b] * tReal - imag[b] * tImag;
                float bImag = real[b] * tImag + imag[b] * tReal;
                real[b] = real[a] - bReal;
                imag[b] = imag[a] - bImag;
                real[a] += bReal;
                imag[a] += bImag;
                float newTReal = tReal * wReal - tImag * wImag;
                tImag = tReal * wImag + tImag * wReal;
                tReal = newTReal;
            }
        }
    }

    if (inverse) {
        float scale = 1.0f / n;
        for (int i = 0; i < n; ++i) {
            real[i] *= scale;
            imag[i] *= scale;
        }
    }
}

// ==================== WSOLA ====================

void TimeStretcher::initWSOLA(int /*maxBlockSize*/) {
    m_wsolaWindowSize  = std::max(64, static_cast<int>(m_sampleRate * kWsolaWindowMs / 1000.0));
    m_wsolaOverlapSize = std::max(32, static_cast<int>(m_sampleRate * kWsolaOverlapMs / 1000.0));
    m_wsolaSearchRange = std::max(16, static_cast<int>(m_sampleRate * kWsolaSearchMs / 1000.0));
    m_overlapBuffer.assign(m_wsolaOverlapSize, 0.0f);
    m_overlapBufferR.assign(m_wsolaOverlapSize, 0.0f);
    // Raised-cosine (Hann) crossfade: C1-smooth, constant sum (fadeIn + fadeOut == 1)
    m_wsolaFadeIn.resize(m_wsolaOverlapSize);
    for (int i = 0; i < m_wsolaOverlapSize; ++i) {
        m_wsolaFadeIn[i] = 0.5f * (1.0f - std::cos(static_cast<float>(M_PI) * i / m_wsolaOverlapSize));
    }
    m_wsolaInputPos = 0.0;
    m_wsolaOutputWritten = 0;
}

int TimeStretcher::findBestOverlap(const float* input, int inputAvailable, int nominalPos) {
    const int minPos = std::max(0, nominalPos - m_wsolaSearchRange);
    const int maxPos = std::min(inputAvailable - m_wsolaWindowSize, nominalPos + m_wsolaSearchRange);
    if (maxPos < minPos) return std::clamp(nominalPos, 0, std::max(0, inputAvailable - m_wsolaWindowSize));

    int bestPos = std::clamp(nominalPos, minPos, maxPos);
    float bestCorr = -1e30f;

    float normA = 0.0f;
    for (int i = 0; i < m_wsolaOverlapSize; ++i)
        normA += m_overlapBuffer[i] * m_overlapBuffer[i];
    if (normA < 1e-12f) return bestPos;

    for (int pos = minPos; pos <= maxPos; ++pos) {
        float corr = 0.0f;
        float normB = 0.0f;
        const float* cand = input + pos;
        for (int i = 0; i < m_wsolaOverlapSize; ++i) {
            float b = cand[i];
            corr += m_overlapBuffer[i] * b;
            normB += b * b;
        }
        float denom = std::sqrt(normA * normB);
        if (denom > 1e-10f) corr /= denom;
        if (corr > bestCorr) {
            bestCorr = corr;
            bestPos = pos;
        }
    }
    return bestPos;
}

int TimeStretcher::findBestOverlapStereo(const float* inL, const float* inR,
                                         int inputAvailable, int nominalPos) {
    const int minPos = std::max(0, nominalPos - m_wsolaSearchRange);
    const int maxPos = std::min(inputAvailable - m_wsolaWindowSize, nominalPos + m_wsolaSearchRange);
    if (maxPos < minPos) return std::clamp(nominalPos, 0, std::max(0, inputAvailable - m_wsolaWindowSize));

    int bestPos = std::clamp(nominalPos, minPos, maxPos);
    float bestCorr = -1e30f;

    float normA = 0.0f;
    for (int i = 0; i < m_wsolaOverlapSize; ++i) {
        float a = 0.5f * (m_overlapBuffer[i] + m_overlapBufferR[i]);
        normA += a * a;
    }
    if (normA < 1e-12f) return bestPos;

    for (int pos = minPos; pos <= maxPos; ++pos) {
        float corr = 0.0f;
        float normB = 0.0f;
        const float* cL = inL + pos;
        const float* cR = inR + pos;
        for (int i = 0; i < m_wsolaOverlapSize; ++i) {
            float a = 0.5f * (m_overlapBuffer[i] + m_overlapBufferR[i]);
            float b = 0.5f * (cL[i] + cR[i]);
            corr += a * b;
            normB += b * b;
        }
        float denom = std::sqrt(normA * normB);
        if (denom > 1e-10f) corr /= denom;
        if (corr > bestCorr) {
            bestCorr = corr;
            bestPos = pos;
        }
    }
    return bestPos;
}

int TimeStretcher::processWSOLA(const float* input, int inputAvailable,
                                float* output, int maxOutputFrames,
                                int& inputConsumed) {
    int outputWritten = 0;
    const int hopOut = m_wsolaWindowSize - m_wsolaOverlapSize;
    const double hopIn = hopOut * m_speedRatio;
    inputConsumed = 0;

    while (outputWritten + hopOut <= maxOutputFrames) {
        int nominalPos = static_cast<int>(std::llround(m_wsolaInputPos));
        if (nominalPos + m_wsolaWindowSize > inputAvailable)
            break;

        int readPos = (m_wsolaOutputWritten > 0)
                          ? findBestOverlap(input, inputAvailable, nominalPos)
                          : nominalPos;
        if (readPos + m_wsolaWindowSize > inputAvailable)
            break;

        // Output the first `hopOut` samples (overlap region crossfaded with previous tail)
        for (int i = 0; i < hopOut; ++i) {
            float sample = input[readPos + i];
            if (i < m_wsolaOverlapSize && m_wsolaOutputWritten > 0) {
                float fi = m_wsolaFadeIn[i];
                sample = m_overlapBuffer[i] * (1.0f - fi) + sample * fi;
            }
            output[outputWritten + i] = sample;
        }

        // Save overlap tail for next iteration
        const int tailStart = hopOut;
        for (int i = 0; i < m_wsolaOverlapSize; ++i) {
            m_overlapBuffer[i] = input[readPos + tailStart + i];
        }

        outputWritten += hopOut;
        m_wsolaInputPos += hopIn;
        m_wsolaOutputWritten++;
    }

    inputConsumed = static_cast<int>(m_wsolaInputPos);
    return outputWritten;
}

int TimeStretcher::processWSOLAStereo(const float* inL, const float* inR, int inputAvailable,
                                      float* outL, float* outR, int maxOutputFrames,
                                      int& inputConsumed) {
    int outputWritten = 0;
    const int hopOut = m_wsolaWindowSize - m_wsolaOverlapSize;
    const double hopIn = hopOut * m_speedRatio;
    inputConsumed = 0;

    while (outputWritten + hopOut <= maxOutputFrames) {
        int nominalPos = static_cast<int>(std::llround(m_wsolaInputPos));
        if (nominalPos + m_wsolaWindowSize > inputAvailable)
            break;

        int readPos = (m_wsolaOutputWritten > 0)
                          ? findBestOverlapStereo(inL, inR, inputAvailable, nominalPos)
                          : nominalPos;
        if (readPos + m_wsolaWindowSize > inputAvailable)
            break;

        for (int i = 0; i < hopOut; ++i) {
            float sL = inL[readPos + i];
            float sR = inR[readPos + i];
            if (i < m_wsolaOverlapSize && m_wsolaOutputWritten > 0) {
                float fi = m_wsolaFadeIn[i];
                float fo = 1.0f - fi;
                sL = m_overlapBuffer[i]  * fo + sL * fi;
                sR = m_overlapBufferR[i] * fo + sR * fi;
            }
            outL[outputWritten + i] = sL;
            outR[outputWritten + i] = sR;
        }

        const int tailStart = hopOut;
        for (int i = 0; i < m_wsolaOverlapSize; ++i) {
            m_overlapBuffer[i]  = inL[readPos + tailStart + i];
            m_overlapBufferR[i] = inR[readPos + tailStart + i];
        }

        outputWritten += hopOut;
        m_wsolaInputPos += hopIn;
        m_wsolaOutputWritten++;
    }

    inputConsumed = static_cast<int>(m_wsolaInputPos);
    return outputWritten;
}

// ==================== Phase Vocoder (IPL + Transient Reset + Persistent OLA) ====================

void TimeStretcher::initPhaseVocoder(int maxBlockSize) {
    const int half = kPVFFTSize / 2 + 1;
    m_pvWindow.resize(kPVFFTSize);
    for (int i = 0; i < kPVFFTSize; ++i) {
        m_pvWindow[i] = 0.5f * (1.0f - std::cos(2.0f * static_cast<float>(M_PI) * i / kPVFFTSize));
    }
    m_phaseAccum.assign(half, 0.0f);
    m_lastPhase.assign(half, 0.0f);
    m_lastMag.assign(half, 0.0f);
    m_lastEnergy = 0.0f;
    m_pvHasPrev = false;
    m_pvPendingHa = kPVHopSize;

    m_fftReal.assign(kPVFFTSize, 0.0f);
    m_fftImag.assign(kPVFFTSize, 0.0f);
    m_fftRealR.assign(kPVFFTSize, 0.0f);
    m_fftImagR.assign(kPVFFTSize, 0.0f);

    m_iplMag.assign(half, 0.0f);
    m_iplAnaPhase.assign(half, 0.0f);
    m_iplSynPhase.assign(half, 0.0f);
    m_iplPeaks.reserve(half);

    m_pvOutputAccumSize = std::max(maxBlockSize * 4, kPVFFTSize * 8);
    m_pvOutputAccum.assign(kPVFFTSize, 0.0f);
    m_pvOutputAccumR.assign(kPVFFTSize, 0.0f);
    m_pvInputPos = 0.0;
}

void TimeStretcher::computeIPLPhases(int actualHa, int Hs, bool& outTransient) {
    const int N = kPVFFTSize;
    const int half = N / 2 + 1;
    const float twoPi = 2.0f * static_cast<float>(M_PI);

    // 1. Spectral-flux transient detection
    float flux = 0.0f;
    float magSum = 0.0f;
    float curEnergy = 0.0f;
    for (int k = 0; k < half; ++k) {
        float m = m_iplMag[k];
        magSum += m;
        curEnergy += m * m;
        float diff = m - m_lastMag[k];
        if (diff > 0.0f) flux += diff;
    }
    const float normFlux = (magSum > 1e-6f) ? (flux / magSum) : 0.0f;
    outTransient = m_pvHasPrev && (normFlux > 0.35f) &&
                   (curEnergy > 1.8f * m_lastEnergy) && (curEnergy > 1e-5f);

    if (!m_pvHasPrev || outTransient) {
        // First frame or sharp attack transient: lock vertical phase directly to analysis
        for (int k = 0; k < half; ++k) {
            m_iplSynPhase[k] = m_iplAnaPhase[k];
            m_phaseAccum[k]  = m_iplAnaPhase[k];
        }
    } else {
        // 2. Find local spectral peaks for Laroche–Dolson Identity Phase Locking
        m_iplPeaks.clear();
        for (int k = 1; k < half - 1; ++k) {
            if (m_iplMag[k] >= m_iplMag[k - 1] && m_iplMag[k] >= m_iplMag[k + 1] &&
                m_iplMag[k] > 1e-7f) {
                m_iplPeaks.push_back(k);
            }
        }

        if (m_iplPeaks.empty()) {
            // Flat / silent spectrum: fall back to classic per-bin advance
            for (int k = 0; k < half; ++k) {
                float omegaK = twoPi * k / N;
                float dphi = wrapPi(m_iplAnaPhase[k] - m_lastPhase[k] - omegaK * actualHa);
                float instFreq = omegaK + dphi / static_cast<float>(actualHa);
                m_phaseAccum[k] = wrapPi(m_phaseAccum[k] + Hs * instFreq);
                m_iplSynPhase[k] = m_phaseAccum[k];
            }
        } else {
            // Advance peak bins using true instantaneous frequency
            for (int p : m_iplPeaks) {
                float omegaP = twoPi * p / N;
                float dphi = wrapPi(m_iplAnaPhase[p] - m_lastPhase[p] - omegaP * actualHa);
                float instFreq = omegaP + dphi / static_cast<float>(actualHa);
                m_phaseAccum[p] = wrapPi(m_phaseAccum[p] + Hs * instFreq);
                m_iplSynPhase[p] = m_phaseAccum[p];
            }

            // Lock every bin in each peak's region of influence to its peak's phase rotation
            const size_t nPeaks = m_iplPeaks.size();
            for (size_t pi = 0; pi < nPeaks; ++pi) {
                int p = m_iplPeaks[pi];
                int lo = (pi == 0) ? 0 : ((m_iplPeaks[pi - 1] + p) / 2 + 1);
                int hi = (pi + 1 == nPeaks) ? (half - 1) : ((p + m_iplPeaks[pi + 1]) / 2);
                float rot = wrapPi(m_iplSynPhase[p] - m_iplAnaPhase[p]);
                for (int k = lo; k <= hi; ++k) {
                    if (k == p) continue;
                    float syn = wrapPi(m_iplAnaPhase[k] + rot);
                    m_iplSynPhase[k] = syn;
                    m_phaseAccum[k]  = syn;
                }
            }
        }
    }

    // Roll history
    std::copy(m_iplAnaPhase.begin(), m_iplAnaPhase.end(), m_lastPhase.begin());
    std::copy(m_iplMag.begin(),      m_iplMag.end(),      m_lastMag.begin());
    m_lastEnergy = curEnergy;
    m_pvHasPrev = true;
}

int TimeStretcher::processPhaseVocoder(const float* input, int inputAvailable,
                                       float* output, int maxOutputFrames,
                                       int& inputConsumed) {
    const int N = kPVFFTSize;
    const int Hs = kPVHopSize;
    const int half = N / 2 + 1;
    const double hopInFloat = static_cast<double>(Hs) * m_speedRatio;
    int outputWritten = 0;
    inputConsumed = 0;

    int prevStart = -1;
    while (outputWritten + Hs <= maxOutputFrames) {
        int inputStart = static_cast<int>(std::llround(m_pvInputPos));
        if (inputStart + N > inputAvailable) break;

        int actualHa = (prevStart >= 0) ? std::max(1, inputStart - prevStart)
                                        : std::max(1, m_pvPendingHa);
        prevStart = inputStart;

        for (int i = 0; i < N; ++i) {
            m_fftReal[i] = input[inputStart + i] * m_pvWindow[i];
            m_fftImag[i] = 0.0f;
        }
        fft(m_fftReal.data(), m_fftImag.data(), N, false);

        for (int k = 0; k < half; ++k) {
            float re = m_fftReal[k], im = m_fftImag[k];
            m_iplMag[k]      = std::sqrt(re * re + im * im);
            m_iplAnaPhase[k] = std::atan2(im, re);
        }

        bool isTransient = false;
        computeIPLPhases(actualHa, Hs, isTransient);

        for (int k = 0; k < half; ++k) {
            m_fftReal[k] = m_iplMag[k] * std::cos(m_iplSynPhase[k]);
            m_fftImag[k] = m_iplMag[k] * std::sin(m_iplSynPhase[k]);
        }
        for (int k = half; k < N; ++k) {
            m_fftReal[k] =  m_fftReal[N - k];
            m_fftImag[k] = -m_fftImag[N - k];
        }

        fft(m_fftReal.data(), m_fftImag.data(), N, true);

        // Persistent OLA into m_pvOutputAccum -> emit Hs completed samples -> shift tail
        for (int i = 0; i < N; ++i) {
            m_pvOutputAccum[i] += m_fftReal[i] * m_pvWindow[i] * kPVOlaGain;
        }
        std::memcpy(output + outputWritten, m_pvOutputAccum.data(), Hs * sizeof(float));
        std::memmove(m_pvOutputAccum.data(), m_pvOutputAccum.data() + Hs, (N - Hs) * sizeof(float));
        std::memset(m_pvOutputAccum.data() + (N - Hs), 0, Hs * sizeof(float));

        outputWritten += Hs;
        m_pvInputPos  += hopInFloat;
    }

    inputConsumed = static_cast<int>(std::llround(m_pvInputPos));
    m_pvPendingHa = std::max(1, static_cast<int>(std::llround(hopInFloat)));
    return outputWritten;
}

int TimeStretcher::processPhaseVocoderStereo(const float* inL, const float* inR, int inputAvailable,
                                             float* outL, float* outR, int maxOutputFrames,
                                             int& inputConsumed) {
    const int N = kPVFFTSize;
    const int Hs = kPVHopSize;
    const int half = N / 2 + 1;
    const double hopInFloat = static_cast<double>(Hs) * m_speedRatio;
    int outputWritten = 0;
    inputConsumed = 0;

    int prevStart = -1;
    while (outputWritten + Hs <= maxOutputFrames) {
        int inputStart = static_cast<int>(std::llround(m_pvInputPos));
        if (inputStart + N > inputAvailable) break;

        int actualHa = (prevStart >= 0) ? std::max(1, inputStart - prevStart)
                                        : std::max(1, m_pvPendingHa);
        prevStart = inputStart;

        for (int i = 0; i < N; ++i) {
            float w = m_pvWindow[i];
            m_fftReal[i]  = inL[inputStart + i] * w;
            m_fftImag[i]  = 0.0f;
            m_fftRealR[i] = inR[inputStart + i] * w;
            m_fftImagR[i] = 0.0f;
        }
        fft(m_fftReal.data(),  m_fftImag.data(),  N, false);
        fft(m_fftRealR.data(), m_fftImagR.data(), N, false);

        // Build combined mid-guide spectrum (falls back to louder side if L & R cancel)
        for (int k = 0; k < half; ++k) {
            float reL = m_fftReal[k],  imL = m_fftImag[k];
            float reR = m_fftRealR[k], imR = m_fftImagR[k];
            float reM = 0.5f * (reL + reR);
            float imM = 0.5f * (imL + imR);
            float magM = std::sqrt(reM * reM + imM * imM);
            float magL = std::sqrt(reL * reL + imL * imL);
            float magR = std::sqrt(reR * reR + imR * imR);
            if (magM >= 0.25f * std::max(magL, magR)) {
                m_iplMag[k]      = magM;
                m_iplAnaPhase[k] = std::atan2(imM, reM);
            } else if (magL >= magR) {
                m_iplMag[k]      = magL;
                m_iplAnaPhase[k] = std::atan2(imL, reL);
            } else {
                m_iplMag[k]      = magR;
                m_iplAnaPhase[k] = std::atan2(imR, reR);
            }
        }

        bool isTransient = false;
        computeIPLPhases(actualHa, Hs, isTransient);

        // Apply the EXACT same phase rotation Δφ to both L and R -> preserves stereo phase!
        for (int k = 0; k < half; ++k) {
            float dPhi = m_iplSynPhase[k] - m_iplAnaPhase[k];
            float c = std::cos(dPhi);
            float s = std::sin(dPhi);

            float reL = m_fftReal[k],  imL = m_fftImag[k];
            m_fftReal[k]  = reL * c - imL * s;
            m_fftImag[k]  = reL * s + imL * c;

            float reR = m_fftRealR[k], imR = m_fftImagR[k];
            m_fftRealR[k] = reR * c - imR * s;
            m_fftImagR[k] = reR * s + imR * c;
        }
        for (int k = half; k < N; ++k) {
            m_fftReal[k]  =  m_fftReal[N - k];
            m_fftImag[k]  = -m_fftImag[N - k];
            m_fftRealR[k] =  m_fftRealR[N - k];
            m_fftImagR[k] = -m_fftImagR[N - k];
        }

        fft(m_fftReal.data(),  m_fftImag.data(),  N, true);
        fft(m_fftRealR.data(), m_fftImagR.data(), N, true);

        for (int i = 0; i < N; ++i) {
            float wg = m_pvWindow[i] * kPVOlaGain;
            m_pvOutputAccum[i]  += m_fftReal[i]  * wg;
            m_pvOutputAccumR[i] += m_fftRealR[i] * wg;
        }
        std::memcpy(outL + outputWritten, m_pvOutputAccum.data(),  Hs * sizeof(float));
        std::memcpy(outR + outputWritten, m_pvOutputAccumR.data(), Hs * sizeof(float));
        std::memmove(m_pvOutputAccum.data(),  m_pvOutputAccum.data()  + Hs, (N - Hs) * sizeof(float));
        std::memmove(m_pvOutputAccumR.data(), m_pvOutputAccumR.data() + Hs, (N - Hs) * sizeof(float));
        std::memset(m_pvOutputAccum.data()  + (N - Hs), 0, Hs * sizeof(float));
        std::memset(m_pvOutputAccumR.data() + (N - Hs), 0, Hs * sizeof(float));

        outputWritten += Hs;
        m_pvInputPos  += hopInFloat;
    }

    inputConsumed = static_cast<int>(std::llround(m_pvInputPos));
    m_pvPendingHa = std::max(1, static_cast<int>(std::llround(hopInFloat)));
    return outputWritten;
}

// ==================== PGHI (RT-Safe Heap + Fixed Hs + Persistent OLA) ====================

void TimeStretcher::initPhaseVocoderPGHI(int /*maxBlockSize*/) {
    const int half = kPVFFTSize / 2 + 1;
    m_pghiPrevMag      .assign(half, 0.0f);
    m_pghiPrevAnaPhase .assign(half, 0.0f);
    m_pghiPrevSynPhase .assign(half, 0.0f);
    m_pghiPrevPhaseT   .assign(half, 0.0f);
    m_pghiCurMag       .assign(half, 0.0f);
    m_pghiCurAnaPhase  .assign(half, 0.0f);
    m_pghiCurPhaseT    .assign(half, 0.0f);
    m_pghiCurPhaseW    .assign(half, 0.0f);
    m_pghiCurSynPhase  .assign(half, 0.0f);
    m_pghiVisited      .assign(half, 0);
    m_pghiHeap.clear();
    m_pghiHeap.reserve(half);
    m_pghiPrevEnergy = 0.0f;
    m_pghiHasPrev = false;
}

void TimeStretcher::computePGHIPhases(int actualHa, int Hs) {
    const int N = kPVFFTSize;
    const int half = N / 2 + 1;
    const float twoPi = 2.0f * static_cast<float>(M_PI);

    // Time derivative (instantaneous frequency in rad/sample)
    float flux = 0.0f, magSum = 0.0f, curEnergy = 0.0f;
    for (int k = 0; k < half; ++k) {
        const float omega_k = twoPi * k / N;
        float dphi = wrapPi(m_pghiCurAnaPhase[k] - m_pghiPrevAnaPhase[k] - omega_k * actualHa);
        m_pghiCurPhaseT[k] = omega_k + dphi / static_cast<float>(actualHa);

        float m = m_pghiCurMag[k];
        magSum += m;
        curEnergy += m * m;
        float diff = m - m_pghiPrevMag[k];
        if (diff > 0.0f) flux += diff;
    }

    // Frequency derivative (forward diff, unwrapped)
    for (int k = 0; k < half - 1; ++k) {
        m_pghiCurPhaseW[k] = wrapPi(m_pghiCurAnaPhase[k + 1] - m_pghiCurAnaPhase[k]);
    }
    m_pghiCurPhaseW[half - 1] = m_pghiCurPhaseW[half - 2];

    const float normFlux = (magSum > 1e-6f) ? (flux / magSum) : 0.0f;
    const bool isTransient = m_pghiHasPrev && (normFlux > 0.35f) &&
                             (curEnergy > 1.8f * m_pghiPrevEnergy) && (curEnergy > 1e-5f);

    if (!m_pghiHasPrev || isTransient) {
        for (int k = 0; k < half; ++k)
            m_pghiCurSynPhase[k] = m_pghiCurAnaPhase[k];
    } else {
        std::fill(m_pghiVisited.begin(), m_pghiVisited.end(), 0);

        float maxMag = 0.0f;
        for (int k = 0; k < half; ++k)
            if (m_pghiCurMag[k] > maxMag) maxMag = m_pghiCurMag[k];
        const float tolLin = maxMag * std::pow(10.0f, kPghiMagToleranceDb / 20.0f);

        // RT-safe max-heap over pre-allocated m_pghiHeap (zero allocations!)
        auto heapCmp = [](const PghiHeapEntry& a, const PghiHeapEntry& b) {
            return a.mag < b.mag;
        };
        m_pghiHeap.clear();
        for (int k = 0; k < half; ++k) {
            if (m_pghiCurMag[k] >= tolLin)
                m_pghiHeap.push_back({m_pghiCurMag[k], k});
        }
        std::make_heap(m_pghiHeap.begin(), m_pghiHeap.end(), heapCmp);

        const float HsF = static_cast<float>(Hs);
        while (!m_pghiHeap.empty()) {
            std::pop_heap(m_pghiHeap.begin(), m_pghiHeap.end(), heapCmp);
            PghiHeapEntry e = m_pghiHeap.back();
            m_pghiHeap.pop_back();
            if (m_pghiVisited[e.bin]) continue;

            PghiSource src = PghiSource::None;
            float srcMag = 0.0f;

            if (m_pghiPrevMag[e.bin] > srcMag) {
                src = PghiSource::TimeFromPrev;
                srcMag = m_pghiPrevMag[e.bin];
            }
            if (e.bin > 0 && m_pghiVisited[e.bin - 1] &&
                m_pghiCurMag[e.bin - 1] > srcMag) {
                src = PghiSource::FreqFromLeft;
                srcMag = m_pghiCurMag[e.bin - 1];
            }
            if (e.bin + 1 < half && m_pghiVisited[e.bin + 1] &&
                m_pghiCurMag[e.bin + 1] > srcMag) {
                src = PghiSource::FreqFromRight;
                srcMag = m_pghiCurMag[e.bin + 1];
            }

            switch (src) {
                case PghiSource::TimeFromPrev:
                    m_pghiCurSynPhase[e.bin] =
                        wrapPi(m_pghiPrevSynPhase[e.bin] + HsF * m_pghiCurPhaseT[e.bin]);
                    break;
                case PghiSource::FreqFromLeft:
                    m_pghiCurSynPhase[e.bin] =
                        wrapPi(m_pghiCurSynPhase[e.bin - 1] + m_pghiCurPhaseW[e.bin - 1]);
                    break;
                case PghiSource::FreqFromRight:
                    m_pghiCurSynPhase[e.bin] =
                        wrapPi(m_pghiCurSynPhase[e.bin + 1] - m_pghiCurPhaseW[e.bin]);
                    break;
                case PghiSource::None:
                    m_pghiCurSynPhase[e.bin] = m_pghiCurAnaPhase[e.bin];
                    break;
            }
            m_pghiVisited[e.bin] = 1;
        }

        for (int k = 0; k < half; ++k) {
            if (!m_pghiVisited[k])
                m_pghiCurSynPhase[k] = m_pghiCurAnaPhase[k];
        }
    }

    std::copy(m_pghiCurMag.begin(),      m_pghiCurMag.end(),      m_pghiPrevMag.begin());
    std::copy(m_pghiCurAnaPhase.begin(), m_pghiCurAnaPhase.end(), m_pghiPrevAnaPhase.begin());
    std::copy(m_pghiCurSynPhase.begin(), m_pghiCurSynPhase.end(), m_pghiPrevSynPhase.begin());
    std::copy(m_pghiCurPhaseT.begin(),   m_pghiCurPhaseT.end(),   m_pghiPrevPhaseT.begin());
    m_pghiPrevEnergy = curEnergy;
    m_pghiHasPrev = true;
}

int TimeStretcher::processPhaseVocoderPGHI(const float* input, int inputAvailable,
                                           float* output, int maxOutputFrames,
                                           int& inputConsumed) {
    const int N = kPVFFTSize;
    const int Hs = kPVHopSize;
    const int half = N / 2 + 1;
    const double hopInFloat = static_cast<double>(Hs) * m_speedRatio;
    int outputWritten = 0;
    inputConsumed = 0;

    int prevStart = -1;
    while (outputWritten + Hs <= maxOutputFrames) {
        int inputStart = static_cast<int>(std::llround(m_pvInputPos));
        if (inputStart + N > inputAvailable) break;

        int actualHa = (prevStart >= 0) ? std::max(1, inputStart - prevStart)
                                        : std::max(1, m_pvPendingHa);
        prevStart = inputStart;

        for (int i = 0; i < N; ++i) {
            m_fftReal[i] = input[inputStart + i] * m_pvWindow[i];
            m_fftImag[i] = 0.0f;
        }
        fft(m_fftReal.data(), m_fftImag.data(), N, false);

        for (int k = 0; k < half; ++k) {
            float re = m_fftReal[k], im = m_fftImag[k];
            m_pghiCurMag[k]      = std::sqrt(re * re + im * im);
            m_pghiCurAnaPhase[k] = std::atan2(im, re);
        }

        computePGHIPhases(actualHa, Hs);

        for (int k = 0; k < half; ++k) {
            m_fftReal[k] = m_pghiCurMag[k] * std::cos(m_pghiCurSynPhase[k]);
            m_fftImag[k] = m_pghiCurMag[k] * std::sin(m_pghiCurSynPhase[k]);
        }
        for (int k = half; k < N; ++k) {
            m_fftReal[k] =  m_fftReal[N - k];
            m_fftImag[k] = -m_fftImag[N - k];
        }

        fft(m_fftReal.data(), m_fftImag.data(), N, true);

        for (int i = 0; i < N; ++i) {
            m_pvOutputAccum[i] += m_fftReal[i] * m_pvWindow[i] * kPVOlaGain;
        }
        std::memcpy(output + outputWritten, m_pvOutputAccum.data(), Hs * sizeof(float));
        std::memmove(m_pvOutputAccum.data(), m_pvOutputAccum.data() + Hs, (N - Hs) * sizeof(float));
        std::memset(m_pvOutputAccum.data() + (N - Hs), 0, Hs * sizeof(float));

        outputWritten += Hs;
        m_pvInputPos  += hopInFloat;
    }

    inputConsumed = static_cast<int>(std::llround(m_pvInputPos));
    m_pvPendingHa = std::max(1, static_cast<int>(std::llround(hopInFloat)));
    return outputWritten;
}

int TimeStretcher::processPhaseVocoderPGHIStereo(const float* inL, const float* inR, int inputAvailable,
                                                 float* outL, float* outR, int maxOutputFrames,
                                                 int& inputConsumed) {
    const int N = kPVFFTSize;
    const int Hs = kPVHopSize;
    const int half = N / 2 + 1;
    const double hopInFloat = static_cast<double>(Hs) * m_speedRatio;
    int outputWritten = 0;
    inputConsumed = 0;

    int prevStart = -1;
    while (outputWritten + Hs <= maxOutputFrames) {
        int inputStart = static_cast<int>(std::llround(m_pvInputPos));
        if (inputStart + N > inputAvailable) break;

        int actualHa = (prevStart >= 0) ? std::max(1, inputStart - prevStart)
                                        : std::max(1, m_pvPendingHa);
        prevStart = inputStart;

        for (int i = 0; i < N; ++i) {
            float w = m_pvWindow[i];
            m_fftReal[i]  = inL[inputStart + i] * w;
            m_fftImag[i]  = 0.0f;
            m_fftRealR[i] = inR[inputStart + i] * w;
            m_fftImagR[i] = 0.0f;
        }
        fft(m_fftReal.data(),  m_fftImag.data(),  N, false);
        fft(m_fftRealR.data(), m_fftImagR.data(), N, false);

        for (int k = 0; k < half; ++k) {
            float reL = m_fftReal[k],  imL = m_fftImag[k];
            float reR = m_fftRealR[k], imR = m_fftImagR[k];
            float reM = 0.5f * (reL + reR);
            float imM = 0.5f * (imL + imR);
            float magM = std::sqrt(reM * reM + imM * imM);
            float magL = std::sqrt(reL * reL + imL * imL);
            float magR = std::sqrt(reR * reR + imR * imR);
            if (magM >= 0.25f * std::max(magL, magR)) {
                m_pghiCurMag[k]      = magM;
                m_pghiCurAnaPhase[k] = std::atan2(imM, reM);
            } else if (magL >= magR) {
                m_pghiCurMag[k]      = magL;
                m_pghiCurAnaPhase[k] = std::atan2(imL, reL);
            } else {
                m_pghiCurMag[k]      = magR;
                m_pghiCurAnaPhase[k] = std::atan2(imR, reR);
            }
        }

        computePGHIPhases(actualHa, Hs);

        for (int k = 0; k < half; ++k) {
            float dPhi = m_pghiCurSynPhase[k] - m_pghiCurAnaPhase[k];
            float c = std::cos(dPhi);
            float s = std::sin(dPhi);

            float reL = m_fftReal[k],  imL = m_fftImag[k];
            m_fftReal[k]  = reL * c - imL * s;
            m_fftImag[k]  = reL * s + imL * c;

            float reR = m_fftRealR[k], imR = m_fftImagR[k];
            m_fftRealR[k] = reR * c - imR * s;
            m_fftImagR[k] = reR * s + imR * c;
        }
        for (int k = half; k < N; ++k) {
            m_fftReal[k]  =  m_fftReal[N - k];
            m_fftImag[k]  = -m_fftImag[N - k];
            m_fftRealR[k] =  m_fftRealR[N - k];
            m_fftImagR[k] = -m_fftImagR[N - k];
        }

        fft(m_fftReal.data(),  m_fftImag.data(),  N, true);
        fft(m_fftRealR.data(), m_fftImagR.data(), N, true);

        for (int i = 0; i < N; ++i) {
            float wg = m_pvWindow[i] * kPVOlaGain;
            m_pvOutputAccum[i]  += m_fftReal[i]  * wg;
            m_pvOutputAccumR[i] += m_fftRealR[i] * wg;
        }
        std::memcpy(outL + outputWritten, m_pvOutputAccum.data(),  Hs * sizeof(float));
        std::memcpy(outR + outputWritten, m_pvOutputAccumR.data(), Hs * sizeof(float));
        std::memmove(m_pvOutputAccum.data(),  m_pvOutputAccum.data()  + Hs, (N - Hs) * sizeof(float));
        std::memmove(m_pvOutputAccumR.data(), m_pvOutputAccumR.data() + Hs, (N - Hs) * sizeof(float));
        std::memset(m_pvOutputAccum.data()  + (N - Hs), 0, Hs * sizeof(float));
        std::memset(m_pvOutputAccumR.data() + (N - Hs), 0, Hs * sizeof(float));

        outputWritten += Hs;
        m_pvInputPos  += hopInFloat;
    }

    inputConsumed = static_cast<int>(std::llround(m_pvInputPos));
    m_pvPendingHa = std::max(1, static_cast<int>(std::llround(hopInFloat)));
    return outputWritten;
}

// ==================== Complex (Signalsmith Stretch) ====================

void TimeStretcher::initComplex() {
    if (!m_complex) m_complex = std::make_unique<ComplexImpl>();
    m_complex->mono.presetDefault(1, static_cast<float>(m_sampleRate));
    m_complex->stereo.presetDefault(2, static_cast<float>(m_sampleRate));
    m_complex->mono.setTransposeFactor(1.0f);
    m_complex->stereo.setTransposeFactor(1.0f);
    m_complex->mono.reset();
    m_complex->stereo.reset();
    m_complex->ready = true;
}

int TimeStretcher::processComplex(const float* input, int inputAvailable,
                                  float* output, int maxOutputFrames,
                                  int& inputConsumed) {
    inputConsumed = 0;
    if (!m_complex || !m_complex->ready || inputAvailable <= 0 || maxOutputFrames <= 0)
        return 0;

    int targetOut = std::min(maxOutputFrames, 4096);
    int inFrames = static_cast<int>(std::llround(targetOut * m_speedRatio));
    if (inFrames < 1) inFrames = 1;
    if (inFrames > inputAvailable) {
        inFrames = inputAvailable;
        targetOut = static_cast<int>(std::llround(inFrames / m_speedRatio));
        targetOut = std::clamp(targetOut, 1, maxOutputFrames);
    }

    const float* inPtrs[1] = { input };
    float* outPtrs[1] = { output };
    m_complex->mono.process(inPtrs, inFrames, outPtrs, targetOut);
    inputConsumed = inFrames;
    return targetOut;
}

int TimeStretcher::processComplexStereo(const float* inL, const float* inR, int inputAvailable,
                                        float* outL, float* outR, int maxOutputFrames,
                                        int& inputConsumed) {
    inputConsumed = 0;
    if (!m_complex || !m_complex->ready || inputAvailable <= 0 || maxOutputFrames <= 0)
        return 0;

    int targetOut = std::min(maxOutputFrames, 4096);
    int inFrames = static_cast<int>(std::llround(targetOut * m_speedRatio));
    if (inFrames < 1) inFrames = 1;
    if (inFrames > inputAvailable) {
        inFrames = inputAvailable;
        targetOut = static_cast<int>(std::llround(inFrames / m_speedRatio));
        targetOut = std::clamp(targetOut, 1, maxOutputFrames);
    }

    const float* inPtrs[2] = { inL, inR };
    float* outPtrs[2] = { outL, outR };
    m_complex->stereo.process(inPtrs, inFrames, outPtrs, targetOut);
    inputConsumed = inFrames;
    return targetOut;
}

} // namespace audio
} // namespace yawn
