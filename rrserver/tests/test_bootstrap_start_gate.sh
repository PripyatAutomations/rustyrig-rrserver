#!/usr/bin/env bash
# Validate packaged service startup gating with isolated, disposable state.
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 - <<'PY'
from pathlib import Path
import subprocess
import tempfile

source = Path("packaging/rrserver-bootstrap-gate.sh").read_text()
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    config = root / "rrserver.site-local.cfg"
    database = root / "master.db"
    marker = root / ".bootstrap-complete"
    run_mode = root / "rrserver.run-mode"
    paths = {
        "/etc/rustyrig/rrserver.site-local.cfg": config,
        "/var/lib/rustyrig/db/master.db": database,
        "/var/lib/rustyrig/db/.bootstrap-complete": marker,
        "/etc/rustyrig/rrserver.run-mode": run_mode,
    }
    script = source
    for old, new in paths.items():
        script = script.replace(old, str(new))
    gate = root / "gate"
    gate.write_text(script)
    gate.chmod(0o755)
    # Catch even unreachable malformed shell tails before checking outcomes.
    subprocess.run(["sh", "-n", str(gate)], check=True)

    def run(*args, success):
        proc = subprocess.run(["sh", str(gate), *args], capture_output=True, text=True)
        assert (proc.returncode == 0) == success, (args, proc.stdout, proc.stderr)

    def station(domain, name):
        config.write_text(f"[general]\ndomain={domain}\nstation.name={name}\n")

    run("identity-check", success=False)
    run("check", "system", success=False)
    database.write_text("fake-disposable-database")
    run("mark", success=False)
    station("camp.local", "dsmiia00")
    run("identity-check", success=False)
    run("mark", success=False)
    station("ham.example.net", "testnode")
    run("identity-check", success=True)
    for bad_domain in ("bad_domain", "ham..example.net", "-bad.example.net", "bad-.example.net", "a" * 64 + ".net"):
        station(bad_domain, "testnode")
        run("identity-check", success=False)
    for bad_name in ("-node", "node.", "node_1", "a" * 64):
        station("ham.example.net", bad_name)
        run("identity-check", success=False)
    station("ham.example.net", "testnode")
    run("check", "system", success=False)
    run("mark", success=True)
    run("check", "system", success=False)
    run_mode.write_text("system \n")
    run("check", "system", success=True)
    run("check", "desktop", success=False)
    station("ham..example.net", "testnode")
    run("check", "system", success=False)
    station("ham.example.net", "changednode")
    run("mark", success=False)
    run("check", "system", success=False)
    station("ham.example.net", "testnode")
    run("check", "system", success=True)
    marker.write_text("ham.example.net\\ndifferent-node\\n")
    run("check", "system", success=False)
    marker.unlink()
    marker.symlink_to(config)
    run("check", "system", success=False)
    marker.unlink()
    run("check", "system", success=False)
    run("mark", success=True)
    run("check", "system", success=True)
    run_mode.write_text("desktop tester\n")
    run("check", "desktop", success=True)
    run("check", "system", success=False)

rules = Path("debian/rules").read_text()
postinst = Path("debian/rustyrig-server.postinst").read_text()
service = Path("packaging/rrserver.service").read_text()
session = Path("packaging/rrserver-session.service").read_text()
sysv = Path("packaging/rrserver.rc").read_text()
xdg = Path("packaging/rrserver-xdg-session.sh").read_text()
assert "rrserver-bootstrap-gate" in rules
assert "rrserver-bootstrap-gate mark" in postinst
assert "rrserver-bootstrap-gate check system" in service
assert "rrserver-bootstrap-gate check desktop" in session
assert "rrserver-bootstrap-gate check system" in sysv
assert "rrserver-bootstrap-gate check desktop" in xdg
print("PASS: startup denied until bootstrap, identity and service mode match")
PY
