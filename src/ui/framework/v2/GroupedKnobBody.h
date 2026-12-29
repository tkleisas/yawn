#pragma once
// fw2::CustomDeviceBody + fw2::GroupedKnobBody — instrument-custom
// device body, migrated from v1 fw::CustomDeviceBody /
// fw::GroupedKnobBody.
//
// GroupedKnobBody composes (optional) left-side display widget + N
// knob-grid sections. Display and knobs are all native fw2::Widget.

#include "ui/framework/v2/Widget.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/framework/v2/Knob.h"
#include "ui/Theme.h"

#ifndef YAWN_TEST_BUILD
#include "ui/Renderer.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace yawn {
namespace ui {
namespace fw2 {

// ═══════════════════════════════════════════════════════════════════
// CustomDeviceBody — abstract base for custom instrument body layouts.
// Replaces the flat knob grid in fw2::DeviceWidget when set.
// ═══════════════════════════════════════════════════════════════════

class CustomDeviceBody : public Widget {
public:
    virtual ~CustomDeviceBody() = default;

    virtual void updateParamValue(int index, float value) = 0;
    virtual float preferredBodyWidth() const = 0;
    virtual void setOnParamChange(std::function<void(int, float)> cb) = 0;
    virtual void setOnParamTouch(std::function<void(int, float, bool)> cb) { (void)cb; }

