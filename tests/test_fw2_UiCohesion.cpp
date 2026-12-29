// UI v2 — Cohesive UI behavior & capture lifecycle regression tests.
//
// Enforces the foundational invariants for widget interaction and theming:
//   1. Dragging a DeviceWidget knob upward into the device header and releasing
//      cleanly ends the drag (never leaves the knob stuck turning).
//   2. Dragging a knob outside widget bounds and releasing cleanly ends drag.
//   3. GroupedKnobBody lets child knobs own capture directly (no ancestor stomp).
//   4. Holding Shift mid-drag engages fine adjustment live (not frozen to pressMods).
//   5. Hiding/disabling a widget mid-drag or calling releaseCapturedWidget()
//      (e.g. on window focus loss) cleanly ends the gesture and releases capture.
//   6. fw2::setTheme() keeps legacy ui::Theme::* colors in lockstep with
//      fw2::theme().palette.

#include <gtest/gtest.h>

#include "audio/MidiClipEngine.h"
#include "audio/Transport.h"
#include "instruments/BokontepPiano.h"
#include "instruments/DrumRack.h"
#include "instruments/FMSynth.h"
#include "instruments/GranularSynth.h"
#include "instruments/KarplusStrong.h"
#include "instruments/ModMatrix.h"
#include "instruments/Multisampler.h"
#include "instruments/Sampler.h"
#include "instruments/SubtractiveSynth.h"
#include "instruments/WavetableSynth.h"
#include "midi/MidiClip.h"
#include "midi/MidiMonitorBuffer.h"
#include "midi/MidiTypes.h"
#include "ui/framework/v2/ContentGrid.h"
#include "ui/framework/v2/ContextMenu.h"
#include "ui/panels/MidiMonitorLayout.h"
#include "ui/panels/PianoRollPanel.h"
#include "ui/framework/v2/DeviceWidget.h"
#include "ui/framework/v2/GroupedKnobBody.h"
#include "ui/framework/v2/Knob.h"
#include "ui/framework/v2/LayerStack.h"
#include "ui/framework/v2/MenuBar.h"
#include "ui/framework/v2/ModMatrixWidget.h"
#include "ui/framework/v2/Theme.h"
#include "ui/framework/v2/UIContext.h"
#include "ui/Theme.h"

#include <cmath>

using namespace yawn::ui::fw2;

class UiCohesionHarness : public ::testing::Test {
protected:
    void SetUp() override {
        UIContext::setGlobal(&ctx);
        Widget::releaseCapturedWidget();
        savedTheme = theme();
    }
    void TearDown() override {
        Widget::releaseCapturedWidget();
        setTheme(savedTheme);
        UIContext::setGlobal(nullptr);
    }
    UIContext ctx;
    Theme savedTheme;
};

// ─── 1. DeviceWidget: dragging a knob upward into the header ────────

TEST_F(UiCohesionHarness, DeviceWidget_DragKnobUpIntoHeaderReleasesCleanly) {
    DeviceWidget dev;
    dev.setDeviceName("TestFX");
    float lastParamVal = 0.5f;
    dev.setOnParamChange([&](int /*idx*/, float v) { lastParamVal = v; });

    DeviceWidget::ParamInfo p{};
    p.index = 0;
    p.name = "Drive";
    p.unit = "";
    p.minVal = 0.0f;
    p.maxVal = 1.0f;
    p.defaultVal = 0.5f;
    p.isBoolean = false;
    dev.setParameters({p});

    const Size sz = dev.measure(Constraints::unbounded(), ctx);
    dev.layout({0.0f, 0.0f, sz.w, sz.h}, ctx);

    // Knob 0 sits directly below the 26px header + 8px grid padding.
    const float kx = 32.0f;
    const float ky = 26.0f + 32.0f;

    // Mouse down on knob.
    MouseEvent down{};
    down.x = kx; down.y = ky;
    down.lx = kx; down.ly = ky;
    down.button = MouseButton::Left;
    down.timestampMs = 100;
    ASSERT_TRUE(dev.dispatchMouseDown(down));
    ASSERT_NE(Widget::capturedWidget(), nullptr);

    // Drag UP into the device header (y = 8 is inside the 26px header).
    MouseMoveEvent moveUp{};
    moveUp.x = kx; moveUp.y = 8.0f;
    moveUp.lx = kx; moveUp.ly = 8.0f;
    moveUp.dy = 8.0f - ky;
    moveUp.timestampMs = 110;
    ASSERT_TRUE(dev.dispatchMouseMove(moveUp));
    EXPECT_GT(lastParamVal, 0.5f);
    const float valueAtRelease = lastParamVal;

    // Release mouse INSIDE the header rect — previously returned early on
    // m_header.bounds() and left the knob permanently stuck in drag mode.
    MouseEvent upInHeader{};
    upInHeader.x = kx; upInHeader.y = 8.0f;
    upInHeader.lx = kx; upInHeader.ly = 8.0f;
    upInHeader.button = MouseButton::Left;
    upInHeader.timestampMs = 120;
    dev.dispatchMouseUp(upInHeader);

    EXPECT_EQ(Widget::capturedWidget(), nullptr);

    // Subsequent mouse motion far away MUST NOT keep turning the knob.
    MouseMoveEvent strayMove{};
    strayMove.x = kx + 100.0f; strayMove.y = ky + 120.0f;
    strayMove.lx = strayMove.x; strayMove.ly = strayMove.y;
    strayMove.dy = 120.0f;
    strayMove.timestampMs = 130;
    dev.dispatchMouseMove(strayMove);
    EXPECT_FLOAT_EQ(lastParamVal, valueAtRelease);
}

