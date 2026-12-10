#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 - <<'PY'
from pathlib import Path
rules = Path('debian/rules').read_text()
assert 'install -d -m0775 debian/rustyrig-server/var/lib/rustyrig/db' in rules
assert 'install -d -m0775 debian/rustyrig-server/var/lib/rustyrig/modems' in rules
assert 'override_dh_installdeb:' in rules
assert 'dh_installdeb $(OPTIONAL_DH_EXCLUDES)' in rules
assert 'Do not overwrite its generated preinst' in rules
assert 'install -d -orustyrig ' not in rules
assert 'install -o rustyrig' not in rules
preinst = Path('debian/rustyrig-server.preinst').read_text()
postinst = Path('debian/rustyrig-server.postinst').read_text()
assert 'addgroup --system' in preinst
assert 'adduser --system' in preinst
assert 'addgroup --system' not in postinst
assert 'adduser --system' not in postinst
assert 'rustyrig-modems' in preinst
print('PASS: server service accounts are created before package unpacking')
PY
