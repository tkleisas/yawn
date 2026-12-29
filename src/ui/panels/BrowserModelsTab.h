#pragma once
// BrowserModelsTab — 3D Models tab for the BrowserPanel (fw2::Widget).
// A scrollable list of .glb/.gltf models found across the bundled
// examples folder and a user library folder (scanned by ModelLibrary),
// paired with a live interactive 3D turntable preview pane at the bottom:
//   - Single-click selects a model and loads it into the 3D preview.
//   - Drag inside the 3D preview to orbit (yaw/pitch); scroll to zoom;
//     double-click inside the preview to reset the camera pose.
//   - Double-click a row (or click the "Assign" pill) to assign the model
//     to the selected visual clip.

#include "ui/framework/v2/Widget.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/framework/v2/Theme.h"
#include "ui/Renderer.h"
#include "ui/Theme.h"
#include "visual/ModelLibrary.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

namespace yawn {
namespace ui {
namespace fw2 {

class BrowserModelsTab : public Widget {
public:
    BrowserModelsTab() {
        setName("BrowserModelsTab");
        setFocusable(false);
        setAutoCaptureOnUnhandledPress(false);
        m_lastFrameTime = std::chrono::steady_clock::now();
    }

    // Directories to scan; `bundledCount` of them are flagged bundled.
    void setLibraryDirs(std::vector<std::string> dirs, int bundledCount) {
        m_library.setDirectories(std::move(dirs), bundledCount);
        refresh();
    }
    void refresh() {
        m_library.refresh();
        const auto& list = m_library.entries();
        if (list.empty()) {
            m_selectedIndex = -1;
        } else if (m_selectedIndex < 0 || m_selectedIndex >= static_cast<int>(list.size())) {
            m_selectedIndex = 0;
        }
    }

    // Called when the user double-clicks a model or clicks "Assign" (absolute path).
    void setOnAssign(std::function<void(const std::string&)> cb) {
        m_onAssign = std::move(cb);
    }

    // Render-time lookup: path → cached thumbnail GL texture (0 if none yet).
    void setThumbnailLookup(std::function<unsigned(const std::string&)> cb) {
        m_thumbLookup = std::move(cb);
    }

    // Render-time lookup: path → live 3D preview GL texture (0 if still loading
    // or if the cached preview belongs to a different model).
    void setPreviewTextureLookup(std::function<unsigned(const std::string&)> cb) {
        m_previewTexLookup = std::move(cb);
    }

    // Library entries (for the App's frame-start thumbnail-generation pass).
    const std::vector<visual::ModelLibraryEntry>& entries() const {
        return m_library.entries();
    }

    // Visible row range [firstIdx, lastIdx) plus a small lookahead buffer, so
    // thumbnail generation prioritizes on-screen models even with 1,000+ files.
    void visibleEntryRange(int& firstIdx, int& lastIdx) const {
        const int total = static_cast<int>(m_library.entries().size());
        if (total <= 0) { firstIdx = lastIdx = 0; return; }
        const float listH = m_listRect.h > 0.0f ? m_listRect.h : 240.0f;
        const int visible = std::max(1, static_cast<int>(std::ceil(listH / kRowHeight)));
        firstIdx = std::clamp(m_scrollOffset, 0, total);
        lastIdx  = std::clamp(m_scrollOffset + visible + 2, firstIdx, total);
    }

    int selectedIndex() const { return m_selectedIndex; }
    int scrollOffset() const  { return m_scrollOffset; }
    Rect scrollTrackRect() const { return m_scrollTrackRect; }
    Rect scrollThumbRect() const { return m_scrollThumbRect; }

    std::string selectedModelPath() const {
        const auto& list = m_library.entries();
        if (m_selectedIndex < 0 || m_selectedIndex >= static_cast<int>(list.size()))
            return {};
        return list[static_cast<size_t>(m_selectedIndex)].path;
    }

    // Advance turntable & animation clock once per frame (called from App_Frame
    // when the Models tab is active) and output the current preview pose.
    struct PreviewPose {
        float yawDeg   = 0.0f;
        float pitchDeg = 12.0f;
        float zoom     = 1.0f;
        float animTime = 0.0f;
    };