// ─── 2. DeviceWidget: dragging a knob outside widget bounds ─────────

TEST_F(UiCohesionHarness, DeviceWidget_DragKnobOutsideBoundsAndRelease) {
    DeviceWidget dev;
    dev.setDeviceName("TestFX");
    float lastParamVal = 0.5f;
    dev.setOnParamChange([&](int /*idx*/, float v) { lastParamVal = v; });

    DeviceWidget::ParamInfo p{};
    p.index = 0; p.name = "Mix"; p.minVal = 0.0f; p.maxVal = 1.0f;
    p.defaultVal = 0.5f; p.isBoolean = false;
    dev.setParameters({p});

    const Size sz = dev.measure(Constraints::unbounded(), ctx);
    dev.layout({100.0f, 100.0f, sz.w, sz.h}, ctx);

    const float kx = 100.0f + 32.0f;
    const float ky = 100.0f + 26.0f + 32.0f;

    MouseEvent down{};
    down.x = kx; down.y = ky;
    down.lx = kx - 100.0f; down.ly = ky - 100.0f;
    down.button = MouseButton::Left;
    down.timestampMs = 200;
    ASSERT_TRUE(dev.dispatchMouseDown(down));

    // Drag down outside the device widget.
    MouseMoveEvent moveOut{};
    moveOut.x = kx; moveOut.y = ky + 60.0f;
    moveOut.lx = moveOut.x - 100.0f; moveOut.ly = moveOut.y - 100.0f;
    moveOut.dy = 60.0f;
    moveOut.timestampMs = 210;
    dev.dispatchMouseMove(moveOut);
    EXPECT_LT(lastParamVal, 0.5f);
    const float valueAtRelease = lastParamVal;

    // Release outside bounds.
    MouseEvent upOut{};
    upOut.x = kx; upOut.y = ky + 60.0f;
    upOut.lx = upOut.x - 100.0f; upOut.ly = upOut.y - 100.0f;
    upOut.button = MouseButton::Left;
    upOut.timestampMs = 220;
    dev.dispatchMouseUp(upOut);

    EXPECT_EQ(Widget::capturedWidget(), nullptr);

    // Further motion must not alter knob value.
    MouseMoveEvent after{};
    after.x = kx; after.y = ky - 80.0f;
    after.lx = after.x - 100.0f; after.ly = after.y - 100.0f;
    after.dy = -140.0f;
    after.timestampMs = 230;
    dev.dispatchMouseMove(after);
    EXPECT_FLOAT_EQ(lastParamVal, valueAtRelease);
}

// ─── 3. GroupedKnobBody: child knob owns capture directly ───────────

TEST_F(UiCohesionHarness, GroupedKnobBody_KnobOwnsCaptureAndReleasesCleanly) {
    GroupedKnobBody body;
    float lastVal = 0.5f;
    body.setOnParamChange([&](int /*idx*/, float v) { lastVal = v; });

    GroupedKnobBody::ParamDesc pd{};
    pd.index = 0;
    pd.name = "Cutoff";
    pd.unit = "Hz";
    pd.minVal = 0.0f;
    pd.maxVal = 1.0f;
    pd.defaultVal = 0.5f;
    pd.isBoolean = false;

    GroupedKnobBody::Config cfg;
    cfg.sections.push_back({"OSC", {0}});
    body.configure(cfg, {pd});

    const Size sz = body.measure(Constraints::unbounded(), ctx);
    body.layout({0.0f, 0.0f, sz.w, sz.h}, ctx);

    // Find the first knob's center by probing inside the section body.
    // Section header is kSectionHeaderH (16) + pad (8) = 24px from top.
    const float kx = 32.0f;
    const float ky = 45.0f;

    MouseEvent down{};
    down.x = kx; down.y = ky;
    down.lx = kx; down.ly = ky;
    down.button = MouseButton::Left;
    down.timestampMs = 300;
    ASSERT_TRUE(body.dispatchMouseDown(down));

    // Capture must belong to the knob itself, NOT the GroupedKnobBody.
    ASSERT_NE(Widget::capturedWidget(), nullptr);
    EXPECT_NE(Widget::capturedWidget(), static_cast<Widget*>(&body));

    MouseMoveEvent move{};
    move.x = kx; move.y = ky - 40.0f;
    move.lx = kx; move.ly = ky - 40.0f;
    move.dy = -40.0f;
    move.timestampMs = 310;
    body.dispatchMouseMove(move);
    EXPECT_GT(lastVal, 0.5f);
    const float valAtUp = lastVal;

    MouseEvent up{};
    up.x = kx; up.y = ky - 40.0f;
    up.lx = kx; up.ly = ky - 40.0f;
    up.button = MouseButton::Left;
    up.timestampMs = 320;
    body.dispatchMouseUp(up);
    EXPECT_EQ(Widget::capturedWidget(), nullptr);

    MouseMoveEvent after{};
    after.x = kx; after.y = ky + 80.0f;
    after.lx = kx; after.ly = ky + 80.0f;
    after.dy = 120.0f;
    after.timestampMs = 330;
    body.dispatchMouseMove(after);
    EXPECT_FLOAT_EQ(lastVal, valAtUp);
}

// ─── 4. FwKnob: live Shift modifier mid-drag ────────────────────────

