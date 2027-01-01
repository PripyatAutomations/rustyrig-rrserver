# Native sBitx v3 bring-up

This milestone controls the BFO and LO directly; it is NOT a working receiver
yet. No ALSA IF capture, demodulation, GPIO board sequencing or TX is available.
Physically inhibit the PA/transmitter before stopping stock software or running
this backend. The config assertion is not an electrical interlock.

Copy the original saved hw_settings.ini into a RustyRig-owned configuration
directory without altering the original. Do not substitute default calibration.
The raw parser preserves individual tx_band sections; the importer validates
BFO and nonoverlapping band ranges and positive finite scale factors. TX scales
are stored but not yet applied. The upstream saved file contains bfo_freq and
per-band f_start/f_stop/scale. Other revision-specific fields are not imported.
Do not assume si570_xtal is a Si5351 calibration. Configure a known measured
Si5351 reference correction separately in the oscillator mapping.

Example rig-specific configuration (add to your existing rig list):
    
    [rig:sbitx]
    backend=sbitx
    vfos=A
    sbitx.calibration-file=/etc/rustyrig/sbitx-hw.ini
    sbitx.oscillator=si5351:lo
    sbitx.external-tx-inhibit=true
    vfo.A.frequency-hz=14074000

Configure the oscillator according to doc/si5351.md using the actual Linux I2C
adapter. Stock firmware bit-bangs I2C; verify the Pi device tree/pin routing
before assuming a kernel adapter is available. CLK1 is the calibrated BFO;
CLK2 is dial + BFO - 24000 Hz. CLK0 remains off. The hardware is leased
exclusively within rrserver. No software PTT request can enable TX.

Next: verified GPIO receive state, native codec/96 kHz IF capture, DSP worker,
graph audio/spectrum, then mode offsets and TX sequencing. Hardware test and
build verification are pending. Reference: https://github.com/afarhan/sbitx/blob/main/sbitx.c
