# Physical RF antenna switch blocks

Antenna switches are **server-owned physical RF resources**, not PCM
or arbitrary graph wires. Their future patchbay blocks must be visually
distinct from DSP ICs: RF connector pins, a physical-relay icon, explicit
hardware ownership/status, selected route, active TX lease, and a red
faulted/inhibited state. No RF switch may be automatically plumbed on
server startup.

## Initial server coordinator

`inc/rrserver/antenna.switch.h` and `rrserver/antenna.switch.c`
implement a hardware-independent switch coordinator. This is the
shared safety/selection layer intended for sBitx and other radio
backends. It is **not yet** a persisted server graph object or a
hardware GPIO adapter, and must not be mistaken for an installed
antenna switch that can safely authorize transmitting.

Topologies modeled:

- **SPDT / NC–NO**: two radio ports; coil de-energized selects the
  configured normally-closed port. It has no RF disconnected state.
- **One-hot N-way**: 2–16 radio ports, each with its own relay output;
  all coils off is a disconnected/parked position.
- **Rotary 1-to-N**: selection requires a dedicated controller/backing
  with verified contact position. It cannot safely be implemented as
  guessed GPIO bit combinations.

Callbacks must implement **readback and settling confirmation**.
Verifying a GPIO output level alone is not the same as confirming that
RF relay contacts moved; use a position sensor/feedback where available
and a validated, bounded settling contract otherwise. Switching
under active RF must be prevented by an independent TX-inhibit path
with failure-safe hardware behavior.

The coordinator tracks an exclusive transmit grant, RX/default route
and independently configurable band-to-radio assignments. Selection
policies are manual, follow the transmitting radio, and per band.
The software allows neither concurrent TX grants nor selection changes
while a TX grant exists. Before **every** relay movement, it checks
that all connected radios report de-keyed, not merely that PTT was
requested OFF. It revokes the selected rig's individual TX permit
before restoring RX routing, leaving other rigs inhibited.
Any failure latches a fault and inhibits TX until deliberate recovery.

## Planned patchbay integration

A special **Antenna Switch (Physical RF)** block will expose:
- RF ANT common and RF RADIO 1..N physical connectors, not PCM pins.
- Control: `REQUEST PORT`, `FOLLOW TX`, `BAND`, `INHIBIT`,
  `TX LEASE` and `FAULT/STATUS` (typed controls).
- Hardware backing: named graph GPIO relay blocks (with normally
  open/closed polarity), 1-of-N output bank, or feedback-capable
  rotary controller (including external relay devices later).
- Return-to-RX: previous receive radio, configurable default radio,
  selected band policy or parked state where hardware permits.
- Per-radio TX requests and a shared resource lease; never allow a
  second rig to bypass or race the lease.
- Explicit GPIO/relay ownership and readback states; preserve
  operator wiring and never auto-select a default physical line.

The antenna switch backing must be configured on rrserver itself.
The client may graphically control or inspect it only through
authorized server control messages. No default GPIO chip offset,
WiringPi number, contact polarity, antenna load or RF power
rating may be inferred.

## TX integration gate

Enabling the sBitx backend TX checkbox remains necessary but not
sufficient. Before allowing physical PTT, we still need the
WM8731 TX IF signal path, per-board TX_LINE/PA drive,
calibration and a genuinely independent hardware de-key watchdog.
Once a configured antenna switch is assigned to the rig, its
exclusive grant and confirmed route must also gate TX.

We can implement the generic switch model and relay planners before
the physical driver is commissioned, but cannot safely enable RF
just because a planner reports a valid route.

Manual focused regression:

```sh
bash rrserver/tests/test_antenna_switch.sh
```

## Physical interlock caveats

A conventional SPDT relay has a valid NC RF route without coil power:
it cannot represent a truly disconnected safe state. The coordinator
therefore requires an external transmitter inhibit regardless of switch
position. A mechanical switch whose contacts are make-before-break,
whose RF rating is insufficient, or whose position cannot be trusted
must not be commissioned for TX without suitable protection.

The future GPIO backing will map **logical coil requests** from
`rr_antsw_relay_plan()` onto configured physical lines. GPIO
`active_low` specifies electrical polarity separately from the
relay's NC/NO contact geometry. Any one-hot bank must first command
all outputs off and confirm completion before selecting a new route;
rotary drivers need their own controller and feedback policy. The
generic coordinator intentionally does **not** guess relay settling
time, contact position or ratings.

## Physical RF block catalog and ATU control

The server now compiles `rrserver/rf.blocks.c` as an initial typed
catalog for the future **Physical RF** page/library. These are
metadata descriptors, **not yet persisted or exposed as interactive
patchbay nodes**. RF pins represent real coax/feedline connections;
they can only connect to other RF pins and are deliberately separate
from graph PCM, DSP and generic control/event wires. The catalog
defines:

- Radio RF port and physical antenna/feedline.
- Antenna switch, external ATU, filter bank and external PA.
- Dummy load and power/SWR meter.
- Native sBitx RF port, shared RX/TX A/B/C/D LPF bank and TX gate.

An RF device may optionally have a control backing: explicitly named
server GPIO, RPC, CAT, serial, validated graph events, or manual/no control. A control source
can command a physical device only through a future validated adapter,
and may not treat a queued GPIO change or an RPC acknowledgment
as proof that contacts moved. Hardware status includes unconfigured,
inactive, ready for RX, ready for TX, transitioning and fault.
A fault latches; none of these descriptors themselves release PTT.