TEST_F(UiCohesionHarness, Knob_LiveShiftModifierMidDrag) {
    FwKnob k;
    k.setRange(0.0f, 1.0f);
    k.setValue(0.5f);
    k.layout({0.0f, 0.0f, 50.0f, 60.0f}, ctx);

    const float x = 25.0f;
    float y = 30.0f;

    MouseEvent down{};
    down.x = x; down.y = y; down.lx = x; down.ly = y;
    down.button = MouseButton::Left;
    down.modifiers = 0; // NO Shift at press time
    down.timestampMs = 400;
    k.dispatchMouseDown(down);

    // Move up 20px with no modifiers.
    y -= 20.0f;
    MouseMoveEvent m1{};
    m1.x = x; m1.y = y; m1.lx = x; m1.ly = y;
    m1.modifiers = 0;
    m1.timestampMs = 410;
    k.dispatchMouseMove(m1);
    const float deltaNormal = k.value() - 0.5f;
    EXPECT_GT(deltaNormal, 0.05f);

    // Now hold Shift mid-drag and move up another 20px.
    const float beforeFine = k.value();
    y -= 20.0f;
    MouseMoveEvent m2{};
    m2.x = x; m2.y = y; m2.lx = x; m2.ly = y;
    m2.modifiers = ModifierKey::Shift;
    m2.timestampMs = 420;
    k.dispatchMouseMove(m2);
    const float deltaFine = k.value() - beforeFine;

    // Fine delta should be ~10% of normal delta.
    EXPECT_NEAR(deltaFine, deltaNormal * 0.1f, 0.005f);

    MouseEvent up{};
    up.x = x; up.y = y; up.lx = x; up.ly = y;
    up.button = MouseButton::Left;
    up.timestampMs = 430;
    k.dispatchMouseUp(up);
    EXPECT_EQ(Widget::capturedWidget(), nullptr);
}

// ─── 5. Cancel gesture on hide / disable / focus loss ───────────────

TEST_F(UiCohesionHarness, Widget_HideOrDisableMidDragCancelsCapture) {
    FwKnob k;
    k.setRange(0.0f, 1.0f);
    k.setValue(0.5f);
    k.layout({0.0f, 0.0f, 50.0f, 60.0f}, ctx);

    int dragEndCount = 0;
    k.setOnDragEnd([&](float, float) { ++dragEndCount; });

    MouseEvent down{};
    down.x = 25.0f; down.y = 30.0f; down.lx = 25.0f; down.ly = 30.0f;
    down.button = MouseButton::Left;
    down.timestampMs = 500;
    k.dispatchMouseDown(down);

    MouseMoveEvent m1{};
    m1.x = 25.0f; m1.y = 10.0f; m1.lx = 25.0f; m1.ly = 10.0f;
    m1.timestampMs = 510;
    k.dispatchMouseMove(m1);
    ASSERT_TRUE(k.hasMouseCapture());
    ASSERT_TRUE(k.isPressed());

    // Hiding the knob mid-drag must fire onDragEnd and clear capture.
    k.setVisible(false);
    EXPECT_EQ(dragEndCount, 1);
    EXPECT_FALSE(k.hasMouseCapture());
    EXPECT_FALSE(k.isPressed());
    EXPECT_EQ(Widget::capturedWidget(), nullptr);

    // Re-show and repeat with setEnabled(false).
    k.setVisible(true);
    k.dispatchMouseDown(down);
    k.dispatchMouseMove(m1);
    ASSERT_TRUE(k.hasMouseCapture());

    k.setEnabled(false);
    EXPECT_EQ(dragEndCount, 2);
    EXPECT_FALSE(k.hasMouseCapture());
    EXPECT_EQ(Widget::capturedWidget(), nullptr);
}

TEST_F(UiCohesionHarness, Widget_ReleaseCapturedWidgetCancelsStuckDrag) {
    FwKnob k;
    k.setRange(0.0f, 1.0f);
    k.setValue(0.5f);
    k.layout({0.0f, 0.0f, 50.0f, 60.0f}, ctx);

    int dragEndCount = 0;
    k.setOnDragEnd([&](float, float) { ++dragEndCount; });

    MouseEvent down{};
    down.x = 25.0f; down.y = 30.0f; down.lx = 25.0f; down.ly = 30.0f;
    down.button = MouseButton::Left;
    down.timestampMs = 600;
    k.dispatchMouseDown(down);

    MouseMoveEvent m1{};
    m1.x = 25.0f; m1.y = 10.0f; m1.lx = 25.0f; m1.ly = 10.0f;
    m1.timestampMs = 610;
    k.dispatchMouseMove(m1);
    const float valBeforeFocusLoss = k.value();

    // Simulate window focus loss / missed mouse-up.
    Widget::releaseCapturedWidget();
    EXPECT_EQ(dragEndCount, 1);
    EXPECT_EQ(Widget::capturedWidget(), nullptr);
    EXPECT_FALSE(k.isPressed());

    // Subsequent motion must not move the knob.
    MouseMoveEvent m2{};
    m2.x = 25.0f; m2.y = 80.0f; m2.lx = 25.0f; m2.ly = 80.0f;
    m2.timestampMs = 620;
    k.dispatchMouseMove(m2);
    EXPECT_FLOAT_EQ(k.value(), valBeforeFocusLoss);
}

// ─── 6. Theme unification: fw2::setTheme syncs legacy Theme::* ──────

