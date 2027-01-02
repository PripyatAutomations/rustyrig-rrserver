// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_SBITX_RX_H
#define RRSERVER_SBITX_RX_H
#include <stdbool.h>
#include <stdint.h>

/* Pure RX tuning arithmetic for the sBitx 40 MHz first IF.
 * These numbers are actual clock-pin frequencies, not dial frequencies.
 * No device I/O, GPIO changes or TX behavior. */
typedef enum {
   RR_SBITX_RX_SSB = 0,
   RR_SBITX_RX_CW,
   RR_SBITX_RX_CWR
} rr_sbitx_rx_mode_t;

typedef struct {
   uint32_t bfo_hz;   /* Board-specific second oscillator, supplied explicitly. */
   uint32_t if_hz;    /* Offset of desired audio passband within the first IF. */
   uint32_t cw_pitch_hz;
   uint32_t rf_min_hz;
   uint32_t rf_max_hz;
} rr_sbitx_rx_config_t;

typedef struct {
   uint32_t clk2_hz;  /* RF first mixer oscillator. */
   uint32_t clk1_hz;  /* Fixed second conversion oscillator. */
   unsigned clk2_output;
   unsigned clk1_output;
} rr_sbitx_rx_plan_t;

/* Validate that every supported RX mode can tune both endpoints.
 * This does not read or claim the oscillator. */
bool rr_sbitx_rx_profile_valid(const rr_sbitx_rx_config_t *config);

bool rr_sbitx_rx_plan(const rr_sbitx_rx_config_t *config,
                       uint32_t dial_hz, rr_sbitx_rx_mode_t mode,
                       rr_sbitx_rx_plan_t *out);
#endif
