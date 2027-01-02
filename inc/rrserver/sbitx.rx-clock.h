// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_SBITX_RX_CLOCK_H
#define RRSERVER_SBITX_RX_CLOCK_H
#include <stdbool.h>
#include <stdint.h>
#include <rrserver/sbitx.rx.h>
#include <rrserver/hardware.h>

/* Clock operations are invoked only by the single owning hardware worker.
 * A callback allows testing without access to a physical synthesizer.
 * All failures leave the session unusable until explicit reinitialization. */
typedef bool (*rr_sbitx_clock_set_fn)(void *context, unsigned output,
                                      uint32_t frequency_hz);
typedef struct {
   void *context;
   rr_sbitx_clock_set_fn set;
   bool active;
} rr_sbitx_rx_clock_t;

/* Start and retune are RX-only. CLK0 is never deliberately enabled.
 * These operations require an already acquired, safe device claim. */
bool rr_sbitx_rx_clock_start(rr_sbitx_rx_clock_t *clock,
                              const rr_sbitx_rx_plan_t *plan);
bool rr_sbitx_rx_clock_retune(rr_sbitx_rx_clock_t *clock,
                               const rr_sbitx_rx_plan_t *plan);
bool rr_sbitx_rx_clock_stop(rr_sbitx_rx_clock_t *clock);

/* Adapter: requires an already claimed native Si5351 device. */
bool rr_sbitx_rx_clock_si5351(void *context, unsigned output,
                               uint32_t frequency_hz);
#endif