    // Text-edit support for knob double-click numeric entry.
    virtual bool hasEditingKnob() const { return false; }
    virtual bool forwardKeyDown(int /*key*/) { return false; }
    virtual bool forwardTextInput(const char* /*text*/) { return false; }
    virtual void cancelEditingKnobs() {}
};

// Utility — format a parameter value for display (matches v1).
inline std::string groupedFormatParamValue(float value,
                                            const std::string& unit,
                                            bool isBoolean) {
    if (isBoolean) return value > 0.5f ? "On" : "Off";
    char buf[32];
    if (unit == "Hz") {
        if (value >= 1000.0f) std::snprintf(buf, sizeof(buf), "%.1fk", value / 1000.0f);
        else                   std::snprintf(buf, sizeof(buf), "%.0f",  value);
    } else if (unit == "dB") std::snprintf(buf, sizeof(buf), "%.1f", value);
    else if (unit == "ms")   std::snprintf(buf, sizeof(buf), "%.0f", value);
    else if (unit == "%")    std::snprintf(buf, sizeof(buf), "%.0f%%", value * 100.0f);
    else if (unit == "s") {
        if (value < 0.1f) std::snprintf(buf, sizeof(buf), "%.0fms", value * 1000.0f);
        else              std::snprintf(buf, sizeof(buf), "%.2fs", value);
    } else if (unit == "x") std::snprintf(buf, sizeof(buf), "%.1fx", value);
    else                     std::snprintf(buf, sizeof(buf), "%.2f", value);
    return buf;
}

// Shorten parameter labels for compact knob display (matches v1).
inline std::string groupedShortenLabel(const std::string& name) {
    std::string s = name;
    if (s.size() > 4 && s[0] == 'O' && s[1] == 'p' && s[2] >= '1' && s[2] <= '9' && s[3] == ' ')
        s = s.substr(4);

    if (s == "Algorithm")   return "Algo";
    if (s == "Feedback")    return "FB";
    if (s == "Volume")      return "Vol";
    // Multisampler — "Vel Crossfade" is too wide for the standard
    // 52-px knob cell and bleeds into the neighbouring knob's label.
    // Abbreviated form mirrors how Logic/Kontakt/Falcon label velocity
    // crossfade controls in their compact macro views.
    if (s == "Vel Crossfade") return "VelXFd";

    // Vocoder param names — most overflow the 52-px cell. Names match
    // how typical hardware vocoders (Roland VP-330, EMS, Korg MS-20)
    // label these on their front panels in compact form.
    if (s == "Carrier Type")  return "Type";
    if (s == "Mod Source")    return "Mod";
    if (s == "Bandwidth")     return "BW";
    if (s == "Formant Shift") return "Shift";
    if (s == "HF Tilt")       return "Tilt";
    if (s == "Unvoiced")      return "Unvc";
    if (s == "Dry Carrier")   return "Dry";
    if (s == "Env Attack")    return "Atk";
    if (s == "Env Release")   return "Rel";
    if (s == "Output Filter") return "Filt";
    if (s == "Level")       return "Lvl";
    if (s == "Attack")      return "Atk";
    if (s == "Release")     return "Rel";
    if (s == "Cutoff")      return "Cut";
    if (s == "Resonance")   return "Res";
    if (s == "Depth")       return "Dpt";
    if (s == "Amount")      return "Amt";
    if (s == "Sustain")     return "Sus";
    if (s == "Decay")       return "Dcy";
    if (s == "Noise Level") return "Noise";
    if (s == "Root Note")   return "Root";
    if (s == "Filter Type") return "Type";
    if (s == "Filter Cutoff") return "Cut";
    if (s == "Filter Cut")    return "Cut";
    if (s == "Filter Res")    return "Res";
    if (s == "Filter Reso")   return "Reso";
    if (s == "Filter Env")    return "FiltEnv";
    if (s == "Osc1 Wave")     return "Wave";
    if (s == "Osc1 Level")    return "Level";
    if (s == "Osc2 Wave")     return "Wave";
    if (s == "Osc2 Level")    return "Level";
    if (s == "Osc2 Detune")   return "Detune";
    if (s == "Osc2 Octave")   return "Octave";
    if (s == "Sub Level")     return "Sub";
    if (s == "LFO Rate")      return "Rate";
    if (s == "LFO Depth")     return "Depth";
    if (s == "Amp Attack")    return "Atk";
    if (s == "Amp Decay")     return "Dcy";
    if (s == "Amp Sustain")   return "Sus";
    if (s == "Amp Release")   return "Rel";
    if (s == "Filt Attack")   return "Atk";
    if (s == "Filt Decay")    return "Dcy";
    if (s == "Filt Sustain")  return "Sus";
    if (s == "Filt Release")  return "Rel";
    if (s == "Loop Start")    return "Start";
    if (s == "Loop End")      return "End";
    if (s == "Sample Gain")   return "Gain";
    if (s == "Slice Count")   return "Slices";
    if (s == "Slice Mode")    return "Mode";
    if (s == "Orig BPM")      return "BPM";
    if (s == "Base Note")     return "Base";
    if (s == "Swing")         return "Swng";
    if (s == "Start Offset")  return "Offs";
    // DrumSlop per-pad
    if (s == "Pad Vol")       return "Vol";
    if (s == "Pad Pan")       return "Pan";
    if (s == "Pad Pitch")     return "Pitch";
    if (s == "Pad Rev")       return "Rev";
    if (s == "Pad Cutoff")    return "Cut";
    if (s == "Pad Reso")      return "Reso";
    if (s == "Pad Atk")       return "Atk";
    if (s == "Pad Dec")       return "Dcy";
    if (s == "Pad Sus")       return "Sus";
    if (s == "Pad Rel")       return "Rel";
    // DrumRack per-selected-pad — the rack itself uses "Pad Volume"
    // / "Pad Pitch" already shortened above. New entries cover the
    // v0.59.0 additions (choke / AR env / region trim) so they fit
    // the 52-px knob cell without bleeding into neighbours.
    if (s == "Pad Volume")    return "Vol";
    if (s == "Choke")         return "Chk";
    if (s == "Start")         return "Start";
    if (s == "End")           return "End";
    // InstrumentRack chain params — full names ("Chain Vol" / "Key
    // Low" / etc.) overflow the 52-px cell and overlap horribly.
    // Compact forms keep the columns readable in the rack widget.
    if (s == "Chain Vol")     return "ChVol";
    if (s == "Chain Pan")     return "ChPan";
    if (s == "Key Low")       return "K Lo";
    if (s == "Key High")      return "K Hi";
    if (s == "Vel Low")       return "V Lo";
    if (s == "Vel High")      return "V Hi";
    // String Machine — "16' Level" etc. are wider than the 52-px
    // cell. Drop the "Level" word; the octave glyph is the unique
    // identifier (matches Solina front-panel labelling). Brightness
    // / Ensemble * also need compact forms.
    if (s == "16' Level")     return "16'";
    if (s == "8' Level")      return "8'";
    if (s == "4' Level")      return "4'";
    if (s == "Brightness")    return "Bright";
    if (s == "Ens Depth")     return "EnsDpt";
    if (s == "Ens Rate")      return "EnsRt";
    if (s == "Ens On")        return "Ens";
    return s;
}

// ═══════════════════════════════════════════════════════════════════
// GroupedKnobBody — left-side display + N sections × knob-grid.
// Layout:  [Display?]  |  [Section 1]  |  [Section 2]  |  ...
// Each section: label row on top, then 2-row knob grid.
// ═══════════════════════════════════════════════════════════════════

class GroupedKnobBody : public CustomDeviceBody {
public:
    struct ParamDesc {
        int index;
        std::string name, unit;
        float minVal, maxVal, defaultVal;
        bool isBoolean;
        void (*formatFn)(float, char*, int) = nullptr;
        std::vector<std::string> valueLabels{};
    };
    struct SectionDef {
        std::string label;
        std::vector<int> paramIndices;
    };
    struct Config {
        // Optional left-side display widget (instrument-specific viz).
        // GroupedKnobBody takes ownership on configure().
        Widget* display = nullptr;
        float displayWidth = 0;
        std::vector<SectionDef> sections;
        // Optional right-side display widget (e.g. ModMatrixWidget).
        // GroupedKnobBody takes ownership on configure().
        Widget* rightDisplay = nullptr;
        float rightDisplayWidth = 0;
    };