    PreviewPose advancePreview() {
        const auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - m_lastFrameTime).count();
        m_lastFrameTime = now;
        dt = std::clamp(dt, 0.0f, 0.1f);

        m_animTime += dt;
        if (!m_orbiting) {
            m_yawDeg = std::fmod(m_yawDeg + dt * 24.0f, 360.0f);
        }
        return {m_yawDeg, m_pitchDeg, m_zoom, m_animTime};
    }

protected:
    Size onMeasure(Constraints c, UIContext&) override {
        return c.constrain({c.maxW, c.maxH});
    }
    void onLayout(Rect bounds, UIContext&) override {
        m_bounds = bounds;
        computeSubRects();
    }

    bool onMouseDown(MouseEvent& e) override {
        computeSubRects();
        const auto& entries = m_library.entries();
        const int total = static_cast<int>(entries.size());

        // 1. Click inside the 3D Preview pane
        if (m_hasPreviewPane && m_previewRect.contains(e.x, e.y)) {
            if (m_assignBtnRect.contains(e.x, e.y)) {
                const std::string path = selectedModelPath();
                if (!path.empty() && m_onAssign) m_onAssign(path);
                return true;
            }
            if (e.clickCount >= 2) {
                m_yawDeg   = 0.0f;
                m_pitchDeg = 12.0f;
                m_zoom     = 1.0f;
                return true;
            }
            m_orbiting       = true;
            m_orbitStartX    = e.x;
            m_orbitStartY    = e.y;
            m_orbitStartYaw  = m_yawDeg;
            m_orbitStartPitch = m_pitchDeg;
            captureMouse();
            return true;
        }

        // 2. Click on the list scrollbar (thumb drag or track jump)
        int visible = 1, maxScroll = 0;
        computeScrollbarRects(visible, maxScroll);
        if (maxScroll > 0 && m_scrollTrackRect.contains(e.x, e.y)) {
            m_scrollDragging = true;
            if (m_scrollThumbRect.contains(e.x, e.y)) {
                m_scrollDragGrabY = e.y - m_scrollThumbRect.y;
            } else {
                // Jump thumb center to click position and start dragging
                m_scrollDragGrabY = m_scrollThumbRect.h * 0.5f;
                applyScrollbarDragY(e.y, maxScroll);
            }
            captureMouse();
            return true;
        }

        // 3. Click inside the model list
        if (e.y < m_listRect.y || e.y >= m_listRect.y + m_listRect.h) return false;
        int row = static_cast<int>((e.y - m_listRect.y) / kRowHeight) + m_scrollOffset;
        if (row < 0 || row >= total) return false;

        auto now = std::chrono::steady_clock::now();
        bool dbl = (row == m_lastClickRow &&
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now - m_lastClickTime).count() < 400);
        m_lastClickRow = row;
        m_lastClickTime = now;
        selectRow(row);
        if (dbl && m_onAssign) m_onAssign(entries[static_cast<size_t>(row)].path);
        return true;
    }

    bool onMouseMove(MouseMoveEvent& e) override {
        if (m_scrollDragging) {
            if (!hasMouseCapture()) {
                m_scrollDragging = false;
                return false;
            }
            int visible = 1, maxScroll = 0;
            computeScrollbarRects(visible, maxScroll);
            applyScrollbarDragY(e.y, maxScroll);
            return true;
        }
        if (m_orbiting) {
            if (!hasMouseCapture()) {
                m_orbiting = false;
                return false;
            }
            const float dx = e.x - m_orbitStartX;
            const float dy = e.y - m_orbitStartY;
            m_yawDeg   = m_orbitStartYaw + dx * 0.65f;
            m_pitchDeg = std::clamp(m_orbitStartPitch + dy * 0.45f, -75.0f, 75.0f);
            return true;
        }
        int visible = 1, maxScroll = 0;
        computeScrollbarRects(visible, maxScroll);
        m_scrollHovered = (maxScroll > 0 && m_scrollTrackRect.contains(e.x, e.y));
        return false;
    }

