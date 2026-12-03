# ShengHidInput

sheng touch input through IOHIDDevice.

used by the sheng touch path.

Build and interface details: [documentation](https://unixnu.com/drivers/sheng-hid-input). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).

The legacy builder is limited to arm64 iOS 17 / IOHIDFamily 2031.120.4.
For arm64e source-interface compilation, use UniXNU's
`scripts/build-sheng-source-drivers.py`. It selects `IOHIDDevice.h`, uses the
report-type enum and omits the legacy virtual-table edge-event patch.
The generated report distinguishes compilation from family linking and device
qualification; HID startup and edge gestures remain pending.
See the [migration procedure](https://unixnu.com/porting/migration#source-drivers).

On macOS, the independent Focus Pen uses
`DigitizerCollectionDispatch=false` before HID startup. IOHIDFamily's
single-transducer path carries tip pressure and maps Tip Switch to the primary
pointer button. The separate multi-finger device keeps collection dispatch.
The sp7 device delivered nonzero SPI pressure but its collection-dispatched
desktop tablet events had zero pressure; this revised pen path still requires
matching-image validation of application clicks, pressure and release.


The sp9 follow-up retains a stable PMIC identity only while Apple's native
pairing record still identifies that exact peer. It remembers that paired
address across app launches; a different nonzero PMIC identity replaces it.
PMIC zero-address snapshots no longer tear down a paired pen's connection.
Pairing consent still reads the unmodified fresh power snapshot and never
uses the retained identity. The app checks the exact-address M80p BLE HID
registry service, independently of whether this app requested a connection.
It keeps its owned BLE client on HID attachment, shows the pending phase
between rate-limited requests, and starts bounded reconnect windows for an
already paired peer. The independent Pen publishes DigitizerTipThreshold=0
on the device and HIDEventServiceProperties so real nonzero contact can click
without the target service's observed default 75-percent threshold. Pressure
and range gating, explicit release and the separate touch screen remain.
sp8 booted successfully, but its actual DriverKit Digitizer collectionDispatch
was still true despite the device false property. This property alone does
not prove single-transducer dispatch or restored desktop pressure. sp9 still
requires matching-image application pressure/click evidence.


sp10 addresses the user-confirmed sp9 undock failure: native BluetoothManager
paired can disappear while the exact BLE HID remains. The app latches an
already confirmed peer identity for its session and also accepts that peer's
exact attached HID when restoring the saved identity. Zero PMIC address no
longer cancels that active peer. New consent continues to require live PMIC.
For macOS compatibility, a separate standard Mouse HID named Sheng Focus Pen
Contact reports only primary-button transitions with zero relative motion.
It is fed by the same serialized production Pen report: successful absolute
coordinate delivery, in-range, real tip-down and nonzero bounded BLE pressure
are all required. Hover never presses it; pressure/coordinate loss and explicit
release send button-up. The original Pen descriptor and pressure reports stay
available. This supplies native pointer clicking without relying on the
DriverKit collection parent's pressure or the ineffective device threshold.
It does not establish pressure-sensitive tablet drawing, which remains pending.


sp11 follows the user's sp10 confirmation of pressure and clicking, with no
dragging. The contact service now reports 16-bit absolute X/Y and primary
button together. Movement while held emits a new report even when the button
is unchanged; stationary duplicate samples are suppressed. Hover stays up.
Range loss releases at the last valid coordinate rather than jumping to zero.
The matched 26C5035r HIDDriverKit contains parsePointerElement and
handleAbsolutePointerReport, including Button-page and GenericDesktop X/Y
processing. Original Pen pressure reports remain. Real application dragging
and scrolling still require matching-image validation.


The first barrel key (BLE Page Down, flag bit 2) provides explicit page-scroll
mode while the pen is in range. Absolute position and a signed relative Wheel
share the companion report. Vertical motion accumulates in normalized units
and emits bounded wheel steps; entering/leaving the mode resets the remainder.
The companion primary button and original Pen tip/barrel/pressure are released
in scroll mode to avoid drawing, selection or a context menu while scrolling.
Releasing the key restores ordinary real-pressure drag/drawing. Range loss
clears scroll state. This key mode preserves normal pen drawing semantics.

## Adjustable motion in Xiaomi Pen 0.3

The controls page stores scroll speed from 25 to 200 percent; 100 percent is
sp11's original displacement ratio and the default is 50 percent. The bounded
`kern.unixnu_pen_motion` integer contains speed in bits 0..7 and stabilization
0..3 in bits 8..9. It is a local user preference, grants no input access, and
rejects unknown bits and out-of-range speeds. The app saves only successful
changes and reapplies them on menu launch. Older kernels show disabled controls.

The macOS Pen and its companion receive one shared filtered coordinate. The
integer One Euro filter uses measured sample intervals, 1 Hz derivative
smoothing, minimum cutoffs of 12/6/3 Hz, and 0.002 Hz per HID-unit/s of speed.
Range loss, a gap over 100 ms and strength changes reset history. Pressure and
button transitions remain immediate and unfiltered. Disabling stabilization
preserves raw coordinates. These are initial engineering defaults, not panel
noise measurements or a physical calibration.

Scroll mode freezes both services' cursor at the entry position, uses a
48-unit spatial hysteresis and a fractional displacement accumulator, and
caps a report at eight wheel steps without queued excess. Mode/range loss,
a gap over 100 ms or settings changes reanchor without scrolling. Slowly
accumulated travel is preserved; no per-frame minimum displacement is imposed.
Wheel steps still pass through macOS and application scrolling behavior.

Reference: [Casiez et al., CHI 2012](https://gery.casiez.net/publications/CHI2012-casiez.pdf).
ASan/UBSan synthetic replays in `scripts/pen/tests/motion.cpp` cover stationary
noise, variable-rate fast movement, slow scrolling, speed ratios, bounds and
reentry. Their output is not physical writing, latency or jitter validation.

## Application 0.4 input ownership and idle work

Each side key selects scroll, native Page Down/Up, or disabled. The pressure
service applies Apple's per-service UserKeyMapping API only to the M80p BLE
keyboard service (VID 0x22, PID 0x4d80, keyboard usage in DeviceUsagePairs).
Scroll/disabled maps that key to keyboard usage zero; page mode leaves its
native event. Other key mappings are retained. The bridge acknowledges the
exact applied options only after mapping readback agrees. The kernel emits
custom scroll only with that acknowledgement, and suppresses pen barrel bits
for these separately assigned keys. Held keys defer mapping changes until
release. Graceful service exit restores its prior mapping if nobody changed it.
There is no global keyboard remap, event tap, exclusive capture or synthetic
page-key injection. Reference: Apple TN2450.

The speed control is now a 0..50 scale, not the old percentage label. It has
0.01 increments, a numeric field, a separate direction choice, and reserves
half the slider for 0..1. Zero stops scroll. Nonzero gain spans approximately
1..50 percent of the old wheel ratio, so even the smallest setting can emit
one integral wheel step within one full panel traversal. Native wheel steps
remain discrete; this is not a fractional-pixel touchpad scroll path. The
default is speed 10 with balanced stabilization, key A scroll, key B native
Page Up. New settings use a versioned preference; old 25..200-percent writes
are accepted through a capped compatibility conversion.

Hidden connected UI polls at most once per five seconds, unavailable input
once per two seconds, and active connection attempts once per second. Native
BLE delegates reset the schedule on state changes. Hidden controls are never
refreshed; unchanged visible values and menu strings do not trigger setters.
HID lookup matches this model before fetching only transport/address, and
reuses attachment within a tick instead of serializing every HID descriptor.
The root service narrows value callbacks to keyboard elements, skips duplicate
zero pressure, refreshes steady nonzero pressure every 100 ms, and submits
changes/zero release immediately. Event callbacks remain live while its
run-loop timeout is one second. Health output is one second while receiving
input and three seconds while idle. Per-service mapping is refreshed only on
arrival/config change or bounded retry. A process-cached authorization denial
causes orderly exit after 30 seconds, allowing launchd's existing throttle to
start a process that reads the user's current permission. It never writes TCC.

Source compile and replay results are distinct from live conflict/CPU results.