    GroupedKnobBody() {
        setName("GroupedKnobBody");
        setAutoCaptureOnUnhandledPress(false);
    }

    // Knobs and the display widget are unique_ptr-owned — no manual
    // destructor needed.

    void configure(const Config& config, const std::vector<ParamDesc>& allParams) {
        m_display.reset(config.display);
        m_displayWidth = config.displayWidth;
        m_rightDisplay.reset(config.rightDisplay);
        m_rightDisplayWidth = config.rightDisplayWidth;

        for (auto& sd : config.sections) {
            InternalSection sec;
            sec.label = sd.label;
            for (int idx : sd.paramIndices) {
                if (idx < 0 || idx >= static_cast<int>(allParams.size())) continue;
                const auto& pd = allParams[idx];
                auto k = std::make_unique<FwKnob>();
                k->setRange(pd.minVal, pd.maxVal);
                k->setDefaultValue(pd.defaultVal);
                k->setValue(pd.defaultVal);
                k->setLabel(groupedShortenLabel(pd.name));

                const float range = pd.maxVal - pd.minVal;
                const bool isInteger = (range >= 2.0f && range <= 32.0f &&
                                         pd.minVal == std::floor(pd.minVal) &&
                                         pd.maxVal == std::floor(pd.maxVal) &&
                                         pd.unit.empty() && !pd.isBoolean);
                if (pd.formatFn) {
                    k->setValueFormatter([fn = pd.formatFn](float v) {
                        char buf[24];
                        fn(v, buf, static_cast<int>(sizeof(buf)));
                        return std::string(buf);
                    });
                    if (!pd.valueLabels.empty()) {
                        k->setStep(1.0f);
                        k->setPixelsPerFullRange(48.0f);
                    }
                } else if (!pd.valueLabels.empty()) {
                    k->setStep(1.0f);
                    k->setPixelsPerFullRange(48.0f);
                    k->setValueFormatter([labels = pd.valueLabels, mn = pd.minVal](float v) {
                        int idx = static_cast<int>(std::round(v - mn));
                        if (idx >= 0 && idx < static_cast<int>(labels.size()))
                            return labels[idx];
                        char buf[16];
                        std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(std::round(v)));
                        return std::string(buf);
                    });
                } else if (isInteger) {
                    k->setStep(1.0f);
                    k->setPixelsPerFullRange(48.0f);
                    k->setValueFormatter([](float v) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "%d",
                                       static_cast<int>(std::round(v)));
                        return std::string(buf);
                    });
                } else {
                    k->setValueFormatter([unit = pd.unit, isBool = pd.isBoolean](float v) {
                        return groupedFormatParamValue(v, unit, isBool);
                    });
                }

