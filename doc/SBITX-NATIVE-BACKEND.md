# Native sBitx backend — implementation notes

Development branch: `v1.2.1-pre`; target radio: `ashtwv01`.

## Hardware independence

The goal is to operate an sBitx board directly from rrserver, without
running the stock sBitx GUI/process, Hamlib, an external CAT daemon, or
a browser. Hardware-specific clock control belongs to the native sBitx owner; hardware
resources such as GPIO lines, filter selectors, codec endpoints and control
signals must be exposed as graph blocks. The backend must create the actual
attached hardware endpoints in the graph, not ask the operator to rediscover
or manually add the AudioInjector card.

**Initial sBitx auto-plumb is permitted only after successful hardware
ownership verification.** Ownership means a real acquired/held device lease,
not a device path existing or a process-name check. On first provisioning,
the confirmed owner may connect the sBitx receive path to the matching
graph-owned audio and control blocks. It must never create a TX/PTT
authorization, wire unrelated server cards, overwrite an existing graph
layout/wires or silently reconnect a cable intentionally removed by the
operator. Once configured, the operator controls wiring; there is no
general-purpose server audio autoplumber. GPIO and filter resources should
be visible, individually addressable blocks; board-safe relay sequencing
is explicit and must not be bypassed by auto-wiring.

**Current implementation:** `backend=sbitx` validates the explicit
I2C path, ALSA card/device and receive clock profile. When the backend
initializes, it registers one physical combined capture/playback card
for the server routing graph using the exact card ID and configured sample
rate. On first-boot default graph provisioning only, the graph synthesizes
the card node without creating any cables. Later explicit graph applies
do not recreate intentionally removed hardware blocks.
The sBitx backend worker now claims the configured Si5351 hardware,
initializes CLK1/CLK2 and supports VFO A frequency retuning. Its
worker now reports real RX frequency/mode through the normal backend
poll-state interface. USB, LSB, CW and AM modes are accepted for RX
control; CW retunes the first LO with the configured pitch. These
settings do not imply implemented receive-mode DSP. A complete
96 kHz RX audio worker and owner-gated graph auto-wiring are not yet
implemented. **No automatic RX cable is authorized today.** The server's graph capture
path now checks `rr_backend_sbitx_rx_ready()` before admitting any
PCM to the sBitx rig's HQ RX mixer: claim and CLK1/CLK2 initialization
must both succeed. This is checked on every capture delivery, not once
at graph load, so a retune failure or backend shutdown also closes RX
admission without deleting saved cables. The readiness gate controls
PCM admission only; it is not an ALSA-card ownership lease and does
not authorize PTT. PTT is refused.

Example rig-scoped settings (verify all values against the target board):

```ini
backend=sbitx
sbitx.i2c-bus=/dev/i2c-22
sbitx.si5351-id=si5351:lo
sbitx.start-hz=7100000
sbitx.alsa-card=audioinjectorpi
sbitx.alsa-device=0
sbitx.alsa-rate=96000
sbitx.tx-enabled=false
# Optional explicit graph relay; must already exist and default safe OFF:
# sbitx.tx-relay-block=sbitx_tx_relay
# To prepare the TX path after reviewing hardware calibration:
# sbitx.tx-enabled=true
# sbitx.calibration-file=/home/pi/sbitx/data/hw_settings_v3.ini
sbitx.bfo-hz=40035000
sbitx.if-hz=24000
sbitx.cw-pitch-hz=700
sbitx.rf-min-hz=100000
sbitx.rf-max-hz=30000000
```

The I2C bus, sample rate, and ALSA card ID are examples, not device
selection defaults. The graph model accepts a 96 kHz physical capture endpoint, while
the HQ RX mixer still runs at its configured 44.1/48 kHz. The existing
`rr_audio_engine_add_stream_format()` per-stream FIR resampler accepts
96 kHz PCM and converts it into the HQ mixer clock when an operator
connects a capture channel to the rig RX bus. A source-rate regression
now covers 96 -> 44.1/48 kHz conversion and high-frequency rejection.
The server logs the actual rate boundary when the physical RX wire is
activated. These are software-path tests, **not** confirmation that the
AudioInjector board has successfully opened at 96 kHz or that the
analog IF is correctly demodulated.

