// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_RF_TUNER_H
#define RRSERVER_RF_TUNER_H
#include <stdbool.h>
#include <stdint.h>
#include <rrserver/rf.blocks.h>

typedef enum {
   RR_RF_TUNER_UNKNOWN = 0,
   RR_RF_TUNER_BYPASS,
   RR_RF_TUNER_TUNING,
   RR_RF_TUNER_TUNED,
   RR_RF_TUNER_FAULT
} rr_rf_tuner_state_t;

typedef struct {
   void *context;
   /* Independent TX inhibit must be acknowledged before changes.
    * Hardware must not allow a tuning carrier until separately leased. */
   bool (*inhibit_tx)(void *context, bool inhibit);
   bool (*command_bypass)(void *context, bool bypass);
   bool (*command_tune)(void *context, uint32_t frequency_hz);
   bool (*readback)(void *context, rr_rf_tuner_state_t *state);
} rr_rf_tuner_io_t;

typedef struct {
   rr_rf_tuner_io_t io;
   rr_rf_control_type_t backing;
   rr_rf_tuner_state_t state;
   bool faulted;
   bool tx_inhibited;
   uint32_t frequency_hz;
} rr_rf_tuner_t;

/* A control backing is optional, but cannot be imagined. A manual tuner
 * is an inventory object, not remotely tunable or TX-ready. */
bool rr_rf_tuner_init(rr_rf_tuner_t *tuner, rr_rf_control_type_t backing,
                      const rr_rf_tuner_io_t *io);
bool rr_rf_tuner_bypass(rr_rf_tuner_t *tuner);
bool rr_rf_tuner_tune(rr_rf_tuner_t *tuner, uint32_t frequency_hz);
bool rr_rf_tuner_refresh(rr_rf_tuner_t *tuner);
bool rr_rf_tuner_ready(const rr_rf_tuner_t *tuner);
void rr_rf_tuner_trip(rr_rf_tuner_t *tuner);
#endif
