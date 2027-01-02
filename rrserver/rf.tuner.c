// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.tuner.h>
#include <errno.h>
#include <string.h>

void rr_rf_tuner_trip(rr_rf_tuner_t *tuner) {
   if (!tuner) {
      return;
   }
   tuner->faulted = true;
   tuner->state = RR_RF_TUNER_FAULT;
   tuner->tx_inhibited = true;
   if (tuner->io.inhibit_tx) {
      (void)tuner->io.inhibit_tx(tuner->io.context, true);
   }
}

bool rr_rf_tuner_init(rr_rf_tuner_t *tuner, rr_rf_control_type_t backing,
                      const rr_rf_tuner_io_t *io) {
   if (!tuner || backing < RR_RF_CONTROL_NONE ||
       backing > RR_RF_CONTROL_GRAPH_EVENT) {
      errno = EINVAL;
      return false;
   }
   if (backing != RR_RF_CONTROL_NONE &&
       backing != RR_RF_CONTROL_MANUAL &&
       (!io || !io->inhibit_tx || !io->command_bypass ||
        !io->command_tune || !io->readback)) {
      errno = EINVAL;
      return false;
   }
   memset(tuner, 0, sizeof(*tuner));
   tuner->backing = backing;
   tuner->state = RR_RF_TUNER_UNKNOWN;
   tuner->tx_inhibited = true;
   if (io) {
      tuner->io = *io;
   }
   if (backing == RR_RF_CONTROL_NONE ||
       backing == RR_RF_CONTROL_MANUAL) {
      return true;
   }
   if (!io->inhibit_tx(io->context, true)) {
      rr_rf_tuner_trip(tuner);
      errno = EIO;
      return false;
   }
   return true;
}

bool rr_rf_tuner_refresh(rr_rf_tuner_t *tuner) {
   if (!tuner || tuner->faulted || !tuner->io.readback) {
      errno = ENOTSUP;
      return false;
   }
   rr_rf_tuner_state_t observed = RR_RF_TUNER_UNKNOWN;
   if (!tuner->io.readback(tuner->io.context, &observed) ||
       (observed != RR_RF_TUNER_BYPASS &&
        observed != RR_RF_TUNER_TUNING &&
        observed != RR_RF_TUNER_TUNED)) {
      rr_rf_tuner_trip(tuner);
      errno = EIO;
      return false;
   }
   tuner->state = observed;
   return true;
}

bool rr_rf_tuner_bypass(rr_rf_tuner_t *tuner) {
   if (!tuner || tuner->faulted || !tuner->io.inhibit_tx ||
       !tuner->io.command_bypass) {
      errno = EPERM;
      return false;
   }
   if (!tuner->io.inhibit_tx(tuner->io.context, true) ||
       !tuner->io.command_bypass(tuner->io.context, true) ||
       !rr_rf_tuner_refresh(tuner) ||
       tuner->state != RR_RF_TUNER_BYPASS) {
      rr_rf_tuner_trip(tuner);
      errno = EIO;
      return false;
   }
   tuner->tx_inhibited = true;
   return true;
}

bool rr_rf_tuner_tune(rr_rf_tuner_t *tuner, uint32_t frequency_hz) {
   if (!tuner || tuner->faulted || !frequency_hz ||
       !tuner->io.inhibit_tx || !tuner->io.command_tune) {
      errno = EPERM;
      return false;
   }
   if (!tuner->io.inhibit_tx(tuner->io.context, true) ||
       !tuner->io.command_tune(tuner->io.context, frequency_hz) ||
       !rr_rf_tuner_refresh(tuner) ||
       (tuner->state != RR_RF_TUNER_TUNING &&
        tuner->state != RR_RF_TUNER_TUNED)) {
      rr_rf_tuner_trip(tuner);
      errno = EIO;
      return false;
   }
   tuner->frequency_hz = frequency_hz;
   tuner->tx_inhibited = true;
   return true;
}

bool rr_rf_tuner_ready(const rr_rf_tuner_t *tuner) {
   return tuner && !tuner->faulted && tuner->io.readback &&
          tuner->state == RR_RF_TUNER_TUNED;
}
