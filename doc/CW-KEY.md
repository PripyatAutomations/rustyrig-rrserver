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

Patch DETECT to KEY in SrvRouting. With cw.key-enabled=true, an authorized
TX request selects the KEY-only path automatically when hardware reports
CW/CW-R. No CAT PTT ON is sent for that grant; non-CW modes retain normal
PTT. Mode selection alone never grants TX. Release and re-request TX after
a mode, VFO, frequency or other hardware control change. Existing ownership,
quota, accounting and TX timeout rules apply to the whole grant. Configure
the radio for straight-key input and break-in; native Yaesu checks break-in,
no split, VFO A and idle TX at grant start. Hamlib requires verified current
VFO, no split and PTT OFF at grant start. Hamlib TX remains opt-in.
CW grants expire if CAT verification is not renewed within 1500ms.
No fallback to CAT PTT on failed CW setup.

Loss of authorization, detector validity or a 100ms refresh deadline releases
KEY. The watchdog is independent of CAT I/O. An expired high must return low
before re-key. I/O faults inhibit KEY until backend restart. Shutdown attempts
release. A hung kernel/driver, USB disconnect or power loss cannot be made
fail-safe in software alone.

The detector records each analysis-hop transition on the PCM sample clock.
A bounded per-detector history and per-sink deadline queue preserve the
observed mark/space intervals with 50ms playout delay. Overwrite, stale PCM,
graph replacement, or missed deadlines discard pending edges and release
KEY. A baseline high never starts a mark. Actual detection speed remains
limited by the tone detector's analysis window; timing cannot reconstruct
marks missed by DSP. Native paddle/KEY transport is future work.

Run make test-cw-key for logical lease/edge regression tests.
Physical dummy-load testing is required before on-air use.
