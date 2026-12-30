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
