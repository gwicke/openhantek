# Calibration / ADC zero-offset investigation — Hantek DSO-2150 USB

Date: reverse-engineering of the artefacts in this directory only.
No hardware was available during this investigation; every wire-level
claim below is traced to a named function/address in a shipped binary.
Items that still need on-hardware confirmation are marked **[verify]**.

## TL;DR for the open-source GUI implementer

* There **is** a calibration mechanism, and it is a **single byte**
  (`WORD` in the SDK, only the low byte is ever sent), stored
  **in the device firmware/EZ-USB**, not on the host.
* It is reached through two exported-but-undocumented SDK functions
  `dsoGetCalData` / `dsoSetCalData` (present in both `SDKDLL.dll` and
  the VB `SDK2150.dll`, **absent** from `SDKDLL.h`, the VB `Declare`
  file, and all manuals except one LabVIEW parameter name).
* At USB level it is a vendor control transfer:
  `bmRequestType=0xC2` (get) / `0x42` (set), `bRequest=0xA2`,
  `wValue=0x0060`, `wIndex=0`, 1 data byte.
  A libusb GUI can issue this directly — no Windows driver/IOCTL
  needed. **[verify on hardware: direction byte and `wIndex`]**
* Semantically it is a **zero-level pedestal subtracted in software**
  from rendered codes `< 0xFF`: `code<=cal -> 0`, else `code-cal`.
  It is **not** a signed offset, gain, or per-channel/per-range table.
* The shipped SDK already does the right protective thing on read:
  a returned `0xFF` is treated as "no calibration" and replaced by `0`.
* A safe host-side calibration routine therefore is:
  set both inputs to GND, capture, take the (robust) mean/mode of the
  grounded codes, **clamp to `0..0xFE`**, write via `0xA2`, read back
  and verify. Details and caveats in §6.

---

## 1. Inventory — what was examined

| Artefact | Notes |
|---|---|
| `SDK/VC/DLL/SDKDLL.dll` (== `SDK/VC/VCProject/SDKDLL.dll`, md5 `b19858c4…`) | VC SDK, 123 exports |
| `SDK/VB/DLL/SDK2150.dll` | VB build of same SDK, 121 exports; cal code present, same constants |
| `SDK/VC/VCProject/SDKDLL.h`, `SDK/VB/VBProject/DeclareFunctions.bas` | Public headers — **no `*CalData*`** |
| `SDK/LabVIEW/SDKManual.pdf` | Only manual hint: `dsoGetChannelData(..., int calData) // Calibration Data Offset. Range(0~10)` |
| `SDK/VC/Manual/SDK.doc`, `SDK/VB/Manual/SDKManual.doc` | `sd*` wrappers only; no calibration |
| `SDK/{VC,VB}Project` sample sources | Call `sdGetData/sdSetOffset/…`; never `*CalData*` |
| `Driver/DSO21501.SYS` (VID `04B4`) | EZ-USB loader/reset driver; no data path (see §5) |
| `Driver/DSO21502.sys` (VID `04B5`) | Data driver, `\\.\dso2150-0…3`; IOCTL dispatch reversed in §4 |
| `64bit Driver/*.sys` | Same two drivers rebuilt for amd64/ia64/x86; not separately reversed |
| `Setup.exe` (Wise installer), `Trouble Shooting.chm` | Installer/application payload; CHM has no calibration text. The 8051 firmware **does** ship — embedded in `DSO21501.SYS` as `_loader`/`_firmware` blobs (§5); no standalone `.hex/.bin`, and no FPGA bitstream anywhere in the tree |

Method: `objdump -p/-d`, `strings`, `pdftotext`, Capstone for the
(mis-aligned in objdump) driver dispatch. Addresses below are
`SDKDLL.dll` VAs (`0x1000xxxx`, image base `0x10000000`) unless stated.

## 2. The calibration exports

Export-table entries in `SDKDLL.dll` (ordinal / RVA→target):

```
 ord 5  dsoChannelDataAdjustOffset   0x11cc -> 0x10005eb0   (software helper, §3.2)
 ord62  dsoGetCalData                0x11e0 -> 0x10003260   (§3.1)
 ord63  dsoSetCalData                0x119a -> 0x10003450   (§3.1)
 ord30  dsoGetChannelData            0x11c7 -> 0x10010aa0   (applies cal, §3.3)
 ord34  dsoSetOffset                 0x1159 -> 0x1000f9b0   (NOT calibration, §3.4)
 sdGetData (ord100) -> 0x100155a0, sdSetOffset (ord106) -> 0x10015aa0  (public wrappers)
```

Neither `dsoGetCalData` nor `dsoSetCalData` has an `sd*` wrapper, a
header declaration, or a sample caller. Reconstructed prototypes
from disassembly + call sites (stdcall, returns `WORD` 1/0):

```c
WORD __stdcall dsoGetCalData(WORD DeviceIndex, WORD *pCalByte);
WORD __stdcall dsoSetCalData(WORD DeviceIndex, WORD *pCalByte); // only *pCalByte low byte sent
```