TEST_F(UiCohesionHarness, Theme_SetThemeSyncsLegacyColors) {
    Theme custom = theme();
    custom.name = "BokontepTest";
    custom.palette.background    = {18, 20, 26};
    custom.palette.panelBg       = {26, 29, 38};
    custom.palette.accent        = {232, 168, 76};
    custom.palette.textPrimary   = {238, 240, 246};
    custom.palette.textSecondary = {142, 150, 170};
    custom.palette.trackColors[0] = {200, 120, 60};

    setTheme(custom);

    EXPECT_EQ(yawn::ui::Theme::background.r, 18);
    EXPECT_EQ(yawn::ui::Theme::background.g, 20);
    EXPECT_EQ(yawn::ui::Theme::background.b, 26);

    EXPECT_EQ(yawn::ui::Theme::panelBg.r, 26);
    EXPECT_EQ(yawn::ui::Theme::panelBg.g, 29);
    EXPECT_EQ(yawn::ui::Theme::panelBg.b, 38);

    EXPECT_EQ(yawn::ui::Theme::transportAccent.r, 232);
    EXPECT_EQ(yawn::ui::Theme::transportAccent.g, 168);
    EXPECT_EQ(yawn::ui::Theme::transportAccent.b, 76);

    EXPECT_EQ(yawn::ui::Theme::textPrimary.r, 238);
    EXPECT_EQ(yawn::ui::Theme::textSecondary.r, 142);
    EXPECT_EQ(yawn::ui::Theme::trackColors[0].r, 200);
}

// ─── 7. Built-in theme presets & fontScale ──────────────────────────

TEST_F(UiCohesionHarness, Theme_BuiltinPresetsAreDistinctAndValid) {
    const auto names = builtinThemeNames();
    ASSERT_GE(names.size(), 4u);
    EXPECT_EQ(names[0], "Bokontep Slate");

    const Theme bokontep = makeBuiltinTheme("Bokontep Slate", 1.0f);
    const Theme cyan     = makeBuiltinTheme("Midnight Cyan",  1.0f);
    const Theme hc       = makeBuiltinTheme("High Contrast",  1.0f);
    const Theme classic  = makeBuiltinTheme("Classic Dark",   1.0f);
    const Theme fallback = makeBuiltinTheme("DoesNotExist",   1.25f);

    EXPECT_EQ(bokontep.name, "Bokontep Slate");
    EXPECT_EQ(cyan.name,     "Midnight Cyan");
    EXPECT_EQ(hc.name,       "High Contrast");
    EXPECT_EQ(classic.name,  "Classic Dark");
    EXPECT_EQ(fallback.name, "Bokontep Slate");

    // Distinct accents across presets.
    EXPECT_NE(bokontep.palette.accent.b, cyan.palette.accent.b);
    // High contrast uses pure white text, darker bg, and thicker border.
    EXPECT_EQ(hc.palette.textPrimary.r, 255);
    EXPECT_LT(hc.palette.background.r, bokontep.palette.background.r);
    EXPECT_GT(hc.metrics.borderWidth, bokontep.metrics.borderWidth);
    // fontScale scales typography metrics cleanly.
    EXPECT_NEAR(fallback.metrics.fontSize, bokontep.metrics.fontSize * 1.25f, 0.01f);
}

// ─── 8. MenuBar: second click on open header closes the menu ────────

TEST_F(UiCohesionHarness, MenuBar_SecondClickOnOpenHeaderClosesMenu) {
    LayerStack layers;
    ctx.layerStack = &layers;

    ContextMenuManager::instance()._testResetAll();
    FwMenuBar mb;
    mb.addMenu("File", {Menu::item("New", []{}), Menu::item("Open", []{})});
    mb.addMenu("Edit", {Menu::item("Undo", []{})});

    const Size sz = mb.measure(Constraints::tight(600.0f, 24.0f), ctx);
    mb.layout({0.0f, 0.0f, sz.w, sz.h}, ctx);
    ASSERT_GE(mb.titleStrips().size(), 2u);

    const auto& fileStrip = mb.titleStrips()[0];
    const float fx = fileStrip.x + fileStrip.w * 0.5f;
    const float fy = sz.h * 0.5f;

    MouseEvent click{};
    click.x = fx; click.y = fy; click.lx = fx; click.ly = fy;
    click.button = MouseButton::Left;
    click.timestampMs = 1000;

    // 1st click opens "File".
    ASSERT_TRUE(mb.dispatchMouseDown(click));
    EXPECT_TRUE(mb.isOpen());
    EXPECT_EQ(mb.openIndex(), 0);

    // 2nd click on "File" while open closes it cleanly.
    click.timestampMs = 1100;
    ASSERT_TRUE(mb.dispatchMouseDown(click));
    EXPECT_FALSE(mb.isOpen());
    EXPECT_EQ(mb.openIndex(), -1);

    ContextMenuManager::instance()._testResetAll();
    ctx.layerStack = nullptr;
}

// ─── 9. Bokontep Piano built-in instrument DSP & text labels ────────

TEST_F(UiCohesionHarness, BokontepPiano_RendersAudioAndExposesTextLabels) {
    yawn::instruments::BokontepPiano piano;
    piano.init(48000.0, 512);

    // Text-mapped enum labels present
    const auto& modelInfo = piano.parameterInfo(yawn::instruments::BokontepPiano::kModel);
    ASSERT_EQ(modelInfo.valueLabelCount, 2);
    EXPECT_STREQ(modelInfo.valueLabels[0], "Grand");
    EXPECT_STREQ(modelInfo.valueLabels[1], "Upright");

    const auto& excInfo = piano.parameterInfo(yawn::instruments::BokontepPiano::kExciterMode);
    ASSERT_EQ(excInfo.valueLabelCount, 4);
    EXPECT_STREQ(excInfo.valueLabels[3], "E-Bow");

    // Send NoteOn C4 + Sustain CC64
    yawn::midi::MidiBuffer midi;
    midi.addMessage(yawn::midi::MidiMessage::noteOn(0, 60, 100));
    midi.addMessage(yawn::midi::MidiMessage::cc(0, 64, 127));

    std::vector<float> buf(512 * 2, 0.0f);
    piano.process(buf.data(), 512, 2, midi);

    float peak = 0.0f;
    for (float s : buf) {
        ASSERT_TRUE(std::isfinite(s));
        peak = std::max(peak, std::abs(s));
    }
    EXPECT_GT(peak, 0.001f);
    EXPECT_GE(piano.activeVoices(), 1);
    EXPECT_GT(piano.sustainAmount(), 0.5f);
}

