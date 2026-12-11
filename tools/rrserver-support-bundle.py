#!/usr/bin/python3
"""Create a private, locally retained rrserver support bundle.

Invoked only by the authenticated/opt-in rrserver SIGUSR1 path. This helper
does not use the network, upload anything, execute shell commands or attach
a debugger. Archive output is atomically published once complete.
"""
# SPDX-License-Identifier: GPL-2.0-only

import argparse
import datetime
import io
import os
from pathlib import Path
import stat
import sys
import tarfile

LOG_LIMIT = 1024 * 1024
STATUS_FIELDS = frozenset((
    "Name", "State", "Threads", "VmPeak", "VmSize", "VmHWM", "VmRSS",
    "FDSize", "voluntary_ctxt_switches", "nonvoluntary_ctxt_switches",
))


def private_directory(path: Path) -> None:
    if not path.is_absolute():
        raise ValueError("Support dump directory must be absolute")
    # pathlib's parents=True applies mode only to the final directory;
    # create each missing ancestor privately as well.
    missing = []
    parent = path
    while not parent.exists():
        missing.append(parent)
        if parent == parent.parent:
            break
        parent = parent.parent
    for directory in reversed(missing):
        directory.mkdir(mode=0o700, exist_ok=True)
    info = path.lstat()  # Do not accept a symlink to a different directory.
    if not stat.S_ISDIR(info.st_mode):
        raise ValueError("Support dump directory must be a real directory")
    if info.st_uid != os.geteuid() or stat.S_IMODE(info.st_mode) & 0o077:
        raise PermissionError(
            "Support dump directory must be owned by rrserver and mode 0700"
        )


def log_tail(path: Path) -> tuple[bytes, str]:
    try:
        with path.open("rb", buffering=0) as source:
            info = os.fstat(source.fileno())
            if not stat.S_ISREG(info.st_mode):
                raise ValueError("Configured log is not a regular file")
            start = max(info.st_size - LOG_LIMIT, 0)
            source.seek(start)
            data = source.read(LOG_LIMIT)
            return data, (
                f"Log bytes captured: {len(data)}\n"
                f"Log bytes skipped at beginning: {start}\n"
            )
    except (OSError, ValueError) as error:
        return (f"Unable to read configured server log: {error}\n").encode(), (
            "Configured log was unavailable; see server-log.txt.\n"
        )


def process_status(pid: int) -> bytes:
    """Only a small, explicitly whitelisted subset of /proc metadata."""
    try:
        with open(f"/proc/{pid}/status", encoding="utf-8") as source:
            rows = [
                line for line in source
                if line.partition(":")[0] in STATUS_FIELDS
            ]
        return "".join(rows).encode("utf-8")
    except OSError:
        return b"Process status not available on this host.\n"


def member(archive: tarfile.TarFile, name: str, value: bytes) -> None:
    info = tarfile.TarInfo(name)
    info.size = len(value)
    info.mode = 0o600
    info.mtime = int(datetime.datetime.now(datetime.timezone.utc).timestamp())
    archive.addfile(info, io.BytesIO(value))


def build_bundle(log: Path, output: Path, pid: int, version: str) -> Path:
    if not output.is_absolute() or output.suffix != ".tgz":
        raise ValueError("Archive path must be absolute and end in .tgz")
    private_directory(output.parent)
    if output.exists() or output.is_symlink():
        raise FileExistsError(f"Refusing to overwrite support archive: {output}")

    log_data, log_note = log_tail(log)
    created = datetime.datetime.now(datetime.timezone.utc).isoformat()
    report = (
        "RustyRig server support report - LOCAL / NOT SUBMITTED\n"
        "An administrator must inspect and explicitly submit this archive.\n"
        "WARNING: content is unredacted and may contain private data.\n\n"
        f"Created UTC: {created}\n"
        f"Server PID: {pid}\n"
        f"Server version: {version}\n"
        f"Configured log path: {log}\n"
        f"{log_note}"
        "No configuration files, credentials, database dumps or private keys "
        "are included.\n"
    ).encode("utf-8")

    temporary = output.with_name(output.name + f".part-{os.getpid()}")
    fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        with os.fdopen(fd, "wb") as stream:
            with tarfile.open(fileobj=stream, mode="w:gz") as bundle:
                member(bundle, "report.txt", report)
                member(bundle, "server-log.txt", log_data)
                member(bundle, "process-status.txt", process_status(pid))
            stream.flush()
            os.fsync(stream.fileno())
        # Atomic publication; hard link fails rather than replacing a prior dump.
        os.link(temporary, output, follow_symlinks=False)
        return output
    finally:
        try:
            temporary.unlink()
        except FileNotFoundError:
            pass


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log_file", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("server_pid", type=int)
    parser.add_argument("server_version")
    args = parser.parse_args()
    try:
        saved = build_bundle(args.log_file, args.output, args.server_pid, args.server_version)
    except (OSError, ValueError, tarfile.TarError) as error:
        print(f"rrserver support bundle failed: {error}", file=sys.stderr)
        return 1
    print(f"Saved private support report: {saved}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
