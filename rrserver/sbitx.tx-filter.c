// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.tx-filter.h>
#include <errno.h>

bool rr_sbitx_tx_filter_off(rr_sbitx_tx_filter_t *selector) {
   if (!selector || !selector->write) {
      errno = EINVAL;
      return false;
   }
   bool safe = true;
   for (rr_sbitx_lpf_t filter = RR_SBITX_LPF_A;
        filter <= RR_SBITX_LPF_D; filter++) {
      /* Attempt every deassertion even after a failed one. */
      if (!selector->write(selector->context, filter, false)) {
         safe = false;
      }
   }
   selector->selected = RR_SBITX_LPF_NONE;
   if (!safe) {
      selector->faulted = true;
      errno = EIO;
   }
   return safe;
}

bool rr_sbitx_tx_filter_select(rr_sbitx_tx_filter_t *selector,
                               uint32_t frequency_hz) {
   rr_sbitx_lpf_t selected;
   if (!selector || !selector->write || selector->faulted ||
       !rr_sbitx_lpf_for_frequency(frequency_hz, &selected)) {
      errno = EINVAL;
      return false;
   }
   if (!rr_sbitx_tx_filter_off(selector)) {
      selector->faulted = true;
      return false;
   }
   if (!selector->write(selector->context, selected, true)) {
      int original = errno ? errno : EIO;
      (void)rr_sbitx_tx_filter_off(selector);
      selector->faulted = true;
      errno = original;
      return false;
   }
   selector->selected = selected;
   return true;
}

bool rr_sbitx_rf_filter_tune(rr_sbitx_tx_filter_t *selector,
                              uint32_t frequency_hz) {
   rr_sbitx_lpf_t target;
   if (!selector || selector->faulted ||
       !rr_sbitx_lpf_for_frequency(frequency_hz, &target)) {
      errno = EINVAL;
      return false;
   }
   if (selector->selected == target) {
      return true;
   }
   return rr_sbitx_tx_filter_select(selector, frequency_hz);
}
