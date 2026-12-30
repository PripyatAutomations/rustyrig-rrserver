#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test-only flrig XML-RPC endpoint. Never installed with rrserver."""
import sys
import time
from xmlrpc.client import Fault
from xmlrpc.server import SimpleXMLRPCServer

port_file = sys.argv[1]
radio = {
    "vfoA": 14074000.0,
    "vfoB": 7074000.0,
    "modeA": "USB",
    "modeB": "LSB",
    "active": "A",
    "ptt": 0,
    "split": 0,
    "power": 10,
    "volume": 50,
    "bwA": 2400,
    "bwB": 1800,
    "disable_b": 0,
    "ptt_stuck": 0,
    "fail_next": "",
    "delay_ms": 0,
}
modes = ["USB", "LSB", "CW", "AM", "FM", "USB-D", "LSB-D"]
bandwidths = [300, 500, 1800, 2400, 3000]

def guard(method):
    if radio["delay_ms"]:
        delay = radio["delay_ms"]
        radio["delay_ms"] = 0
        time.sleep(delay / 1000.0)
    if radio["fail_next"] == method:
        radio["fail_next"] = ""
        raise Fault(503, method + ": injected test fault")
    if radio["disable_b"] and (method.endswith("B") or method.endswith("B_fast")):
        raise Fault(400, "VFO B unsupported by mock transceiver")

def register(name, func):
    def command(*args):
        guard(name)
        return func(*args)
    server.register_function(command, name)

server = SimpleXMLRPCServer(("127.0.0.1", 0), logRequests=False,
                           allow_none=True)

register("main.get_version", lambda: "flrig-mock-2.0")
register("rig.get_xcvr", lambda: "Mock Transceiver")
register("rig.get_modes", lambda: modes)
register("rig.get_bws", lambda: bandwidths)
register("rig.get_bw", lambda: [radio["bw" + radio["active"]]])
register("rig.get_bwA", lambda: [radio["bwA"]])
register("rig.get_bwB", lambda: [radio["bwB"]])
register("rig.get_vfoA", lambda: str(round(radio["vfoA"])))
register("rig.get_vfoB", lambda: str(round(radio["vfoB"])))
register("rig.get_modeA", lambda: radio["modeA"])
register("rig.get_modeB", lambda: radio["modeB"])
register("rig.get_AB", lambda: radio["active"])
register("rig.get_ptt", lambda: int(radio["ptt"]))
register("rig.get_split", lambda: int(radio["split"]))
register("rig.get_power", lambda: int(radio["power"]))
register("rig.get_pwrmax", lambda: "100")
register("rig.get_smeter", lambda: "S9")
register("rig.get_SWR", lambda: "1.2")
register("rig.get_pwrmeter", lambda: "10")
register("rig.get_volume", lambda: int(radio["volume"]))
def set_bandwidth(hz):
    hz = int(hz)
    radio["bw" + radio["active"]] = min(bandwidths, key=lambda bw: abs(bw - hz))
    return 0
register("rig.set_verify_bandwidth", set_bandwidth)
register("rig.set_bandwidth", set_bandwidth)
register("rig.set_AB", lambda vfo: radio.__setitem__("active", vfo) or 0)


def set_vfo(which, hz):
    radio["vfo" + which] = float(hz)
    return radio["vfo" + which]
for which in ("A", "B"):
    register("rig.set_vfo" + which, lambda hz, which=which: set_vfo(which, hz))
    register("rig.set_verify_vfo" + which, lambda hz, which=which: set_vfo(which, hz))

def set_mode(which, name):
    if name not in modes:
        raise Fault(400, "Unsupported mode: " + name)
    radio["mode" + which] = name
    return 0
for which in ("A", "B"):
    register("rig.set_mode" + which, lambda name, which=which: set_mode(which, name))
    register("rig.set_verify_mode" + which, lambda name, which=which: set_mode(which, name))

def set_ptt(on):
    if not radio["ptt_stuck"]:
        radio["ptt"] = int(on)
    return 0
register("rig.set_ptt", set_ptt)
register("rig.set_verify_ptt", set_ptt)
register("rig.set_split", lambda on: radio.__setitem__("split", int(on)) or 0)
register("rig.set_verify_split", lambda on: radio.__setitem__("split", int(on)) or 0)
register("rig.set_verify_power", lambda watts: radio.__setitem__("power", int(watts)) or 0)
register("rig.set_verify_volume", lambda volume: radio.__setitem__("volume", int(volume)) or 0)
def swap():
    radio["vfoA"], radio["vfoB"] = radio["vfoB"], radio["vfoA"]
    radio["modeA"], radio["modeB"] = radio["modeB"], radio["modeA"]
    return 0
register("rig.swap", swap)

# Non-production fault injection is deliberately under test.* only.
server.register_function(lambda enabled: radio.__setitem__("disable_b", int(enabled)) or 0,
                         "test.disable_b")
server.register_function(lambda enabled: radio.__setitem__("ptt_stuck", int(enabled)) or 0,
                         "test.ptt_stuck")
server.register_function(lambda name: radio.__setitem__("fail_next", name) or 0,
                         "test.fail_next")
server.register_function(lambda ms: radio.__setitem__("delay_ms", int(ms)) or 0,
                         "test.delay_ms")
server.register_function(lambda: dict(radio), "test.state")

with open(port_file, "w", encoding="ascii") as fp:
    fp.write(str(server.server_address[1]))
server.serve_forever()
