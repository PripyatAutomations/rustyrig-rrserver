#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
core=rrserver/media.c
grep -Fq 'const bool source_ok = !synthetic_rx ||' "$core"
grep -Fq 'fwdsp_audio_capture_start(rx, NULL, rrserver_rig_rx_pcm, radio)' "$core"
grep -Fq 'const bool sink_ok = true;' "$core"
grep -Fq 'graph_capture_start();' "$core"
grep -Fq 'graph_sinks_start();' "$core"
if grep -Eq 'fwdsp_audio_playback_start\(tx|migrate_physical_devices\(|fwdsp_audio_capture_start\(rx, NULL, rrserver_rig_rx_pcm, radio\).*(custom_pipeline|generated)' "$core"; then
  echo 'FAIL: implicit rig-local hardware pipeline remains' >&2
  exit 1
fi
echo 'PASS: no default rig hardware pipelines; graph devices and noise retained'
