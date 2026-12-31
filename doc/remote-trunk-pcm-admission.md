# Remote Trunk PCM: reciprocal admission (2026-12-30)

**Source-only, implemented / verify.** The media transport and fwdsp worker
lifecycle are **not** yet connected. No PCM frames are sent or received by
this change. Do not label a MESSAGE probe as media-ready or TX-authorized.

## Control-plane probe

The existing authenticated, nonce-bound peer probe now sends:

```text
<UUID nonce>|<canonical codec,rate,channels>|<PCM mask>
```

The mask is a single digit (0–3): bit 0 means a graph cable terminates on
the sending pair's **PCM IN**, bit 1 means a cable originates from its
**PCM OUT**. The counterpart must advertise the opposite direction. The
same canonical codec/rate/channels must be configured at both ends.

The server discards expired/noncanonical probes. Older probe bodies without
a mask are rejected (both rrservers need the prerelease update).
MESSAGE connectivity is independent and remains available when audio
profiles disagree or either PCM lane is unwired.

The server status reports `compatible` only when a codec match **and at
least one reciprocal PCM lane** exist, `unwired` when codecs match but
neither reciprocal lane is available, or `mismatch` for differing codecs.
These are negotiation observations, **not running-media statuses**.

## Media-worker admission API

`rrserver_message_routes_pcm_admit(block_id, incoming, profile, peer, endpoint)`
returns true only when the server still has:

- enabled node messaging and message trunks;
- an exact validated Remote Trunk Pair and non-off codec;
- the requested direction's local graph PCM pin wired;
- a currently routed mesh peer, exact peer UUID and endpoint;
- an unexpired authenticated nonce-bound profile exchange, equal caps and
  the **opposite wired PCM pin on the remote**;
- an unchanged authoritative routing document generation.

Incoming means peer **PCM OUT** feeds this site's graph sink. Outgoing
means this site's graph source feeds peer **PCM IN**.

This is **a short-lived candidate check**, not a resource reservation,
transport lease, stream-creation API, codec worker, or PTT grant. The future
audio session manager must revalidate it after reconnect / graph Apply / peer
changes, before starting either direction, and perform ordinary TX/PTT
authorization separately. Never invoke it on a realtime audio callback.
Keep media on the native binary transport and fwdsp, **never MESSAGE text**.

## Still to implement and test

Session identity and negotiated stream binding; authorized worker launch;
native PCM or fwdsp codec path; bounded timestamped jitter/buffer queues;
backpressure and reconnect/stop; drop/bitrate/error metrics; two-server test
with missing peer lane, mismatch, replay, stale route generation, and PTT
interlocks. The source guard
`rrserver/tests/test_remote_trunk_pcm_admission.py` is static and
does not establish runtime correctness.

## December 30 transport audit (C01)

The control plane and graph contract are present; a trunk media session is not.
The following ownership boundaries were verified on `v1.2.1-pre`:

- `librustyrig/include/librustyrig/message.route.h` defines the desired
  profile, profile validation, codec-to-fwdsp ID mapping, PCM pin descriptors,
  and exact per-block local cable readiness. The profile is saved intent,
  not a live stream.
- `librustyrig/src/message.audio.c` validates canonical codec/rate/channel
  tuples. LQ PCM is 16 kHz mono; HQ PCM is 44.1 or 48 kHz mono/stereo.
  G.722 and FLAC currently have 16 kHz mono presets. Opus has 16 kHz mono
  and 48 kHz mono/stereo presets. PCM uses S16LE and no codec worker.
- `rrserver/message.routes.c` performs the nonce-bound authenticated
  reciprocal probe and exposes `rrserver_message_routes_pcm_admit()`. That
  API is control-thread admission only; it is not a lease and cannot be
  called from a PCM callback.
- `rrserver/media.c` owns existing per-rig/SDR media channels, binframe
  handling, fwdsp encoder/decoder instances and their PCM callbacks. Those
  workers are currently keyed to media-channel UUIDs and existing rig/VFO
  media flows; there is no Remote Trunk session binding to them.
- `rrserver/relay.media.c` and `rrserver/relay.c` already relay subscribed
  client media and room voice between linked servers. Their inter-server
  application path fragments binframes into base64 fields in signed
  dictionary messages, reassembles them, and forwards to websocket clients.
  This is useful for existing room/client relay semantics, but it is not a
  suitable real-time Remote Trunk PCM transport: it is not a dedicated
  binary media lane, couples delivery to room/client subscriptions, and
  does not bind frames to the Remote Trunk block/profile/routing generation.
- `doc/media-frames.md` specifies the 28-byte binframe used on websocket
  media. Its header/payload semantics are reusable, but the existing
  websocket client stream ID is not a peer-to-peer trunk session identity.

### Transport decision

Do not send Remote Trunk PCM through MESSAGE, RPC request bodies, roomvoice,
or the base64-fragmented client media relay. Keep MESSAGE for discovery,
probe, lifecycle and diagnostics only. Add a dedicated authenticated
server-to-server binary media lane, using the existing binary frame codec
where appropriate, with a session envelope that binds at least:

- local trunk block UUID and remote peer UUID/endpoint;
- a fresh session ID/nonce and negotiated profile;
- direction and independent LQ/HQ stream identity;
- sequence number and monotonic timestamp;
- the routing generation/admission epoch used to create the session.

The session manager must run on a control/worker thread, revalidate
`rrserver_message_routes_pcm_admit()` immediately before activation and
on every relevant graph/peer/profile transition, and own worker/queue
lifetimes. It must stop stale sessions on graph Apply, peer loss, profile
change or authorization revocation. No socket I/O, allocation, codec launch,
waiting, or mutex acquisition belongs in an audio callback.

For compressed codecs, the manager launches/reuses the matching fwdsp
encoder and decoder behind the existing fwdsp boundary. Raw PCM bypasses
fwdsp codec workers. Each LQ/HQ clock remains independent; never infer 48 kHz
from HQ, silently resample, or combine their backpressure/sequence state.
Incoming audio may feed only the explicitly wired graph sink. Any route
that can reach a transmitter remains subject to the existing independent
PTT/TX authorization and interlocks; reconnect and module reload never
restore or grant keying.

### C01 result and next implementation boundary

C01 is audited. The next implementation is a dedicated mesh binary media
transport/session API and its bounded packet/queue contract, before wiring
it into the graph PCM executor. Reusing the existing JSON/base64 relay for
this would create a latency and lifecycle shortcut that is difficult to
remove later. No runtime media behavior changed by this audit.

### Existing binary-link substrate (follow-up audit)

A useful correction to the initial transport boundary: a generic binary
transport primitive already exists in `librustyaxe/transport.h`:
`RR_TRANSPORT_BINARY_MESSAGES`, `RR_TRANSPORT_EVENT_BINARY_MESSAGE`,
and `rr_transport_send_binary_message()`. The native WSS driver dispatches
WebSocket binary frames through that event. This means we should extend the
existing authenticated mesh link rather than introduce another socket,
transport driver, or fwdsp-specific network connection.

The current rrserver mesh adapter does not use that capability:
`rrserver/link.native.c:native_callback()` handles text
`RR_TRANSPORT_EVENT_MESSAGE` after mesh authentication but has no binary
message branch. The mesh sender in `rrserver/link.c` serializes dictionaries
and calls `rr_transport_send_message()`; there is no binary send API or
binary forwarding path. Thus the missing component is the mesh protocol
adapter and its routing/session envelope, not WebSocket binary support.

Next implementation should add a narrowly scoped binary mesh API and
dispatch path, with:
- explicit negotiated capability/version so older peers never receive
  unexpected binary frames;
- authenticated ingress peer binding, end-to-end origin/session identity,
  destination routing and bounded hop count;
- strict maximum frame size and bounded per-peer send queues/backpressure;
- no JSON/base64 conversion and no call from PCM callbacks;
- explicit drop behavior for unsupported peers, stale sessions, malformed
  frames, queue saturation and route loss.

Do not simply forward arbitrary binary payloads or trust source/destination
UUIDs carried by a frame. The envelope must bind the sender to its
authenticated mesh identity and the session created by the trunk control
plane. The existing link tree is a routing topology, not by itself a media
authorization grant.

### C06 finding: LQ and HQ must be separate negotiated lanes

The current `rr_remote_audio_profile_t` and saved `audio=CODEC,RATE,CHANNELS`
field describe **one** selected profile per pair. That is insufficient for
simultaneous LQ and HQ transports. Do not treat the current single-profile
implementation as satisfying C06.

The next schema revision should represent two optional profiles on the same
pair, independently:

- LQ: fixed 16 kHz mono; its own codec choice, session ID, sequence space,
  timestamp clock, bounded queue, counters and worker lifecycle.
- HQ: 44.1 or 48 kHz, mono or stereo; its own codec choice, session ID,
  sequence space, timestamp clock, bounded queue, counters and worker lifecycle.

Each lane may be OFF independently. A 48 kHz HQ lane must never determine the
clock of an LQ lane, and an LQ lane must never downsample or gate HQ. Never
infer 48 kHz from the generic word HQ. PCM remains S16LE at the exact selected
lane clock; compressed codec workers stay behind fwdsp.

The current two-bit PCM direction mask (peer IN / peer OUT) must become
lane-qualified. Negotiate local and remote lane capability plus wired
direction for each lane; require reciprocal directions independently for
LQ and HQ. One lane may be compatible and active while the other is unwired
or mismatched. The UI must report that per lane, not collapse both into one
green/amber status.

Use a versioned canonical offer containing both lane profiles and lane
direction bits. Because this is still early-adopter development, prefer a
clean versioned state/probe contract over ambiguous fallback parsing. Any
migration of existing single-profile records must be deterministic: classify
16 kHz presets as LQ and 44.1/48 kHz presets as HQ, leaving the other lane OFF;
reject invalid or ambiguous records rather than guessing.

This schema work precedes stream-session implementation. It is not a reason
to start PCM callbacks or workers before the binary mesh media envelope,
session binding and bounded queues are ready.
