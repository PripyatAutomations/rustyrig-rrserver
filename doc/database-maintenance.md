# Automatic SQLite maintenance

Both native applications schedule VACUUM without expiring records.
In `[general]`, configure:

| Setting | rrserver | rrclient |
|---|---|---|
| db.vacuum.interval | 6h | 3h |
| db.vacuum.restarts | not used | 3 |

Use d/h/m/s, e.g. 1d2h30m, or a bare number of minutes. Zero disables
that trigger. Invalid durations fall back to the documented default.

Each database stores its last successful VACUUM and launch count in
rr_db_maintenance. An unrecorded VACUUM is due at the first startup with
maintenance enabled. Later startup checks compare the persisted timestamp
against wall-clock time and increment the client launch count. A successful
manual Compact DB also resets both. Failed or interrupted attempts remain due.

Runtime maintenance runs on a separate SQLite connection. The server defers
while local or relayed client sessions or TX are active, and cancels if
activity resumes. The client defers during PTT. SQLite still needs its
writer lock for VACUUM, so runtime write contention is possible; failures
are logged and retried. Both applications join the worker before closing
the database. Receiver-directory caches and other auxiliary SQLite databases
are not included.

## Log storage policy

Normal operational logs use librustyaxe file/console/syslog sinks. Only
AUDIT events and explicit audit insertions enter the audit table. PTT
accounting and chat history are separate datasets, not ordinary debug logs.

The shipped server configuration illustrates a 90-day / 50,000-row audit
retention policy. Both limits apply independently. Omitted limits default to
zero (preserve existing history); export required audit history before enabling
or reducing a limit. The local settings are:

    db.retention.audit-days=90
    db.retention.audit-rows=50000
    db.retention.warn-free-mib=256

Pruning removes at most 128 rows in a job, with a separate connection and no
busy wait. Large backlogs are processed gradually. It is deferred while PTT
is active, and coordinated with the existing VACUUM worker. It does not delete
chat, completed PTT accounting, recordings, users, or settings. Deleted SQLite
pages are reusable; physical shrinking is handled by existing VACUUM policy.
A 16 MiB journal reuse limit applies after checkpoints, not to WAL files held
open by readers. Low-space warnings do not silently delete additional data.

Ordinary log files rotate at 8 MiB with two archives by default. Set
`log.file.max-mib`, `log.file.keep`, and `log.stdout` to adjust local disk use.
Existing oversized archives and external system journals have separate storage
policies. Configure a syslog collector for longer-term diagnostics. This is
not a hard total database/filesystem cap; recordings and other data need their
own storage policies.
