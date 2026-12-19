#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
for cfg in config/rrserver.pipelines.cfg; do
   # Only PCM hub/codec workers may be required for decoded radio media.
   # Hardware capture and playback belong to explicit graph devices.
   if grep -En '(pulse|alsa|wasapi|autoaudio|osxaudio|pipewire)(src|sink)' "$cfg"; then
      echo "FAIL: $cfg still owns a physical audio endpoint" >&2
      exit 1
   fi
   for codec in opus pc16 mu16 mu08 g722 aacv oggv flac; do
      grep -q "^$codec.rx=" "$cfg"
   done
   grep -q 'appsink name=hub-sink' "$cfg"
done
echo 'PASS: server media codec recipes require no host audio device'