`dsoSetCalData` has **no internal callers** in the DLL — it exists
purely for the (missing) factory/application calibration dialog.
`dsoGetCalData` has exactly three internal callers, all of which
treat the result identically:

```c
dsoGetCalData(dev, &cal);
if (cal == 0xFF) cal = 0;          // 0x100165c4, 0x10016cea, 0x10017d0b
```

Callers: wrapper `sdGetData` (its `dsoGetChannelData` call at
`0x100165fd`), the scroll-data path (`0x10016cd8`), and a third
acquisition path at `0x10017cfa` (export thunk `0x10001005`
neighbourhood; all three then pass the byte as the last argument
to `dsoGetChannelData`).
**`0xFF` is an erased/unprogrammed sentinel** (consistent with an
EEPROM/cypress internal location that was never written, or a
firmware default). Any GUI must do the same `0xFF→0` mapping and
must never *write* `0xFF` as a calibration value (see §6).

## 3. How the SDK uses the byte

### 3.1 Get/Set — `0x10003260` / `0x10003450`

Both functions are thin wrappers over one internal IOCTL helper
(thunk `0x10001055` → `0x100018f0`, which builds an `OVERLAPPED`
structure and calls `DeviceIoControl` via thunk `0x10001122` →
`0x10001830`). The distinguishing constants:

| | `dsoGetCalData` | `dsoSetCalData` |
|---|---|---|
| direction byte (helper arg) | `1` (`-0xc(%ebp)=1`) | `0` |
| `bRequest` | `0xA2` | `0xA2` |
| `wValue` | `0x60` | `0x60` |
| length | `1` | `1` |
| buffer | stack byte → copied to `*pCal` as `WORD` | `*pCal` low byte (`mov (%eax),%cl`) |
| return | `1` ok / `0` fail | `1` ok / `0` fail |

Six functions in the DLL share `bRequest=0xA2` (device address
`wValue=0x000A` get/set, channel level `wValue=0x0008`, cal
`0x0060`) — i.e. `0xA2` is the generic "read/write a device byte
at selector `wValue`" vendor request, **not** a cal-only opcode.
(`sdGetLevel` at `0x100155d8` also uses `0xA2`, length `0x48`.)

Device names are `\\.\dso2150-0..3` (`0x1002e070…`, index→suffix
in helper `0x100015c0`); open access `GENERIC_READ|WRITE (0x40000000)`,
share `2`, `OPEN_EXISTING (3)`.

### 3.2 `dsoChannelDataAdjustOffset(offset, buf)` — `0x10005eb0`

A pure software helper (no I/O, exported but with no internal
callers found): for each of `0x8000` samples,
`buf[i] = (WORD)(buf[i] + 0x80 - (offset & 0xFFFF))`.
This is a *signed* re-centring (±) helper for display code, and is
**not** what the acquisition path uses. Don't confuse it with the
cal byte semantics in §3.3.

### 3.3 Where the byte is applied — `dsoGetChannelData` `0x10010aa0`

Signature (LabVIEW manual, confirmed against stack offsets
`ebp+8…ebp+0x28`):

```c
WORD dsoGetChannelData(WORD dev, WORD ch1Att, WORD ch2Att, WORD posTrig,
                       WORD *ch1, WORD *ch2, ControlStruct *ctl,
                       int ramAddr, int calData);
```

After the bulk fetch (`IOCTL 0x22204E`, §4), every unpack loop
(CH1 ×2 ranges, CH2 ×2 ranges — `0x10011028`, `0x100110ea`,
`0x100111be`, `0x10011365`, …) applies **the same single byte to
both channels**:

```c
if (code <= calData)      out = 0;
else if (code < 0xFF)     out = code - calData;
else                      out = code;        // >=0xFF untouched
```

Consequences worth knowing before designing a routine:

1. **It is a pedestal, not a signed zero offset.** Positive-going
   signal near zero is fine, but a grounded input whose raw mean
   sits *below* the true pin-0 code (noise/undershoot) gets
   clamped to 0 rather than going negative. There is no way to
   represent "raw zero is at code 40, please show −5 counts".
