# Site-addressed messages, graph wires and TDoA

Status (2026-12-26): **node-event message transport integrated, not a full RPC
or cross-site graph transport yet**. The existing authenticated mesh relay
remains the only wire transport. No server-side remote-code execution.

## Catalog versus telemetry

Resource catalogs are owner-authored, versioned, and kept current when
resources appear/disappear or their *capabilities/configuration* change.
Catalogs identify each resource by stable UUID, node owner, type,
supported channels/signals, nominal rates, access capability, and
availability/freshness. Removing a resource withdraws its descriptor.
Reconnect obtains a snapshot, followed by signed catalog deltas. Cache
status is never confused with an authoritative live observation.

The catalog must not continuously replicate rapidly changing readings.
A newly opened resource displays its **last authoritative state snapshot**
with an observed timestamp and a freshness/stale indicator. To receive
future values (VFO, PTT, S-meter, GPS, FFT rows, decoder events, recording
progress), the consumer **explicitly subscribes**, choosing topic, max
update rate, and, where relevant, quality. Disconnect/timeout revokes the
subscription; the last observed value remains labeled stale. An
unsubscribed client receives no unsolicited live values except
safety/ownership invalidations. This contract needs to be applied across
remaining legacy catalog/state publishers; it is not claimed complete.

## Lightweight addressed node events — first implemented slice

Server RustyScript may call:

`cluster.node.send(node_uuid, "user.my-topic", "small UTF-8 payload")`

The relay signs a `link.application` envelope with
`kind=node-event`, authenticated origin/destination and a unique nonce,
using existing end-to-end identity verification. Intermediate rrservers
forward through the existing tree, with the link's hop TTL; they cannot
alter the signed event content or spoof the sender. The existing receive
path verifies trusted identity, signature, destination, nonce, and ingress.

The receiving rrserver must explicitly set:

`mesh.node-messages.enabled=true`

Otherwise the event is dropped. Only `user.`-prefixed topics containing
alphanumerics, dot, underscore and hyphen (6–96 chars total), and payloads
of at most 4 KiB, are accepted. Delivery is rate-limited to
20 events per authenticated origin per second (up to 256 origin quotas).
A successful delivery emits the local
event-bus topic `cluster.node.message` with `origin`,
`destination`, `topic`, `body`, `authenticated`. Scripts must
individually subscribe to the local event if they want to act on it.
This is **data transport only**, never an instruction to execute an
arbitrary script, CAT command, PTT, GPIO operation or shell command.
Neither queued-offline replay nor at-least-once delivery is implemented.
A successful `cluster.node.send` means queued at an available route,
**not accepted or processed by the target**. Each direct mesh hop advertises the optional `node.event-v1`
capability; send attempts fail locally if the next hop has not announced
it, rather than disconnect an older decoder with an unknown message kind.
There is no automatic downgrade, end-to-end destination capability
advertisement or delivery acknowledgment yet.

For proper request/reply RPC later, add correlation ID, expiration,
idempotency key, accepted/failed/timeout response, registered method names,
per-method permissions and request ACL. Never expose a generic remote
`execute` method; no node event should bypass the normal PTT watchdog.

## Graph UI concept: separate MESSAGE and media edges

Do not make every remote wire a raw WebSocket. Proposed graph components:

- **Node Message TX / RX**: one typed `MESSAGE` port, topic filter,
  target node/resource UUID, delivery status, counters, error/TTL;
  no implied hardware capabilities.
- **RPC Client / RPC Service**: request and reply MESSAGE pins,
  registered method schemas and correlation, optional CV/BOOL adapters
  to translate approved measurements into commands. An RPC Service
  runs only named methods after permission checks.
- **Remote Trunk IN / OUT**: persistent graph pair binding local pins to
  a named remote graph endpoint. The pair negotiates typed signal families
  and creates subscriptions only for connected pins; it is not itself a
  protocol or a blanket permission grant.
- **Remote Audio / Spectrum / IQ transport**: separate bandwidth-aware
  stream types. The MESSAGE/RPC lane is bounded control/telemetry,
  not a substitute for PCM, FFT rows or IQ sample blocks.

One underlying mesh link multiplexes these resources. Graph wiring is
declarative; its executable adapters use the common wire
connect/disconnect/hit-test/undo logic and retain stable block IDs after
remote disconnect. The application can use the node-message API without
opening the routing editor.

## Repeater example

