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

## RPC implementation follow-up: December 26, 2026

A bounded RPC lifecycle broker is now compiled into rrserver. The pending
request registry supports up to 256 concurrent calls, 100–60000 ms request
timeouts, exact expected responder UUID, reply correlation/expiry matching,
one-time completion, cancellation, and timeout events. A separate 1024-entry
request replay table rejects reuses of an authenticated origin + correlation
UUID until expiry, including freshly signed retransmissions. Expired calls
are not re-sent or resumed after a partition/restart.

`cluster.rpc.response` is emitted only for a matched, authenticated reply,
with `origin`, `destination`, `correlation`, `status`, `body`,
`authenticated`. `cluster.rpc.timeout` carries the correlation,
destination, and timeout status. Additional RustyScript natives:
`cluster.rpc.pending()`, `cluster.rpc.cancel(correlation_uuid)`,
and `cluster.rpc.stats()`. Stats are snapshot-only, not broadcast.

An opt-in C service registry provides named methods with per-caller
authorization. It runs on the control thread and must never run heavy
DSP or blocking network operations. No generic `execute` method exists.
The first two services are read-only and use the server's authoritative
local rig registry, not the cached cluster catalog:

- `cluster.site.info` (empty request body): node UUID, current rig count.
- `cluster.site.rigs` (optional decimal offset request body): up to eight
  rig descriptors per page, `total`, `offset`, `next`. Descriptors
  contain UUID, alias and room only; no live VFO/PTT or audio data.

Both return UTF-8 JSON with `schema=1`, `kind=snapshot` and
`observed_utc_ms`. Every page is a new observation, not a transactionally
frozen catalog revision. The client should refresh if the catalog changes
while paging.

Receiver configuration defaults:

```ini
mesh.node-messages.enabled=false
mesh.rpc.site-info.enabled=false
mesh.rpc.site-info.allowed-nodes=
mesh.rpc.inventory.enabled=false
mesh.rpc.inventory.allowed-nodes=
```

An administrator enables node messaging on the destination, enables only
the required RPC methods, and allows the calling rrserver UUIDs as a
comma-separated list. Explicit `*` in the allowlist permits any
*already enrolled and cryptographically authenticated* node; blank always
denies. No RPC service is authorized solely by possessing a signed packet.

A new shared graph test simulates two local graphs separated by a
message-send callback: outbound trunk -> checked origin/topic ->
remote inbound trunk -> consumer. Disconnect, incorrect origin and
oversized payloads are checked by separate tests. A synchronous
MESSAGE graph callback depth limit of 16 prevents unbounded local
recursion; it is **not** a substitute for end-to-end trunk loop IDs and
hop budgets.

### Remaining end-to-end work

Remote Trunk MESSAGE adapters are graph-native **primitives**, not yet a
runtime-installed editor block binding. A proper implementation must extend
the authoritative revisioned `rr_audio_route_document_t` and Local/Remote
editor properties to persist destination node, endpoint, port identities,
direction, and ACL. Activation must require valid saved wires and
authorization; disconnect retains block identities/wiring without keeping
an old grant active. The server owns the network event-loop adapter, not
the DSP callback. New applications must not create a parallel hidden
routing model.

Real two- and three-node authenticated deployment tests remain mandatory,
including mixed-version capability negotiation, link reconnection,
replayed/expired messages, ACL failures, dispatch timeouts, no-PTT-on-failure,
and bounded malformed input. The source commits have **not** been compiled
in this environment; do not report successful CI or live mesh validation.

## Remote Trunk pair authorization (December 26 follow-up)

Remote MESSAGE Trunks are now first-class add-ons inside the SAME revisioned
routing document used by Remote Routing. Five native block types are provided:

- `rustyrig.message.source` — local RustyScript `MESSAGE OUT`.
- `rustyrig.message.sink` — local event `MESSAGE IN`.
- `rustyrig.message.trunk.out` — consumes local MESSAGE; forwards via
  existing authenticated node-event mesh.
- `rustyrig.message.trunk.in` — receives a verified peer's matching
  node-event and emits MESSAGE through local saved graph cables.
- `rustyrig.message.trunk.pair` — one bidirectional block with
  `MESSAGE IN` (socket 1) and `MESSAGE OUT` (socket 2), sharing peer
  node UUID and endpoint. Existing one-way IN/OUT blocks remain valid.

Each remote adapter stores `remote-node-uuid|endpoint` as its persisted
state. Pin direction and exact peer UUID are validated with the ordinary
native IC graph cable validator. Saved cables survive node disconnects.
Network grants and live state are **never** persisted as trust in the
routing document.

**Both admins must authorize the pair independently.** An operator with
remote-routing edit permission for site A cannot create or edit site B's
routes using a MESSAGE, RPC, or a trunk. Site B must separately be opened in
Remote Routing with its own valid admin session/graph-edit lock. Each
administrator explicitly creates and Applies their half. A valid wire on
site A alone grants no access to site B. The target site rejects packets
without an applied, wired IN block addressed to that exact authenticated
origin node UUID and endpoint.