2. **Only codes `< 0xFF` are corrected.** The top of the 8-bit
   range (and, in the interleaved dual-channel format, the other
   channel's samples at `+1`) pass through verbatim. Gain/full-scale
   calibration does not exist anywhere in this SDK.
3. The LabVIEW manual's "Range (0~10)" is the *expected magnitude*
   of the factory trim, not an enforced limit: the stored value is
   a full byte `0x00..0xFE` (with `0xFF` reserved as sentinel), and
   `dsoGetChannelData` will happily subtract up to `0xFE`.
   `ramAddr` is separately range-checked (`≤0x27FF`/`≤0x7FFF`) —
   unrelated to cal.

### 3.4 `sdSetOffset` is not calibration

`dsoSetOffset` (`0x1000f9b0`) computes two bytes from the channel
levers (vertical position `0..255`) and level table, sets bit
`0x20`, and sends them via IOCTL `0x222059`-family vendor writes
(§4). It positions the trace/trigger level. It does not read or
write the cal byte, and the sample programs call it on every knob
move. A GUI implementing calibration must not repurpose it.

### 3.5 No gain calibration exists in the shipped SDK/driver

Exhaustive enumeration of every vendor `bRequest` the DLLs emit
(all `movb $imm` sites feeding the `0x222059` IOCTL helper, VC and
VB builds identical):

| bRequest | Selector / use | Calibration? |
|---|---|---|
| `0xA2` | `wValue=0x000A` device address get/set | no |
| `0xA2` | `wValue=0x0008` `dso{Get,Set}ChannelLevel` (caller-length buffer; vertical level table) | no — runtime level, not a trim |
| `0xA2` | `wValue=0x0060` cal byte get/set (§3.1) | **zero offset only** |
| `0xB2` | internal helper `0x10001a30` (10-byte block) | no |
| `0xB3` | internal helper `0x10001bd0` | no |
| `0xB4` | `dsoSetOffset` lever/level bytes (§3.4) | no |
| `0xB5` + payload bytes (`0xFB/0xF7/…`) | `dsoSetVoltageAndCoupling{First,Second}` — V/div attenuator + AC/DC coupling selection | no — runtime range switching, not stored trim |

And in the data path (`dsoGetChannelData`, §3.3) the fetched
codes are only ever clamped/subtracted by the cal byte — there is
no multiply/divide (gain) step anywhere in the unpack loops, and
no `gain`/`full-scale` string or export in either DLL or driver.
So: **zero-offset (pedestal) calibration only; no gain, linearity,
or per-range calibration is implemented by the shipped software**
(and a GUI-side gain correction would have to be invented and
stored host-side, as the device exposes no register for it — an
undocumented firmware selector the SDK never uses cannot be ruled
out from these artefacts, but there is no evidence for one).

## 4. Driver and USB wire format (`DSO21502.sys`, VID 04B5)

Dispatch (function at VA `0x10c94`, Capstone-verified):

* `IOCTL 0x222059` (`CTL_CODE(0x22, 0x816, METHOD_BUFFERED, FILE_ANY_ACCESS)`)
  → `0x10f17` → transfer helper `0x111f4`.
* Helper requires input length `== 10` (`cmp [eax+8],0xa`), else
  `STATUS_INVALID_PARAMETER (0xC000000D)`.
* Input layout (SDK builds it at `ebp-0x34`, driver reads `ebx`):

```
 offset 0  u8   direction selector: byte==0 -> URB bulk type 2, else 3
 offset 1  u8   endpoint/index part A (SDK: 2)
 offset 2  u8   endpoint/index part B (SDK: 0)   -> combined at 0x11246:
                  idx = ([1]<<2 | [2]) - 4, must be <=7, jump table
                  [0x11262,0x11266,0x1126a,0x1126e,0x11272,0x11276,0x1127a,0x1127e]
                  = URB Function 0x17..0x20 (vendor class requests)
 offset 3  u8   unused by SDK cal path (padding)
 offset 4  u8   bRequest            = 0xA2
 offset 6  u16  wValue              = 0x0060
 offset 8  u16  wIndex / wLength selector = 0
```

* URB (`_URB_CONTROL_VENDOR_OR_CLASS_REQUEST`, size `0x50`, function
  `0x17` for idx 0) fields set at `0x11280`: `+0x14` = type (2/3),
  `+0x18` = transfer length (`[edi+4]` of the I/O stack location =
  output length, here 1), `+0x20` = transfer buffer pointer,
  SetupPacket `+0x49` = bRequest, `+0x4A` = wValue, `+0x4C` = wIndex.
  `bmRequestType` (`+0x48`) is **never written** in this helper —
  it stays whatever `ExAllocatePool` left… in practice the EZ-USB
  sample framework's URB template; **[verify] on the wire** whether
  the firmware sees `0xC2/0x42` (vendor, device-to-host/host-to-device)
  as expected. This is the one genuinely uncertain byte.
* Result length is written back to the I/O stack location
  (`[edi+0x1c]`) and the SDK copies `length` bytes out.

For a libusb GUI the equivalent is one control transfer:

```c
// read:  libusb_control_transfer(h, 0xC2, 0xA2, 0x0060, 0, buf, 1, timeout);
// write: libusb_control_transfer(h, 0x42, 0xA2, 0x0060, 0, buf, 1, timeout);  // bmRequestType [verify]
```

End points/descriptors (from `dso2150usb.inf`): VID `04B4` PID
`2150` = loader driver (`DSO21501`), VID `04B5` PID `2150` = data
driver (`DSO21502`). Only `04B5` serves `0x222059`. Data acquisition
uses bulk/isochronous IOCTLs `0x22204E` (start/read) and `0x222051`
(read) in the same dispatch — the cal request is control-endpoint
only and does not interfere with streaming.

## 5. Firmware — where the cal byte lives, and whether it could be patched

The full 8051 firmware ships embedded in the loader driver
`DSO21501.SYS` (VID `04B4` personality). `_Ezusb_StartDevice`
(`0x1054c`) performs the classic two-stage EZ-USB boot:
`_Ezusb_8051Reset(1)` (`0xA0`→`0x7F92` CPUCS) →
`_Ezusb_DownloadIntelHex(_loader)` (`0x12898`) →
reset toggle → `_Ezusb_DownloadIntelHex(_firmware)` (`0x108a0`) →
reset, after which the device re-enumerates as VID `04B5` under
`DSO21502.sys`. `_Ezusb_DownloadIntelHex` (`0x10794`) parses
22-byte records (`len, addr16, flags, data[≤16]`) and writes each
chunk twice: vendor `0xA3` (internal RAM, addr ≤ `0x1B3F`) while
held in reset, then `0xA0` (external RAM) for the same address.

| Blob | Records | Data bytes | Span |
|---|---|---|---|
| `_loader` | 59 | 792 | `0x0000–0x0404` (reset `LJMP 0x037F`) |
| `_firmware` | 371 | 4,620 | `0x0000–0x127A` (reset `LJMP 0x0080`) |

Calibration-relevant implications:

* **The cal byte is firmware state, nothing more.** The entire
  `0xA2/0x60` get/set handling (§§3–4) is implemented by this
  4.6 KB 8051 image; there is no FPGA/CPLD bitstream anywhere in
  the drivers, DLLs, or `Setup.exe` (no Xilinx/Altera/Lattice
  magic, and 4.6 KB is far too small for a bitstream anyway).
  Acquisition, trigger and bulk streaming likewise live in the
  8051 — the analog front end does the rest.
* **Persistence is still the open question.** Firmware is
  RAM-resident and re-uploaded on every plug-in, so whatever
  backing store the `0xA2/0x60` byte has (8051 RAM vs an I2C
  EEPROM) is decided inside this image.
  `dsoSetCalData` has no read-back-after-write in any shipped
  code path, so treat survival across power-cycle as unproven
  **[verify]** on hardware (write, power-cycle, re-read).
* **Modifiability (calibration angle only).** The boot is
  unsigned and unchecked — records can be extracted, patched,
  and re-emitted (or steps 1–5 replayed from a libusb GUI),
  and `DSO21502.sys` even exposes a generic RAM-write
  (`_Ezusb_AnchorDownload`, 64-byte `0xA0` chunks, IOCTL
  `0x22206D`) that the SDK never calls. So in principle the
  firmware's handling of the cal byte (e.g. signed offsets,
  per-channel bytes) *could* be patched — but that means
  reverse-engineering ~4.6 KB of unsymbolled 8051, gains
  nothing over host-side correction in a GUI (§6), and any
  patch evaporates at unplug. Not recommended as a calibration
  strategy; noted only because the path is provably open.