    bool onMouseUp(MouseEvent&) override {
        if (m_scrollDragging) {
            m_scrollDragging = false;
            releaseMouse();
            return true;
        }
        if (m_orbiting) {
            m_orbiting = false;
            releaseMouse();
            return true;
        }
        return false;
    }

    bool onKeyDown(KeyEvent& e) override {
        computeSubRects();
        const int total = static_cast<int>(m_library.entries().size());
        if (total <= 0) return false;

        const int visible = std::max(1, static_cast<int>(m_listRect.h / kRowHeight));
        const int cur = (m_selectedIndex >= 0 && m_selectedIndex < total) ? m_selectedIndex : 0;

        switch (e.key) {
            case Key::Up:
                selectRow(m_selectedIndex < 0 ? 0 : cur - 1);
                return true;
            case Key::Down:
                selectRow(m_selectedIndex < 0 ? 0 : cur + 1);
                return true;
            case Key::PageUp:
                selectRow(cur - visible);
                return true;
            case Key::PageDown:
                selectRow(cur + visible);
                return true;
            case Key::Home:
                selectRow(0);
                return true;
            case Key::End:
                selectRow(total - 1);
                return true;
            case Key::Enter: {
                const std::string path = selectedModelPath();
                if (!path.empty() && m_onAssign) m_onAssign(path);
                return true;
            }
            default:
                return false;
        }
    }

