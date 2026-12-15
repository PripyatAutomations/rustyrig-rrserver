# Native flrig XML-RPC backend

The `flrig` rig backend connects directly from rrserver to flrig's XML-RPC
server. flrig retains serial/CAT ownership. There is no `rigctld`, Hamlib
subprocess, Python runtime, or libcurl requirement in this path.

## XML-RPC implementation

The HTTP transport and XML codec are independent C modules:

- `backend.flrig.c` maps rrserver CAT operations to flrig XML-RPC methods.
- `flrig.transport.c` performs bounded HTTP requests on the existing per-rig
  backend worker, using GIO sockets.
- `flrig.xml.glib.c` provides the default no-extra-dependency XML-RPC scalar
  codec, based on GLib GMarkup.
- `flrig.xml.libxml2.c` is an optional alternative response parser. Both
  codecs share the same request encoder and `rr_flrig_xml_codec_t` interface.

Build with `make FLRIG_XML=glib` (default), or
`make FLRIG_XML=libxml2` if `libxml2` development headers are installed.
Changing this option requires rebuilding rrserver objects; use a clean build
when switching codec configurations.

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

The first implementation supports VFO A/B frequency, mode read/write,
PTT read/write and transceiver identification. Capabilities, bandwidth,
split and advanced controls are intentionally a later layer.

## TX and operational safety

- TX is disabled unless `flrig.tx-enabled=true` **and** rrserver's own
  authorization allows transmission.
- A clean startup must observe PTT OFF before considering key-down requests.
- XML-RPC failures latch a TX inhibit. An explicit, verified PTT-OFF operation
  is necessary to clear the inhibit after ambiguous connection state.
- During normal shutdown rrserver attempts PTT OFF and reports an unconfirmed
  release rather than assuming it succeeded.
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

The XML codec tests exercise GMarkup, and libxml2 when installed. The transport
test starts a temporary Python-stdlib XML-RPC mock on the loopback interface
and performs native C HTTP calls. Python is **only** used for this test fixture.

Live interop against flrig, unsupported-VFO behavior, mode-name variation and
PTT safety still need hardware testing before production TX is enabled.
