// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_SBITX_TX_FILTER_H
#define RRSERVER_SBITX_TX_FILTER_H
#include <stdbool.h>
#include <stdint.h>
#include <rrserver/sbitx.board.h>

/* Four explicit, independently claimed output blocks. The caller supplies
 * physical writes with readback; no GPIO offsets or default pins are guessed.
 * Outputs must be OFF on acquisition and have a safe-OFF configuration. */
typedef struct {
   void *context;
   bool (*write)(void *context, rr_sbitx_lpf_t filter, bool active);
   bool faulted;
   rr_sbitx_lpf_t selected;
} rr_sbitx_tx_filter_t;

/* OFF every filter first; then select exactly one. A failure latches the
 * selector and attempts to return every output to its safe OFF state. */
bool rr_sbitx_tx_filter_select(rr_sbitx_tx_filter_t *selector,
                               uint32_t frequency_hz);
/* Shared RX/TX filter tune: avoid relay chatter within the same band.
 * The selector retains exclusive responsibility for the physical outputs. */
bool rr_sbitx_rf_filter_tune(rr_sbitx_tx_filter_t *selector,
                              uint32_t frequency_hz);
bool rr_sbitx_tx_filter_off(rr_sbitx_tx_filter_t *selector);
#endif