`rrserver/rf.tuner.c` introduces the first generic external tuner
state machine. A GPIO/RPC/CAT/serial/graph-event adapter implements **inhibit TX,
request tune, request bypass and readback**. Manual tuners remain
inventory-only until hardware status is independently known.
A requested tune is not an RF transmit authorization: tuning carriers
need their own separately commissioned low-power TX permission.
The tuner reports a tuned state only after readback; failed commands
latch a fault and request TX inhibit. No external tuner driver or
physical wiring is auto-created.

sBitx remains graph-only for the **96 kHz IF PCM audio**; the RF block
descriptors only describe its physical antenna, shared LPFs and
DE/V2+ physical TX controls. The existing independent TX watchdog
and calibrated output sequencing are still required before enabling
physical transmission.

Focused tests for the new model (maintainer-run; not CI):

```sh
bash rrserver/tests/test_rf_blocks.sh
bash rrserver/tests/test_rf_tuner.sh
bash rrserver/tests/test_antenna_switch.sh
```

## Follow-up implementation work

1. Expose descriptor metadata as authoritative server graph objects,
   including persisted positions and physical RF link records.
2. Add typed client patchbay renderers with RF connectors distinct
   from PCM/control pins and a prominent hardware ownership/fault face.
3. Implement separately-owned GPIO relay backings and RPC adapters,
   with physical settle/readback and no silent fallback.
4. Add low-power tuning carrier permission, SWR and temperature
   constraints, and rig-specific TX interlock integration.
5. Validate radio, antenna, tuner, switch and dummy-load wattage,
   frequency ranges, impedance and port exclusivity before granting
   any actual TX lease.

## Server-owned RF graph document (initial persistence)

`inc/rrserver/rf.document.h` and `rrserver/rf.document.c` now
provide a separate SQLite document for **physical RF nodes and cables**.
The database tables `server_rf_nodes` and `server_rf_cables`
store stable operator-chosen IDs, type IDs, block positions and
typed RF connector endpoints. Deleting a node deletes its cables
transactionally. Each physical RF connector accepts only one
direct cable; RF splitting requires an explicit splitter/switch block.

The model rejects links to control/status pins and connections
within the same physical block. It does **not** reuse the
PCM/control graph wire table, create hardware, infer coax paths,
claim GPIO, perform RPC, energize relays, auto-plumb or permit TX.
An RF cable in the document records the operator's intended
physical wiring, not an independently verified cable installation.
SQLite access is expected to be serialized on the server admin
thread until graph revisions/remote editor RPC are integrated.
Call `rr_rf_document_create_tables()` when opening an RF editor
document; ordinary server startup does not yet instantiate RF
objects from these records.

The document layer is now built into rrserver but is **not yet**
connected to the server's routing admin protocol or GTK page.
These adapters, permissions, revisioning, and hardware feedback
remain prerequisites for an interactive physical RF graph.

Manual regression (maintainer-run, no CI):

```sh
bash rrserver/tests/test_rf_document.sh
```

## Antenna rotator block (foundation implemented)

The `rf.rotator` catalog entry is a **physical-control block** with
numeric BEARING (azimuth degrees) and optional ELEVATION (degrees)
inputs, STOP and PARK event inputs, and actual azimuth/elevation,
MOVING and FAULT outputs. It has **no RF coax pin**: antennas are
represented separately with the RF cable/feedpoint, and their
mounting/rotator relationship will be a physical attachment relation.

`rrserver/rf.rotator.c` provides an initial independent
rotator controller with explicit mechanical azimuth/elevation
limits, park position, travel overlap support (such as 0–450 degrees),
asynchronous movement status, observed position and fault-latched
STOP on failed command/readback. Azimuth-only installations reject a
nonzero elevation request. The code does not infer a rotation path
or wrap strategy: limits and absolute travel angle must be set by
the operator for their specific hardware. `on_target` requires
observed feedback within configured tolerance **and not moving**;
command acknowledgment alone is never treated as arrival.

Hardware adapters for rotctl/Hamlib, GPIO motor drivers and position
sensors, RPC controllers or serial devices remain to be implemented,
along with timeouts, stalled-motor watchdog, cable-wrap avoidance,
rotator reversal and position feedback validation. A rotator block
must not move without operator-configured limits and confirmed
driver ownership. Server graph pins should be typed number/event
rather than generic PCM.

## Long-term antenna models and automatic selection (future goal)

Keep `rf.antenna` as a first-class physical RF resource whose
descriptive attributes can eventually include frequency-dependent
SWR/return-loss traces, resonance windows, nominal impedance,
feedline loss, TX power handling, polarization, geographic pointing,
beam width, azimuth/elevation radiation patterns, fixed or rotatable
mounting, location, visibility and satellite suitability.

Future selection should combine the radio's **frequency, band,
location and intended target bearing/elevation** with the antenna's
measured SWR trace, known pattern/gain, power limits, switch port
and rotator availability. A poor or unknown match should disallow
automatic TX selection rather than silently assume a usable antenna.
Selection needs to consider switch path occupancy, tuning state,
rotator slew time, station protection, minimum movement, and a
configurable manual override. A directional antenna may be useful
on RX despite a TX-unsafe match; TX readiness must be evaluated
separately.

Antenna characteristic data should be a separate versioned attachment
to a stable physical antenna block ID, not encoded into graph wire
types or transitory GUI properties. Later support may import
frequency/SWR CSV, VNA Touchstone files and pattern data, with
provenance, units, measurement date and uncertainty. Satellite passes
can provide desired bearing/elevation from the existing pass engine,
but may only request rotator motion through a safely configured
control lease. Nothing in this future model authorizes physical TX
or auto-plumbs server hardware.

Focused manual regression:

```sh
bash rrserver/tests/test_rf_rotator.sh
```
