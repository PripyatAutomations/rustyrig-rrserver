# Shared external-resource distribution

Signed global mesh service descriptors now advertise cached external-resource
metadata: source node, SHA-256, length, original acquisition and expiry.
Large content is available via authenticated `resource-snapshot`
subscriptions and bounded pages, never embedded in discovery descriptors.

Publication and serving default on. Receiving authority remains governed
by the locally enrolled peer's resource-source trust preference.

Live sources connected: KC2G/GIRO ionosonde station observations (15m) and
the Kiwi SDR directory (24h). Republishing preserves the original acquisition
time, and a replica must not extend the TTL. Expired entries are neither
advertised nor served.

Generic source IDs are reserved for OpenWebRX/public SDR catalogs, model maps
and NOAA HF products, but their ingestion and subscriber clients remain
separate work. Automatic cluster-wide fetch election, all-source mesh
replication, codec negotiation and app client consumption are not yet live.
No builds/CI executed.

The signed service descriptors now include machine-readable `resource.id`,
`resource.origin`, `resource.digest`, `resource.fetched`,
`resource.expires` and `resource.bytes` fields. New/changed resources
invalidate the local catalog immediately; expired ones are pruned during
server polling and withdrawn on the next catalog update. These extra fields
require the matching `librrprotocol/v1.2.1-pre` schema revision.

### SDR directory coverage

All currently implemented rrserver SDR-directory fetchers now register
verified snapshots through the shared resource registry: Kiwi, OpenWebRX,
SpyServer, FM-DX, UberSDR, SDR List, Receiverbook, SDRx, CQDX, and
Receiverbook Kiwi. Each uses its own stable `sdr.<provider>.directory` key
and the original **successful retrieval** time plus its source's 24-hour
cache TTL (not the replica arrival time). Cache restoration and normal
refresh completion both attempt publication. Invalid/expired persisted
snapshots are not published. Client-side and mesh selection/replication
still need to consume generic feeds to actually avoid cross-cluster downloads.

### NOAA HF condition feeds

The server now has a headless low-frequency cache for the same NOAA SWPC
Kp, GOES soft X-ray and 10.7cm solar-flux feeds already used by the GTK
client's `space.weather` decoder. Validated source payloads publish as
`hf.noaa.kp`, `hf.noaa.xray`, `hf.noaa.sfi`. Acquisition TTLs are
15, 5 and 15 minutes respectively. Fetching happens on a worker thread
via the existing optional server HTTPS module, with a bounded payload,
source-specific validation and no publishing of failed responses.

The GTK weather decoder still fetches independently; converting it to a
subscriber-first consumer is a separate integration. Automatic mesh-wide
leader election/replication is also not complete.

The same headless feed worker now also shares NOAA OVATION aurora JSON
(`map.noaa.aurora`, 15-minute TTL) and D-RAP absorption-frequency grid
(`hf.noaa.drap`, 5-minute TTL). Validation follows the existing map
consumers' basic schema/size expectations; those consumers retain their
own stricter numeric grid checks. Client subscription wiring remains pending.

NOAA fetch start is staggered using the configured per-node/per-source
SHA-256 jitter window. Metered nodes with fallback disabled do not fetch
these feeds from the public internet. This reduces spikes but does **not**
yet ensure a single fetch per source across the cluster: reliable election,
lease/failover and generic remote snapshot adoption are still required.
