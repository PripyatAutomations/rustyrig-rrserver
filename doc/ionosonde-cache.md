# Server ionosonde shared cache (source-only, not build tested)

The headless rrserver module `ionosonde.cache.c` owns the KC2G/GIRO
stations.json snapshot. Authenticated native connections can send
`msg.type=ionosonde-cache`, `iono.cmd=status|list`, with an opaque
`iono.request` nonce and zero-based `iono.page` (8 chunks per page).
Replies contain status metadata or 12 KiB base64 chunks, with SHA-256 digest,
generation and sequence/total. Consumers MUST authenticate, reassemble,
verify SHA-256 and use `rr_iono_parse_kc2g` before adopting a snapshot.

Fetches are demand-driven and coalesced across all authenticated clients.
The minimum refresh is fifteen minutes; failures retry after five minutes
and do not replace the last valid snapshot. A bounded, validated snapshot
is cached on disk. Retrieved timestamp != station observation timestamp.
The service never grants remote stations or clients arbitrary upstream URLs.
Cluster-wide election/relay, push subscriptions and rrclient message handling
remain future integration; do not claim they are active.

No CI or builds executed.