**sBitx never uses ALSA `plughw:` or implicit rate conversion.**
Its created graph endpoint is `alsa://strict-hw:CARD=<id>,DEV=<n>`.
The ALSA provider recognizes `strict-hw:` as an application-only
selector, opens the corresponding `hw:` PCM directly, disables ALSA
resampling and verifies the negotiated hardware rate equals the configured
rate. An unsupported rate/channel/format or busy device fails the open;
there is no fallback to `plughw:`, `default`, or another card. Other
server audio endpoints retain their independent device policy.

The explicit **graph** FIR conversion from 96 kHz source frames to the
44.1/48 kHz HQ mixer remains valid and necessary; it does not change
the AudioInjector hardware clock. Hardware capture and end-to-end
RX/IF demodulation still require Pi-side verification.
Filter/relay GPIO may be registered separately and explicitly wired
to the VFO-driven band selector; it is not a mandatory sBitx
backend preflight device.

## DE / V2+ TX switching preparation

The backend now uses the stock board-family distinction when preparing
TX switching. `TX_LINE` is an explicitly selected graph relay
(`sbitx.tx-relay-block`). On the **DE** hardware, the separate
`TX_POWER` output can be configured with
`sbitx.tx-power-block`; the output requires the same safe-OFF
configuration and readback-confirmed GPIO writes as the other relays.
**V2+ never writes a DE-only TX_POWER output.**

The safe TX control sequence first arms the independent watchdog and
mutes RX, then takes all four LPFs OFF **before** switching TX_LINE.
After readback and the board-specific settle delay (DE 2 ms; V2+
20 ms), it selects the intended LPF, prepares the remaining TX
chain, refreshes the watchdog, and only then asserts DE TX_POWER
(if applicable) and RF drive. De-key requests RF drive OFF and
TX_POWER OFF before switching TX_LINE back, and restores the RX
LPF before unmuting RX. If any RF output cannot be confirmed OFF,
the independent watchdog remains armed and TX faults are latched.
On shutdown the DE TX_POWER output is separately driven OFF even
when no other TX callbacks have been installed.

**Physical TX remains blocked**: the complete TX waveform/codec,
independent watchdog and calibrated drive callbacks are not yet
commissioned.
Unlike a generic synthesizer-based TX design, stock sBitx keeps its
existing Si5351 CLK1/CLK2 conversion frequencies while the WM8731
playback channel generates the transmit IF. The sequencer no longer
requires a non-existent CLK0 or independent TX-clock callback. Configuring GPIO blocks does not authorize PTT or
cause automatic server-side wiring.

## Shared RX/TX low-pass filters

The original sBitx `set_rx1()` calls `set_lpf_40mhz()` when
changing RX frequency. The native backend now follows that behavior
**when all four operator-selected LPF graph blocks are configured**:
it chooses the initial RX LPF after the oscillator lease/clock setup,
and switches bands when RX frequency crosses a stock LPF boundary.
Tuning within the same band does not re-cycle the relay bank.
The RX path uses the exact same selector as TX, preventing two
independent owners from choosing conflicting filters.

In reception, a correctly positioned RF low-pass filter primarily
helps reject strong out-of-band signals and their resulting
intermodulation/overload. It does not inherently reduce the
receiver's thermal noise floor; whether it improves actual
sensitivity depends on the RF board's signal path and filter loss.

A failed RX LPF selection prevents the receiver from advertising
healthy RX PCM. TX remains prohibited unless its own independent
hardware safety prerequisites are satisfied. Ordinary PTT-off during
receive **preserves** the selected LPF; backend shutdown still
attempts to deassert all four outputs.

## Explicit server-graph TX low-pass filters

The native sBitx backend now has a four-output **break-before-make**
LPF selector. The selected filter follows the stock sBitx 5.5/10.5/
18.5 MHz boundaries. All four output blocks must be explicitly named:

```ini
sbitx.lpf-a-block=sbitx_lpf_a
sbitx.lpf-b-block=sbitx_lpf_b
sbitx.lpf-c-block=sbitx_lpf_c
sbitx.lpf-d-block=sbitx_lpf_d
```

These are example **server graph block names**, not automatic device
creation or GPIO pin assignments. The backend refuses startup if any
two configured LPF, TX_LINE or TX_POWER controls use the same graph
block name. Each block must already exist as
an independently claimed `relay` class output with safe value OFF,
must not be driven by a separate graph link, and must support
readback-acknowledged writes. No server auto-plumbing or GPIO fallback
is performed.

On a selection request, the LPF controller drives all four OFF and
requires confirmation before asserting the chosen band. Any failed
selection attempts a complete safe-off and permanently latches a TX
fault. The backend requests LPF safe-off during PTT-off and shutdown
even if other TX callbacks are still absent. The TX sequencer does
**not** disarm an independent watchdog while drive, DE PA power,
TX relay or LPF safe-off reports a failure.

This only stages physical control interfaces. **Physical TX remains
disabled** until the board-revision-specific TX_LINE, TX_POWER,
settling, WM8731 transmit waveform, PA drive and independent
watchdog are fully implemented and tested. The operator must verify
that configured block names and pin polarity match the board; stock
WiringPi numbers are not Linux gpiochip offsets.

Manual tests (no CI/build invoked by development assistant):

```sh
bash rrserver/tests/test_sbitx_board.sh
bash rrserver/tests/test_sbitx_tx_filter.sh
bash rrserver/tests/test_sbitx_tx_sequence.sh
```

## Board-family detection (DE and V2+)

The backend now defaults `sbitx.board` to `auto`. On backend-worker
startup it performs the stock software's read-only four-byte I2C
probe at address `0x08` on the **explicitly configured** I2C bus.
A valid response selects the **V2+** hardware family, covering
the V2 and V3 revisions. A definite NACK selects **DE**.
Any unexpected bus, permission, adapter or transport failure
returns **unknown**, not DE, and inhibits physical TX.

```ini
sbitx.board=auto
# Advanced override when the probing adapter is not accessible:
# sbitx.board=de
# sbitx.board=v2+
# sbitx.board=v3  # accepted as the V2+ family
```

Explicit settings are useful when the actual board controller is on a
different GPIO-driven I2C adapter; an explicit family is a configuration
choice and not independent hardware verification. The detector cannot
distinguish V2 from V3 from this older stock probe alone. Both use
V2+ control planning until later proven capability differences require
distinct behavior. A V3 calibration file is not a reliable detection
method.

**Important:** the configured `sbitx.i2c-bus` must actually expose
the stock board controller at address `0x08` for automatic detection
to work. The Si5351 may be wired on another bus; do not use failure
to access the board controller as permission to transmit. The native
TX path still requires complete commissioned GPIO, filter, codec,
watchdog and drive callbacks; automatic detection alone never
enables PTT.

## Stock sBitx reference and board revision

