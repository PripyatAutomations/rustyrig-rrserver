# Hardware integration: GPIO controllers, I²S, and SDRs

Status: architectural contract and staged implementation plan; not a claim of hardware support.
Target: source development branch `v1.2.1-pre`. No new implicit graph routes.

## Invariants

- The selected rrserver owns local hardware discovery, leases, live values, and output state. GTK/TUI only render/edit snapshots and submit authorized changes.
- Shared patchbay core defines the typed signal contract; loadable modules implement device I/O, processing or hardware translation. Keep clients/servers out of vendor SDKs.
- Graph block, pin and wire identities survive reloads, module replacement, unplug/replug, and label/position edits. Pin alias is separate from physical line identity.
- All RF/audio/Boolean wiring is explicit. Offline hardware produces an inactive/fault state, not an implicit fallback edge.
- TX is an explicit backend capability plus an authorized graph/PTT lease/interlock. Device discovery must never imply TX readiness.
- Publish resource capabilities as compact inventory snapshots. Live values, edges, buffers and spectra are delivered only to subscribers.
- No direct JavaScript/Node/npm dependency.

## 1. GPIO Controller block

One graph block per kernel gpiochip, including GPIO expanders that register through the kernel GPIO subsystem. Do not create one graph block per line.

Stable identity: `<server-identity>/gpiochip/<kernel-stable-device-identity>`; line key `<controller-id>/line/<chip-offset>`. Never rely on transient global GPIO numbers. Resolve saved stable chip identities to the current `/dev/gpiochipN` at discovery time. Show both chip-relative offsets and, only when a verified board profile exists, connector/header names.

Properties:
- Controller name, chip identification, discovered driver/kernel label, hardware availability and owner.
- A selectable chip diagram/list with many selected lines. On each selected line: user pin alias, source label, kernel offset, input/output, active-low, bias as-is/pull-up/pull-down/disabled, drive push-pull/open-drain/open-source **where supported**, debouncing and edge polarity **where supported**, output safe logical state.
- Busy/owned lines can be inspected but cannot be claimed; no reassignment by alias.
- Existing assignments can be edited through an atomic transaction with preflight capability checks, safe quiescence, conflict/rollback and (where driver supports it) reconfiguration without releasing ownership. Mark unsupported bias/drive/debounce settings clearly.
- Exactly one typed patchbay terminal per configured line in the appropriate direction, with explicit `READ/FAULT` feedback if needed. A terminal displays `<alias> · GPIO <offset>`. Use stable `line/<offset>` identities underneath.
- Compact visible pin rows, an Add pin/Manage pins action and optional expanded/rolled display. Never allocate block height according to the highest offset.

Kernel-supported expander families to verify: MCP23008/MCP23017 (gpio-mcp23s08), PCA9535/PCA9555/TCA9535 (gpio-pca953x), PCF8574/PCF8575 (gpio-pcf857x), MCP23S17 (SPI). GPIO is controlled via kernel gpiochip/libgpiod v2 **after** the expander has been provisioned through the kernel/DT/ACPI. Do not add unsafe arbitrary userspace I²C register writes to the general GPIO controller.

## 2. GPIO MUX block (separate from expander)

An expander is not a selector/multiplexer. Expose `Add > IO > GPIO > GPIO MUX` only when executable support exists. Device families:
- Digital address-select mux/demux: 74HC151, 74HC153, 74HC157, 74HC138, etc., parameterized by enable/select GPIO lines and typed Boolean inputs/outputs.
- Analog signal mux: 74HC4051/4052/4053 and CD4067. These switch external analog signals; **do not** claim they transport software PCM or RF IQ data. Model only control/address GPIO pins and observed/assumed selection state. Document analog voltage, bandwidth and break-before-make constraints as hardware attributes, not fake software audio wires.
- I²C bus muxes: PCA954x/TCA9548A. Kernel i2c-mux owns child adapters, never a generic GPIO Boolean mux. A future bus-controller block may select a logical bus; device binding and bus occupancy remain kernel-owned.

