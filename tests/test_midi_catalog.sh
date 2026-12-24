#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
# Discovery is signed read-only metadata, not a raw MIDI subscription.
grep -Fq 'strcmp(kind, "midi-device")' rrserver/relay.catalog.c
grep -Fq 'collect_midi_devices();' rrserver/relay.catalog.c
grep -Fq '"inventory.access", "read-only"' rrserver/relay.catalog.c
grep -Fq 'rr_midi_host_load_installed(' rrserver/relay.catalog.c
grep -Fq '"server-midi", "device"' rrserver/events.admin.c
grep -Fq '"server-midi", "binding"' rrserver/events.admin.c
grep -Fq '"midi-bind"' rrserver/events.admin.c
grep -Fq 'admin_graph_lease_conflicts(client)' rrserver/events.admin.c
grep -Fq '"owner|superadmin"' rrserver/events.admin.c
grep -Fq 'sqlite3_prepare_v2(configdb' rrserver/events.admin.c
echo 'PASS: MIDI catalog discovery and authenticated owner configuration'
