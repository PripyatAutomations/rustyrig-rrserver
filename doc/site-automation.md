# Site-local automation: owner-first cluster model

Status: initial **read-only inventory** and architectural contract.
This is not yet a distributed scheduler or a task persistence system.

Each physical SDR/radio lives beside an rrserver at its own site.
A site can keep running its installed scripts, graph, DSP, audio capture,
recordings and safety enforcement while its mesh/WAN connection is down.
Do not move IQ across an LTE/Starlink link to compute a waterfall on the
client when the site's rrserver can compute it locally.

## Server-local RustyScript APIs

`cluster.site.info()` returns a dictionary:

- `node_uuid`: authoritative local node UUID, or empty string when not set
- `rig_count`: number of *locally registered* rigs
- `authority`: `site-local`
- `mesh_required`: `false` for this local read-only inventory API
- `catalog_scope`: `local-only`

`cluster.site.rigs()` returns an array of dictionaries with:

- `uuid`: stable rig UUID
- `alias`: local configuration alias
- `room`: locally owned room name, or empty string
- `authority`: `local`
- `control_scope`: `owner-only`

Both are read-only, argument-free server-host natives. They return
`null` until the local registry is initialized. Their output never
includes secrets, credentials, a VM handle or raw hardware pointer.
They deliberately **do not include** cached remote rigs: remote presence
can be stale after a mesh partition.

## Next milestones

1. **Site-local tasks:** persist a task manifest (UUID, site owner,
   command/graph target, trigger, run mode, backoff, limits) in a versioned
   store. Local tasks must not require an active client or mesh connection.
2. **Local scheduling and audit:** reuse RustyScript timers and the existing
   host execution context. Give runs unique IDs, timestamped outcomes,
   bounded queues, cancellation and visible error/status. Keep blocking
   DSP in fwdsp workers, not script callbacks.
3. **Authoritative actions:** use existing permissions and PTT/watchdog
   gates. A scheduled TX is *not* implicitly authorized merely because
   a task exists. Never replay a queued PTT command after reconnection.
4. **Remote observation:** publish owner-authored catalog and task-status
   deltas with incarnation/sequence numbers and freshness, not mirrored
   authority. Offline sites are stale/unavailable to controllers; their
   local tasks may continue independently.
5. **Remote orchestration:** only then add owner-acknowledged
   task submissions, idempotency keys, leases, expiry and retry contracts.
   Link failure must never cause duplicate transmissions.

The existing `doc/cluster-state.md` ownership and incarnation rules
apply to automation just as they do to rig/CAT/PTT control. Graph audio
and IQ remain explicitly wired, including server-side TCI waterfall DSP.
