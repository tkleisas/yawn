#pragma once

// Shared primitives for YAWN's multi-algorithm reverb / delay ports.
// These are adapted from the Michanisma DSP (same author) and follow
// the same rules: allocate only in prepare/init, process never
// allocates, conditional-wrap ring indexing on the hot path.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace yawn {
namespace effects {
namespace multifx {

constexpr float kPi = 3.14159265358979323846f;

inline float clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

// Linear-interpolated ring read. Positions are sample offsets and may
// be negative or beyond the buffer (they wrap).
inline float readRing(const std::vector<float>& b, float pos) {
    const int n = static_cast<int>(b.size());
    if (n <= 1) return 0.0f;
    while (pos < 0.0f) pos += static_cast<float>(n);
    while (pos >= static_cast<float>(n)) pos -= static_cast<float>(n);
    const int i0 = static_cast<int>(pos) % n;
    const int i1 = (i0 + 1) % n;
    const float f = pos - std::floor(pos);
    return b[size_t(i0)] + (b[size_t(i1)] - b[size_t(i0)]) * f;
}

struct Allpass {
    std::vector<float> buf;
    int idx = 0;

    void resize(int n) {
        buf.assign(size_t(std::max(2, n)), 0.0f);
        idx = 0;
    }
    void reset() {
        std::fill(buf.begin(), buf.end(), 0.0f);
        idx = 0;
    }
    float process(float x, float g) {
        const float delayed = buf[size_t(idx)];
        const float y = -g * x + delayed;
        buf[size_t(idx)] = x + g * y;
        if (++idx >= static_cast<int>(buf.size())) idx = 0;
        return y;
    }
};

struct Svf {
    float ic1 = 0.0f, ic2 = 0.0f;
    void reset() { ic1 = ic2 = 0.0f; }

    float bandpass(float x, float g, float k) {
        const float a1 = 1.0f / (1.0f + g * (g + k));
        const float a2 = g * a1;
        const float a3 = g * a2;
        const float v3 = x - ic2;
        const float v1 = a1 * ic1 + a2 * v3;
        const float v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2.0f * v1 - ic1;
        ic2 = 2.0f * v2 - ic2;
        return v1;
    }
};

// Three-grain overlapping pitch shifter (used by shimmer reverb and
// pitch delay). Rate is a frequency multiplier, e.g. 2 = octave up.
struct PitchShifter {
    std::vector<float> buf;
    int write = 0;
    int grainLen = 2048;
    int spawn = 0;
    float rate = 2.0f;

    struct Grain {
        bool active = false;
        int age = 0;
        float start = 0.0f;
        float rate = 1.0f;
    };
    Grain grains[3];

    void prepare(int maxSamples, int len) {
        buf.assign(size_t(std::max(8, maxSamples)), 0.0f);
        grainLen = std::max(64, len);
        write = 0;
        spawn = 0;
        for (auto& g : grains) g = Grain{};
    }

    void reset() {
        std::fill(buf.begin(), buf.end(), 0.0f);
        write = 0;
        spawn = 0;
        for (auto& g : grains) g = Grain{};
    }

    void setRate(float r) { rate = std::clamp(r, 0.25f, 4.0f); }

    float readAt(float pos) const {
        const int n = static_cast<int>(buf.size());
        float p = pos;
        while (p < 0.0f) p += static_cast<float>(n);
        while (p >= static_cast<float>(n)) p -= static_cast<float>(n);
        const int i0 = static_cast<int>(p) % n;
        const int i1 = (i0 + 1) % n;
        const float f = p - std::floor(p);
        return buf[size_t(i0)] + (buf[size_t(i1)] - buf[size_t(i0)]) * f;
    }

    float process(float x) {
        buf[size_t(write)] = x;

        if (--spawn <= 0) {
            Grain* g = &grains[0];
            for (auto& c : grains)
                if (!c.active || c.age > g->age) g = &c;
            g->active = true;
            g->age = 0;
            g->rate = rate;
            g->start = static_cast<float>(write) -
                       static_cast<float>(grainLen) * rate;
            spawn = grainLen / 2;
        }

        float y = 0.0f;
        const float invLen = 1.0f / static_cast<float>(grainLen);
        for (auto& g : grains) {
            if (!g.active) continue;
            if (g.age >= grainLen) {
                g.active = false;
                continue;
            }
            const float w = 0.5f - 0.5f * std::cos(
                2.0f * kPi * static_cast<float>(g.age) * invLen);
            y += readAt(g.start + static_cast<float>(g.age) * g.rate) * w;
            ++g.age;
        }

        if (++write >= static_cast<int>(buf.size())) write = 0;
        return y * 0.9f;
    }
};

// In-place 8-point Hadamard transform, normalised to unity gain.
inline void hadamard8(float* v) {
    for (int step = 1; step < 8; step <<= 1) {
        for (int i = 0; i < 8; i += step << 1) {
            for (int j = 0; j < step; ++j) {
                const float a = v[i + j];
                const float b = v[i + j + step];
                v[i + j] = a + b;
                v[i + j + step] = a - b;
            }
        }
    }
    constexpr float kNorm = 0.35355339059f;  // 1/sqrt(8)
    for (int i = 0; i < 8; ++i) v[i] *= kNorm;
}

} // namespace multifx
} // namespace effects
} // namespace yawn