One-way example:

```
Site A (authenticated node UUID A):
  MESSAGE Source --MESSAGE--> Remote OUT [node=B, endpoint=repeater]

Site B (authenticated node UUID B):
  Remote IN [node=A, endpoint=repeater] --MESSAGE--> MESSAGE Sink
```

Reverse traffic needs another OUT on B and IN on A with corresponding
locally authorized saved cables. The existing on-page trunk pairs are
different: they connect pages within one graph, not independent host ACLs.

Enable on each receiving host only if desired:

```ini
mesh.node-messages.enabled=true
mesh.message-trunks.enabled=true
```

`routing.server.message.emit(source_id,body)` injects ONLY through a
saved MESSAGE Source on the local server. The event
`routing.server.message` is emitted ONLY for a saved MESSAGE Sink; the
event includes source, sink, body, and authenticated origin indication.
An authenticated remote IN cannot wire directly to another remote OUT;
no implicit transit, RF PTT or CAT privilege follows a MESSAGE connection.
Peer messages are bounded to 4 KiB; the mesh enforces existing origin
verification and per-node rate limiting.

A read-only, explicitly registered RPC method `cluster.trunk.pair` accepts
the endpoint as its body and checks whether the *requester's authenticated
node UUID* has a matching, wired local IN endpoint on the destination host.
It cannot acquire edit locks, alter the graph or replace the destination
host's signed ACL. It is a diagnostic/compatibility probe, **not** a
persistent grant or connection lease; receiver-side graph validation is
repeated for every incoming message.

Graph SOURCE/SINK delivery and remote adapter routing are now connected
on the rrserver control thread through `message.routes.c`. This does not
replace the normal RPC service ACL mechanism.

Remaining before broad beta: verify the rrserver/client build, exercise
real signed two-node traffic and reconnection, validate editor add/drag/
wire/remove on both hosts, add authenticated pair state telemetry with
expiry and link-change invalidation, and test throughput/failure behavior.
Do not claim live compatibility until these tests run.

### Bidirectional paired-block setup

On A, create `Remote Trunk Pair` with peer UUID B and endpoint
`repeater`; on B create another `Remote Trunk Pair` with peer UUID A and
the same endpoint. Each must be edited under its OWN Remote Routing lock,
with independent authorization to edit the corresponding rrserver graph,
then Apply each host separately. Wire local `MESSAGE Source -> Pair
MESSAGE IN` and `Pair MESSAGE OUT -> MESSAGE Sink` on each site for
two-way operation. No automatic peer-side graph edit occurs.

A pairing RPC only checks that the peer has the corresponding committed
IN socket and a saved cable. It cannot establish an administrator session,
obtain a remote graph lock, create the other side, or authorize itself.
Deleting or unwiring either end immediately makes that direction unable
to deliver to the corresponding local sink. Pair activity indicators
require a future explicit subscription/transport acknowledgment; a saved
descriptor by itself is not a live connection.

### Operator-facing Remote Trunk Pair stabilization

Remote Routing now presents **Remote Trunk Pair** under Routing. The
one-way IN/OUT blocks and MESSAGE Source/Sink are grouped under
**Messages (Advanced)**. The pairing Properties dialog exposes the
exact selected site's UUID so the operator can copy it to the opposite
host. Both hosts must independently obtain the existing graph-edit
lock and Apply their own document; no mesh message grants remote
administrator permissions.

For a two-way MESSAGE link between A and B:

1. On A, add Remote Trunk Pair, enter peer UUID B and endpoint `repeater`.
   Wire local Source → Pair MESSAGE IN and Pair MESSAGE OUT → local Sink.
   Apply A's revisioned graph.
2. On B, repeat with peer UUID A and the identical endpoint.
   Apply B's graph under separately authorized graph-edit permission.
3. Enable `mesh.node-messages.enabled=true` and
   `mesh.message-trunks.enabled=true` on the receiving sites.
4. Publish `routing.server.message.emit("message.source.1","ping")`
   through site A's saved Source. Site B's configured Sink emits
   `routing.server.message`; handlers must subscribe explicitly.

The read-only `cluster.trunk.pair` RPC now returns a versioned on-demand
JSON snapshot with `rx_wired`, `tx_wired`, `observed_utc_ms`, and
`live:null`. The receiving server requires a matching authenticated
origin and saved local wiring to answer. **This is not a connection
acknowledgment or an enduring grant.** The editor reports local TX/RX
wiring independently and explicitly says remote status is unverified
until a live status subscription is implemented.

For performance, the server caches its compiled MESSAGE graph by the
authoritative route generation. Graph Apply builds a new generation
lazily; active event dispatches hold an immutable reference and reject
deliveries from a stale generation. An invalid graph fails validation
before replacing the currently applied routing document. The cache
is released on relay teardown. Wrong-origin and disconnect/reconnect
behavior is exercised by deterministic two-node pair unit tests,
added to the manual shared-library CI workflow.

