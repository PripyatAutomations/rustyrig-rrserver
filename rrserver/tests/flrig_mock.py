#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Test-only flrig XML-RPC fixture. No Python runtime dependency in rrserver.
import sys
from xmlrpc.server import SimpleXMLRPCServer

port_file = sys.argv[1]
rig = {"freq": 14074000.0, "ptt": 0}
server = SimpleXMLRPCServer(("127.0.0.1", 0), logRequests=False, allow_none=True)
server.register_function(lambda: str(int(rig["freq"])), "rig.get_vfoA")
def set_vfo(freq):
    rig["freq"] = float(freq)
    return rig["freq"]
server.register_function(set_vfo, "rig.set_vfoA")
server.register_function(lambda: rig["ptt"], "rig.get_ptt")
def set_ptt(on):
    rig["ptt"] = int(on)
    return 0
server.register_function(set_ptt, "rig.set_ptt")
with open(port_file, "w", encoding="ascii") as f:
    f.write(str(server.server_address[1]))
server.serve_forever()
