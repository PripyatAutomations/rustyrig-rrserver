#!/usr/bin/env python3
"""Static regression guard for fail-closed Remote Trunk PCM admission.

Does not substitute for a native two-server transport/authorization test.
"""
from pathlib import Path

root=Path(__file__).resolve().parents[1]
source=(root/"message.routes.c").read_text()
header=(root/"message.routes.h").read_text()

assert "bool rrserver_message_routes_pcm_admit(" in source
assert "bool rrserver_message_routes_pcm_admit(" in header
assert 'cfg_get_bool("mesh.node-messages.enabled",false)' in source
assert 'cfg_get_bool("mesh.message-trunks.enabled",false)' in source
assert "rr_audio_route_remote_pcm_block_ready(snap->doc,block_id,incoming)" in source
assert "rrserver_links_route(binding.remote_node)" in source
assert "slot->generation==snap->generation" in source
assert "now-slot->last_ack_us<RR_TRUNK_PROBE_EXPIRY_US" in source
assert "slot->remote_audio_known && slot->audio_compatible" in source
assert "(slot->remote_pcm_mask & (incoming?2u:1u))" in source
assert "rrserver_audio_routing_generation()==snap->generation" in source
assert 'g_snprintf(out,96,"%s|%s|%u"' in source
assert "last[1]>'3'" in source
assert "trunk_pcm_mask(snap->doc,node->id)" in source
assert 'audio_state=!reciprocal?"unwired":' in source
assert '!local_pcm_mask?"unwired":"pending"' in source
assert 'if(audio_valid && local_pcm_mask &&' in source
assert 'rr_remote_audio_config_from_trunk(node,&lanes)' in source
assert 'lanes.lq.codec!=RR_REMOTE_AUDIO_OFF' in source
assert 'lanes.hq.codec!=RR_REMOTE_AUDIO_OFF' in source
assert 'dual_lane?"dual-pending":' in source
assert 'const bool audio_valid=config_valid &&' in source
assert '((local_pcm_mask&1u) && (slot->remote_pcm_mask&2u))' in source
assert '((local_pcm_mask&2u) && (slot->remote_pcm_mask&1u))' in source
print("PASS: authenticated reciprocal PCM admission and non-media probe status guards")
