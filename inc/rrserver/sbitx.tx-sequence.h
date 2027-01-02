// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_SBITX_TX_SEQUENCE_H
#define RRSERVER_SBITX_TX_SEQUENCE_H
#include <stdbool.h>
#include <stdint.h>

/* All callbacks operate on explicit, already-owned graph hardware. Never
 * assume a TX relay, codec or watchdog exists merely because RX is online. */
typedef struct {
   void *context;
   bool (*rx_mute)(void *, bool);
   bool (*select_band)(void *, uint32_t);
   bool (*filter_off)(void *);
   /* Restore the shared RX band filter only after all TX outputs are OFF. */
   bool (*restore_rx_band)(void *);
   bool (*relay)(void *, bool);
   /* DE has a separate PA-power GPIO; V2+ does not assert this line. */
   bool (*pa_power)(void *, bool);
   bool (*settle)(void *);
   /* Stock sBitx transmits using the shared CLK1/CLK2 RX conversion
    * clocks and a codec-generated IF, not a separate TX oscillator. */
   bool (*drive)(void *, double);
   bool (*watchdog)(void *, bool);
   /* Feed an independent hardware watchdog; the hardware must de-key
    * autonomously if these calls stop arriving. */
   bool (*watchdog_refresh)(void *);
} rr_sbitx_tx_io_t;

typedef struct {
   rr_sbitx_tx_io_t io;
   bool keyed, faulted;
   bool rx_muted, relay_on, pa_power_on, drive_on, watchdog_on;
} rr_sbitx_tx_sequence_t;

/* True indicates success (unlike the backend's error-valued callbacks).
 * A complete verified callback set, calibrated drive scale and explicit
 * enable signal are all required. No state is carried across restarts. */
bool rr_sbitx_tx_sequence_key(rr_sbitx_tx_sequence_t *,
                             uint32_t frequency_hz, double scale,
                             bool enabled);
bool rr_sbitx_tx_sequence_dekey(rr_sbitx_tx_sequence_t *);
/* Invoke periodically on the owner worker while keyed. Failure trips TX. */
bool rr_sbitx_tx_sequence_heartbeat(rr_sbitx_tx_sequence_t *);
/* Called by an independent hardware/worker watchdog after loss of heartbeats.
 * Permanently locks out re-keying until an explicit fresh initialization. */
bool rr_sbitx_tx_sequence_trip(rr_sbitx_tx_sequence_t *);
#endif
