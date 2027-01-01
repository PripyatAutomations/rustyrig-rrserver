#!/usr/bin/env python3
"""Keep server-only signed mesh metadata off strict client descriptor frames."""
from pathlib import Path

root = Path(__file__).resolve().parents[2]
src = (root / "rrserver/relay.catalog.c").read_text()
start = src.index("void rr_relay_strip_catalog_identity(dict *d)")
end = src.index("/* Preserve contributor fields", start)
strip = src[start:end]

assert '"protocol.profile",' in strip
assert '"mesh.encryption.public-key",' in strip
assert '"catalog.visibility"' in strip
assert 'rr_relay_strip_catalog_identity(d);' in src[src.index("void rrserver_relay_objects_collect("):]
assert 'dict_add(d, "protocol.profile", RR_NODE_PROFILE_FULL);' in src
print("PASS: mesh profile retained internally, stripped from client descriptors")
