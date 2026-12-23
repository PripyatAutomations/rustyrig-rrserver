#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Non-destructive regression guard: desktop reset must not enumerate /etc.
set -eu
cd "$(dirname "$0")/../.."
python3 - <<'PY'
from pathlib import Path
source = Path("inc/rrserver/maintenance.h").read_text()
main = Path("rrserver/main.c").read_text()
assert 'const bool desktop = rrserver_support_is_desktop();' in source
assert 'const char *desktop_roots[] = {' in source
desktop = source.split('const char *desktop_roots[] = {', 1)[1].split('};', 1)[0]
assert '"/var/lib/rustyrig"' in desktop
assert '"/var/log/rustyrig"' in desktop
assert '"/etc/rustyrig"' not in desktop
assert 'const char *const *roots = desktop ? desktop_roots : system_roots;' in source
assert 'if (!desktop && geteuid() != 0)' in source
assert 'rr_reset_confirm("--factory-reset", "rrserver")' in source
assert 'rrserver.run-mode' in main
print("PASS: desktop factory reset leaves /etc/rustyrig outside its deletion scope")
PY