                k->setOnChange([this, pidx = pd.index](float v) {
                    if (m_onParamChange) m_onParamChange(pidx, v);
                });
                k->setOnDragEnd([this, pidx = pd.index](float startV, float endV) {
                    if (!m_onParamTouch) return;
                    m_onParamTouch(pidx, startV, /*touching*/true);
                    m_onParamTouch(pidx, endV,   /*touching*/false);
                });
                sec.knobs.push_back({pd.index, std::move(k)});
            }
            m_sections.push_back(std::move(sec));
        }
    }

    void updateParamValue(int index, float value) override {
        for (auto& sec : m_sections)
            for (auto& ke : sec.knobs)
                if (ke.paramIndex == index) {
                    if (!ke.knob->isDragging() && !ke.knob->isEditing())
                        ke.knob->setValue(value);
                    return;
                }
    }

    float preferredBodyWidth() const override {
        float w = 0;
        if (m_display) w += m_displayWidth + kSectionGap;
        for (auto& sec : m_sections)
            w += sectionWidth(sec) + kSectionGap;
        if (m_rightDisplay) w += m_rightDisplayWidth + kSectionGap;
        return w;
    }

    // Runtime-mutable display width — for display panels that
    // grow/shrink (e.g. MultisamplerDisplayPanel toggling its 2D
    // zone-map). The configured `displayWidth` from configure() is
    // the initial value; callers can flip it later and the device
    // strip re-flows on the next measure pass.
    void setDisplayWidth(float w) {
        if (w == m_displayWidth) return;
        m_displayWidth = w;
        invalidate();
    }
    float displayWidth() const { return m_displayWidth; }

    void setOnParamChange(std::function<void(int, float)> cb) override {
        m_onParamChange = std::move(cb);
    }

    void setOnParamTouch(std::function<void(int, float, bool)> cb) override {
        m_onParamTouch = std::move(cb);
    }

    // ─── v1-display cache ───────────────────────────────────────────
    // The hosting panel stashes its v1 UIContext here before calling
    // render()/onLayout() so we can drive the v1 display widget's
    // lifecycle. Non-owning; valid only for the duration of the call.
    Widget* display() const { return m_display.get(); }

    // ─── fw2 Widget overrides ───────────────────────────────────────

    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({preferredBodyWidth(), c.maxH});
    }

    void onLayout(Rect bounds, UIContext& ctx) override {
        Widget::onLayout(bounds, ctx);
        float x = bounds.x;
        const float y = bounds.y;
        const float h = bounds.h;

        if (m_display) {
            if (m_display->alignsToKnobGrid()) {
                // Span the knob grid exactly: from the first knob
                // row's top (below the section-label row) to the last
                // row's bottom.
                m_display->layout(
                    {x, y + kLabelRowH, m_displayWidth,
                     (kMaxRows - 1) * kRowH + kKnobH}, ctx);
            } else {
                // Ask the display what height it prefers at the slot width;
                // cap to our body height so it never overflows. Keeps sub-
                // displays (OSC / Filter / AMP / FILT envelopes) at their
                // intended ~4:3 aspect instead of stretching vertically.
                auto ps = m_display->measure(
                    Constraints::loose(m_displayWidth, h), ctx);
                const float displayH = std::min(h, std::max(48.0f, ps.h));
                m_display->layout({x, y, m_displayWidth, displayH}, ctx);
            }
            x += m_displayWidth + kSectionGap;
        }

        for (auto& sec : m_sections) {
            const int   cols = sectionCols(sec);
            const float secW = sectionWidth(sec);
            sec.x = x;
            sec.w = secW;

            const float knobsX = x;
            const float knobY  = y + kLabelRowH;
            for (size_t i = 0; i < sec.knobs.size(); ++i) {
                const int col = static_cast<int>(i) % cols;
                const int row = static_cast<int>(i) / cols;
                const float kx = knobsX + col * kCellW;
                const float ky = knobY + row * kRowH;
                sec.knobs[i].knob->measure(
                    Constraints::tight(kKnobW, kKnobH), ctx);
                sec.knobs[i].knob->layout({kx, ky, kKnobW, kKnobH}, ctx);
            }

            x += secW + kSectionGap;
        }

        if (m_rightDisplay) {
            m_rightDisplay->measure(Constraints::loose(m_rightDisplayWidth, h), ctx);
            m_rightDisplay->layout({x, y, m_rightDisplayWidth, h}, ctx);
        }
    }

#ifdef YAWN_TEST_BUILD
    void render(UIContext&) override {}
