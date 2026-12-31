#!/usr/bin/env python3
"""Source guard for authenticated per-lane Remote Trunk v2 negotiation.

Not a substitute for compiled tests or a live two-server PCM worker test.
"""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
source = (root / "message.routes.c").read_text()
header = (root / "message.routes.h").read_text()

for contract in (
    'cfg_get_bool("mesh.node-messages.enabled",false)',
    'cfg_get_bool("mesh.message-trunks.enabled",false)',
    "rrserver_links_route(binding.remote_node)",
    "slot->generation==snap->generation",
    "now-slot->last_ack_us<RR_TRUNK_PROBE_EXPIRY_US",
    "rrserver_audio_routing_generation()==snap->generation",
    "rr_remote_audio_offer_encode(offer,encoded,sizeof(encoded))",
    "rr_remote_audio_offer_parse(sep+1,offer)",
    "rr_remote_audio_config_from_trunk(addon,&offer->config)",
    "rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,false,false)",
    "rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,true,false)",
    "rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,false,true)",
    "rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,true,true)",
    "slot->remote_offer=offered",
    "slot->remote_audio_known &&",
    "lane_agreed(&local,&slot->remote_offer,hq,incoming)",
    "rr_remote_audio_offers_compatible(&local,&slot->local_offer)",
    "rr_audio_route_remote_pcm_lane_block_ready(",
    "const bool dual_lane=lq && hq",
    'dual_lane?"dual-pending":"pending"',
    'agreed==available?"compatible":"partial"',
    "return unique && rrserver_message_routes_pcm_admit_lane(",
):
    assert contract in source, f"missing source contract: {contract}"

assert "bool rrserver_message_routes_pcm_admit_lane(" in source
assert "bool rrserver_message_routes_pcm_admit_lane(" in header
assert "bool rrserver_message_routes_pcm_admit(" in header
assert "remote_pcm_mask" not in source
assert "slot->audio_compatible" not in source
print("PASS: v2 LQ/HQ authenticated per-lane negotiation and fail-closed admission guards")
