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
tci.tx-resample=true       # optional; default true, 44.1 kHz HQ → 48 kHz TCI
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
- The backend requests 48-kHz S16 receiver audio with a configured
  mono/stereo channel count. Incoming INT16/INT24/INT32/FLOAT32 samples
  are normalized and sent only through the explicitly connected RX L/R
  pins into the HQ mixer. Its existing FIR converts native rates into the
  ordinary 16-kHz RX bus; no implicit speaker path or stereo downmix.
- Incoming IQ streams are validated and counted as complex frames;
  the server IQ-to-graph executor and waterfall FFT are not yet connected.
- TX HQ audio now enters a bounded graph-to-backend queue **only** for
  separately patched TCI TX L/R lanes. The existing per-rig CAT worker
  answers incoming ExpertSDR3 `TX_CHRONO` requests with precisely the
  requested count of S16 `TX_AUDIO_STREAM` samples, when available.
  The worker requires a locally requested and remotely confirmed PTT ON.
  Incoming `trx:true` notifications alone cannot authorize media.
  Unavailable/stale samples are omitted rather than replayed, and a
  committed graph Apply invalidates queued data. The optional,
  default-enabled `tci.tx-resample` adapter uses the existing shared
  bandlimited stereo FIR to convert a native HQ graph clock (including
  44.1 kHz) to TCI's 48 kHz transport clock **inside the CAT worker**,
  not inside the real-time graph output callback. Turning it off requires
  native 48 kHz input. Source-clock changes and graph Apply reset its
  filter history instead of combining incompatible epochs.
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


### IQ is a native graph signal, not audio

`tci.<uuid>.iq / IQ OUT` carries complex I/Q samples at the negotiated
receiver rate, with RF center frequency metadata. No demodulation, audio
resampling, or conversion to PCM happens inside the TCI backend.
The TCI protocol's distinct `RX_AUDIO_STREAM` is an independent optional
PCM resource; its presence does not mean IQ was converted into audio.

IQ subscription follows the saved graph connections from `IQ OUT` to
any typed consumer, not just the RF waterfall. Demodulators, filters,
spectrum analyzers, and other consumers belong in separate blocks.
For now, the server's executable IQ consumer is the separately wired
`TCI Waterfall` FFT. Generic server IQ fanout remains an integration
task and must not be confused with a working demodulator.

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
PTT grant is created. TCI TX cables now feed the backend's bounded
48-kHz HQ queue, with actual WebSocket TX_AUDIO emission paced by peer
TX_CHRONO and gated by the existing backend PTT authorization.
The waterfall output is disabled until its FFT worker exists.

The outgoing backend property `tci.audio-channels=1|2` selects mono
or stereo RX (mono is the default); the two graph pins are independently
patchable even while the peer is disconnected.

## Graph blocks and server-side virtual rigs

Configured TCI rig endpoints now advertise a shared graph pin inventory:
`tci.<rig-uuid>.rx` (RX L/R), `.tx` (TX L/R and PTT),
`.iq` (IQ OUT), and `.waterfall` (IQ IN and spectrum OUT).
RX and TX PCM workers are now attached to their respective saved
graph cables. IQ output and RF spectrum FFT remain dormant.
The PCM route and PTT authorization remain independently required.

A server-side virtual rig should have its own stable identity and listener
URL, bound to a registered server rig through the existing rig registry and
authorization path. A TCI listener already runs headlessly on rrserver and can
serve software running on that host or a trusted LAN/VPN. A true server VRig
with independent PTY/CAT/GPS devices, persisted virtual binding, and control
dispatch is not yet implemented; it must not bypass the backend worker.