// ─── 10. Reusable ModMatrix + Sampler/Multisampler/FM text labels ───

TEST_F(UiCohesionHarness, ModMatrix_AndExtendedSamplerLabels) {
    using namespace yawn::instruments;

    // ModMatrix routing verification
    std::array<ModSlot, 2> slots{{
        {ModSource::LFO,      ModTarget::Cutoff, 0.5f},
        {ModSource::Velocity, ModTarget::Pitch,  1.0f},
    }};
    ModInputs in{};
    in.lfo = 1.0f;
    in.velocity = 0.5f;
    const ModOutputs out = evalModMatrix(slots, in);
    EXPECT_NEAR(out.cutoff, 0.25f, 1e-5f);
    EXPECT_NEAR(out.pitchSemi, 6.0f, 1e-5f);

    // Sampler Root Note formats as musical note name + has ModMatrix params
    Sampler sampler;
    char noteBuf[16]{};
    Sampler::formatMidiNote(60.0f, noteBuf, sizeof(noteBuf));
    EXPECT_STREQ(noteBuf, "C4");
    EXPECT_GE(sampler.parameterCount(), 24);
    EXPECT_EQ(sampler.parameterInfo(Sampler::kFilterType).valueLabelCount, 3);
    EXPECT_STREQ(sampler.parameterInfo(Sampler::kLoopMode).valueLabels[2], "PingPng");

    // Multisampler has FilterType + ModMatrix params
    Multisampler ms;
    EXPECT_GE(ms.parameterCount(), 23);
    EXPECT_EQ(ms.parameterInfo(Multisampler::kFilterType).valueLabelCount, 3);
    EXPECT_EQ(ms.parameterInfo(Multisampler::kModSrc1).valueLabelCount, 6);

    // FM Synth Algorithm has descriptive text labels
    FMSynth fm;
    EXPECT_EQ(fm.parameterInfo(FMSynth::kAlgorithm).valueLabelCount, 8);
    EXPECT_STREQ(fm.parameterInfo(FMSynth::kAlgorithm).valueLabels[0], "1:Serial");
}

// ─── 11. PianoRoll: layout sync (no vertical offset) & custom drum rows ──

TEST_F(UiCohesionHarness, PianoRoll_CustomDrumRowsAndDrumRackNames) {
    PianoRollPanel pr;
    yawn::midi::MidiClip clip(4.0);
    pr.setClip(&clip, 0);
    pr.setOpen(true);

    // Custom drum rows (e.g. DrumRack pads with sample names)
    pr.setDrumRows({{36, "808 Kick"}, {38, "Tight Snare"}, {42, "Crisp Hat"}});
    EXPECT_TRUE(pr.drumMode());
    EXPECT_EQ(pr.drumRowCount(), 3);
    EXPECT_STREQ(pr.drumRowLabel(0), "808 Kick");
    EXPECT_STREQ(pr.drumRowLabel(1), "Tight Snare");
    EXPECT_STREQ(pr.drumRowLabel(2), "Crisp Hat");
    EXPECT_EQ(pr.pitchToDrumSlot(38), 1);
    EXPECT_EQ(pr.drumSlotToPitch(2), 42);

    // Layout at two different Y offsets — syncGeometry() must update immediately
    // without requiring a render() pass first.
    pr.layout({0.0f, 300.0f, 800.0f, 320.0f}, ctx);
    pr.layout({0.0f, 520.0f, 800.0f, 320.0f}, ctx);
    EXPECT_EQ(pr.bounds().y, 520.0f);

    // DrumRack pad sample names persist cleanly
    yawn::instruments::DrumRack rack;
    rack.setPadName(36, "Analog Kick");
    EXPECT_EQ(rack.padName(36), "Analog Kick");
}

// ─── 12. MidiClipEngine: moving a sounding note emits NoteOff ───────

TEST_F(UiCohesionHarness, MidiClipEngine_MovingSoundingNoteReleasesNoteOff) {
    yawn::audio::Transport transport;
    transport.setSampleRate(48000.0);
    transport.setBPM(120.0); // 2 beats/sec = 24000 samples/beat
    transport.play();

    yawn::audio::MidiClipEngine engine;
    engine.setTransport(&transport);
    engine.setSampleRate(48000.0);

    yawn::midi::MidiClip clip(4.0);
    clip.setLoop(true);
    yawn::midi::MidiNote n{};
    n.pitch = 60;
    n.startBeat = 0.0;
    n.duration = 1.0;
    n.velocity = 50000;
    clip.addNote(n);

    engine.scheduleClip(0, 0, &clip, yawn::audio::QuantizeMode::None);
    engine.checkAndFirePending();

    std::vector<yawn::midi::MidiBuffer> bufs(yawn::kMaxTracks);

    // Process 1st buffer (0.0 -> 0.25 beats): NoteOn for pitch 60 fires.
    engine.process(bufs.data(), 6000);
    bool sawNoteOn60 = false;
    for (int i = 0; i < bufs[0].count(); ++i) {
        if (bufs[0][i].isNoteOn() && bufs[0][i].note == 60) sawNoteOn60 = true;
    }
    ASSERT_TRUE(sawNoteOn60);
    EXPECT_TRUE(engine.trackState(0).heldNotes.any());

    // Now move the sounding note in-place to a different beat & pitch (as
    // happens during a live PianoRoll Move drag while looping).
    clip.note(0).startBeat = 2.0;
    clip.note(0).pitch = 64;

    // Next buffer: engine MUST detect that pitch 60 is no longer active at
    // the playhead and immediately emit NoteOff(60) so it never hangs.
    bufs[0].clear();
    engine.process(bufs.data(), 6000);
    bool sawNoteOff60 = false;
    for (int i = 0; i < bufs[0].count(); ++i) {
        if (bufs[0][i].isNoteOff() && bufs[0][i].note == 60) sawNoteOff60 = true;
    }
    EXPECT_TRUE(sawNoteOff60);
    EXPECT_FALSE(engine.trackState(0).heldNotes.any());
}