* There is no other calibration-related vendor request: the six
  `0xA2` users are device-address (×2), channel-level (×2),
  cal (×2), and `sdGetLevel`'s long read; `0xA0` is used for bulk
  control writes (offsets/trigger, URB type 3). No gain, linearity,
  or per-range commands exist in the DLLs or drivers searched.

## 6. Recommended calibration routine for an open-source GUI

Goal: choose the single pedestal byte so a grounded input renders
at code 0, per §3.3 semantics. Both channels share the byte, and it
is applied regardless of V/div — so calibrate once, at the most
sensitive range, and accept the compromise (this matches the
factory design: one trim byte for the unit).

```
1. Prompt user: disconnect inputs / fit GND leads. Confirm.
2. Configure: DC coupling, 1 V/div (or highest sensitivity in use),
   lever centred, both channels enabled, filter whatever the GUI
   normally uses (record it). Trigger: software/free-run (the SDK
   wrappers' sdForceTrigger path is the model).
3. Acquire N>=16 frames of raw (pre-pedestal) codes
   (a libusb GUI reads raw codes before any pedestal; if your
   path already subtracts the stored byte, use the
   zero-then-measure flow in the notes below).
4. For each channel compute a robust centre of the grounded
   distribution: median is safest (noise + hum); mean after
   outlier rejection is fine. Take c = max(ch1Centre, ch2Centre)
   (single shared byte; the larger pedestal wins, the other
   channel will clamp slightly — preferable to a positive bias).
5. candidate = clamp(round(c), 0, 0xFE)     // 0xFF is the sentinel, never write it
   If candidate > 0x7F: warn — this is far outside the documented
   0..10 factory range; likely a real hardware fault or a signal
   still connected. Offer abort.
6. Write: vendor set 0xA2/0x0060 with candidate. Read back with
   get; require equality, else report failure and do not save.
7. Re-acquire grounded frames through the normal path; verify
   rendered mean ≈ 0 (exactly 0 for most samples) and that a
   known small DC source (e.g. probe-compensator 1 kHz / a flea
   battery via divider) is not visibly shifted beyond 1–2 counts.
8. Persist GUI-side too: store {value, date, V/div, coupling,
   firmware USB VID/PID} in the GUI config, and on connect do a
   get+compare, warning on mismatch. (Hedge against §5's unknown
   persistence.)
```

