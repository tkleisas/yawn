#pragma once

#include <algorithm>
#include <array>

namespace bokontep {

// Models the 3 piano pedals:
// - Sustain / Damper (CC64): continuous 0..1 for half-pedaling
// - Sostenuto (CC66): latches dampers open ONLY for keys physically held when pressed
// - Una Corda / Soft (CC67): continuous 0..1
class PedalState {
public:
    void reset() {
        sustain_ = 0.0f;
        sostenuto_ = false;
        unaCorda_ = 0.0f;
        keysHeld_.fill(false);
        sostenutoLatched_.fill(false);
    }

    void setKeyHeld(int midiNote, bool held) {
        if (midiNote >= 0 && midiNote < 128) {
            keysHeld_[static_cast<size_t>(midiNote)] = held;
        }
    }

    void setSustain(float value01) {
        sustain_ = std::clamp(value01, 0.0f, 1.0f);
    }

    void setSostenuto(float value01) {
        const bool engaged = (value01 >= 0.5f);
        if (engaged && !sostenuto_) {
            // Rising edge: latch all currently held keys
            sostenutoLatched_ = keysHeld_;
        } else if (!engaged && sostenuto_) {
            // Falling edge: release all latched keys
            sostenutoLatched_.fill(false);
        }
        sostenuto_ = engaged;
    }

    void setUnaCorda(float value01) {
        unaCorda_ = std::clamp(value01, 0.0f, 1.0f);
    }

    float getSustain() const { return sustain_; }
    bool isSostenutoEngaged() const { return sostenuto_; }
    float getUnaCorda() const { return unaCorda_; }
    bool isKeyHeld(int midiNote) const {
        return (midiNote >= 0 && midiNote < 128) ? keysHeld_[static_cast<size_t>(midiNote)] : false;
    }

    // Returns continuous damper engagement for a given note:
    //   0.0 = damper completely lifted (free decay)
    //   1.0 = damper fully pressed on string
    float getDamperAmount(int midiNote, bool hasDamper) const {
        if (!hasDamper) {
            return 0.0f;
        }
        if (midiNote < 0 || midiNote >= 128) {
            return 1.0f;
        }
        const size_t idx = static_cast<size_t>(midiNote);
        if (keysHeld_[idx] || sostenutoLatched_[idx]) {
            return 0.0f;
        }
        return 1.0f - sustain_;
    }

private:
    float sustain_ = 0.0f;
    bool sostenuto_ = false;
    float unaCorda_ = 0.0f;

    std::array<bool, 128> keysHeld_{};
    std::array<bool, 128> sostenutoLatched_{};
};

} // namespace bokontep
