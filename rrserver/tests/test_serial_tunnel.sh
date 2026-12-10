#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
client_root=${RRPK_CLIENT_SOURCE:-"$PWD/../rustyrig-client"}
test -d "$client_root/rrclient" || { echo "Missing client source: $client_root" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
${CC:-cc} ${CFLAGS:-} rrserver/tests/modem_pcm_worker.c -o "$work/modem_pcm_worker"
${CC:-cc} ${CFLAGS:-} -ffunction-sections -fdata-sections -I. -Iinc -I"$client_root" -I"$client_root/inc" -Ibuild/${PROFILE:-radio} \
   rrserver/tests/serial_tunnel.c rrserver/serial.c "$client_root/rrclient/serial.c" "$client_root/rrclient/sercom.c" \
   $(pkg-config --cflags --libs glib-2.0) -L. -Wl,-rpath,"$PWD" \
   -lrrprotocol -lrustyaxe -lfwdspmgr -lutil -Wl,--gc-sections ${LDFLAGS:-} -o "$work/serial_tunnel"
# rr_sercom_init() manages links under $HOME/dev; isolate from the running client.
HOME="$work" "$work/serial_tunnel" "$work" "$work/modem_pcm_worker"
