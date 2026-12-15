#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Test-only Python XML-RPC fixture; rrserver runtime remains native C.
set -eu
cd "$(dirname "$0")/../.."
tmp="$(mktemp -d)"
server_pid=""
trap 'test -z "$server_pid" || kill "$server_pid" 2>/dev/null || true; rm -rf "$tmp"' EXIT HUP INT TERM
python3 rrserver/tests/flrig_mock.py "$tmp/port" &
server_pid=$!
i=0
while [ ! -s "$tmp/port" ] && [ "$i" -lt 50 ]; do
   sleep .1
   i=$((i + 1))
done
test -s "$tmp/port"
cc="${CC:-cc}"
$cc -std=c11 -Wall -Wextra -Werror -Irrserver \
    $(pkg-config --cflags gio-2.0) \
    rrserver/tests/flrig_transport.c rrserver/flrig.transport.c rrserver/flrig.xml.glib.c \
    $(pkg-config --libs gio-2.0) -lm -o "$tmp/flrig-transport"
"$tmp/flrig-transport" "$(cat "$tmp/port")"
