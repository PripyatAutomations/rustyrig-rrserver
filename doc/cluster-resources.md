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