The native implementation must follow the actual source in
[afarhan/sbitx](https://github.com/afarhan/sbitx), especially
`sbitx.c` (`radio_tune_to()`, `set_lpf_40mhz()`,
`tr_switch_de()`, `tr_switch_v2()`), `sbitx_sound.c`,
`si5351v2.c`, and the hardware-settings INI files. The stock
code is a **hardware-behavior reference**, not an instruction to
copy its `plughw:` audio device policy into RustyRig.

**Correction to the earlier TX-clock proposal:** stock sBitx uses
Si5351 CLK1 for its BFO and CLK2 for its first local oscillator;
TX does not require enabling a separate CLK0 oscillator. The
experimental CLK0 controller was removed from this branch.
Do not add a `sbitx.tx-clock-hz` configuration option or assert
CLK0 without board-specific evidence.

Stock software distinguishes **DE** from the **V2+ family** with different
TX_LINE/TX_POWER/LPF behavior. DE and V2 have materially different
relay settle sequences (approximately 2 ms and 20 ms on the
respective TX assertion paths). No default revision should be
guessed from station name or device path. The new pure
`rrserver/sbitx.board.c` models these revision choices and the
stock LPF frequency boundaries:

| Frequency (Hz) | LPF |
| --- | --- |
| 3,000,000–5,499,999 | D |
| 5,500,000–10,499,999 | C |
| 10,500,000–18,499,999 | B |
| 18,500,000–29,999,999 | A |

These are **logical filter selections**, not Linux GPIO offsets.
Stock WiringPi pin numbers must never be copied directly into
`gpiochip` offsets. Physical relay/filter pin ownership, contact
settling, TX_POWER sequencing and the distinction between DE and V2
still need hardware-matched callbacks and commissioning. The
board planner does not itself touch GPIO or enable TX.

Some sBitx boards use a GPIO-bit-banged I²C bus for the Si5351 to
avoid interference with the WM8731 control bus. Confirm which
hardware bus `ashtwv01` actually exposes: a configured
`/dev/i2c-22` path must not be assumed equivalent to the stock
bit-banged lines without verifying its adapter and wiring.

A standalone test covers the LPF frequency boundaries and
board-revision timing:

```sh
bash rrserver/tests/test_sbitx_board.sh
```

## TX enablement and backend properties

The remote Rig Backend Properties editor includes sBitx and a
**Enable TX** checkbox. The persisted rig-scoped key is
`sbitx.tx-enabled`, with a **false** default even when omitted from
config. Enabling it loads the explicitly configured
`sbitx.calibration-file` into the native backend instance; unknown or
invalid calibration is rejected rather than guessed. On each attempted
key-down, the backend checks the current VFO frequency against a
calibrated `[tx_band]` range.

**The checkbox is a permission gate, not a substitute for TX hardware
initialization.** The native TX sequencer now implements watchdog-first
key-down and reverse-order de-key with latched failure handling:
arm watchdog, mute RX, disconnect the LPFs, assert TX_LINE, wait
for the board-specific relay settling delay, select the transmit
filter, refresh the watchdog, assert DE-only TX_POWER where applicable,
then enable calibrated drive. De-key attempts drive OFF, DE PA power
OFF, TX_LINE OFF and LPF OFF before disarming the watchdog. The
receive LPF is restored before RX is unmuted. A failed
operation triggers rollback and prevents re-key until an explicit
reinitialization. Its callback table must provide **every** hardware
operation, including the independent watchdog **and heartbeat
refresh**; a missing callback rejects key-down. The watchdog is armed
before any relay assertion and refreshed immediately before RF drive.
While keyed, the backend worker continues refreshing it on the normal
idle service cycle. A failed refresh requests de-key, latches the fault
and keeps the RX PCM path muted until a safe state can be verified.
The *external watchdog* must still de-key autonomously if the worker
hangs: backend software heartbeats cannot substitute for that hardware
deadline. Frequency and mode changes are refused while TX is keyed
or fault-latched.

The backend PTT handler now calls this sequencer after checking
`sbitx.tx-enabled`, verified RX ownership and calibration coverage.
The RX-mute callback is now wired into the existing server graph
capture-admission gate, so it really suppresses sBitx RX PCM when
invoked. The four graph-based LPFs, TX_LINE, DE TX_POWER and settling
callbacks are now staged. The WM8731 TX IF waveform, calibrated
drive and independent watchdog callbacks are **not yet connected**,
so the TX callback table remains incomplete and physical key-down is refused even with
Enable TX checked. A new `rr_gpio_blocks_set_confirmed()` operation submits a write to
the existing serial GPIO worker, waits for a physical line readback,
and rejects busy, offline, graph-linked and non-relay outputs.
For TX, it additionally requires the block's safe state to be OFF.
Timeouts fail closed against the original monotonic deadline;
a late assertion or rejected write/readback is forced back OFF before
the worker acknowledges completion. A failed OFF rollback is logged as
a critical hardware fault; line readback cannot prove relay contacts
actually moved. The optional rig setting
`sbitx.tx-relay-block` now connects this acknowledged interface to
the TX sequencer, using **only the explicitly named server graph
relay block**. The block must already be configured/claimed by the
normal graph hardware service.

The physical relay feedback verifies the requested GPIO line level,
not contacts or RF power. The independent watchdog, calibrated
drive and codec TX waveform callbacks are still missing, so no
physical TX key-down is permitted yet. The backend also attempts to de-key an explicitly configured relay
on PTT-off and shutdown, even if other TX modules remain unimplemented.
Incomplete hardware cannot report a fully verified safe shutdown and
TX remains fault-latched. A failed or timed-out GPIO operation must be
investigated before re-enabling transmission.
Key-up is supported and cannot assert outputs. The existing
server-wide PTT and TX watchdog permissions are additional gates,
not replacements for the sBitx-specific checks.

The standalone sequencer can be checked without a radio or invoking a
build of the full server:

```sh
bash rrserver/tests/test_sbitx_tx_sequence.sh
```

The regression exercises the watchdog-first key-down stages, full
safe-off path, failed operations at every stage, missed heartbeat,
missing refresh callbacks and latched faults.
This does not validate hardware GPIO timing, analog drive levels, relay
polarity or the independent hardware watchdog on a real sBitx.

## Saved TX calibration

The stock application stores board-specific data in
`/home/pi/sbitx/data/hw_settings.ini`. In particular, several
`[tx_band]` sections may appear in one file:

```ini
[tx_band]
f_start=3500000
f_stop=4000000
scale=0.0042

[tx_band]
f_start=7000000
f_stop=7300000
scale=0.0035
```

`rr_sbitx_calibration_load()` imports all entries **read-only**, preserving
their order. It also understands `[tx_band:0001]`,
`[tx_band:0002]`, etc., whose suffixes must be unique. The rest of
the file is ignored by this **TX-band-specific** parser (the general
server config parser is unchanged).

The importer rejects incomplete records, non-finite/non-positive scales,
overlapping frequency intervals, and duplicate explicit suffixes.
Lookup is half-open `[f_start, f_stop)` and **fails closed** outside the
calibrated ranges. There is no default power scale and no automatic
calibration, and the file is never modified.

Once native TX exists, its drive computation **must** use the imported,
validated scale for the selected frequency, and must refuse key-up when
calibration is absent/invalid or a band has no entry. Do not interpret
a scale as a wattage or assume hardware model-specific safe power.

## Test (manual, not automatically run)

```sh
cc -Iinc $(pkg-config --cflags glib-2.0) \
   rrserver/sbitx.calibration.c rrserver/tests/sbitx_calibration.c \
   -o /tmp/rr-sbitx-calibration-test $(pkg-config --libs glib-2.0) -lm
/tmp/rr-sbitx-calibration-test
```

## Read-only board preflight

`rr_sbitx_preflight()` verifies the explicitly selected Linux I2C
character device (and optional GPIO path, if provided), then resolves
the exact ALSA card ID from `/proc/asound/cards`, checking that its
specified PCM device exposes capture and playback nodes. It does not open, change or claim the hardware,
scan/select a default audio device, inspect I2C registers, or key TX.

A successful presence check is **not** proof of sBitx board identity or
exclusive device ownership. Native device access will be implemented directly
in rrserver, using OS/device-level claims where available, not by detecting
or interacting with the stock sBitx software. TX remains disabled until the
later safety gates.
The sBitx integration requires an explicit ALSA card ID, PCM device index
and sample rate; successful preflight registers its unwired audio graph
block. Initial auto-wiring is deferred until a real hardware claim and
RX-safe graph route can be verified. Other server devices stay manual.

Manual standalone preflight test (not automatically run):

```sh
cc -Iinc $(pkg-config --cflags glib-2.0) \
   rrserver/sbitx.preflight.c rrserver/tests/sbitx_preflight.c \
   -o /tmp/rr-sbitx-preflight-test $(pkg-config --libs glib-2.0)
/tmp/rr-sbitx-preflight-test
```

## Native RX clock planning

`rr_sbitx_rx_plan()` now implements the receive mixer clock equations as
pure arithmetic; no stock executable or library is used. With the input
dial frequency `f`, board-specific BFO `b`, IF offset `i`, and CW
pitch `p`, it plans:

- CLK1 = `b` (second conversion oscillator).
- CLK2 = `f + b - i` for normal SSB/other untuned modes.
- CLK2 = `f + b - i - p` for CW, or `f + b - i + p` for CWR.

The stock reference implementation uses 40,035,000 Hz BFO, 24,000 Hz
IF offset, and 700 Hz CW pitch. These values are **examples, not implicit
hardware defaults**; a native board profile must provide the actual
configuration. RF bounds are explicit, calculations use signed 64-bit
intermediates, and the native Si5351 frequency limits are enforced. The backend now uses this planner in its worker to initialize CLK1/CLK2
and retune the RX oscillator. The planner itself performs no hardware I/O.

Native `backend=sbitx` now requires these **explicit** rig-scoped RX
profile settings before completing preflight:

```ini
sbitx.bfo-hz=40035000
sbitx.if-hz=24000
sbitx.cw-pitch-hz=700
sbitx.rf-min-hz=100000
sbitx.rf-max-hz=30000000
```

These are illustrative sBitx settings, not automatic defaults. Use the
actual board's BFO and limits. Inputs must be unsigned decimal integers.
The whole configured RF range is checked against the Si5351 clock limits
at both endpoints in SSB, CW and CWR. Invalid/missing profile entries
prevent initialization. Additionally `sbitx.si5351-id` names an
already registered node-wide Si5351 (via `hardware.si5351` and its
`si5351:<name>` section), and `sbitx.start-hz` sets the RX startup
dial. The backend worker claims that device, verifies its bus, initializes
CLK1/CLK2 and retunes CLK2 for VFO A frequency changes. Initialization
uses actual I2C register writes; TX remains entirely unavailable.
GPIO switching remains independent and belongs to the graph.

Manual isolated test (not automatically run):

```sh
cc -Iinc rrserver/sbitx.rx.c rrserver/tests/sbitx_rx.c -o /tmp/rr-sbitx-rx-test
/tmp/rr-sbitx-rx-test
```

## Receive clock sequencing

`sbitx.rx-clock.c` now provides `rr_sbitx_rx_clock_start()`,
`rr_sbitx_rx_clock_retune()` and `rr_sbitx_rx_clock_stop()`.
The start sequence disables CLK2 first, programs the fixed CLK1 BFO,
then enables CLK2 at the planned first-LO frequency. Retunes touch
only CLK2. Shutdown disables both; any unsuccessful start or retune
attempts to disable both outputs and makes the clock state inactive.
All operations explicitly reject CLK0 and invalid clock plans.

The adapter `rr_sbitx_rx_clock_si5351()` delegates to the existing
native Si5351 driver, and requires an already claimed hardware-registry
device. The backend worker now claims the explicitly configured Si5351,
initializes the RX oscillators, retunes VFO A, and attempts to disable
the oscillators and release the lease on shutdown. Analog front-end
control, graph GPIO filtering, WM8731 and receive PCM processing still
need integration. **No transmit path exists.**

Standalone clock-sequencer regression test (manual, not automatically run):

```sh
cc -Iinc rrserver/sbitx.rx-clock.c rrserver/tests/sbitx_rx_clock.c \
   -o /tmp/rr-sbitx-rx-clock-test
/tmp/rr-sbitx-rx-clock-test
```

## Pending hardware milestones

1. Verify native Si5351 claim, RX tuning and release on real sBitx
   hardware; no stock runtime is needed.
2. Graph-owned GPIO/filter switching, native codec/IF capture at 96 kHz,
   and remaining receiver-mode control.
3. Receive DSP and graph-local audio/IQ endpoints, no implicit server
   patchbay wiring.
4. Receive-side instrumentation and on-hardware verification.
5. Explicit gated TX path: validated calibration scale, PA protection,
   PTT interlocks, watchdog and forced de-key. No TX enablement before
   hardware tests and safe board-revision detection.