#else
    void render(UIContext& ctx) override {
        if (!isVisible()) return;
        if (!ctx.renderer) return;
        auto& r = *ctx.renderer;
        auto* tm = ctx.textMetrics;

        if (m_display)
            m_display->render(ctx);

        // Bokontep-style section cards with accent headers.
        const auto& pal = theme().palette;
        const float lblFs = 8.0f * (48.0f / 26.0f);
        for (auto& sec : m_sections) {
            // Subtle recessed section card behind each knob group.
            r.drawRoundedRectWithBorder(
                sec.x - 4.0f, m_bounds.y + 1.0f,
                sec.w + 8.0f, m_bounds.h - 2.0f,
                5.0f, pal.controlBg, pal.borderSubtle, 1.0f);

            if (!sec.label.empty() && tm)
                tm->drawText(r, sec.label,
                              sec.x + 2.0f, m_bounds.y + 3.0f,
                              lblFs, pal.accent);

            for (auto& ke : sec.knobs)
                ke.knob->render(ctx);
        }

        if (m_rightDisplay)
            m_rightDisplay->render(ctx);
    }
#endif

    // ─── Events ─────────────────────────────────────────────────────

    bool onScroll(ScrollEvent& e) override {
        // Forward wheel events to the display widget when the cursor
        // is over it. Without this, the display panel never sees
        // wheel events at all — DeviceWidget's onScroll only forwards
        // to m_customPanel, not m_customBody, so a panel set via
        // setCustomBody (Multisampler, SplineEQ, ConvReverb) is
        // wheel-deaf. This unblocks list scrolling in
        // MultisamplerDisplayPanel and Q-on-hover-node in SplineEQ.
        if (m_display) {
            const auto& db = m_display->bounds();
            if (e.x >= db.x && e.x < db.x + db.w &&
                e.y >= db.y && e.y < db.y + db.h) {
                if (m_display->dispatchScroll(e)) return true;
            }
        }
        if (m_rightDisplay) {
            const auto& rb = m_rightDisplay->bounds();
            if (e.x >= rb.x && e.x < rb.x + rb.w &&
                e.y >= rb.y && e.y < rb.y + rb.h) {
                if (m_rightDisplay->dispatchScroll(e)) return true;
            }
        }
        return false;
    }

    bool onMouseDown(MouseEvent& e) override {
        // Forward clicks into the display slot first (e.g. DrumSlop pad
        // grid, DrumRack pad / page nav, InstrumentRack chain rows,
        // MultisamplerDisplayPanel toolbar buttons + zone-list rows).
        if (m_display) {
            const auto& db = m_display->bounds();
            if (e.x >= db.x && e.x < db.x + db.w &&
                e.y >= db.y && e.y < db.y + db.h) {
                MouseEvent ev = e;
                ev.lx = e.x - db.x;
                ev.ly = e.y - db.y;
                // Snapshot the global capture before dispatching so we
                // can detect whether a descendant auto-captured (knob,
                // number-input, button gesture SM). If one did, we MUST
                // NOT call captureMouse() ourselves — that would stomp
                // the descendant's capture per the framework gotcha
                // documented in Widget::captureMouse(), and mouseUp
                // would never reach the descendant (so e.g. Auto-Sample
                // button would visually press but never fire its
                // onClick callback).
                Widget* prevCap = Widget::capturedWidget();
                if (m_display->dispatchMouseDown(ev)) {
                    Widget* curCap = Widget::capturedWidget();
                    const bool descendantCaptured =
                        curCap != nullptr && curCap != prevCap && curCap != this;
                    if (!descendantCaptured) {
                        // Display consumed the click without spawning a
                        // descendant capture (DrumSlop pad sweep, etc.).
                        // We capture so subsequent moves keep streaming
                        // into the display — that's what enables drag-
                        // across-pads behaviour.
                        m_draggingDisplay = true;
                        captureMouse();
                    }
                    return true;
                }
            }
        }
        // Knob hit-test — each knob handles its own drag via gesture SM
        // and owns Widget::capturedWidget() directly (no ancestor stomp).
        for (auto& sec : m_sections) {
            for (auto& ke : sec.knobs) {
                const auto& kb = ke.knob->bounds();
                if (e.x < kb.x || e.x >= kb.x + kb.w) continue;
                if (e.y < kb.y || e.y >= kb.y + kb.h) continue;
                MouseEvent ev = e;
                ev.lx = e.x - kb.x;
                ev.ly = e.y - kb.y;
                return ke.knob->dispatchMouseDown(ev);
            }
        }
        if (m_rightDisplay) {
            const auto& rb = m_rightDisplay->bounds();
            if (e.x >= rb.x && e.x < rb.x + rb.w &&
                e.y >= rb.y && e.y < rb.y + rb.h) {
                MouseEvent ev = e;
                ev.lx = e.x - rb.x;
                ev.ly = e.y - rb.y;
                return m_rightDisplay->dispatchMouseDown(ev);
            }
        }
        return false;
    }

    bool onMouseMove(MouseMoveEvent& e) override {
        if (Widget* cap = Widget::capturedWidget(); cap && cap != this) {
            MouseMoveEvent ev = e;
            ev.lx = e.x - cap->bounds().x;
            ev.ly = e.y - cap->bounds().y;
            cap->dispatchMouseMove(ev);
            return true;
        }
        if (m_draggingDisplay && m_display) {
            MouseMoveEvent ev = e;
            ev.lx = e.x - m_display->bounds().x;
            ev.ly = e.y - m_display->bounds().y;
            m_display->dispatchMouseMove(ev);
            return true;
        }
        return false;
    }

    bool onMouseUp(MouseEvent& e) override {
        if (Widget* cap = Widget::capturedWidget(); cap && cap != this) {
            MouseEvent ev = e;
            ev.lx = e.x - cap->bounds().x;
            ev.ly = e.y - cap->bounds().y;
            cap->dispatchMouseUp(ev);
            return true;
        }
        if (m_draggingDisplay && m_display) {
            MouseEvent ev = e;
            ev.lx = e.x - m_display->bounds().x;
            ev.ly = e.y - m_display->bounds().y;
            m_display->dispatchMouseUp(ev);
            m_draggingDisplay = false;
            releaseMouse();
            return true;
        }
        return false;
    }

    // ─── Knob text-edit (forwarded from hosting panel) ──────────────

    FwKnob* editingKnob() const {
        for (auto& sec : m_sections)
            for (auto& ke : sec.knobs)
                if (ke.knob->isEditing()) return ke.knob.get();
        return nullptr;
    }

    bool hasEditingKnob() const override { return editingKnob() != nullptr; }

    bool forwardKeyDown(int key) override {
        auto* k = editingKnob();
        if (!k) return false;
        KeyEvent ke;
        switch (key) {
            case 27 /*SDLK_ESCAPE*/:    ke.key = Key::Escape;    break;
            case 13 /*SDLK_RETURN*/:    ke.key = Key::Enter;     break;
            case 8  /*SDLK_BACKSPACE*/: ke.key = Key::Backspace; break;
            default:                    return false;
        }
        return k->dispatchKeyDown(ke);
    }

    bool forwardTextInput(const char* text) override {
        auto* k = editingKnob();
        if (!k) return false;
        k->takeTextInput(text ? text : "");
        return true;
    }

    void cancelEditingKnobs() override {
        if (auto* k = editingKnob()) k->endEdit(/*commit*/false);
    }