    bool onScroll(ScrollEvent& e) override {
        computeSubRects();
        if (m_hasPreviewPane && m_previewRect.contains(e.x, e.y)) {
            m_zoom = std::clamp(m_zoom * (e.dy > 0.0f ? 1.12f : 0.89f), 0.35f, 2.5f);
            return true;
        }
        const int total = static_cast<int>(m_library.entries().size());
        const int visible = std::max(1, static_cast<int>(m_listRect.h / kRowHeight));
        const int maxScroll = std::max(0, total - visible);
        m_scrollOffset = std::clamp(m_scrollOffset - static_cast<int>(e.dy * 3), 0, maxScroll);
        return true;
    }

public:
    void render(UIContext& ctx) override {
        if (!isVisible() || !ctx.renderer || !ctx.textMetrics) return;
        computeSubRects();

        auto& r = *ctx.renderer;
        auto& tm = *ctx.textMetrics;
        const auto& pal = theme().palette;
        const auto& entries = m_library.entries();
        const float x = m_bounds.x, y = m_bounds.y, w = m_bounds.w;
        const float fs = theme().metrics.fontSizeSmall;
        const float lh = tm.lineHeight(fs);

        // Header hint
        tm.drawText(r, "Click to preview • Double-click to assign",
                    x + 6.0f, y + 4.0f, fs * 0.86f, pal.textSecondary);

        const float listY = m_listRect.y, listH = m_listRect.h;
        const int total = static_cast<int>(entries.size());

        if (listH > 0.0f) {
            if (total == 0) {
                const char* msg = "No models. Drop .glb files in ~/.yawn/models3d";
                float tw = tm.textWidth(msg, fs);
                tm.drawText(r, msg, x + std::max(4.0f, (w - tw) * 0.5f),
                            listY + listH * 0.4f, fs, pal.textDim);
            } else {
                int visible = std::max(1, static_cast<int>(listH / kRowHeight));
                int maxScroll = std::max(0, total - visible);
                if (m_scrollOffset > maxScroll) m_scrollOffset = maxScroll;

                r.pushClip(x, listY, w, listH);
                for (int i = 0; i < visible + 1 && (i + m_scrollOffset) < total; ++i) {
                    int idx = i + m_scrollOffset;
                    const auto& m = entries[static_cast<size_t>(idx)];
                    float ry = listY + i * kRowHeight;
                    if (idx == m_selectedIndex) {
                        r.drawRect(x, ry, w, kRowHeight,
                                   Color(pal.accent.r, pal.accent.g, pal.accent.b, 36));
                        r.drawRect(x, ry, 2.5f, kRowHeight, pal.accent);
                    } else if (i % 2 == 1) {
                        r.drawRect(x, ry, w, kRowHeight, pal.controlBg);
                    }

                    // Row thumbnail (rendered) if available, else a clean placeholder
                    const float ih = kRowHeight - 6.0f;
                    const float iw = ih * 4.0f / 3.0f;
                    const float ix = x + 6.0f, iy = ry + 3.0f;
                    unsigned tex = m_thumbLookup ? m_thumbLookup(m.path) : 0;
                    if (tex) {
                        r.drawTexturedQuad(ix, iy, iw, ih, 0.0f, 0.0f, 1.0f, 1.0f,
                                           Color{255, 255, 255, 255}, tex);
                        r.drawRectOutline(ix, iy, iw, ih, pal.borderSubtle, 1.0f);
                    } else {
                        r.drawRoundedRectWithBorder(ix, iy, iw, ih, 3.0f,
                                                    pal.panelBg, pal.borderSubtle, 1.0f);
                        r.drawRoundedRectAA(ix + iw * 0.28f, iy + ih * 0.24f,
                                            iw * 0.44f, ih * 0.52f, 2.0f,
                                            Color(pal.accent.r, pal.accent.g, pal.accent.b, 90));
                    }

                    const float textY = ry + (kRowHeight - lh) * 0.5f - lh * 0.14f;
                    tm.drawText(r, m.name, ix + iw + 8.0f, textY, fs,
                                idx == m_selectedIndex ? pal.textPrimary : pal.textSecondary);
                    if (m.bundled) {
                        const char* tag = "bundled";
                        float tw = tm.textWidth(tag, fs * 0.82f);
                        tm.drawText(r, tag, x + w - tw - 16.0f, textY, fs * 0.82f, pal.textDim);
                    }
                }
                {
                    int sbVisible = 1, sbMaxScroll = 0;
                    computeScrollbarRects(sbVisible, sbMaxScroll);
                    if (sbMaxScroll > 0) {
                        const float barW = 6.0f;
                        const float barX = x + w - barW - 2.0f;
                        r.drawRoundedRectAA(barX, listY + 1.0f, barW, std::max(0.0f, listH - 2.0f),
                                            3.0f, Color(pal.borderSubtle.r, pal.borderSubtle.g,
                                                        pal.borderSubtle.b, 55));
                        Color thumbCol = m_scrollDragging
                            ? pal.accent
                            : (m_scrollHovered ? pal.textPrimary : pal.textSecondary);
                        r.drawRoundedRectAA(barX, m_scrollThumbRect.y,
                                            barW, m_scrollThumbRect.h, 3.0f, thumbCol);
                    }
                }
                r.popClip();
            }
        }

        // ── Interactive 3D Preview Card ──────────────────────────────
        if (m_hasPreviewPane) {
            const Rect& pr = m_previewRect;
            r.drawRoundedRectWithBorder(pr.x, pr.y, pr.w, pr.h, 6.0f,
                                        pal.controlBg, pal.borderSubtle, 1.0f);

            const bool hasSelection = (m_selectedIndex >= 0 && m_selectedIndex < total);
            const unsigned prevTex = (hasSelection && m_previewTexLookup)
                ? m_previewTexLookup(entries[static_cast<size_t>(m_selectedIndex)].path)
                : 0;

            if (prevTex) {
                // Fit 16:9 (640×360) render inside the preview card while preserving aspect ratio.
                const float pad = 2.0f;
                const float availW = std::max(1.0f, pr.w - pad * 2.0f);
                const float availH = std::max(1.0f, pr.h - pad * 2.0f);
                constexpr float kAspect = 16.0f / 9.0f;
                float drawW = availW;
                float drawH = drawW / kAspect;
                if (drawH > availH) {
                    drawH = availH;
                    drawW = drawH * kAspect;
                }
                const float dx = pr.x + (pr.w - drawW) * 0.5f;
                const float dy = pr.y + (pr.h - drawH) * 0.5f;
                // Flip V (1 -> 0) because M3DRenderer's FBO color attachment is bottom-up.
                r.pushClip(pr.x + 1.0f, pr.y + 1.0f, pr.w - 2.0f, pr.h - 2.0f);
                r.drawTexturedQuad(dx, dy, drawW, drawH, 0.0f, 1.0f, 1.0f, 0.0f,
                                   Color{255, 255, 255, 255}, prevTex);
                r.popClip();
            } else {
                const char* msg = hasSelection ? "Loading 3D preview..." : "Select a 3D model";
                const float tw = tm.textWidth(msg, fs * 0.9f);
                tm.drawText(r, msg, pr.x + (pr.w - tw) * 0.5f,
                            pr.y + (pr.h - lh) * 0.5f - lh * 0.14f,
                            fs * 0.9f, pal.textDim);
            }

            if (hasSelection) {
                const auto& sel = entries[static_cast<size_t>(m_selectedIndex)];
                // Subtle top-left name badge
                const float nameFs = fs * 0.9f;
                const float nameW = tm.textWidth(sel.name, nameFs);
                const float nameH = tm.lineHeight(nameFs);
                r.drawRoundedRectAA(pr.x + 6.0f, pr.y + 5.0f,
                                    std::min(pr.w - 12.0f, nameW + 12.0f), nameH + 4.0f,
                                    3.0f, Color(14, 16, 22, 180));
                tm.drawText(r, sel.name, pr.x + 12.0f, pr.y + 7.0f - nameH * 0.14f,
                            nameFs, pal.textPrimary);

                // Subtle bottom-left interaction hint
                const float hintFs = fs * 0.78f;
                const float hintH = tm.lineHeight(hintFs);
                tm.drawText(r, "Drag: orbit  Scroll: zoom",
                            pr.x + 8.0f, pr.y + pr.h - hintH - 5.0f,
                            hintFs, pal.textDim);

                // Bottom-right "Assign" pill button
                const Rect& ab = m_assignBtnRect;
                r.drawRoundedRectWithBorder(ab.x, ab.y, ab.w, ab.h, 4.0f,
                                            Color(pal.accent.r, pal.accent.g, pal.accent.b, 48),
                                            pal.accent, 1.0f);
                const float atw = tm.textWidth("Assign", fs * 0.88f);
                const float alh = tm.lineHeight(fs * 0.88f);
                tm.drawText(r, "Assign",
                            ab.x + (ab.w - atw) * 0.5f,
                            ab.y + (ab.h - alh) * 0.5f - alh * 0.14f,
                            fs * 0.88f, pal.accent);
            }
        }
    }

private:
    static constexpr float kRowHeight  = 40.0f;
    static constexpr float kHeaderH    = 22.0f;
    static constexpr float kScrollHitW = 12.0f;

