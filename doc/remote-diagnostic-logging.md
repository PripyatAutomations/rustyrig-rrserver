# Temporary remote diagnostic logging

The native client's **Logger Settings** dialog lists authenticated, connected
server profiles alongside **Client (local)**. Selecting a server changes the
Apply action into a bounded remote diagnostic request.

The server, not the client, validates the principal using its
`admin|owner` authorization check. For relayed sessions, the destination
server additionally requires its established `remote-admin` resource grant.
The request uses the existing `talk.cmd=admin` protocol with
`talk.action=log-diagnostics-set` and JSON `talk.data`:

```json
{"spec":"audio.*:debug,media.*:debug,routing.*:debug,fwdsp.*:info","seconds":900}
```

Accepted durations are 300, 900, 1800 and 3600 seconds (5, 15, 30 or
60 minutes), plus 4294967295 (`G_MAXUINT`) for **Until Restart**.
The latter is an in-memory, process-lifetime override, not a multi-year
timer: it is cleared by server restart or by applying Normal, and never
persisted to configuration. A blank spec clears the current override. The optional
`log-diagnostics-get` action reads the current active/remaining status.
Server responses use `talk.target=server-log-diagnostics`.

Only explicit INFO/DEBUG rules in approved operational namespaces can be
requested; the entire wildcard `*`, CRAZY/BLITZ levels, and security,
authentication, credentials, TLS, certificate, audit, token and trust
namespaces are not remotely configurable. Nested protected subsystem
names are likewise excluded when an approved parent uses a `.*` glob.
The diagnostic overlay can increase visibility but cannot reduce a local
log threshold. AUDIT and CRIT are always delivered regardless of local
filter settings.

Overrides are in memory, never written to configuration, expire according
to the server's monotonic clock, and survive client disconnection until
their TTL expires. An audit entry records a successful activation, manual
clear or expiry, without including the raw rule string or credentials.
Existing log destinations, files, rotation, and retention are unaffected.

The existing per-subsystem logging rate limits still apply. Rebuild
`librustyaxe`, `rrserver`, and `rrclient` together to use the feature.
