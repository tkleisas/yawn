# Device & effect UI audit

Scope: every built-in instrument, audio effect and MIDI effect exposed by
`src/util/Factory.h`, plus the shared device-strip widgets that render them.

## What was wrong

1. **Generic-effect knobs were silently tiny.**
   `DeviceWidget` packed each knob into a 66 px cell. The knob's own label
   (15 px) and value row (14 px) plus gaps need roughly 40 px, leaving only
   ~24 px for the disc. The controls looked crammed even on a 1280×800
   window and the text felt disconnected from the control.

2. **Grouped device bodies had the same problem.**
   `GroupedKnobBody` used 64 px-high cells, again shrinking the disc. Long
   compact names also had only 52 px of width.

3. **Step selectors clipped middle values.**
   `FwStepSelector::onMeasure()` measured only the first and last formatted
   value. Enum lists such as `Room … Cathedral … Cloud` or
   `Digital … Ping-Pong … Sync` therefore clipped the longest names inside
   the arrow zones. This affected instrument oscillators, filters, drum
   modes, and the new Multi Reverb / Multi Delay algorithms.

4. **Several custom panels used hard-coded 8–13 px fonts.**
   The worst was the Polivoks section header at a literal 8 px. Most other
   small display labels were fixed at 12.9 px and ignored the user's font
   scale preference. Graph labels could also overlap their plot because the
   plot top was a fixed `y + 11` while the label row grew.

5. **Type-driven control schemas could not refresh.**
   YAWN's detail strip built knobs once. A Type selector could change the
   parameter's meaning, range or widget kind (knob → step selector), but the
   strip continued showing the old schema until the device was recreated.

## Fixes

- Generic device cells are now **84 px tall**, enough for the full 44 px disc
  plus label and value rows. Visualizer-effect layouts reserve the same
  height.
- `GroupedKnobBody` cells are now **80 px tall / 70 px wide** (60 px knob),
  giving grouped instruments and custom bodies readable discs and breathing
  room.
- Cell width now measures the **real theme font** and the **longest possible
  step-selector value**, not just parameter names or enum endpoints.
- `FwStepSelector` measures every formatted value in its range (bounded to a
  sane 256 steps), so middle labels no longer clip.
- `fontSizeSmall` was raised from 13 to **14** and the custom display panels
  now use theme metrics instead of fixed 12.9 px constants. The Polivoks
  section headers use the theme small size instead of 8 px.
- Small graph labels allocate their own top/bottom rows instead of drawing
  over the waveform / envelope / filter plot.
- Added `parameterLayoutRevision()` to the instrument, MIDI-effect and audio-
  effect interfaces. The detail panel polls it and rebuilds **only that
  device strip** when a Type selector changes the schema. Multi Reverb and
  Multi Delay use this to swap labels, ranges and control kinds live:
  - Reverb Decay becomes the selected algorithm's real RT60 range.
  - Pre-Delay follows the algorithm's maximum range.
  - Delay Time becomes a musical Division selector for Sync.
  - Mod becomes Pitch / Pattern / Resonance / Duck, and hides for Reverse.
- Added the two new multi-algorithm devices:
  - **Multi Reverb** — Room, Hall, Plate, Chamber, Cathedral, Spring,
    Shimmer, Gated, Reverse, Cloud.
  - **Multi Delay** — Digital, Tape, BBD, Ping-Pong, Multitap, Reverse,
    Diffuse, Pitch, Dub, Sync.

## Verification

- Full `yawn_tests` suite.
- `tests/test_MultiEffects.cpp` renders every algorithm, checks finite and
  audible tails, maximum-feedback stability, type-switch stability, and the
  type-aware parameter schemas.
- Detail-panel screenshots under Xvfb confirm the larger controls, wider
  step selectors, live type relabelling, and the Polivoks header fix.