    void selectRow(int row) {
        const int total = static_cast<int>(m_library.entries().size());
        if (total <= 0) {
            m_selectedIndex = -1;
            m_scrollOffset  = 0;
            return;
        }
        row = std::clamp(row, 0, total - 1);
        if (m_selectedIndex != row) {
            m_selectedIndex = row;
            m_animTime = 0.0f;
        }
        ensureSelectedVisible();
    }

    void ensureSelectedVisible() {
        const int total = static_cast<int>(m_library.entries().size());
        if (total <= 0 || m_selectedIndex < 0) return;
        const int visible = std::max(1, static_cast<int>(m_listRect.h / kRowHeight));
        const int maxScroll = std::max(0, total - visible);
        if (m_selectedIndex < m_scrollOffset) {
            m_scrollOffset = m_selectedIndex;
        } else if (m_selectedIndex >= m_scrollOffset + visible) {
            m_scrollOffset = m_selectedIndex - visible + 1;
        }
        m_scrollOffset = std::clamp(m_scrollOffset, 0, maxScroll);
    }

    void computeScrollbarRects(int& outVisible, int& outMaxScroll) {
        const int total = static_cast<int>(m_library.entries().size());
        outVisible = std::max(1, static_cast<int>(m_listRect.h / kRowHeight));
        outMaxScroll = std::max(0, total - outVisible);
        m_scrollOffset = std::clamp(m_scrollOffset, 0, outMaxScroll);

        if (outMaxScroll <= 0 || m_listRect.h <= 0.0f || m_listRect.w <= 0.0f) {
            m_scrollTrackRect = {};
            m_scrollThumbRect = {};
            return;
        }
        const float trackX = m_listRect.x + m_listRect.w - kScrollHitW;
        m_scrollTrackRect = {trackX, m_listRect.y, kScrollHitW, m_listRect.h};

        const float frac = static_cast<float>(outVisible) / static_cast<float>(total);
        const float thumbH = std::clamp(m_listRect.h * frac, 24.0f, m_listRect.h);
        const float travel = std::max(0.0f, m_listRect.h - thumbH);
        const float sf = static_cast<float>(m_scrollOffset) / static_cast<float>(outMaxScroll);
        m_scrollThumbRect = {trackX, m_listRect.y + sf * travel, kScrollHitW, thumbH};
    }

