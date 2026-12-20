#pragma once

// UI v2 — Runtime-swappable theme (palette + metrics).
//
// Replaces v1's `namespace Theme { inline constexpr Color ... }` with
// a data-driven, swappable Theme struct read via theme() / setTheme().
// Widgets consume tokens as theme().palette.X / theme().metrics.X.
//
// See docs/ui-v2-theme.md for the complete design.

#include "ui/Theme.h"   // reuse v1 Color

#include <array>
#include <string>
#include <vector>

namespace yawn {
namespace ui {
namespace fw2 {

// Reuse v1's Color — it's a pure POD rgba type, fine for v2.
using ::yawn::ui::Color;

// ───────────────────────────────────────────────────────────────────
// ThemePalette — every color token consumed by v2 widgets.
// Default values form the "Bokontep Slate" theme (deep blue-slate
// surfaces + warm brass/gold accents).
// ───────────────────────────────────────────────────────────────────
struct ThemePalette {
    // Backgrounds
    Color background{18, 20, 26};
    Color panelBg{26, 29, 38};
    Color surface{33, 37, 48};
    Color elevated{42, 47, 60};

    // Controls
    Color controlBg{22, 25, 33};
    Color controlHover{38, 43, 56};
    Color controlActive{50, 56, 72};
    Color border{52, 59, 78};
    Color borderSubtle{38, 43, 56};

    // Accent & state
    Color accent{232, 168, 76};       // Warm brass/gold
    Color accentHover{244, 186, 98};
    Color accentActive{130, 96, 48};  // Muted brass for active pills/tabs
    Color success{86, 204, 140};
    Color warn{242, 194, 78};
    Color error{224, 86, 94};
    Color playing{86, 204, 140};
    Color recording{224, 86, 94};
    Color queued{242, 194, 78};

    // Modulation overlays (LFO / automation / CC indicator on knobs/faders)
    Color modulation{96, 178, 244};
    Color modulationRange{96, 178, 244, 60};

    // Text
    Color textPrimary{238, 240, 246};
    Color textSecondary{148, 156, 176};
    Color textDim{92, 100, 120};
    Color textOnAccent{18, 20, 26};
    Color textOnError{255, 255, 255};

    // Overlays
    Color dropShadow{0, 0, 0, 150};
    Color scrim{8, 10, 14, 165};

    // Track colors (harmonious rotating palette)
    std::array<Color, 8> trackColors{{
        {232, 148,  74},  // warm amber
        { 88, 168, 236},  // cerulean
        { 88, 198, 138},  // sage emerald
        {176, 126, 232},  // soft violet
        {232, 200,  84},  // ochre gold
        { 68, 192, 198},  // teal cyan
        {228, 108, 136},  // coral rose
        {168, 184,  96},  // olive moss
    }};
};

// ───────────────────────────────────────────────────────────────────
// ThemeMetrics — every size/spacing token consumed by v2 widgets.
// All values in LOGICAL pixels (framework multiplies by dpiScale at
// paint time).
// ───────────────────────────────────────────────────────────────────
struct ThemeMetrics {
    // Spacing
    float baseUnit     = 4.0f;
    float cornerRadius = 6.0f;
    float borderWidth  = 1.0f;

    // Control dimensions
    float controlHeight      = 28.0f;
    float scrollbarThickness = 12.0f;
    float splitterThickness  = 6.0f;

    // Typography sizes bumped +2px from the original 13/11/16 after
    // user feedback that v2 widgets read as too small. Runtime scale
    // is driven by AppSettings::fontScale (applied via setTheme() on
    // startup + after the Preferences → Theme tab commits).
    float fontSize      = 15.0f;
    // 14 (was 13) — device/effect sub-labels were consistently the
    // hardest text to read at 1280/1080 and scaled-down HiDPI layouts.
    float fontSizeSmall = 14.0f;
    float fontSizeLarge = 18.0f;
    std::string fontPath;                     // empty = default bundled
    float lineHeightMultiplier = 1.2f;
};

// ───────────────────────────────────────────────────────────────────
// Theme — the value type held globally + swapped atomically.
// ───────────────────────────────────────────────────────────────────
struct Theme {
    std::string  name    = "Bokontep Slate";
    std::string  version = "1.0";
    ThemePalette palette;
    ThemeMetrics metrics;
};

// ───────────────────────────────────────────────────────────────────
// Built-in theme presets
// ───────────────────────────────────────────────────────────────────

// Ordered list of selectable built-in theme names (for Preferences UI).
std::vector<std::string> builtinThemeNames();

// Construct a built-in theme by name (unknown names fall back to
// "Bokontep Slate") with optional fontScale applied to metrics.
Theme makeBuiltinTheme(const std::string& name, float fontScale = 1.0f);

// ───────────────────────────────────────────────────────────────────
// Global access
// ───────────────────────────────────────────────────────────────────

// Returns a reference to the currently-active theme. Call from UI
// thread only. Cheap: ~one pointer indirection.
const Theme& theme();

// Swap the current theme. Bumps the UIContext epoch to invalidate
// measure caches (since metrics changes can affect sizes). UI-thread
// only.
void setTheme(Theme newTheme);

} // namespace fw2
} // namespace ui
} // namespace yawn