// ─── 13. ModMatrixWidget click/drag lifecycle & capture hygiene ──────

TEST_F(UiCohesionHarness, ModMatrixWidget_ClickAndDragLifecycle) {
    ModMatrixWidget mm;
    mm.setBaseParam(16);
    mm.syncFromValues(0, 2.0f, 1, 1, 0.0f, 2, 1, 0.0f);

    int lastIdx = -1;
    float lastVal = -999.0f;
    mm.setOnParamChange([&](int idx, float v) {
        lastIdx = idx;
        lastVal = v;
    });

    mm.layout({20.0f, 10.0f, ModMatrixWidget::kPreferredWidth, 160.0f}, ctx);

    // 1. Left-click LFO Shape cycles 0 -> 1 (Sin -> Tri)
    const Rect shapeR = mm.lfoShapeRect();
    MouseEvent clickShape{};
    clickShape.x = shapeR.x + shapeR.w * 0.5f;
    clickShape.y = shapeR.y + shapeR.h * 0.5f;
    clickShape.button = MouseButton::Left;
    EXPECT_TRUE(mm.dispatchMouseDown(clickShape));
    EXPECT_EQ(mm.lfoShape(), 1);
    EXPECT_EQ(lastIdx, 16 + ModMatrixWidget::kOffLfoShape);
    EXPECT_FLOAT_EQ(lastVal, 1.0f);

    // 2. Right-click Slot 0 Source cycles backward 1 -> 0 (LFO -> Off)
    const Rect src0R = mm.slotSrcRect(0);
    MouseEvent rclickSrc{};
    rclickSrc.x = src0R.x + src0R.w * 0.5f;
    rclickSrc.y = src0R.y + src0R.h * 0.5f;
    rclickSrc.button = MouseButton::Right;
    EXPECT_TRUE(mm.dispatchMouseDown(rclickSrc));
    EXPECT_EQ(mm.slotSource(0), 0);
    EXPECT_EQ(lastIdx, 16 + ModMatrixWidget::kOffMod1Src);

    // 3. Drag Slot 0 Depth bar to the right (+1.0), verify capture + release
    const Rect amt0R = mm.slotAmtRect(0);
    MouseEvent pressAmt{};
    pressAmt.x = amt0R.x + amt0R.w * 0.75f;
    pressAmt.y = amt0R.y + amt0R.h * 0.5f;
    pressAmt.button = MouseButton::Left;
    EXPECT_TRUE(mm.dispatchMouseDown(pressAmt));
    EXPECT_EQ(Widget::capturedWidget(), &mm);
    EXPECT_NEAR(mm.slotAmount(0), 0.5f, 0.05f);

    MouseMoveEvent dragAmt{};
    dragAmt.x = amt0R.x + amt0R.w;
    dragAmt.y = amt0R.y + amt0R.h * 0.5f;
    EXPECT_TRUE(mm.dispatchMouseMove(dragAmt));
    EXPECT_NEAR(mm.slotAmount(0), 1.0f, 1e-4f);
    EXPECT_EQ(lastIdx, 16 + ModMatrixWidget::kOffMod1Amt);

    MouseEvent upAmt = pressAmt;
    EXPECT_TRUE(mm.dispatchMouseUp(upAmt));
    EXPECT_EQ(Widget::capturedWidget(), nullptr);

    // 4. Double-click Slot 0 Depth resets to 0.0
    MouseEvent dblAmt = pressAmt;
    dblAmt.clickCount = 2;
    EXPECT_TRUE(mm.dispatchMouseDown(dblAmt));
    EXPECT_FLOAT_EQ(mm.slotAmount(0), 0.0f);
    EXPECT_EQ(Widget::capturedWidget(), nullptr);
}

// ─── 14. Core synths expose & process ModMatrix cleanly ──────────────