    void applyScrollbarDragY(float mouseY, int maxScroll) {
        if (maxScroll <= 0) {
            m_scrollOffset = 0;
            return;
        }
        const float travel = std::max(1.0f, m_listRect.h - m_scrollThumbRect.h);
        const float thumbTop = std::clamp(mouseY - m_scrollDragGrabY - m_listRect.y, 0.0f, travel);
        const float frac = thumbTop / travel;
        m_scrollOffset = std::clamp(static_cast<int>(std::lround(frac * maxScroll)), 0, maxScroll);
    }

    void computeSubRects() {
        const float x = m_bounds.x, y = m_bounds.y;
        const float w = m_bounds.w, h = m_bounds.h;
        const float bodyY = y + kHeaderH;
        const float bodyH = std::max(0.0f, h - kHeaderH);

        if (bodyH >= 170.0f && w >= 120.0f) {
            m_hasPreviewPane = true;
            const float prevH = std::clamp(bodyH * 0.44f, 115.0f, 210.0f);
            const float pad = 5.0f;
            m_listRect    = {x, bodyY, w, std::max(0.0f, bodyH - prevH - pad)};
            m_previewRect = {x + pad, y + h - prevH, std::max(0.0f, w - pad * 2.0f), prevH - pad};
            const float btnW = 54.0f, btnH = 20.0f;
            m_assignBtnRect = {
                m_previewRect.x + m_previewRect.w - btnW - 6.0f,
                m_previewRect.y + m_previewRect.h - btnH - 5.0f,
                btnW, btnH
            };
        } else {
            m_hasPreviewPane = false;
            m_listRect       = {x, bodyY, w, bodyH};
            m_previewRect    = {};
            m_assignBtnRect  = {};
        }
        int visible = 1, maxScroll = 0;
        computeScrollbarRects(visible, maxScroll);
    }

    visual::ModelLibrary m_library;
    int m_scrollOffset  = 0;
    int m_selectedIndex = -1;
    int m_lastClickRow  = -1;
    std::chrono::steady_clock::time_point m_lastClickTime{};
    std::chrono::steady_clock::time_point m_lastFrameTime{};

    bool  m_hasPreviewPane = false;
    Rect  m_listRect{};
    Rect  m_previewRect{};
    Rect  m_assignBtnRect{};
    Rect  m_scrollTrackRect{};
    Rect  m_scrollThumbRect{};

    bool  m_scrollDragging  = false;
    bool  m_scrollHovered   = false;
    float m_scrollDragGrabY = 0.0f;

    float m_yawDeg   = 0.0f;
    float m_pitchDeg = 12.0f;
    float m_zoom     = 1.0f;
    float m_animTime = 0.0f;

    bool  m_orbiting        = false;
    float m_orbitStartX     = 0.0f;
    float m_orbitStartY     = 0.0f;
    float m_orbitStartYaw   = 0.0f;
    float m_orbitStartPitch = 12.0f;

    std::function<void(const std::string&)>     m_onAssign;
    std::function<unsigned(const std::string&)> m_thumbLookup;
    std::function<unsigned(const std::string&)> m_previewTexLookup;
};

} // namespace fw2
} // namespace ui
} // namespace yawn
