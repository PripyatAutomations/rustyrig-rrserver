// SPDX-License-Identifier: GPL-2.0-only
/* Real 96 kHz IF, high-side LO: USB is below 24 kHz in the sampled IF.
 * Complex mixing followed by a complex bandpass FIR decimates to 16 kHz.
 * No per-sample allocation; caller owns all state. */
#ifndef RR_SBITX_RX_DSP_H
#define RR_SBITX_RX_DSP_H
#include <stdint.h>
#include <stdbool.h>
#define RR_SBITX_RX_TAPS 769
typedef struct {
   double hi[RR_SBITX_RX_TAPS], hq[RR_SBITX_RX_TAPS];
   double xi[RR_SBITX_RX_TAPS], xq[RR_SBITX_RX_TAPS];
   unsigned pos, phase, decimation;
} rr_sbitx_rx_dsp_t;
bool rr_sbitx_rx_init(rr_sbitx_rx_dsp_t *, bool usb);
bool rr_sbitx_rx_sample(rr_sbitx_rx_dsp_t *, int32_t input, int16_t *output);
#endif
