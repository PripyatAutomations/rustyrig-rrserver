# Server support reports

Server support reports are **disabled by default**. Enable this in
`/etc/rustyrig/rrserver.cfg` and reload configuration:

```ini
support.sigusr1=true
support.dump-dir=/var/lib/rustyrig/bug-reports
```

### Request a report

A local operator can trigger a report with `kill -USR1 $(pidof rrserver)`.
The signal is dispatched by GLib on the main context, where a separate,
supervised helper process is launched. No archive compression, GDB attach or
file I/O happens in an async signal handler, and compression does not block
the server's main/audio loop.

Authenticated owners or superadmins may also request a report through the
existing `admin.cmd` envelope, setting `talk.action=support-dump`. This
request is audited and handled by the **target server**, not by the client.
The `talk.target=support`, `talk.action=queued` response confirms only
that the request was accepted; eventual success/failure is recorded in the
server's own `support` log. No user-controlled PID, path or signal number
is accepted from the protocol request.

### Local archive and privacy

The helper creates an archive named
`rrserver-YYYY-MM-DD_HH-MM-SS-PID-XXXXXXXX.tgz` in the configured
`support.dump-dir`, defaulting to `/var/lib/rustyrig/bug-reports`.
The directory is mode **0700**, owned by the server runtime account, and
each completed archive is mode **0600**. The package's post-install and
desktop/system run-mode migration steps maintain that ownership. The
destination must be absolute and cannot be inside the configured HTTP
document root. Pre-existing outputs are never overwritten; an incomplete
archive is not published. A helper timeout is logged and terminates the
helper without stopping the radio daemon.

Contents:

- `report.txt`: creation time, server PID, version, source log path, scope,
  and a conspicuous **LOCAL / NOT SUBMITTED** warning.
- `server-log.txt`: at most the newest 1 MiB of the configured `log.file`,
  or an explicit explanation if that log could not be read.
- `process-status.txt`: a small whitelist of resource counters from the
  server's `/proc/PID/status` when available.

**Nothing is sent over the network or uploaded automatically.** The command
only queues local report generation. An administrator must open and review
the archive, redact any secrets or private station information, and
explicitly decide whether and how to submit it. Logs are **not automatically
redacted**. SQL databases, configurations, TLS private keys, user files and
complete process memory are not captured.

For manual examination on the server:

```sh
sudo -u rustyrig ls -l /var/lib/rustyrig/bug-reports/
sudo -u rustyrig tar -tzf /var/lib/rustyrig/bug-reports/rrserver-YYYY-MM-DD_HH-MM-SS-PID-XXXXXXXX.tgz
```

In desktop run mode, use the configured desktop user instead of
`rustyrig`. Review an individual selected archive rather than unpacking
all reports into a public directory.

The Python 3 standard-library helper lives at
`/usr/libexec/rustyrig/rrserver-support-bundle`. A completed report does
not currently include GDB all-thread backtraces: those are separate
opt-in diagnostics in the GTK client report tool, and server-side GDB
collection remains future work.
