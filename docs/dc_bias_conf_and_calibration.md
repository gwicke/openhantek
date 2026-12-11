# DC bias configuration and calibration — Hantek DSO-2150 USB

Status: Proposal A (DC bias control) and Proposal B (bias-residual
calibration) **implemented**. Builds on `docs/calibration.md`
(§8: device pedestal byte, §9: per-(channel, range) host-side affine
table) and on the GUI-position fix that made vertical position
display-only and pinned the hardware offset DAC to its centre.

## TL;DR

The DSO-2150 has a real analog offset DAC per channel, shared today
with nothing — since the GUI-position fix, it is held at fraction
0.5 permanently. Two follow-ups are proposed:

1. **Expose the DAC deliberately** as a per-channel *DC bias* control
   (the knob is currently dead hardware capability).
2. **Calibrate its non-transparency**: the DAC is not a perfectly
   transparent shift. Measured ~2 codes of residual error over its
   travel (62 mV at gain index 6). A stored residual-vs-fraction
   table, interpolated in code space, removes most of that.

Neither requires device-side storage; both live host-side, keyed per
unit like the existing gain calibration.

## 1. Hardware facts (measured on device, 2025 session)

The offset DAC span was read from the device at connect
(`CONTROL_VALUE` limits table, `retrieveChannelLevelData()` in
`hantekdsocontrol.cpp`; logged per (channel, gain)):

| ch | gain groups (relay cycles) | span (counts) |
|----|----------------------------|---------------|
| 0  | 0,3,6 / 1,4,7 / 2,5,8      | 103 / 103 / 103–104 |
| 1  | 0,3,6 / 1,4,7 / 2,5,8      | 107 / 107 / 107 |

- Span is ~103–107 counts on **every** range: a ~7-bit DAC window.
- `setOffset(channel, fraction)` maps fraction ∈ [0,1] across
  `[start, end]` of that (channel, gain) row; conversion subtracts
  the resulting `offsetReal` fraction. Full fraction travel
  therefore corresponds nominally to **one screen height** at that
  gain: bias from centre = ±0.5 × `gainSteps` (V/screen) = ±4 div.
- In volts: ±20 mV (bottom range) … ±20 V (top range), always
  scaled to the range. A fine range **cannot** be biased by ~20 V;
  the DAC span in codes is constant, the volts follow the attenuator.
- The three relay groups repeat the same span pattern, consistent
  with three attenuator relays cycling every three gains.

## 2. The transparency problem

With the DAC at fraction *f*, conversion computes

```text
volts = (code'/255 − offsetReal(f)) · gainStep
```

which is exact **iff** moving the DAC by Δ codes moves the raw
centre by exactly Δ. Measured: not exact. At gain index 6 the
reading of a fixed 3.466 V source moved by 62 mV ≈ 2.0 codes
between DAC fractions 0.505 (calibration) and the user's knob
position — an `offsetReal` difference of only 0.0078. The existing
per-(channel, range) `(a, b)` is measured at DAC 0.5 and cannot
absorb a DAC-dependent term.

## 3. Proposal A — explicit DC bias control

### UX

New per-channel control in the Voltage dock (next to gain/coupling),
labelled **DC bias**, in volts at the current range (or divs, ±4 max),
default 0. It is distinct from vertical position, which stays
display-only. Changing bias calls, on the control thread:

```cpp
dsoControl->setOffset(channel, 0.5 + biasDivs / DIVS_VOLTAGE);
```

i.e. the existing setter, fraction semantics unchanged. Trigger
level handling is untouched (`setOffset` already re-applies the
trigger level for the new `offsetReal`).

### Settings

New field in `DsoSettingsScopeVoltage`:

```cpp
double dcBias = 0.0; ///< Analog offset-DAC bias, divs from centre (-4..4)
```

Persisted with the existing scope load/save (`settings.cpp`), applied
in `applySettingsToDevice()` alongside coupling/gain. Clamped to the
fraction range the DAC table supports.

### Why expose it at all

- Observe small signals riding on a large DC level without AC
  coupling and without switching to a coarse range (better vertical
  resolution in codes, no clipping).
- It is free hardware capability the GUI previously (accidentally)
  exposed through the position knob.

## 4. Proposal B — bias residual calibration

### Model

Extend the code-space correction with an additive residual term
that depends on DAC fraction:

```text
code' = a[ch][g] · ped(code) + b[ch][g] − r[ch][g](offsetReal)
```

with `r[ch][g](0.5) ≡ 0` by construction (the existing table was
measured at DAC 0.5, so the residual is relative to centre). `r` is
tabulated at a few fractions and linearly interpolated; outside the
tabulated range it clamps.

### Measurement (new calibration-dialog section 5)

Grounded input, DC coupling, per (channel, range): sweep DAC
fractions {0.0, 0.25, 0.5, 0.75, 1.0}, measure the grounded centre
at each (existing robust estimator, 48 frames, stability-gated
settle). At fraction *f* the grounded centre renders, under the
stored `(a, b)`, at `a·p(f) + b` in corrected-code space, where
`p(f)` is the measured pedestal-blocked centre. It should render
at `zIdeal(f) = offsetReal(f)·255`. The residual is the deviation,
in corrected-code units:

```text
r(f) = (a·p(f) + b) − offsetReal(f)·255
```

computed against the same `idealCode()` reference the offset
section uses, so it composes with the existing solve rather than
fighting it. Sections 2–4 are
unchanged; section 5 is independent and savable on its own, returns
to the section list like the others, and previews with
`restorePreviousMode()` (extended to also restore the bias fraction).

Sweep cost: 2 ch × 9 ranges × 5 fractions = 90 points ≈ a few
minutes at 48 frames/point. Acceptable for a one-off; the dialog
groups by input state (all grounded) so there is exactly one prep
prompt.

### Storage

v3 (gain-at-bias is real and asymmetric: at -3 div bias the effective gain shifts
~1.7% on CH1, measured -- grounded fits alone cannot fix that):

```text
calibration/<unitKey>/bias3/<ch>/<gainId>/k<k>/{f,a,an,b,z}
calibration/<unitKey>/bias3/<ch>/<gainId>/{count,date}
```

Each knot stores the full affine (A, B) for its DAC fraction,
solved from two points (grounded + one dialled nominal voltage);
the 0-div knot is pinned to the stored (a, b). Legacy v1 "bias"
residual-only knots are superseded (readers fall back to no v2
table; re-run the bias section to regenerate as v2).

v3 replaces v2 with asymmetric knots (gain-at-bias depends on the
sign of the deflection about the grounded zero): each knot stores
(A+, A-, B+, zeroCode). Conversion selects the half-line by the
sign of (ped - zeroCode); the negative intercept follows from
continuity at zeroCode. The unified pass measures a signed covering
set (+- each anchor voltage); a positive voltage is swept only at
non-positive bias and vice versa (the ADC window rule), and each
side's slope is fitted separately (falling back to the symmetric
slope, then the centred gain).

alongside the existing `gain/<ch>/<gainId>` keys
(`DsoSettings::gainCalibrationFor` pattern). Loaded at startup in
`MainWindow` next to the gain table, installed via a new
`setBiasCalibrationTable()` slot on `HantekDsoControl` (queued, same
pattern as `setGainCalibrationTable`).

### Application

In `convertRawDataToSamples()` (`hantekdsocontrol.cpp`), after the
existing affine step:

```cpp
dataBuf -= biasResidual(channel, gainID, controlsettings.voltage[channel].offsetReal);
```

`biasResidual()` linear-interpolates the stored knots; identity (0)
when nothing is stored for that unit/channel/range. `offsetReal` is
already read per channel there — no new state needed in the hot loop
beyond the table lookup.

## 5. Expected benefit and limits

- Removes most of the ~2-code DAC non-transparency at off-centre
  bias, at every range (residual is in codes, so it matters most on
  sensitive ranges: 2 codes is 62 mV at g6 but ~1 mV at g0 in volts —
  proportionally the same fraction of screen).
- Does **not** improve linearity within a range, ADC noise, or the
  multimeter-entry error that bounds the gain fit.
- Assumes the residual is repeatable per unit (same assumption as the
  gain table) and smooth in fraction (linear interpolation between
  five knots). Both are checkable on hardware before committing to
  the full sweep: measure one range at five fractions, repeat, and
  compare.
- Interaction with existing sections: none if `r(0.5) ≡ 0` is
  enforced — offset/gain calibrations remain valid exactly as today,
  and re-running them does not disturb stored bias residuals (they
  are relative to DAC centre by construction). Re-running section 5
  after a gain/offset re-calibration is still recommended, since
  `a`/`b` moved.

## 6. Implementation order

1. **Bias control only** (Proposal A): settings field, Voltage-dock
   control, `applySettingsToDevice` + dialog-restore wiring. No
   calibration change. DAC held at 0.5 + bias fraction.
2. **Hardware check**: grounded centres at five fractions, two
   ranges, both channels; confirm residuals are repeatable and
   ≳0.5 codes (below that, not worth tabulating).
3. **Storage + application** (Proposal B minus dialog): settings
   keys, `setBiasCalibrationTable`, conversion-path interpolation.
   Verify with hand-entered knot values via the manual-command field
   or a debug build.
4. **Calibration section 5**: sweep + solve + preview/save, following
   the existing section patterns (raw pedestal centres, absolute
   solve, return-to-list).
5. **Docs**: update `docs/calibration.md` §9 cross-reference;  <!-- done in same commit series -->
   remove the connect-time `offsetLimit` diagnostic log once the
   bias feature ships (or keep behind the existing qDebug).

## 7. Open questions

- Is the residual stable over temperature/time, or does it drift
  like the grounded zero does between sweeps? (If it drifts, section
  5 should be re-runnable standalone — it is, by design.)
- Does the residual depend on the signal level as well as the DAC
  fraction (i.e. is it a pure offset, or does effective gain change
  with bias)? A non-zero voltage point checks this if needed: extend
  section 5 with one non-zero point at extreme fractions.
- Should the bias control show volts or divs? Divs match the DAC
  fraction and the gain-relative semantics; volts match user intent
  ("bias this 3.3 V signal to centre"). Probably volts, clamped to
  ±4 div converted at the current range.