An optional hardware wiring profile binds SELECT bits, ENABLE, safe selection and (where available) feedback pins to a controller's claimed offsets. Prevent duplicate claims and respect safe boot/release sequence. A generic software switch continues to be signal-typed and must not be conflated with the physical hardware mux.

## 3. I²S sound device

I²S is a board-level physical bus; Linux ALSA SoC (ASoC) plus device tree/codec driver should expose a real ALSA PCM card. Do not directly bit-bang I²S from rrclient/rrserver and do not create a second unrelated PCM executor.

Implement `librustyaxe-i2s` as an optional ALSA/ASoC **discovery/configuration adapter** over the existing `librustyaxe-alsa` bounded PCM endpoint path (or add a capability to the existing backend if a second plugin would duplicate it). It identifies validated SoC card profiles and exposes card identity, capture/playback channels, supported rates, formats, clock direction, channel map and supported mixer/codec controls. Keep I²C codec setup kernel-controlled; unsupported controls are not synthesized.

Graph: `Add > IO > Audio > I²S Sound Device` and/or normal Sound Device chooser lists it as an ALSA card with an I²S badge, with explicit AUDIO L/R capture and playback sockets. Preserve native sample rate (e.g. 44.1/48/96 kHz only when advertised); resample through graph modules only when wired. Never hardcode 48 kHz or automatically connect TX.

sBITX: identify its real ALSA SoC card and named physical GPIO controls through board-specific profile; separate audio capture/playback from SI5351 tuning, relays and PTT. Treat pinmux assignments reserved for the kernel audio driver as unavailable general GPIO.

## 4. SDR hardware interface

Introduce an optional host-neutral SDR device-provider ABI hosted in a supervised SDR device worker or loadable backend, not GTK. Define: list/probe/open/close; capabilities (RX/TX duplex, frequency ranges, formats, sample rates, gains, antenna, clocks, timestamp support); tune/apply; stream CF32/CS16/CS8 IQ; samples/drops/overruns/hotplug; guarded TX prepare/activate/stop; and immutable hardware ownership identity.

SoapySDR is the first multi-vendor adapter, via an optional package and vendor-specific Soapy modules (HackRF, Airspy, RTL-SDR, etc.). This is for on-site hardware: raw USB SDR IQ need not cross LTE/Starlink. Keep one physical tuner/device owner and graph-visible independent DDC slices. Host publishes compressed audio and compact waterfall/spectrum rows for WAN clients. SoapyRemote is a separate opt-in remote transport, not a local driver URI.

Implement each discovered source as an actual typed graph block with IQ I/Q pins, control and status pins and explicit optional TX only if the driver advertises it and existing RustyRig safety guards approve it. HackRF is half duplex; Airspy RX-only. Never grant TX merely because a Soapy driver supports writeStream.

RadioBerry needs a separate dedicated backend using its Linux driver/HPSDR protocol and FPGA firmware state, feeding the same typed IQ pins and common SDR controller API. It is *not* an I²S audio card.

## Order of implementation

1. Finish grouping existing per-line `server_gpio_blocks` records into a single controller graph node; preserve legacy line IDs through migration. Add transactional per-line editing and per-controller height/port packing.
2. Expose kernel-backed expanders in the same controller UI and test line leases, bias support, persistence, hotplug and safe release with gpio-sim before actual hardware. Add hardware MUX blocks only with validated control semantics.
3. Implement native ALSA/ASoC I²S discovery on sBITX and pinmux conflict visibility, reusing the existing audio host worker.
4. Add optional SoapySDR local provider, initially RX-only for Airspy/HackRF and IQ-to-slice graph integration; add TX capability only through separate audited enablement.
5. Implement RadioBerry driver/protocol adapter, then full integration test with IQ, radio control and safe TX sequencing.

Each stage needs tests for save/restart, module hot-replace, disconnect/reconnect, resource ownership, safe output/offline behavior, and GTK/TUI/remote graph parity. This file does not certify any hardware as working.
