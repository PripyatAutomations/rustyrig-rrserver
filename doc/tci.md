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

Use a verified `wss://` remote endpoint. `tci.pin-sha256` can pin the
TLS public key. Insecure remote `ws://` requires
`tci.allow-insecure-remote=true` and is strongly discouraged.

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

**Security:** The initial listener is restricted to loopback. It can
announce a rig status snapshot to TCI software, but authenticated session
authorization for incoming frequency/mode/PTT changes is not implemented.
It therefore remains read-only, independently of the backend's own TX
permission. WSS encrypts the listener but does not grant a TCI socket
the right to key a radio. Network-facing listening must await the
authenticated control bridge and compatible client authentication.

## Current scope

- Frequency and modulation are handled through the normal per-rig
  control worker. Incoming TCI VFO and PTT observations are cached.
- RX 16-kHz mono S16 TCI audio enters the existing authorized backend
  RX graph path, only if that path is connected. No implicit PCM route.
  Peers that do not support this format are not silently resampled.
- Incoming IQ streams are validated/counted but not yet exported to a
  graph IQ node or waterfall FFT. TX audio and TX_CHRONO are not yet
  connected to the RustyRig graph.
- TCI TX is permitted by default unless disabled with
  `tci.tx-enabled=false` in the backend block. Regular server TX
  authorization, liveness and watchdog controls still apply.

The independent **client-side** TCI listener for numbered virtual rigs
supports CAT/PTT control, disabled until started with `/tci on SLOT`
in rrclient. It is loopback-only, and routes TRX through the numbered virtual-rig
CAT binding and normal server PTT permission checks. The virtual rig
properties also permit explicitly disabling TCI TX requests. See the client
`doc/tci.md` for details.

This feature is development-stage until the server/client build,
third-party TCI interoperability and audio/IQ graph wiring are tested.
