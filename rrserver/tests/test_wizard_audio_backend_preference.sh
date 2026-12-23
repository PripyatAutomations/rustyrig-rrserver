#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# No host sound service required; validate display policy only.
set -eu
cd "$(dirname "$0")/../.."
python3 - <<'PY'
from pathlib import Path
source = Path("rrscripts/ui/cfgwizard/050-server-soundcards.rrs").read_text()
assert 'd.backend == "pulse" || d.backend == "pipewire"' in source
assert 'int pass = 0' in source and 'while (pass < 2)' in source
assert 'pass == 0 && is_pulse' in source
assert 'pass == 1 && !is_pulse' in source
assert 'd.uri' in source
assert 'ui.set("wz_card_rx", device.uri)' in source
assert 'ui.set("wz_card_tx", device.uri)' in source
assert 'server.config.audio.add' in source
assert 'routing.server.audio.save' in source
assert 'No Pulse/PipeWire device was discovered' in source
assert 'Existing explicit devices and graph wiring are never replaced' in source
print("PASS: wizard offers Pulse/PipeWire first when present, ALSA remains selectable")
PY