TEST_F(UiCohesionHarness, CoreSynths_ExposeAndProcessModMatrix) {
    using namespace yawn::instruments;

    auto verifySynth = [](Instrument& inst, int baseParam) {
        inst.init(48000.0, 256);
        ASSERT_GE(inst.parameterCount(), baseParam + 8);
        EXPECT_EQ(inst.parameterInfo(baseParam + 0).valueLabelCount, 5); // LFO Shape
        EXPECT_EQ(inst.parameterInfo(baseParam + 2).valueLabelCount, 6); // Mod1 Src
        EXPECT_EQ(inst.parameterInfo(baseParam + 3).valueLabelCount, 6); // Mod1 Dst

        // Route LFO -> Pitch (+0.5) and ModWheel -> Cutoff (+0.5)
        inst.setParameter(baseParam + 0, 0.0f); // Sine
        inst.setParameter(baseParam + 1, 5.0f); // 5 Hz
        inst.setParameter(baseParam + 2, static_cast<float>(ModSource::LFO));
        inst.setParameter(baseParam + 3, static_cast<float>(ModTarget::Pitch));
        inst.setParameter(baseParam + 4, 0.5f);
        inst.setParameter(baseParam + 5, static_cast<float>(ModSource::ModWheel));
        inst.setParameter(baseParam + 6, static_cast<float>(ModTarget::Cutoff));
        inst.setParameter(baseParam + 7, 0.5f);

        yawn::midi::MidiBuffer midi;
        midi.addMessage(yawn::midi::MidiMessage::cc(0, 1, 100));
        midi.addMessage(yawn::midi::MidiMessage::noteOn(0, 60, 100));

        std::vector<float> buf(256 * 2, 0.0f);
        inst.process(buf.data(), 256, 2, midi);
        for (float s : buf) {
            ASSERT_TRUE(std::isfinite(s));
        }
    };

    SubtractiveSynth sub;
    verifySynth(sub, SubtractiveSynth::kModLfoShape);

    FMSynth fm;
    verifySynth(fm, FMSynth::kLfoShape);

    WavetableSynth wt;
    verifySynth(wt, WavetableSynth::kModLfoShape);

    GranularSynth gr;
    verifySynth(gr, GranularSynth::kLfoShape);

    KarplusStrong ks;
    verifySynth(ks, KarplusStrong::kLfoShape);
}

// ─── 15. BokontepPiano idle sleep & real-time performance budget ─────

TEST_F(UiCohesionHarness, BokontepPiano_IdleSleepAndChordPerformance) {
    yawn::instruments::BokontepPiano piano;
    piano.init(48000.0, 256);

    yawn::midi::MidiBuffer emptyMidi;
    std::vector<float> buf(256 * 2, 0.0f);

    // 1. Idle (0 notes): should produce exact silence and run very fast.
    auto t0 = std::chrono::steady_clock::now();
    constexpr int kIdleBlocks = 200; // ~1.06 s of audio
    for (int b = 0; b < kIdleBlocks; ++b) {
        std::fill(buf.begin(), buf.end(), 0.0f);
        piano.process(buf.data(), 256, 2, emptyMidi);
    }
    auto t1 = std::chrono::steady_clock::now();
    for (float s : buf) {
        EXPECT_FLOAT_EQ(s, 0.0f);
    }
    const double idleUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
    const double audioUs = (kIdleBlocks * 256.0 / 48000.0) * 1e6;
    const double idleCpuPct = (idleUs / audioUs) * 100.0;

    // 2. Active 8-voice sustained chord: finite audio, non-trivial output, well within RT budget.
    yawn::midi::MidiBuffer chordMidi;
    chordMidi.addMessage(yawn::midi::MidiMessage::cc(0, 64, 127));
    for (int note : {36, 48, 55, 60, 64, 67, 71, 74}) {
        chordMidi.addMessage(yawn::midi::MidiMessage::noteOn(0, static_cast<uint8_t>(note), 100));
    }
    std::fill(buf.begin(), buf.end(), 0.0f);
    piano.process(buf.data(), 256, 2, chordMidi);

    auto t2 = std::chrono::steady_clock::now();
    constexpr int kActiveBlocks = 200;
    float peak = 0.0f;
    for (int b = 0; b < kActiveBlocks; ++b) {
        std::fill(buf.begin(), buf.end(), 0.0f);
        piano.process(buf.data(), 256, 2, emptyMidi);
        for (float s : buf) {
            ASSERT_TRUE(std::isfinite(s));
            peak = std::max(peak, std::abs(s));
        }
    }
    auto t3 = std::chrono::steady_clock::now();
    const double activeUs = std::chrono::duration<double, std::micro>(t3 - t2).count();
    const double activeCpuPct = (activeUs / audioUs) * 100.0;

    std::printf("[BokontepPiano perf] idle=%.3f%% RT, 8-voice sustained chord=%.2f%% RT\n",
                idleCpuPct, activeCpuPct);
    EXPECT_GT(peak, 0.01f);
    EXPECT_LT(idleCpuPct, 1.0);
}

// ─── 16. MIDI Monitor exact toggle bounds & wrapping ────────────────

