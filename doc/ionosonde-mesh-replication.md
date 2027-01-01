# Peer-to-peer ionosonde cache replication

`resources.snapshot-source-node=<enrolled UUID>` optionally selects a
trusted resource publisher. The rrserver ionosonde cache attempts to retrieve
its snapshot from that peer before performing its own external fetch.

The existing authenticated mesh `node-event` route carries
`user.resource.iono.get` and `user.resource.iono.chunk` frames. The relay
verifies signed origin identity and the mesh route before dispatching; it
also checks the persisted per-issuer source trust before admitting chunks.
Only `resources.authoritative=true` nodes serve cached snapshots.
Each pull is nonce-bound, sequential, at most 1800 raw bytes per page,
and strictly bounded to 2MiB total. A SHA-256 digest of the uncompressed
JSON and the shared KC2G parser must both validate before cache adoption.
Incoming resource protocol messages never reach script handlers.

A missing/untrusted/unreachable configured peer triggers normal direct
upstream fetching. A timed-out transfer retains last-good content and
permits a later local retry. This is a **configured-source** initial
replication path, not automatic cluster-wide candidate discovery or leader
election. It uses plain base64 control chunks; zstd compression and
negotiation remain separate work. No automated builds/tests run.

Replica adoption additionally requires the source's fetch timestamp to be
newer than our existing snapshot and no more than five minutes in the future.
An expired peer transfer triggers the normal direct-HTTP fallback.
