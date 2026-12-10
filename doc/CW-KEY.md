# Experimental physical CW KEY sink

Native Yaesu and supervised Hamlib support an independent straight-key line on
a dedicated local serial device, not CAT text Morse and not a PTT alias.
A rigctld endpoint does not forward this line; the adapter is attached to rrserver.

Per rig:

    cw.key-enabled=true
    cw.key-device=/dev/serial/by-id/<dedicated-adapter>
    cw.key-line=dtr

Default disabled; the other supported line is rts. Use an isolated straight-key
interface or a dedicated PC-keying serial port configured for that line.
Do not share it with CAT, hardware flow control, PTT or another process.
Serial adapters may assert control lines briefly during open, reset or USB
enumeration. Test with RF inhibited and use external fail-safe hardware.
Modem-line readback verifies the host line, not actual RF.

Patch DETECT to KEY in SrvRouting. This experimental implementation requires
a separate existing authorized and confirmed PTT/TX session as an arm.
KEY never asserts PTT itself. It accepts only CW mode and a fresh valid low
before key-down. Confirm that the radio does not generate a continuous CW
carrier on PTT before using it. Hamlib TX still requires its existing opt-in
and subprocess lease.

Loss of authorization, detector validity or a 100ms refresh deadline releases
KEY. The watchdog is independent of CAT I/O. An expired high must return low
before re-key. I/O faults inhibit KEY until backend restart. Shutdown attempts
release. A hung kernel/driver, USB disconnect or power loss cannot be made
fail-safe in software alone.

The main loop samples the current detector level, not timestamped edges.
Short pulses can be missed under load. Accurate high-speed remote CW and an
independent CW-only grant/accounting path remain follow-up work.

Run make test-cw-key for logical lease/edge regression tests.
Physical dummy-load testing is required before on-air use.
