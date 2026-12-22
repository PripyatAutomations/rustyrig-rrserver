# Audio recording filenames

Recordings use local wall-clock time at recording start:

```
YYYYMMDD.HHMMSS[.recording-id].username.direction.flac
20260916.145901.admin.tx.flac
20260916.145901.k8Q2mN4pR7sT.admin.tx.flac
20260916.145901.radio.rx.flac
```

Direction is radio RX/TX, not fwdsp encoder/decoder mode. Shared RX recordings
use `radio`; TX uses the transmitting username. The native client uses its
configured login name for its own TX recording. Server automatic TX recording
is armed at PTT and stops at key-up; its name is reserved at key-down and the
file is opened when the pipeline delivers its first sample. RX recording starts
with the RX pipeline.
The existing `record.rx`, `record.tx`, and `path.record-dir` settings apply.

Characters outside ASCII letters, digits, `_`, and `-` in the username become
`_`. Names are reserved exclusively, so restarting within one second or
recording multiple channels never overwrites a file. Collisions add a suffix:
`20260916.145901.admin.tx.1.flac`, `.2.flac`, etc.

Codec, VFO, frequency, and other session metadata belong in the database;
they are not encoded in this filename. Server-side PTT recordings carry the
same random `recording_id` in the `ptt_log.recording_id` column. The
`ptt_log.record_file` column is generated at key-down and stores the full path
selected for that PTT session. Recordings without a server PTT event keep the
shorter filename form. Changing codecs closes the current segment and starts
another one with the same PTT ID, so all segments can be found by that ID.

The manager passes recording identity through local control IPC. Rebuild and
restart fwdsp, libfwdspmgr, rrclient, and rrserver together after changing that
structure. This does not change WebSocket media messages.

The headless regression test requires built binaries, GStreamer's
`audiotestsrc`/`appsink` plugins, Python 3, and the `flac`/`metaflac` tools:

```
bash tests/run-tests.sh fwdsp
```

## Administrative recordings in Resource Explorer

When `fwdsp:recording.path` is configured (falling back to `path.record-dir`),
**Resource Explorer → Files** automatically exposes the server-owned,
read-only `/recordings` directory. This follows the actual fwdsp/recording
configuration, not an unrelated legacy directory.
Authenticated users with **admin** or **owner** may list the folder and
download completed recording files through the existing bounded file-transfer
protocol. Files cannot be uploaded, renamed, or deleted through this share,
even by administrators. The recordings directory itself is not exposed to
ordinary `files.read` or `files.write` users.

The share follows the server's configured recording directory; no manual
`[share]` stanza is required, and a conflicting share named `recordings`
cannot override the built-in authorization. Directory traversal and symlinks
remain prohibited by the existing descriptor-relative file service.
For relayed sessions, the destination server also requires an explicit
remote file-resource grant for the `recordings` share. Both the role
check and that site-specific grant are enforced server-side.

This provides browsing and downloading, not streaming playback directly
in the Files dialog. Existing client-local recording playback is separate.

## Session playback through file transfer

The Admin PTT list now includes `recording_id` and `stop_reason`, allowing
session rows to be associated with recording segments. Playback links are
not yet served. `librrprotocol/ws.file-xfer.c` has a private synchronous sender
using legacy `file_meta` frames and binary chunks, but it is not a public,
bounded recording-download service in the current compact wire protocol.

The proposed AUDIT playback path is a server-authorized request by recording
ID, resolved against PTT accounting records and actual completed recording
segments under `path.record-dir`. Clients should not supply filesystem paths.
The server should stream through a bounded transfer queue, preserve transfer
cancellation on disconnect, and reject missing, active, or inaccessible files.
Codec changes can create multiple segments with the same recording ID, so
playback should list those segments rather than assume a single file.
Browser playback can use a received Blob URL; native playback can use the
existing audio pipeline after transfer. Register transfer request/metadata
operations in the wire schema and mirror them in both clients before adding
AUDIT playback links.

## Per-rig recording policy

Rig Backend Properties has independent RX and TX recording choices: inherit the
server default, enabled, or disabled. Existing rigs inherit their previous
server-wide recording policy until explicitly changed. File-managed rigs can
set `record.rx` and `record.tx` under their own `[rig:alias]` section, using
`inherit`, `true`, or `false`. The choices govern automatic server media
recording, not manually wired graph recorders. Disabling recording does not
remove existing files, disable RF, or suppress PTT/audit/usage accounting.
Saving backend properties follows the existing per-rig reconfigure workflow.
