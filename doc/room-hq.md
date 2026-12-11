# Room HQ mode (+H)

`/mode #room +H` requests high-quality audio, and `-H` returns to
ordinary quality. The mode is independent of `+m` moderation, `+v`
voice privileges and all radio/SDR PTT grants. Room operators (`+o`)
or staff may change it, on any joined ordinary, rig or SDR room.
The preference is persisted in the room_chat_modes SQLite table.

## IRC-like modes on every room

Room modes are persistent and available to **ordinary, rig, and SDR rooms**
under the same room-owned policy. They never grant radio CAT/PTT, KEY,
transmitter, serial, or SDR hardware permissions:

| Mode | Meaning |
| --- | --- |
| `+m / -m` | Moderate/unmoderate room text chat and room-only voice. When moderated, speaking requires `+v`, `+o`, or server staff. |
| `+v USER / -v USER` | Grant/revoke the named member's room voice privilege; this is not a rig PTT grant. Supports the verified `USER@home-site` identity. |
| `+o USER / -o USER` | Grant/revoke room operator. Operators can change `+m`, `+H`, and `+v`; only server staff can appoint/revoke operators. |
| `+H / -H` | Prefer HQ audio/return to normal audio. Does not change the speaker or operator permissions. |
| `+b REGEX / -b REGEX` | Add/remove a persistent case-insensitive POSIX extended-regex ban matching authenticated usernames. A matching member cannot join, send text or room voice, publish typing presence, change modes, or edit the topic. |
| `+i / -i` | Enable/disable invite-only JOIN. Existing room operators and server staff may join; other accounts need a one-use `/INVITE`. |
| `+s / -s` | Mark a room secret: suppress it from the home server's ordinary flat and tree room listings unless the viewer is a current member or server staff. |

Room membership is required before changing modes. Mode changes are
broadcast to the joined room and audited. The `+m` and `+H` room flags
and all `+v`/`+o` member grants are **persistent SQLite state**; JOIN,
PART, disconnect, and ordinary server restart do not revoke them.
Every JOIN and explicit `/mode #room` query replays the stored flags
and the member grants, including those of users who are currently offline.
Use explicit `-m`, `-H`, `-v USER`, `-o USER`, and
`-b REGEX` to revoke modes and bans. A room operator cannot install
a `+b` regex matching their own authenticated account name. Bans
apply immediately to already-joined users (who are quieted but remain
present until they PART), and prevent subsequent JOIN until removed.
Regex patterns are case-insensitive, are at most 96 characters, and
must be sent as one argument without whitespace. The `+b` list is
included in the persisted mode snapshot after JOIN. Topic updates
are always operator-only (`+o` or server admin/owner); users may still
read topics without operator status.
The grants remain tied to the verified `username@home-site` identity
across sessions, not a temporary connection or nickname slot. If `+m`, `-v`, or `-o`
revokes an already-keyed voice member's right to speak, the server
releases that microphone immediately and notifies listeners. Rig/SDR
rooms retain their separate radio authorization; enabling `+v` there
does not magically enable chat-room microphone transport in those rooms.

## Invites and secret-room visibility

An operator (`+o`) or `admin|owner` user already in the room can
issue `/invite #room USER`. The server stores the invitation in SQLite
by authenticated username and verified home-site identity; a mesh
recipient is written as `USER@home-site`. Local connected recipients
receive a notification. An invitation survives reconnect and restart
until consumed by the recipient's **next successful JOIN**; a failed
JOIN does not consume it. It is not a permanent membership exemption:
after PART, a second JOIN needs another invitation while `+i` is set.
Operators and staff retain their ordinary access. Room `+b` bans take
precedence even when someone has an invitation.

`+i` and `+s` are persistent channel flags, independent of rig/SDR
hardware permissions, codecs, and PTT. The local `+s` filter applies
to ordinary server room-list and tree rendering. **Mesh catalogs need
separate signed visibility metadata and recipient-filtered relay
serialization** before a remote home's secret room can be considered
hidden throughout the cluster. Do not treat `+s` as an access-control
boundary; `+i` and the underlying permissions enforce entry.

