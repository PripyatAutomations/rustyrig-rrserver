#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
python3 - <<'PY'
from pathlib import Path
src = Path("rrserver/events.admin.c").read_text()
doc = Path("doc/remote-diagnostic-logging.md").read_text()
assert 'seconds != G_MAXUINT && *spec' in src
assert 'dict_add_bool(row, "until_restart", remaining == G_MAXUINT)' in src
assert 'remaining == G_MAXUINT ?' in src
assert 'logger_diagnostic_override_set(spec, seconds)' in src
assert 'admin_actor_has_priv(client, "admin|owner")' in src
assert "1800" in doc and "4294967295" in doc
print("PASS: until restart is not a timer and remains admin protected")
PY