Notes / pitfalls:

* **Raw vs corrected data.** Everything above assumes the GUI can
  see codes *before* the §3.3 subtraction. If the GUI instead
  reuses an existing `dsoGetChannelData`-equivalent that already
  subtracts the stored byte, then step 4 must use
  `centre = rawCentreBeforeSubtraction`, i.e. add the currently
  stored byte back to the rendered codes `< 0xFF` first — or,
  cleaner, calibrate from a deliberately zeroed byte: save old
  value, write `0`, measure, write candidate, restore-on-abort.
  Prefer the zero-then-measure flow; it is self-consistent
  regardless of where the GUI applies the pedestal.
* **Clamping asymmetry (§3.3).** After calibration, sub-zero noise
  excursion on a grounded input reads 0, not negative. Don't try
  to compensate by biasing the byte low — that trades
  a positive DC bias on real signals. The factory behaviour
  (`0..10`) suggests they trimmed to just kill the visible offset.
* **One byte, both channels, all ranges.** If the two channels'
  grounded centres differ by more than ~4 counts, report it; the
  hardware model cannot fix it and the user should know.
* **Never write `0xFF`, never write while streaming.** Stop
  acquisition, do the control transfer, restart. And read the
  old value first so an abort path can restore it.
* Suggested GUI UX: a single "Calibrate zero" button (with the
  §6.1 prompt), the measured centres, the computed candidate,
  old→new values, and a "restore previous" button. No
  per-channel or percentage calibration controls — the device
  cannot honour them.

## 7. Open questions to settle on hardware

1. `bmRequestType` on the wire for `0xA2` get/set (`0xC2/0x42`?) and
   whether `wIndex` must be 0. (USB capture vs the Windows stack,
   or trial-and-error with libusb — a NAK/stall on wrong direction
   is harmless and diagnosable.)
2. Persistence of the `0xA2/0x60` byte across USB reset and power
   cycle (§5).
3. Factory-typical values on real units (is `0xFF` common on
   uncalibrated/second-hand units? distribution of the “0~10”?).
4. Whether firmware applies the byte to codes `≥0xFF` differently
   than the SDK does (the SDK leaves them; firmware behaviour is
   invisible from this tree).

## Appendix — key addresses

```
SDKDLL.dll (VC; VB differs only in layout, same constants):
  dsoGetCalData            0x10003260   (bRequest 0xA2, wValue 0x60, len 1, dir=1)
  dsoSetCalData            0x10003450   (dir=0, stores low byte only)
  shared IOCTL helper      0x100018f0  -> DeviceIoControl 0x222059, 10-byte input
  device-name helper       0x100015c0  (\\.\dso2150-0..3)
  dsoGetChannelData        0x10010aa0   (cal subtraction/clamp at 0x10011028 ff.)
  dsoChannelDataAdjustOffset 0x10005eb0 (software ± helper, unused internally)
  0xFF->0 sentinel mapping 0x100165c4, 0x10016cea, 0x10017d0b

DSO21502.sys (.text VA = fileoff + 0x10000):
  IOCTL dispatch           0x10c94     (0x222059 -> 0x10f17 -> 0x111f4)
  vendor transfer helper   0x111f4     (10-byte input, URB func 0x17.., SetupPacket +0x48)
  jump table               0x112de     (8 entries -> 0x11262..0x1127e)
```

## 8. Implementation plan (OpenHantek, DSO-2150)

Status at time of writing: **implemented and hardware-tested**
(`ControlCalData`, host-side pedestal, measurement + modal dialog,
per-unit host persistence). Hardware findings so far: the `0xA2/0x60`
get/set works, the device byte **persists across restart** (§7.2
closed — it survives in the device), and the candidate is the
grounded centre measured **relative to the currently applied
byte** (`candidate = oldCal + centre − renderedZeroCode`, where
renderedZeroCode is `offsetReal·255` at the *current* user
settings (measurement never changes gain/offset/coupling — the
raw-code zero is configuration-dependent, and transferring a
centre measured at forced settings introduces several codes of
error; the relative form must also not add `oldCal`, since the
collected codes are raw pre-pedestal);
a centre of ~135 with stock byte 5 rendered µV-near-zero, so the
correct candidate stays ≈5 — absolute `centre−0x80` overshot to 7
and worsened the offset to −50/−12 mV). §8.6 items
remaining: bmRequestType on the wire (§7.1, works with our
`0xC2/0x42` construction), double-subtraction (§7.4 — our host-side
subtraction with a small byte renders correctly, so firmware does
not also apply it), serial string presence.
Relevant existing code, verified against this tree:

* The wire primitives already exist and match §4 exactly:
  `Hantek::ControlCode::CONTROL_VALUE = 0xa2`
  (`openhantek/src/hantekprotocol/controlcode.h`) and
  `Hantek::ControlValue::VALUE_FASTRATECALIBRATION = 0x60`
  (`controlvalue.h`, constant already defined for the 2250/5200
  fast-rate use, **never emitted today**). `USBDevice::controlRead`
  / `controlWrite` (`usb/usbdevice.h`) are templates over
  `ControlCommand` that already build
  `bmRequestType = VENDOR|IN/OUT`, `bRequest = code`, `wValue = value`,
  `wIndex = 0` — i.e. precisely the `0xC2/0x42, 0xA2, 0x0060, 0` transfer
  of §4 (the still-unverified byte, §7.1, is therefore inherited for
  free and needs one on-hardware confirmation for the 2150).
* OpenHantek does **not** implement the SDK's §3.3 pedestal today:
  `HantekDsoControl::convertRawDataToSamples` (8-bit path,
  `hantekdsocontrol.cpp`) maps raw codes straight through
  `(code/limit - offsetReal) * gainStep` with no `cal` subtraction.
  Writing the device byte alone would therefore be a **no-op in this
  GUI** unless §7.4 resolves in our favour (firmware applies it).
  The plan below implements the §3.3 semantics host-side, gated to
  the 2150, so calibration works regardless of §7.4's answer.
* Device selection is static: `main.cpp` picks one device at startup
  and quits on `deviceDisconnected`. "Greyed out unless a DSO-2150 is
  connected" is thus a construction-time enable/disable in
  `MainWindow`, not dynamic hot-plug handling. (`USBDevice::isConnected`
  still checked defensively in the control slots, as elsewhere.)
* `HantekDsoControl` runs in its own thread (`main.cpp`); the dialog
  lives on the GUI thread. All device access must go through queued
  slots/signals on `HantekDsoControl` — the dialog never touches
  `USBDevice` directly. Calibration also requires acquisition stopped
  (§6: never write while streaming), via existing `enableSampling`.

### 8.1 Protocol layer

1. `controlStructs.{h,cpp}`: add `ControlCalData : ControlCommand`
   modelled on `ControlGetLimits` — ctor sets
   `code = CONTROL_VALUE`, `value = 0x60`, 1 data byte;
   `uint8_t getCalData()` returns `data()[0]` (applying the §2
   `0xFF -> 0` sentinel mapping on read), `setCalData(uint8_t)` clamps
   to `0..0xFE` (never writes `0xFF`).
2. `controlvalue.h`: extend the `VALUE_FASTRATECALIBRATION` doc to
   note the DSO-2150 zero-offset use of selector `0x60` (§3.3);
   no new enum value needed.
3. Register the command in `ModelDSO2150::applyRequirements`
   (`addCommand(new ControlCalData(), false)`) so the
   `control[]` table in `HantekDsoControl` can address it.
   Gate: only the 2150 registers it — the feature flag for the menu
   item and matcher is `ModelDSO2150::ID == device->getModel()->ID`,
   consistent with the existing `ModelDSO6022BE::ID` special case in
   `convertRawDataToSamples`.

### 8.2 Control layer (`HantekDsoControl`, control thread)

Add slots (queued from the dialog), following the established
`setOffset`/`retrieveChannelLevelData` patterns (`isConnected` guard,
`Dso::ErrorCode` return, `controlRead`/`controlWrite`):

* `Dso::ErrorCode getCalData(uint8_t &cal)` — control-read `0x60`,
  sentinel-map `0xFF -> 0`, cache in `controlsettings` (new field,
  e.g. `uint8_t calData = 0` + `bool calDataValid`).
* `Dso::ErrorCode setCalData(uint8_t cal)` — reject `0xFF`,
  control-write, read back and require equality (§6 step 6),
  update the cache only on verified read-back.
* `Dso::ErrorCode calibrateZero()` (or a `measureGrounded()` +
  explicit write, see §8.3) — orchestrates §6 on the control thread:
  snapshot old cal, `enableSampling(false)`, write `0`
  (zero-then-measure, per §6 notes) **or** read raw frames, configure
  DC coupling / most sensitive gain (0.08 V/div → gain index 0 in
  `ModelDSO2150`), software trigger, both channels used; acquire
  ≥16 frames via the existing force-trigger/capture path; robust
  per-channel centre (median); `candidate = clamp(round(max(c1,c2)), 0, 0xFE)`;
  warn-and-abort if `candidate > 0x7F` or `|c1-c2| > 4`; write candidate,
  read back, verify; restore previous acquisition settings and resume
  sampling if it was on; on any failure restore the old byte.
  Statistics must be computed from **raw codes** (`rawData`) before
  gain/offset conversion — expose the raw-frame hook inside the
  control class rather than trying to invert the rendered volts.

