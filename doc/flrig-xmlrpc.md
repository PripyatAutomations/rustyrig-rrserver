# Native flrig XML-RPC backend

The `flrig` rig backend connects directly from rrserver to flrig's XML-RPC
server. flrig retains serial/CAT ownership. There is no `rigctld`, Hamlib
subprocess, Python runtime, or libcurl requirement in this path.

## XML-RPC implementation

The HTTP transport, shared XML-RPC request writer, and selectable response parser are independent C modules:

- `backend.flrig.c` maps rrserver CAT operations to flrig XML-RPC methods.
- `flrig.transport.c` performs bounded HTTP requests on the existing per-rig
  backend worker, using GIO sockets.
- `flrig.xml.glib.c` provides the common request writer and default GLib GMarkup response parser, supporting nested XML-RPC arrays, structs, booleans and scalars.
- `flrig.xml.libxml2.c` is an optional alternative response parser. Both parsers implement the `rr_flrig_xml_parser_t` interface.

Build with `make FLRIG_XML=glib` (default), or
`make FLRIG_XML=libxml2` if `libxml2` development headers are installed.
Changing this option requires rebuilding rrserver objects; use a clean build
when switching parser implementations.

The HTTP layer is separate, so other XML-RPC engines or HTTP providers can
be added without changing CAT method dispatch or user configuration.

## Rig settings

```ini
[rig:rig0]
backend = flrig
vfos = A B
flrig.host = 127.0.0.1
flrig.port = 12345
flrig.timeout-ms = 2000
flrig.tx-enabled = false
```

Use the same backend in **SrvRouting → Add/Configure Rig**. For `flrig`,
the backend endpoint field is the hostname/IP, and the numeric field is the
**XML-RPC TCP port**, not a serial baud rate. The default is localhost:12345.
Use `vfos = A` when the radio/flrig configuration has no independently
readable VFO B.

The backend supports VFO A/B frequency and mode read/write with verification, PTT readback and guarded TX, transceiver and version identification, advertised modes and bandwidths, split, VFO swap, volume, power, and lower-rate meter observations. Unsupported VFO B is disabled when A remains reachable. Bandwidth readback and numeric writes use flrig's `rig.get_bwA/B` and `rig.set_verify_bandwidth`; writes require the requested VFO to be confirmed active so a VFO-B change cannot accidentally modify VFO A. flrig may round to an advertised supported width. Hardware interoperability still needs validation.

## TX and operational safety

- Newly configured flrig rigs enable the experimental CAT TX checkbox; TX requires `flrig.tx-enabled=true` **and** rrserver's own authorization. Previously saved settings are preserved.
- A clean startup must observe PTT OFF before considering key-down requests.
- XML-RPC failures latch a TX inhibit. An explicit, verified PTT-OFF operation
  is necessary to clear the inhibit after ambiguous connection state.
- A configurable per-rig CAT PTT watchdog (`flrig.ptt-max-ms`, default 30000) attempts a release when transmission exceeds its limit, then latches TX inhibition. During normal shutdown rrserver attempts PTT OFF and reports an unconfirmed release rather than assuming it succeeded.
- If the network or flrig itself dies while transmitting, rrserver **cannot
  guarantee RF release**. A hardware PTT watchdog/timeout is strongly
  recommended before enabling remote TX.

Bind flrig's XML-RPC server to localhost or a trusted interface. It is a rig
control endpoint, not rrserver's authenticated remote user protocol.

## Tests

Run from the repository root:

```sh
sh rrserver/tests/test_flrig_xml.sh
sh rrserver/tests/test_flrig_transport.sh
```

The XML parser and request-writer tests exercise GMarkup, and libxml2 when installed. The transport
test starts a temporary Python-stdlib XML-RPC mock on the loopback interface
and performs native C HTTP calls. Python is **only** used for this test fixture.

Live interop against flrig, unsupported-VFO behavior, mode-name variation and
PTT safety still need hardware testing before production TX is enabled.

## Connection-state telemetry and tests

SrvRouting rig backend blocks now display high-contrast **Connecting**, **Connected**, **Reconnecting**, **Disconnected** and (for flrig's TX latch) **TX inhibited** backgrounds. These use the common rrserver CAT worker poll health for all backend types and do not alter graph layout. The properties dialog includes Test Connection, a read-only worker-queued CAT probe, and flrig version, last reply timestamp and last error. The test-only Python mock supports injectable XML-RPC faults, missing VFO B, PTT readback failure and timeout; no Python dependency is introduced for rrserver runtime. Shared backend-worker state transitions have regression tests.

**Implementation is committed but compilation, automated tests and live flrig TX remain unverified.** A CAT software watchdog is not a substitute for a physical hardware PTT timeout.
