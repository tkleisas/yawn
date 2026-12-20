#include "Theme.h"

#include "UIContext.h"

#include <algorithm>

namespace yawn {
namespace ui {
namespace fw2 {

namespace {
void syncLegacyTheme(const ThemePalette& p) {
    namespace Legacy = ::yawn::ui::Theme;
    Legacy::background      = p.background;
    Legacy::panelBg         = p.panelBg;
    Legacy::trackHeaderBg   = p.surface;
    Legacy::sceneLabelBg    = Color::lerp(p.background, p.panelBg, 0.7f);

    Legacy::clipSlotEmpty   = Color::lerp(p.background, p.panelBg, 0.55f);
    Legacy::clipSlotHover   = p.controlHover;
    Legacy::clipSlotBorder  = p.borderSubtle;

    Legacy::playing         = p.playing;
    Legacy::queued          = p.queued;
    Legacy::stopped         = p.textSecondary;
    Legacy::recording       = p.recording;

    Legacy::transportBg     = Color::lerp(p.background, p.panelBg, 0.5f);
    Legacy::transportText   = p.textPrimary;
    Legacy::transportAccent = p.accent;

    Legacy::controlBg       = p.controlBg;
    Legacy::controlHover    = p.controlHover;
    Legacy::controlActive   = p.controlActive;
    Legacy::controlBorder   = p.border;
    Legacy::toggleOffBg     = p.surface;
    Legacy::toggleOffHover  = p.elevated;

    Legacy::textPrimary     = p.textPrimary;
    Legacy::textSecondary   = p.textSecondary;
    Legacy::textDim         = p.textDim;

    for (int i = 0; i < Legacy::kNumTrackColors && i < static_cast<int>(p.trackColors.size()); ++i) {
        Legacy::trackColors[i] = p.trackColors[i];
    }
}

Theme& mutableCurrentTheme() {
    static Theme g_theme = [] {
        Theme t{};
        syncLegacyTheme(t.palette);
        return t;
    }();
    return g_theme;
}
} // anon

std::vector<std::string> builtinThemeNames() {
    return {
        "Bokontep Slate",
        "Midnight Cyan",
        "High Contrast",
        "Classic Dark",
    };
}

Theme makeBuiltinTheme(const std::string& name, float fontScale) {
    Theme t{};
    if (name == "Midnight Cyan") {
        t.name = "Midnight Cyan";
        auto& p = t.palette;
        p.background      = {14, 18, 23};
        p.panelBg         = {22, 28, 36};
        p.surface         = {29, 37, 48};
        p.elevated        = {38, 48, 62};
        p.controlBg       = {18, 23, 30};
        p.controlHover    = {34, 44, 58};
        p.controlActive   = {44, 58, 76};
        p.border          = {48, 62, 82};
        p.borderSubtle    = {33, 43, 56};
        p.accent          = {56, 189, 248};
        p.accentHover     = {96, 208, 255};
        p.accentActive    = {31, 88, 115};
        p.success         = {64, 212, 160};
        p.warn            = {245, 196, 81};
        p.error           = {236, 92, 108};
        p.playing         = {64, 212, 160};
        p.recording       = {236, 92, 108};
        p.queued          = {245, 196, 81};
        p.modulation      = {168, 132, 250};
        p.modulationRange = {168, 132, 250, 60};
        p.textPrimary     = {236, 242, 248};
        p.textSecondary   = {142, 158, 178};
        p.textDim         = {88, 102, 120};
        p.textOnAccent    = {12, 18, 24};
    } else if (name == "High Contrast") {
        t.name = "High Contrast";
        auto& p = t.palette;
        p.background      = {8, 9, 12};
        p.panelBg         = {16, 18, 24};
        p.surface         = {24, 28, 36};
        p.elevated        = {34, 39, 50};
        p.controlBg       = {12, 14, 19};
        p.controlHover    = {40, 46, 60};
        p.controlActive   = {56, 64, 82};
        p.border          = {138, 148, 170};
        p.borderSubtle    = {84, 92, 112};
        p.accent          = {255, 196, 54};
        p.accentHover     = {255, 218, 108};
        p.accentActive    = {172, 124, 34};
        p.success         = {50, 232, 160};
        p.warn            = {255, 214, 64};
        p.error           = {255, 78, 78};
        p.playing         = {50, 232, 160};
        p.recording       = {255, 78, 78};
        p.queued          = {255, 214, 64};
        p.modulation      = {96, 200, 255};
        p.modulationRange = {96, 200, 255, 75};
        p.textPrimary     = {255, 255, 255};
        p.textSecondary   = {206, 214, 230};
        p.textDim         = {144, 154, 174};
        p.textOnAccent    = {8, 9, 12};
        t.metrics.borderWidth = 1.5f;
    } else if (name == "Classic Dark") {
        t.name = "Classic Dark";
        auto& p = t.palette;
        p.background      = {30, 30, 33};
        p.panelBg         = {40, 40, 43};
        p.surface         = {50, 50, 55};
        p.elevated        = {58, 58, 62};
        p.controlBg       = {40, 40, 43};
        p.controlHover    = {65, 65, 75};
        p.controlActive   = {80, 80, 85};
        p.border          = {70, 70, 75};
        p.borderSubtle    = {55, 55, 58};
        p.accent          = {255, 165, 0};
        p.accentHover     = {255, 180, 50};
        p.accentActive    = {220, 140, 0};
        p.success         = {80, 230, 80};
        p.warn            = {255, 200, 50};
        p.error           = {220, 70, 70};
        p.playing         = {80, 230, 80};
        p.recording       = {255, 60, 60};
        p.queued          = {255, 200, 50};
        p.modulation      = {100, 150, 255};
        p.modulationRange = {100, 150, 255, 60};
        p.textPrimary     = {220, 220, 220};
        p.textSecondary   = {140, 140, 145};
        p.textDim         = {90, 90, 95};
        p.textOnAccent    = {20, 20, 22};
        p.trackColors = {{
            {255, 120,  50}, {100, 180, 255}, {120, 220, 100}, {220, 100, 220},
            {255, 220,  60}, {100, 220, 220}, {255, 100, 130}, {180, 180, 100},
        }};
        t.metrics.cornerRadius = 3.0f;
    } else {
        t.name = "Bokontep Slate";
    }

    const float sc = std::clamp(fontScale, 0.5f, 3.0f);
    t.metrics.fontSize      *= sc;
    t.metrics.fontSizeSmall *= sc;
    t.metrics.fontSizeLarge *= sc;
    return t;
}

const Theme& theme() {
    return mutableCurrentTheme();
}

void setTheme(Theme newTheme) {
    mutableCurrentTheme() = std::move(newTheme);
    syncLegacyTheme(mutableCurrentTheme().palette);
    UIContext::global().bumpEpoch();
}

} // namespace fw2
} // namespace ui
} // namespace yawn