### 8.3 Applying the pedestal (host-side, §3.3 semantics)

In `convertRawDataToSamples`, 8-bit non-fast-rate path, for the
2150 only: before the existing conversion, transform each raw code
`code` with the cached `cal` exactly as `dsoGetChannelData` does:

```c
code = (code <= cal || code >= 0xFF) ? (code >= 0xFF ? code : 0) : code - cal;
```

(separate handling for the two branches above: `<0xFF` → clamp/subtract,
`>=0xFF` → untouched, per §3.3.)
Fetch/refresh the cached byte at connect time (next to
`retrieveChannelLevelData`) and after every successful `setCalData`.
Note in code that this duplicates SDK behaviour on purpose (§8
header) and is removable if §7.4 shows the firmware already applies
it — to be settled on hardware **before** enabling the menu item by
default (double-subtraction would be worse than none).

### 8.4 GUI

* `mainwindow.ui` + `mainwindow.cpp`: add `actionCalibration` to
  `menuOscilloscope` (after Settings, before the separator/Sampling).
  In `MainWindow` ctor:
  `ui->actionCalibration->setEnabled(device model ID == ModelDSO2150::ID)`
  — greyed out for every other device and, trivially, when no 2150
  is connected (the app only constructs `MainWindow` with a selected
  device). Icon via `iconFont` like the neighbouring actions.
* New `CalibrationDialog` (`configdialog/`-style, or a small dialog
  class registered in `CMakeLists.txt`): shows current device cal
  byte (fetched on open), the §6.1 grounded-inputs prompt, measured
  per-channel centres, computed candidate, old → new, and
  Calibrate / Restore-previous / Cancel buttons. All device work via
  queued calls to the §8.2 slots; results delivered via signals.
  On "restore" it re-writes the byte read at dialog open.

### 8.5 Persistence (§6 step 8, §5 unknown)

Store calibration host-side in `DsoSettings` (QSettings, next to
existing scope settings), keyed per physical unit — **not** one
global value — because the device-side byte's persistence across a
power-cycle is unproven (§5, §7.2: it may live in 8051 RAM rather
than an I2C EEPROM, and the firmware is re-uploaded on every plug
in). If the on-hardware test (§8.6.2) shows it *does* survive, the
host copy is merely a backup/audit record; until then it is the
source of truth and the device byte must be re-applied
(user-confirmed, never silently at startup) after a mismatch.

Keying, in order of preference:

1. **USB iSerialNumber string** (descriptor index from
   `libusb_get_device_descriptor`), if the 2150 exposes one —
   `[verify]`: nothing in this tree reads a serial today, and the
   `0xFF` sentinel (§2) suggests at least some storage is
   unprogrammed on some units. `RawDevicesListModel` already has a
   `readUSBdescriptor()` helper pattern to reuse after
   `libusb_open`. Note the EZ-USB re-enumerates VID `04B4 -> 04B5`
   when firmware loads, so read the serial **after** firmware upload
   (in `USBDevice::connectDevice` / `HantekDsoControl`, not during
   device selection).
2. **Fallback when there is no serial:** composite of model ID +
   VID/PID + the firmware `VALUE_DEVICEADDRESS` byte (`0xA2/0x0a`,
   §8.1's sibling selector — a 1-byte *device address*, not a
   serial, see `controlvalue.h`; useful only as a tiebreak), plus
   **the topology port-path ID we already compute**
   (`USBDevice::computeUSBdeviceID` = `libusb_get_port_numbers`,
   `usbdevice.cpp`) under a clearly-labelled `unmanaged:<portpath>`
   key. That ID identifies *where* the unit is plugged in, not
   *which* unit it is: two 2150s swapped between ports would swap
   keys. Acceptable as a single-scope convenience (the common case
   is one scope on one machine), but the dialog/settings text must
   say so, and a key collision on connect (device byte disagrees
   with the stored value) must warn rather than overwrite.

Per-unit record: `{cal, date, V/div, coupling, VID/PID, serial-or-
portpath-key}` under a `calibration/<key>` QSettings group. On
connect for the 2150: `getCalData`, look up by serial (else
port-path), compare — warn (status message, not a modal) on
mismatch or on the `0xFF` sentinel, and offer re-apply.

### 8.6 Verification (§7 items, on hardware)

1. Wire check (§7.1): `0xA2` get with `0xC2` returns 1 byte; set with
   `0x42` succeeds, read-back matches. (Manual-command status-bar
   field can be used for the first trial:
   `send control a2 60 <byte>`.)
2. Persistence (§7.2): write, power-cycle, re-read.
3. Double-subtraction check (§7.4/§8.3): with cal ≠ 0, compare
   grounded raw codes with/without host-side subtraction before
   shipping the host-side application; disable §8.3 if firmware
   already applies it.
4. End-to-end: grounded centre renders at 0 (all/most samples),
   small DC source unshifted beyond 1–2 counts, abort path restores
   previous byte, menu item disabled on a non-2150 model.