private:
    // 80-px-tall cells leave the full disc after the label + value rows;
    // the extra width gives compact names ("Filter Env", "Vel XFd") room
    // without bleeding into the neighbouring column.
    static constexpr float kKnobW      = 70.0f;
    static constexpr float kKnobH      = 80.0f;
    static constexpr float kCellW      = 76.0f;
    static constexpr float kRowH       = 84.0f;
    static constexpr float kLabelRowH  = 20.0f;
    static constexpr float kSectionGap = 16.0f;
    static constexpr float kPadX       = 6.0f;
    static constexpr int   kMaxRows    = 2;

    struct KnobEntry { int paramIndex; std::unique_ptr<FwKnob> knob; };
    struct InternalSection {
        std::string label;
        std::vector<KnobEntry> knobs;
        float x = 0, w = 0;
    };

    std::unique_ptr<Widget>           m_display;
    float                             m_displayWidth = 0;
    std::unique_ptr<Widget>           m_rightDisplay;
    float                             m_rightDisplayWidth = 0;
    std::vector<InternalSection>      m_sections;

    bool                              m_draggingDisplay = false;
    std::function<void(int, float)>              m_onParamChange;
    std::function<void(int, float, bool)>        m_onParamTouch;

    static int sectionCols(const InternalSection& s) {
        const int n = static_cast<int>(s.knobs.size());
        return n <= kMaxRows ? 1 : (n + kMaxRows - 1) / kMaxRows;
    }
    static float sectionWidth(const InternalSection& s) {
        const float knobsW = static_cast<float>(sectionCols(s)) * kCellW;
        const float labelW = static_cast<float>(s.label.size()) * 8.0f + 4.0f;
        return std::max(knobsW, labelW);
    }
};

} // namespace fw2
} // namespace ui
} // namespace yawn
