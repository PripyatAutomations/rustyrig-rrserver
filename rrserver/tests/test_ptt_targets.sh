#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
${CC:-cc} -pthread -std=gnu11 -I. -Iinc -Ibuild/${PROFILE:-radio} \
   -ffunction-sections -fdata-sections rrserver/tests/ptt_targets.c rrserver/backend.c \
   rrserver/rig.registry.c rrserver/tests/rig_media_stubs.c rrserver/tests/backend_room_fixture.c rrserver/cfg.rig.c rrserver/tests/config_db_fixture.c rrserver/backend.instance.c rrserver/backend.worker.c rrserver/rig.properties.c \
   $(pkg-config --cflags --libs glib-2.0) -Wl,--gc-sections -L. -Wl,-rpath,"$PWD" \
   -lrrprotocol -lrustyaxe -lsqlite3 -o "$work/ptt_targets"
"$work/ptt_targets"