Suggested commit granularity: (a) `ControlCalData` + 2150 registration
+ GUI-side read/write slots (no behaviour change), (b) host-side
pedestal in `convertRawDataToSamples` behind the 2150 gate,
(c) menu action + `CalibrationDialog` + settings persistence.

## 9. Per-range host-side calibration (zero + gain)

Hardware observation (real DSO-2150): the device byte is a single
shared pedestal for both channels (§§3.3, on-device), but the
*rendered* zero shifts by several codes across V/div ranges, and
non-zero readings deviate strongly per range. The firmware byte
cannot express any of that. Host-side per-`(channel, gainId)`
correction is therefore stored instead/additionally, in code
space before the volts conversion:

```
code' = a[ch][gainId] * code + b[ch][gainId]      // then existing (code'/255 - offsetReal)*gainStep
```

with `a`/`b` defaulting to identity wherever nothing was measured.
2150 ranges (gainSteps V/div): 0.08, 0.16, 0.40, 0.80, 1.6, 4, 8,
16, 40 → 18 `(a,b)` pairs. Full-screen approx = 8·gainSteps
(±4·gainSteps about centre).

### 9.1 Are zero and gain orthogonal?

In code space, yes — an affine map is two parameters, and any
`(a,b)` pair acts independently per range. Three couplings in
practice, all handled by measuring in code space per range:

1. **Offset DAC.** `setOffset` programs a per-`(channel,gain)`
   `ControlSetOffset` value from the device's offset-limit table
   (`HantekDsoControl::setOffset`), and `convertRawDataToSamples`
   subtracts `offsetReal` in volts. The DAC shifts the analog
   zero, so the raw-code centre depends on the offset position —
   the bug behind the earlier wrong candidates. Measuring `b` at
   a fixed, centred offset (0.5) and applying the correction in
   code space *before* the `offsetReal` subtraction makes `b`
   offset-invariant by construction (the DAC shift is then
   accounted where it already is: in `offsetReal`).
2. **Clipping.** Codes saturate at 0/255 (and the pedestal clamps
   below `cal`). A calibration point must sit inside the
   measurable window with margin — target ≈ ±3 divs, never at
   the rail — or the median is a rail value, not a measurement.
3. **Gain-step relays.** Below-1 V / below-100 mV coupling relays
   (`ControlSetRelays` in `setGain`) change the analog path per
   range, which is exactly why zero and gain both move per range
   and must be stored per range rather than derived from one
   master trim.

So: measure `b` (zero) and `a` (gain) per `(channel, gainId)`,
zero first at each range (it pins `b`), then one non-zero point
pins `a` given `b`. Two points per range fully determine the
affine map; extra points only add least-squares robustness.

### 9.2 Procedure (loop over ranges, one voltage per covering set)

```
1. Zero pass (existing dialog flow, extended): at each gainId,
   centred offset, grounded input → median raw code → b.
   (Per channel; the shared device byte can stay at its factory
   value throughout — host-side b absorbs the residual. Optionally
   zero the device byte for measurement purity, restoring after;
   not required since b is measured relative to what is applied.)
2. For each calibration voltage V in a covering set
   (e.g. ±0.3, ±3, ±30 V — user-dialled from a stable source,
   value entered/confirmed against a multimeter):
   for each gainId whose ±4·gainSteps window covers V with
   margin (|V| <= 3·gainSteps):
       set gain, offset centred, DC; apply V; user presses
       "Stable — measure"; collect N frames; median code m;
       a = ((V/gainStep + offsetReal·255 ...) solved in code
           space: code_zero + (m - code_zero) * a = ideal code
           for V at this gain) — i.e. a from the two-point form
           a = (ideal(V) - ideal(0)) / (m(V) - m(0)).
   A single V thus calibrates every range that can display it,
   matching the user's covering-set idea.
3. Negative voltages: repeat with -V if the source allows
   (verifies symmetry / detects even-order error the affine map
   cannot fix — report, don't fit, unless a quadratic term is
   added later).
4. Store all (a,b) per unit key (serial / unmanaged composite as
   §8.5) in DsoSettings under calibration/<key>/gain/<ch>/<id>.
   Apply at measurement time in convertRawDataToSamples, only
   where measured; identity elsewhere.
5. Verify pass: re-acquire each V at one range, check rendered
   mean ≈ V within 1-2 codes; report residuals in the dialog.
```

Notes: input loading (scope 1 MΩ vs meter 10 MΩ) matters if the
source impedance is high — measure V with the meter connected
through a tee at the scope input, or note the caveat in the
dialog. Settle time after gain/voltage changes: discard the
first frames. Export correction: decide whether exporters see
raw or corrected volts (pipeline order in `main.cpp`: a
correction `Processor` placed before `samplesToExportRaw`
exports corrected; after, raw — recommend corrected-by-default
with the raw option left to a future toggle).