TEST_F(UiCohesionHarness, MidiMonitor_ExactToggleBoundsAndWrapping) {
    MidiMonitorLayout layout;
    layout.compute(nullptr, 10.0f, 30.0f, 300.0f);

    EXPECT_TRUE(layout.valid);
    EXPECT_GT(layout.clockToggle.w, 20.0f);
    EXPECT_GT(layout.sysexToggle.w, 20.0f);
    EXPECT_GT(layout.rtToggle.w,    20.0f);
    EXPECT_GT(layout.vkbdToggle.w,  20.0f);
    EXPECT_GT(layout.pauseBtn.w,    20.0f);
    EXPECT_GT(layout.clearBtn.w,    20.0f);
    EXPECT_GT(layout.autoBtn.w,     20.0f);

    auto noOverlap = [](const Rect& a, const Rect& b) {
        return (a.x + a.w <= b.x) || (b.x + b.w <= a.x) ||
               (a.y + a.h <= b.y) || (b.y + b.h <= a.y);
    };
    EXPECT_TRUE(noOverlap(layout.clockToggle, layout.sysexToggle));
    EXPECT_TRUE(noOverlap(layout.sysexToggle, layout.rtToggle));
    EXPECT_TRUE(noOverlap(layout.rtToggle,    layout.vkbdToggle));
    EXPECT_TRUE(noOverlap(layout.pauseBtn,    layout.clearBtn));
    EXPECT_TRUE(noOverlap(layout.clearBtn,    layout.autoBtn));

    // Exact hit-testing inside each toggle rect, and no bleed just outside
    EXPECT_TRUE(MidiMonitorLayout::hit(layout.clockToggle,
        layout.clockToggle.x + 1.0f, layout.clockToggle.y + 1.0f));
    EXPECT_FALSE(MidiMonitorLayout::hit(layout.clockToggle,
        layout.clockToggle.x + layout.clockToggle.w + 1.0f, layout.clockToggle.y + 1.0f));
    EXPECT_TRUE(MidiMonitorLayout::hit(layout.vkbdToggle,
        layout.vkbdToggle.x + layout.vkbdToggle.w * 0.5f,
        layout.vkbdToggle.y + layout.vkbdToggle.h * 0.5f));

    // Narrow panel wraps later filter pills onto a second row cleanly
    MidiMonitorLayout narrow;
    narrow.compute(nullptr, 0.0f, 0.0f, 160.0f);
    EXPECT_GT(narrow.vkbdToggle.y, narrow.clockToggle.y);
    EXPECT_TRUE(noOverlap(narrow.clockToggle, narrow.vkbdToggle));
    EXPECT_GE(narrow.listY, narrow.vkbdToggle.y + narrow.vkbdToggle.h);
}

// ─── 17. ContentGrid decoupled dividers, collapse strips & capture ──

TEST_F(UiCohesionHarness, ContentGrid_DecoupledDividersCollapseAndCapture) {
    struct DummyPane : Widget {
        Size onMeasure(Constraints c, UIContext&) override { return c.constrain({0, 0}); }
    };
    DummyPane tl, tr, bl, br;
    ContentGrid grid;
    grid.setChildren(&tl, &tr, &bl, &br);
    grid.setDividerRatios(0.60f, 0.70f, 0.80f);
    grid.layout({0.0f, 0.0f, 1000.0f, 600.0f}, ctx);

    const float initVTop = grid.vTopDivX();
    const float initVBot = grid.vBotDivX();
    EXPECT_NEAR(initVTop, 700.0f, 1.0f);
    EXPECT_NEAR(initVBot, 800.0f, 1.0f);

    // 1. Drag top vertical divider left by 100px -> vTop moves, vBot stays untouched!
    MouseEvent downTop{};
    downTop.x = initVTop + 2.0f;
    downTop.y = 100.0f;
    downTop.button = MouseButton::Left;
    EXPECT_TRUE(grid.dispatchMouseDown(downTop));
    EXPECT_EQ(Widget::capturedWidget(), &grid);

    MouseMoveEvent dragTop{};
    dragTop.x = initVTop - 98.0f;
    dragTop.y = 100.0f;
    EXPECT_TRUE(grid.dispatchMouseMove(dragTop));
    EXPECT_NEAR(grid.vTopDivX(), 600.0f, 2.0f);
    EXPECT_NEAR(grid.vBotDivX(), 800.0f, 1.0f);

    MouseEvent upTop = downTop;
    upTop.x = dragTop.x;
    EXPECT_TRUE(grid.dispatchMouseUp(upTop));
    EXPECT_EQ(Widget::capturedWidget(), nullptr);
    EXPECT_FALSE(grid.isDraggingDivider());

    // 2. Double-click top vertical divider resets to kDefaultVTopRatio
    MouseEvent dblTop{};
    dblTop.x = grid.vTopDivX() + 2.0f;
    dblTop.y = 100.0f;
    dblTop.button = MouseButton::Left;
    dblTop.clickCount = 2;
    EXPECT_TRUE(grid.dispatchMouseDown(dblTop));
    EXPECT_NEAR(grid.vTopDividerRatio(), ContentGrid::kDefaultVTopRatio, 1e-4f);

    // 3. Collapse Browser -> topLeft expands, clicking restore strip re-expands Browser
    grid.setBrowserCollapsed(true);
    EXPECT_TRUE(grid.isBrowserCollapsed());
    EXPECT_FALSE(tr.isVisible());
    EXPECT_GT(tl.bounds().w, 950.0f);

    const Rect brRect = grid.browserRestoreRect();
    MouseEvent clickBr{};
    clickBr.x = brRect.x + brRect.w * 0.5f;
    clickBr.y = brRect.y + brRect.h * 0.5f;
    clickBr.button = MouseButton::Left;
    EXPECT_TRUE(grid.dispatchMouseDown(clickBr));
    EXPECT_FALSE(grid.isBrowserCollapsed());
    EXPECT_TRUE(tr.isVisible());

    // 4. Collapse Mixer -> top row takes full height minus restore bar, click restores
    grid.setMixerCollapsed(true);
    EXPECT_TRUE(grid.isMixerCollapsed());
    EXPECT_FALSE(bl.isVisible());
    EXPECT_FALSE(br.isVisible());
    EXPECT_GT(tl.bounds().h, 570.0f);

    const Rect mrRect = grid.mixerRestoreRect();
    MouseEvent clickMr{};
    clickMr.x = mrRect.x + mrRect.w * 0.5f;
    clickMr.y = mrRect.y + mrRect.h * 0.5f;
    clickMr.button = MouseButton::Left;
    EXPECT_TRUE(grid.dispatchMouseDown(clickMr));
    EXPECT_FALSE(grid.isMixerCollapsed());
    EXPECT_TRUE(bl.isVisible());
    EXPECT_TRUE(br.isVisible());
}
