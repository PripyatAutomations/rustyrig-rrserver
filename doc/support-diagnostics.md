# Server support reports

Server support reports are **disabled by default**. Enable this in
`/etc/rustyrig/rrserver.cfg` and reload configuration:

```ini
support.sigusr1=true
support.dump-dir=auto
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

The helper creates a `rrserver-YYYY-MM-DD_HH-MM-SS-PID-XXXXXXXX.tgz`
archive in `support.dump-dir`. With its default value `auto`, the directory
depends on the selected runtime mode:

| Run mode | Default report directory |
| --- | --- |
| System service (`rustyrig` account) | `/var/lib/rustyrig/bug-reports/` |
| Desktop session | `$XDG_STATE_HOME/rustyrig/bug-reports/` |
| Desktop without `XDG_STATE_HOME` | `~/.local/state/rustyrig/bug-reports/` |

The server reads `/etc/rustyrig/rrserver.run-mode` and checks that the
selected desktop user matches the running account. A manually started
server that does not match the configured desktop user uses the system
default unless an absolute `support.dump-dir` is explicitly configured.
The desktop directory is created on first use. Changing run mode doesn't
move old archives; earlier system reports remain in `/var/lib/rustyrig`.

Keeping persistent support artifacts in `/var/lib` is appropriate for
system services; `/var/log` is reserved for the live log. Desktop sessions
use XDG state alongside the existing `rrserver-session.log`.

The report directory must be owned by the runtime user and mode **0700**;
archives use **0600**. The system package provisions its service directory,
but does not create or chown the desktop user's archive directory.
An explicit `support.dump-dir` can override either default. Never
configure it inside the HTTP document root or an exported file share.
Pre-existing outputs aren't overwritten, and incomplete archives aren't
published. A helper timeout is logged and terminates the helper without
stopping the server.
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

In desktop run mode, use the selected desktop account and look under
`$XDG_STATE_HOME/rustyrig/bug-reports/` (falling back to
`~/.local/state/rustyrig/bug-reports/`). Review a selected archive rather
than unpacking all reports into a public directory.

The Python 3 standard-library helper lives at
`/usr/libexec/rustyrig/rrserver-support-bundle`. A completed report does
not currently include GDB all-thread backtraces: those are separate
opt-in diagnostics in the GTK client report tool, and server-side GDB
collection remains future work.