An SDR site does local COS/squelch/demodulation and sends authenticated
`user.repeater.cos` observations to a coordinator. This may trigger a
*local* relay control graph, but only if its server owner has installed
an allowed service or graph cable. Audio flows via dedicated codec
transport, not as a large event JSON. A network outage must not
leave PTT latched or replay delayed TX commands on reconnection.

## TDoA: timing is distinct from messaging

Time difference of arrival requires synchronized sampled IQ, **not**
just arrival times of websocket script events. Necessary foundations:

1. At each site, a disciplined sample clock (prefer GNSS PPS plus
   GPSDO or accurately measured clock offset/drift). NTP/Starlink latency
   alone is not sufficient for precise RF TDoA.
2. A timestamped sample capture graph block reporting node UUID,
   receiver UUID, clock source/quality/uncertainty, RF center, sample rate,
   sample index, PPS epoch, frequency offset, and overrun/discontinuity.
3. An addressed **arm-capture** method with common future UTC epoch,
   correlation ID, expiration, ACK and local scheduling, then bounded
   actual sample capture at each site. Safety policy does not depend on
   remote liveness.
4. Cross-correlation of matching signal windows, correcting sample
   clocks and frequency errors; publish `delta_t`, confidence and
   uncertainty. For short acquisitions the RR server can exchange
   appropriately bounded IQ chunks via separate lossless media transport;
   for constrained WAN, consider site-local preprocessing or correlation
   features with explicit accuracy tradeoffs.
5. A solver combining at least three suitably placed sites (and better
   four or more), accurate antenna coordinates and propagation assumptions
   to estimate location and error ellipse/hyperbola intersections.

The catalog advertises clock capability and receiver metadata, not
per-sample measurements. Subscribers receive capture progress and
results, not continuously flooded IQ. Avoid conflating received network
time or link RTT with sample capture time.

## Validation plan

- Wire-codec roundtrip accepts `node-event`, rejects unknown kinds.
- Two authenticated linked rrservers: sender, receiver opt-in, spoofed
  signer rejection, nonce replay, expired TTL, reconnect without replay.
- Three-node relay: destination-only delivery and signature retention.
- No listener/consumer: event does not trigger hardware or script work.
- Catalog snapshot/delta and live telemetry subscription convergence.
- TDoA: common-sample-clock simulator injecting known fractional sample
  delay and sample-rate drift; verify recovered lag and uncertainty.

Implementation builds and live tests are not claimed to have run.

## Implementation progress (December 26, 2026)

The shared `librustyrig` graph now registers `RR_AG_SIGNAL_MESSAGE`
(4096-byte limit), plus declarative Node Message TX/RX, RPC Client/Service,
and Remote Trunk IN/OUT blocks. These inherit existing typed wire IDs,
connection, disconnection and fan-out. MESSAGE permits bidirectional
request/reply pins without loosening PCM feedback prevention.

`rpc.message.h` defines a bounded UTF-8 `RRPC1` request/reply envelope:
kind (Q/R), UUID correlation, UTC expiry in milliseconds,
method (or `ok`/`error` reply status), and body. It is data-only.
`message.trunk.h` defines a named endpoint adapter with a configured
remote node UUID, exact incoming origin/topic match, and explicit active
state. The host's enqueue callback performs network scheduling; its ingress
callback emits to graph wires after mesh signature/identity verification.
Those host bindings and UI properties are not yet installed, so graph
descriptors alone do not create live network trunks.

Server RustyScript exposes:

- `cluster.rpc.request(node_uuid, method, body, timeout_ms)`: returns
  the correlation UUID if queued to the existing authenticated mesh.
- `cluster.rpc.reply(origin_uuid, request_wire, "ok"/"error", body)`:
  replies to a non-expired request body.
- `cluster.rpc.parse(wire_body)`: returns a dictionary with
  `reply`, `correlation`, `method`, `body`, `expires_utc_ms`,
  and `expired`, or null for invalid data.

Wire topics are `user.rpc.request`, `user.rpc.reply`, and
`user.trunk.<endpoint>`. Scripts still consume `cluster.node.message`
only after explicitly subscribing; handlers must check the trusted event
origin and authenticated flag, reject expired requests, authorize the
requested method against local policy, and deduplicate correlation IDs.
The packet's method string is NEVER executable authority. A reply must
be accepted only from the node to which its original request was sent.
Request enqueue success is not remote acceptance or completion.

Outstanding: bind graph block properties and persistent remote trunk
identities to rrserver/rrclient runtime adapters, method registry/ACL
and reply correlation table, response timeout processing,
resource snapshot/subscription integration, observable counters,
and authenticated multi-node integration tests. CI/build not run for
this slice.
