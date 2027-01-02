// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.tx-sequence.h>
#include <math.h>
#include <errno.h>

static bool complete(const rr_sbitx_tx_io_t *io) {
   return io && io->rx_mute && io->select_band && io->filter_off &&
          io->restore_rx_band && io->relay &&
          io->pa_power && io->settle && io->drive && io->watchdog &&
          io->watchdog_refresh;
}

/* An attempted operation might physically succeed before reporting failure.
 * Therefore always attempt to turn off every output, even if its success
 * flag was never set. Never return to RX if the relay could still be keyed. */
bool rr_sbitx_tx_sequence_dekey(rr_sbitx_tx_sequence_t *s) {
   if (!s) {
      errno = EINVAL;
      return false;
   }
   void *ctx = s->io.context;
   /* Never abandon an installed relay simply because another TX module
    * is unavailable. Attempt every available safe-off operation, even
    * after an earlier failure. Incomplete hardware cannot report a
    * confirmed safe shutdown or unlock another key-down. */
   bool drive_off = s->io.drive && s->io.drive(ctx, 0.0);
   /* DE PA power must be removed before any TX/RX relay changes. */
   bool pa_off = s->io.pa_power && s->io.pa_power(ctx, false);
   bool relay_off = s->io.relay && s->io.relay(ctx, false);
   bool filter_off = s->io.filter_off && s->io.filter_off(ctx);
   /* The external watchdog must remain armed if any RF output may
    * still be active. Never disarm it on an unsuccessful safe-off. */
   bool outputs_off = drive_off && pa_off && relay_off &&
                      filter_off;
   bool watchdog_off = outputs_off && s->io.watchdog &&
                       s->io.watchdog(ctx, false);
   bool rx_band_ready = false;
   bool unmuted = false;
   if (complete(&s->io) && outputs_off && watchdog_off) {
      rx_band_ready = s->io.restore_rx_band(ctx);
      if (rx_band_ready) {
         unmuted = s->io.rx_mute(ctx, false);
      }
   }
   bool safe = complete(&s->io) && outputs_off &&
               watchdog_off && rx_band_ready && unmuted;
   s->keyed = false;
   s->drive_on = !drive_off;
   s->pa_power_on = !pa_off;
   s->relay_on = !relay_off;
   s->watchdog_on = !watchdog_off;
   s->rx_muted = !unmuted;
   if (!safe) {
      s->faulted = true;
      errno = EIO;
   }
   return safe;
}

bool rr_sbitx_tx_sequence_key(rr_sbitx_tx_sequence_t *s,
                             uint32_t frequency_hz, double scale,
                             bool enabled) {
   if (!s || !complete(&s->io) || !enabled || !frequency_hz ||
       !isfinite(scale) || scale <= 0.0 || scale > 1.0 ||
       s->faulted || s->keyed) {
      errno = EPERM;
      return false;
   }
   void *ctx = s->io.context;
   /* Arm the independent de-key watchdog BEFORE activating the relay. */
   if (!s->io.watchdog(ctx, true)) {
      goto failed;
   }
   s->watchdog_on = true;
   if (!s->io.rx_mute(ctx, true)) {
      goto failed;
   }
   s->rx_muted = true;
   /* Stock V2+ isolates the LPFs while TX_LINE changes; DE uses
    * its separate PA gate. Disconnect first, switch the relay, wait
    * for the board-specific settling interval, then select the band. */
   if (!s->io.filter_off(ctx) || !s->io.relay(ctx, true)) {
      goto failed;
   }
   s->relay_on = true;
   if (!s->io.settle(ctx) ||
       !s->io.select_band(ctx, frequency_hz)) {
      goto failed;
   }
   /* Confirm a live watchdog immediately before enabling RF drive. */
   if (!s->io.watchdog_refresh(ctx)) {
      goto failed;
   }
   /* DE PA power is a separate verified output. V2+ uses the
    * board-specific callback that never drives the DE-only line. */
   if (!s->io.pa_power(ctx, true)) {
      goto failed;
   }
   s->pa_power_on = true;
   if (!s->io.drive(ctx, scale)) {
      goto failed;
   }
   s->drive_on = true;
   s->keyed = true;
   return true;

failed:
   {
      int original = errno ? errno : EIO;
      (void)rr_sbitx_tx_sequence_dekey(s);
      /* A failed key-down is a latched fault, not a retry opportunity. */
      s->faulted = true;
      errno = original;
   }
   return false;
}

/* A real watchdog stays armed on the external hardware. Calling this
 * from the backend worker is only a heartbeat, never a substitute for
 * an independently enforced de-key deadline. */
bool rr_sbitx_tx_sequence_heartbeat(rr_sbitx_tx_sequence_t *s) {
   if (!s || !s->keyed || s->faulted || !complete(&s->io)) {
      errno = EPERM;
      return false;
   }
   if (s->io.watchdog_refresh(s->io.context)) {
      return true;
   }
   int saved = errno ? errno : EIO;
   (void)rr_sbitx_tx_sequence_trip(s);
   errno = saved;
   return false;
}

bool rr_sbitx_tx_sequence_trip(rr_sbitx_tx_sequence_t *s) {
   if (!s) {
      errno = EINVAL;
      return false;
   }
   s->faulted = true;
   return rr_sbitx_tx_sequence_dekey(s);
}
