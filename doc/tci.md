# TCI rig backend (development)

RustyRig can connect as a WebSocket TCI client to a TCI-capable rig
(ExpertSDR compatible).

## Configuration

In Remote Routing choose rig backend `tci`, endpoint WebSocket URL,
and receiver 0–7. Alternatively, persist these settings on the rig:

```ini
backend=tci
tci.url=ws://127.0.0.1:50001
tci.receiver=0
tci.tx-enabled=true
```

Explicit `ws://` endpoints work on localhost, trusted LANs and VPNs.
Use verified `wss://` on untrusted networks. `tci.pin-sha256` can pin the
TLS public key. Set `tci.allow-insecure-remote=false` to reject remote
plaintext WS if desired. Do not expose a TCI listener to the WAN.

## Independent listener role (any rig backend)

A rig can connect outward using the TCI backend and/or serve incoming
TCI listeners through a separate setting. The listener works with
internal, flrig, Hamlib, Yaesu, and TCI-controlled rigs alike.

```ini
tci.listen.url=ws://127.0.0.1:50011/
# Or use wss://127.0.0.1:50011/ with:
tci.listen.cert-file=/var/lib/rustyrig/identity/tls-cert.pem
tci.listen.key-file=/var/lib/rustyrig/identity/tls-key.pem
```

Remote Routing's advanced TCI WebSocket section exposes these optional
settings; empty listener URL disables listening. Each rig needs its own
bound URL/port. Listener changes are rebound following successful
backend-property updates without restarting rrserver.

**Security:** Bind to an explicit localhost, LAN, or VPN interface address;
using a wildcard interface must be a deliberate choice with firewall rules.
The server listener can announce a rig status snapshot, but authenticated
session authorization for incoming frequency/mode/PTT changes is not implemented.
It therefore remains read-only, independently of the backend's own TX
permission. WSS encrypts the listener but does not grant a TCI socket
the right to key a radio. Only expose these endpoints on trusted LANs/VPNs,
never directly to the WAN.

## Current scope

- Frequency and modulation are handled through the normal per-rig
  control worker. Incoming TCI VFO and PTT observations are cached.
- The backend requests 48-kHz mono S16 TCI audio. Mono S16/F32 frames
  (8/12/16/24/48 kHz) enter the existing graph-gated backend RX route.
  The shared engine performs FIR sample-rate conversion to the 16-kHz RX
  bus. Unconnected backend RX pins admit no audio. Stereo and other formats
  are not silently downmixed.
- Incoming IQ streams are validated and counted as complex frames;
  the server IQ-to-graph executor and waterfall FFT are not yet connected.
- The shared `librustyrig` codec can now serialize graph-provided float
  PCM into validated S16 TCI TX_AUDIO packets (mono/stereo, supported
  source rates). The actual server TX graph consumer, authorized PTT
  scheduling and TX_CHRONO transport are **not yet connected**; the codec
  alone cannot transmit.
- TCI TX is permitted by default unless disabled with
  `tci.tx-enabled=false` in the backend block. Regular server TX
  authorization, liveness and watchdog controls still apply.

The independent **client-side** TCI listener for numbered virtual rigs
supports CAT/PTT control, disabled until started with `/tci on SLOT`
in rrclient. It can bind to a selected LAN/VPN IP and routes TRX through the numbered virtual-rig
CAT binding and normal server PTT permission checks. The virtual rig
properties also permit explicitly disabling TCI TX requests. See the client
`doc/tci.md` for details.

This feature is development-stage until the server/client build,
third-party TCI interoperability and audio/IQ graph wiring are tested.


### Native TCI RX/TX graph cabling

Remote Routing now offers `TCI RX Audio`, `TCI TX Audio`, `TCI IQ`
and `TCI Waterfall` companions for TCI-configured rigs. The regular
rig block still owns CAT/mode/frequency/PTT. The editor stages exactly
the same versioned native media links as IC connections:

- `tci.<uuid>.rx / RX L` → `<uuid>.mix.rx.hq / L IN`
  (and RX R → R IN independently).
- `<uuid>.mix.tx.hq / L OUT` → `tci.<uuid>.tx / TX L`
  (and R OUT → TX R independently).
- `tci.<uuid>.iq / IQ OUT` → `tci.<uuid>.waterfall / IQ IN`
  (the spectrum worker is still dormant).

After **Apply**, only patched TCI RX lanes enter the server's actual HQ
mixer. The existing FIR converts the negotiated source clock into the
normal RX chain. No implicit soundcard connection, CAT-side audio path or
PTT grant is created. The TCI TX cable is saved and displayed, but the
authorized TX media worker and TX_CHRONO handling are not yet bound.
The waterfall output is disabled until its FFT worker exists.

The outgoing backend property `tci.audio-channels=1|2` selects mono
or stereo RX (mono is the default); the two graph pins are independently
patchable even while the peer is disconnected.

## Graph blocks and server-side virtual rigs

Configured TCI rig endpoints now advertise a shared graph pin inventory:
`tci.<rig-uuid>.rx` (RX L/R), `.tx` (TX L/R and PTT),
`.iq` (IQ OUT), and `.waterfall` (IQ IN and spectrum OUT).
These nodes are **dormant descriptors**, not yet executable TX/IQ/FFT
processors. The PCM route and PTT authorization remain independently required.

A server-side virtual rig should have its own stable identity and listener
URL, bound to a registered server rig through the existing rig registry and
authorization path. A TCI listener already runs headlessly on rrserver and can
serve software running on that host or a trusted LAN/VPN. A true server VRig
with independent PTY/CAT/GPS devices, persisted virtual binding, and control
dispatch is not yet implemented; it must not bypass the backend worker.
