#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
# Split repositories own independent Debian and source changelogs.
test -f debian/changelog && test ! -L debian/changelog
test -f CHANGELOG && test ! -L CHANGELOG
test "$(dpkg-parsechangelog -l debian/changelog -S Source)" = "rustyrig-rrserver"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/tools" "$work/debian"
cp tools/bump-version.sh "$work/tools/"
cp CHANGELOG "$work/"
cp debian/changelog "$work/debian/"
cp .version "$work/"
check_changelog() {
    dpkg-parsechangelog --all -l "$1" >/dev/null 2>"$work/parser.warnings"
    if [[ -s "$work/parser.warnings" ]]; then
        cat "$work/parser.warnings" >&2
        return 1
    fi
}
check_changelog debian/changelog
export SOURCE_DATE_EPOCH=1791659777
bash "$work/tools/bump-version.sh" --version 1.2.3 --dry-run >/dev/null
cmp CHANGELOG "$work/CHANGELOG"
cmp debian/changelog "$work/debian/changelog"
cmp .version "$work/.version"
bash "$work/tools/bump-version.sh" --version 1.2.3 >/dev/null
[[ $(cat "$work/.version") == 1.2.3 ]]
[[ $(dpkg-parsechangelog -l "$work/debian/changelog" -S Version) == 1.2.3-1 ]]
check_changelog "$work/debian/changelog"
python3 - "$work" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
for path in ("debian/changelog", "CHANGELOG"):
    original = Path(path).read_bytes()
    new = (root / path).read_bytes()
    assert new.endswith(original), f"{path}: historical entries changed"
    entry = new[:-len(original)]
    assert entry.startswith(b"rustyrig-rrserver (1.2.3"), entry
    assert b"Sat, 10 Oct 2026 19:16:17 +0000" in entry, entry
PY
cp "$work/debian/changelog" "$work/first-debian"
cp "$work/CHANGELOG" "$work/first-source"
bash "$work/tools/bump-version.sh" --version 1.2.4 >/dev/null
check_changelog "$work/debian/changelog"
python3 - "$work" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
assert (root / "debian/changelog").read_bytes().endswith((root / "first-debian").read_bytes())
assert (root / "CHANGELOG").read_bytes().endswith((root / "first-source").read_bytes())
PY
echo 'PASS: independent Debian and source release history; dry run, repeat bump, and timestamp'