**Rig backend room keys (+k):** SrvRouting's owner/superadmin-only
"Configure rig backend" properties include a masked *Room join key* field
and an explicit *Remove configured key* checkbox. Saving a nonempty key
stores it only in the server's rig backend configuration (the `room-key`
setting, or `[rig:alias] room-key` in a file-managed deployment).
A blank field leaves an existing key unchanged. The client receives only
`room_key_set`, never its plaintext value; room MODE lists report only
`+k` or `-k`. `+k` is derived from backend configuration and cannot be
changed through `/mode`.

To join a protected rig or its associated VFO room, use
`/join #room KEY`. The provided key is checked privately by the owning
server, not added to a room catalog or broadcast. It must travel over
a trusted encrypted transport: do not enter secrets through unencrypted
WebSocket or IRC links. Currently keys are server-side configuration
secrets, not end-to-end cryptographic room authentication.

**Cluster secrecy:** signed catalog records for a `+s` local room
and its corresponding rig/VFO descriptors are marked `server-only`.
Linked servers retain them for room routing, but ordinary clients do
not receive these records in public room lists, remote trees, or
inventory. This only prevents casual discovery, not a determined
participant from learning room names through other channels.
Known room names remain joinable without extra authorization unless
`+i`, `+b`, or `+k` is active. The private rig key is never included
in either client or server catalogs; only a key-required flag may be.

`+e`, `+I`, and quiet-only `+q` remain intentionally out of scope.
`+k` for non-rig chat rooms is not implemented.

## Transport status

**Ordinary voice rooms:** the existing end-to-end Opus relay can run 48 kHz
mono, 20-ms packets, if every current participant explicitly advertises
48-kHz capability and the room has at least 96 kbps of common usable
bandwidth. Otherwise all clients stay on 16-kHz Opus. 48 kHz is a genuine
native microphone capture stream; never upsample legacy 16-kHz speech
to label it HQ. A room format change revokes microphone floors, resets
encoder/decoder state and announces the reason. Subscribers must re-key.
The server forwards each compressed Opus speaker track unchanged and does
not use rig CAT/PTT.

**Rig/SDR media:** `media.available` and `media.subscribed` announce
`media.hq-requested` and `media.preferred-rates="48000 44100"`
when `+H` is set. These are *desired* formats, not a claim about the
current stream. The existing radio/SDR codec pipeline is still built
around 16-kHz samples and therefore must not silently flip its fourcc or
declare 48 kHz active. The remaining work is to add native-rate
per-channel encoder/decoder profiles, negotiate client capabilities,
switch the shared channel atomically with subscriber acknowledgments,
and preserve the correct HQ mixer sample clock. Do not force a 48-kHz
codec onto a 16-kHz source or an older client.

**44.1 kHz input:** Opus supports 48 kHz, not 44.1 kHz; resample native
44.1-kHz microphone input once at the capture boundary for Opus HQ.
Lossless transport can preserve native 44.1 kHz in a future channel
profile. Until then, a client configured to capture at 44.1 kHz only
advertises legacy room voice support.

## Acceptance tests

1. `/mode #rig-room +H` persists after restart, does not affect rig PTT,
   and broadcasts mode and media quality policy.
2. Two HQ-capable voice peers negotiate 48-kHz Opus and hear each
   other with independent per-speaker decoders at the HQ sink.
3. Joining a 16-kHz-only peer triggers room-wide fallback and revokes PTT.
   Leaving triggers upgrade, no stale audio frames survive.
4. A 44.1-kHz capture configuration does not claim 48-kHz transport.
5. Explicit 48-kHz radio/SDR capability/format switching is a separate
   acceptance gate, not implemented merely by the `+H` flag.
