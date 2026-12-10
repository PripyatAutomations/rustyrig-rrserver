#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
bridge_root=${RRPK_BRIDGE_SOURCE:-"$PWD/../rustyrig-rrbridge"}
test -f "$bridge_root/rrbridge/tests/mock-driver.c" || { echo "Missing bridge source: $bridge_root" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
${CC:-cc} -std=gnu11 -fPIC -shared -I. -Iinc -Ibuild/${PROFILE:-rrserver} \
   -I"$bridge_root/inc" "$bridge_root/rrbridge/tests/mock-driver.c" -L. -Wl,-rpath,"$PWD" -lrrprotocol -lrustyaxe $(pkg-config --cflags --libs glib-2.0) \
   -o "$work/rrbridge-mock.so"
ln -s "$bridge_root/bin/rrbridge-kiwi.so" "$work/rrbridge-kiwi.so"
python3 rrserver/tests/bridge_live.py "$work"
