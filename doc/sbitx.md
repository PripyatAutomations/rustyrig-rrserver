# Native sBitx v3 bring-up

This milestone controls the BFO and LO directly; it is NOT a working receiver
yet. The six receive-state GPIO outputs are leased and held inactive before clock initialization. Standalone ALSA IF capture and demodulation diagnostics exist; integrated graph audio and TX are not available.
Physically inhibit the PA/transmitter before stopping stock software or running
this backend. The config assertion is not an electrical interlock.

Copy the original saved revision-specific calibration (hw_settings_v3.ini for v3) into a RustyRig-owned configuration
directory without altering the original. Do not substitute default calibration.
The raw parser preserves individual tx_band sections; the importer validates
BFO and nonoverlapping band ranges and positive finite scale factors. TX scales
are stored but not yet applied. The upstream saved file contains bfo_freq and
per-band f_start/f_stop/scale and optional clip. Clip is retained as an unsigned
raw threshold, with explicit presence tracking; missing clip values remain
unspecified. Neither scale nor clip is applied to TX yet. Other revision-specific
fields are not imported.
Do not assume si570_xtal is a Si5351 calibration. Configure a known measured
Si5351 reference correction separately in the oscillator mapping.

Example rig-specific configuration (add to your existing rig list):
    
    [rig:sbitx]
    backend=sbitx
    vfos=A
    sbitx.calibration-file=/etc/rustyrig/sbitx-hw.ini
    sbitx.oscillator=si5351:lo
    sbitx.codec-mixer=hw:audioinjectorpi
    sbitx.codec-pcm=hw:audioinjectorpi,0
    sbitx.external-tx-inhibit=true
    vfo.A.frequency-hz=14074000
    sbitx.gpio.pa=gpio:sbitx-pa
    sbitx.gpio.tx=gpio:sbitx-tx
    sbitx.gpio.lpf-a=gpio:sbitx-lpf-a
    sbitx.gpio.lpf-b=gpio:sbitx-lpf-b
    sbitx.gpio.lpf-c=gpio:sbitx-lpf-c
    sbitx.gpio.lpf-d=gpio:sbitx-lpf-d

Register these six mappings in hardware.gpio-lines and individual [gpio:*]
sections as described in doc/internal-hardware.md. Use direction=output,
active-low=false and safe-value=0. Confirm actual chip-relative offsets
against the physical board and kernel GPIO chip; do not use WiringPi numbers.
The optional server gpiod provider must be installed. Missing, duplicate,
unsafe or unavailable mappings prevent oscillator startup. Keep external
TX inhibition because GPIO release or power loss can remove software control.

Configure the oscillator according to doc/si5351.md using the actual Linux I2C
adapter. Stock firmware bit-bangs I2C; verify the Pi device tree/pin routing
before assuming a kernel adapter is available. CLK1 is the calibrated BFO;
CLK2 is dial + BFO - 24000 Hz. CLK0 remains off. The hardware is leased
exclusively within rrserver. No software PTT request can enable TX.

Next: hardware validation of GPIO receive state, native codec/96 kHz IF capture, DSP worker,
graph audio/spectrum, then mode offsets and TX sequencing. Hardware test and
build verification are pending. Reference: https://github.com/afarhan/sbitx/blob/main/sbitx.c

## Native codec probe

Enable Native sBitx support in rrpk's Server modules menu (default off),
or use `USE_SBITX=true` for a source build. Debian builds use the positive
`pkg.rustyrig.sbitx` profile. The ALSA development SDK is required when
selected; the GPIO v2 provider is required for hardware operation. The
backend and `bin/rrsbitx` are omitted when disabled. The installed worker
lives in RustyRig's libexec directory.
This is initially an RX-only diagnostic, not a running graph worker. With
physical TX inhibition and the board held in receive, use `arecord -l` to
identify the codec and run `rrsbitx --rx-probe hw:CARD hw:CARD,DEVICE` with
its actual ALSA card and device. Both arguments must name the same hardware
card; no default or plug PCM is accepted. The probe opens exact stereo
S32_LE at 96000 Hz, configures line input with playback muted, and reports
left-channel IF RMS and peak. The right lane is microphone, not Q. It changes
codec mixer settings and leaves playback muted. No PCM playback is opened.
The backend launches the continuous RX PCM mode after GPIO and clocks are
initialized. The diagnostic remains independently available. Mixer control availability must be verified on the board.

## Receive demodulator diagnostic

With the board in RX and physically TX-inhibited, `rrsbitx --rx-pcm hw:CARD hw:CARD,DEVICE usb` (or `lsb`) emits mono signed 16-bit native little-endian PCM at 16000 Hz on stdout. Redirect to a file; no sound device is opened for playback. The fixed 300–3000 Hz filter mixes the real IF at 24 kHz and selects the inverted sideband implied by the high-side LO. This first DSP path has no AGC or mode control IPC. To hear a recording, use an explicitly selected playback device elsewhere. Ctrl-C stops capture. No graph integration yet. The sideband orientation and codec mixer controls need on-radio verification.

## Pi 4 / AudioInjector observed hardware

On the tester's Pi 4B Rev 1.4, ALSA identifies the WM8731 as
`hw:audioinjectorpi` (mixer) and `hw:audioinjectorpi,0` (PCM). Use the named
card, never an enumeration index. All requested mixer elements are present.
The diagnostic disables the analog line bypass and preserves Capture gain
and ADC High Pass Filter unless an explicit optional gain percentage is
supplied (Capture only). The observed initial Capture value was 15/31.

GPIO mappings from upstream WiringPi numbers translated to BCM offsets:
PA 16, TX relay 23, LPF A/B/C/D 24/25/8/7 on /dev/gpiochip0.
GPIO6 (SCL) and GPIO13 (SDA) are already owned by the kernel i2c-gpio RTC
adapter, observed as /dev/i2c-22, with RTC at 0x68. This is a candidate
Si5351 bus, not yet verified at address 0x60. Do not start a second bitbang
master. Verify the bus and board revision before enabling oscillator writes.

Example probe after stopping other codec users, establishing RX state and
physically inhibiting TX:

    /usr/libexec/rustyrig/rrsbitx --rx-probe hw:audioinjectorpi hw:audioinjectorpi,0

The optional final argument sets capture gain in percent (0–100).

## Backend-managed RX

The backend launches the configured `sbitx.worker-path` (default
`/usr/libexec/rustyrig/rrsbitx`) with explicit `sbitx.codec-mixer` and
`sbitx.codec-pcm`. Its stdout is consumed in 320-frame mono 16 kHz blocks
and submitted to the existing graph-gated backend RX input. No virtual
sound card or direct playback is opened. USB/LSB changes restart the worker;
shutdown cancels the reader, terminates and reaps the subprocess before
releasing GPIO and clocks. A clock fault stops PCM. Worker EOF is logged;
automatic recovery and graph status publication are not implemented yet.

## Raw codec transport (graph migration)

`rrsbitx --rx-if hw:audioinjectorpi hw:audioinjectorpi,0` emits the original
interleaved S32_LE 96 kHz frames, left = real IF (24 kHz center), right =
microphone. No demodulation, filtering, gain normalization or decimation is
performed. The two lanes are not I/Q. Capture loss terminates the worker;
no device substitution. The graph host must split the lanes and carry the
native clock, with an explicit real-IF to complex-baseband conversion.
The current backend still uses the temporary SSB diagnostic until the graph
has a native 96 kHz source and executable typed DSP path. Never feed raw IF
into the existing 16 kHz voice input. WDSP is the preferred reusable DSP
provider; no modulation should remain in the final codec worker.