**Current capability boundary:** Remote Trunk Pair currently transports
bounded MESSAGE events over the existing authenticated node-message mesh.
It does **not** yet transport PCM audio, I/Q sample streams, CV, serial
bytes or hardware PTT over graph wires. Those must use explicit typed
transport adapters and negotiated/authenticated media paths, with
server-local hardware grants; do not advertise this as a complete
general-purpose media trunk. For WAN sites, keep SDR IQ local and use
compressed audio/spectrum summaries by default.

Remaining operational prerequisites: successful compile and package
tests, signed live two-rrserver connection/reconnect test, an
authenticated live pair-status subscription/lease, and signal-specific
network adapters for PCM/CV/serial as required. No CI pass or
live mesh test is asserted by these source commits.

### Authenticated live status and codec profile preflight

A subscribed Remote Routing viewer now triggers bounded, round-robin
`user.trunk.probe.<endpoint>` node events (at most two probes per UI tick).
The receiving owner verifies the signed link identity before any dispatch,
requires the corresponding committed incoming MESSAGE graph cable, and
responds only to the authenticated origin with the same one-time nonce.
The sender validates the expected node UUID, endpoint, nonce, generation
and expiry. The existing `status-media` subscription carries compact
`trunk_status` entries. Indicators: green for a recent authenticated
MESSAGE acknowledgment, amber while connecting, red if there is no mesh
route, grey if unwired. The 13-second freshness bound prevents stale
acknowledgments from surviving a partition. Edits clear readiness by
graph generation; tab close stops probes.

The audio profile is independent of these MESSAGE acknowledgments.
If a Remote Trunk Pair has a non-OFF audio profile, its block remains
amber even if MESSAGE is green, labelled *audio pending negotiation*.
There must be a separate verified media-ready event before painting it
green. A successful control-plane ACK never means a PCM/codec stream,
physical audio sink, or PTT capability is active.

The routing Properties dialog saves codec preference and actual PCM
format without starting workers. Built-in fwdsp codec IDs are chosen
according to the exact profile: `opus` (16k mono), `op48` (48k mono),
`ops2` (48k stereo), `g722` (16k mono) and `flac` (16k mono).
Raw PCM LQ/HQ bypasses the *codec* worker. Media negotiations must
require identical codec, clock and channel count on both separately
authorized hosts; never guess a fallback or silently convert 44.1/48k.
The fwdsp codec subprocesses belong to the media lifecycle on each host,
not to the MESSAGE mesh or renderer.

PCM warning: S16LE bitrate = sample_rate × channels × 16 bits/sec
(excluding framing/IP/TLS/WebSocket headers). This is **per active
direction**: 16k mono = 256 kbit/s, 44.1k mono = 705.6 kbit/s,
44.1k stereo = 1411.2 kbit/s, 48k mono = 768 kbit/s, 48k stereo =
1536 kbit/s. Bidirectional traffic doubles these figures.
A user can continue with PCM or return to the same dialog to select a
compressed codec.

**Important remaining implementation:** Although the audio preference,
validation, worker ID mapping and bandwidth warning are committed,
the pair currently has MESSAGE pins, not executable PCM/audio pins.
The implicit fwdsp worker pair, authenticated media stream, graph PCM
connection, codec negotiation/ACK, and codec stop/cleanup on disconnect
are NOT yet wired end-to-end. Do not claim a functioning audio stream
or that the top-left LED confirms one.

### Peer codec comparison and conservative status (next development slice)

The authenticated Remote Trunk readiness packet now contains a one-time
UUID nonce plus a strictly bounded canonical codec offer
`CODEC,RATE,CHANNELS`. The receiving rrserver selects the saved profile
of the **exact wired receiving block**, and echoes its own profile with
the original nonce. Only the expected cryptographically authenticated
origin can complete the pending nonce. Both sides compare codec,
actual sample clock and channel count exactly; there is no codec,
clock or mono/stereo fallback. Duplicate blocks sharing an endpoint
cannot borrow another block's wiring.

Status data extends `trunk_status` to
`block_id=connected|connecting|disconnected|unwired,off|pending|compatible|mismatch;`.
The GTK top-left LED stays amber for agreed audio that has not
actually started, and turns red on a verified codec mismatch;
green requires a live authenticated MESSAGE connection with no
unstarted audio requirement. The status subscription never starts
an audio subprocess.

Probes have a separate `user.trunk-probe.*` control topic namespace,
distinct from all user `user.trunk.*` MESSAGE endpoints. Their
aggregate rate is bounded across concurrent subscribed editors. A
relay restart invalidates pending probes. A changed authoritative
graph revision revokes the old acknowledgment.

**Still outstanding:** selecting mutually compatible profiles is only
preflight. Graph-native PCM L/R pins, an authenticated negotiated media
channel and automatic per-direction fwdsp encoder/decoder lifecycle
must be added before the pair can transmit audio. PCM remains a
separate media path; never encode it inside MESSAGE node-events.
