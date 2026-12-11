# Server support log snapshots

Server snapshots are **disabled by default**. Enable in `rrserver.cfg`:

```ini
support.sigusr1=true
```

After a restart or configuration reload, a local operator can request a
snapshot with `kill -USR1 $(pidof rrserver)`. The handler is registered through
GLib; the signal handler itself performs no file I/O. A private
`rrserver-support-YYYYMMDD-HHMMSS-PID.log` file is created next to
`log.file`, containing the newest 1 MiB of that log.

Remote authenticated clients can use the existing `admin.cmd` envelope with
`talk.action=support-dump`. This is restricted to **owner or superadmin**
privilege, checked on the target server, and is audited. The response
`talk.target=support`, `talk.action=queued` confirms only that the request
was queued, not that the output file was saved. No arbitrary signal numbers,
process IDs, paths or shell commands are accepted.

The dump contains **unredacted log lines** and stays local to the server.
It is not returned over the network. It may contain sensitive values; inspect
before sharing. File permissions are 0600, and an existing output path will
never be overwritten. An inaccessible or unwritable log directory results in
a warning instead of a dump.

This feature takes a **log snapshot**, not an all-thread debugger backtrace.
The GDB support recipes currently belong to the optional GTK client support
dump. Neither SIGUSR1 nor the protocol action automatically attaches GDB,
and server subprocess collection has not been added.
