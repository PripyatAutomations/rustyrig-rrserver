#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
core=rrserver/media.c
route=rrserver/audio.routing.c
if grep -Fq 'server_audio_use_engine' "$core"; then
   echo 'FAIL: legacy audio executor selector remains in server media' >&2
   exit 1
fi
if grep -Fq 'server_audio_use_engine = cfg_get_bool(' "$core"; then
   echo 'FAIL: legacy executor can be re-enabled via config' >&2
   exit 1
fi
grep -Fq 'if (!host->execution_bound || !host->execution_route.playback_to_device)' "$core"
grep -Fq 'rrserver_media_audio_route_epoch_begin();' "$route"
grep -Fq 'rrserver_media_audio_route_epoch_end(true);' "$route"
echo 'PASS: rrserver requires graph executor and graph-gated playback'
