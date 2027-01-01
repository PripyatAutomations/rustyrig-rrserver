# External-resource snapshot authority and fetch selection

This policy is **preparatory**, not live mesh replication. Configuration now
includes:
- `resources.authoritative=false` (explicit operator opt-in)
- `resources.download-kbps=0` and `resources.upload-kbps=0` (estimated decimal
  kb/s, 0 = unknown, not unconstrained)
- `resources.metered=false`
- `resources.priority=50` (0..100)
- `resources.allow-metered-fallback=false`
- `resources.fetch-jitter-seconds=120` (0..3600)

The pure C selector `resource.election.c` provides a deterministic ranking
and SHA-256-based per-node/per-resource/per-refresh-round jitter. Capacity
bottleneck and outbound capacity affect ranking; metered nodes are excluded
unless explicitly permitted, and lose to unmetered candidates even when
permitted. These inputs are **operator claims, not speed tests**. Peers
MUST be authenticated and entitled to request resource snapshots before
they participate; do not elevate arbitrary client-supplied advertisements.

Suggested future protocol:
1. Authenticated peers advertise capability, priority, metered status and
   snapshot generation/observation age, plus per-resource opt-ins.
2. Only peers with verified identities and snapshot permissions enter the
   candidate set; all nodes deterministically choose the same provider per
   resource and epoch.
3. The candidate waits its stable jitter, requests a lease or freshness
   digest, then fetches only if no fresh authoritative snapshot is available.
4. On failure or peer loss, advance to the next eligible candidate using
   bounded exponential backoff, never a simultaneous all-node fetch.
5. Deduplicate by source URL, content hash and observation timestamps;
   audit source, acquisition node, generation and expiry. Preserve last-good
   data across upstream failure.

**Compression investigation:** zstd level 1-3 is a good default for large
JSON/GeoJSON once both peers advertise support; gzip/deflate is a compatible
fallback (GLib GZlibCompressor), and `none` remains mandatory. Skip
compression when overhead outweighs savings and avoid recompressing PNG,
JPEG, GIF or already compressed content. Never double-compress WebSocket
frames. Apply strict compressed/uncompressed byte limits, max expansion
ratio and digest verification over the **uncompressed original** before
adopting a snapshot. Benchmarks against actual payloads should determine
the threshold and codec; no compression benchmark or mesh integration has
been run.

Existing ionosonde cache requests remain served locally. This revision does
NOT advertise authoritative peers, forward snapshot chunks, elect network
leaders, suppress duplicate fetching across servers or implement
compression on the wire yet. Implement those only after an authenticated
mesh-resource service and codec negotiation exist.
