// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.rx.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The sBitx receive first mixer uses CLK2 = dial + BFO - IF.
 * CW tunes the first LO down by pitch; CWR tunes it up.
 * Hardware-specific BFO and supported RF window are never guessed. */
bool rr_sbitx_rx_plan(const rr_sbitx_rx_config_t *config,
                       uint32_t dial_hz, rr_sbitx_rx_mode_t mode,
                       rr_sbitx_rx_plan_t *out) {
   if (!config || !out) {
      return false;
   }
   memset(out, 0, sizeof(*out));
   if (!config->rf_min_hz || config->rf_min_hz >= config->rf_max_hz ||
       dial_hz < config->rf_min_hz || dial_hz > config->rf_max_hz ||
       !config->bfo_hz || !config->if_hz || config->if_hz >= config->bfo_hz ||
       config->bfo_hz > 100000000U ||
       (mode != RR_SBITX_RX_SSB && mode != RR_SBITX_RX_CW &&
        mode != RR_SBITX_RX_CWR) ||
       ((mode == RR_SBITX_RX_CW || mode == RR_SBITX_RX_CWR) &&
        (!config->cw_pitch_hz || config->cw_pitch_hz >= config->if_hz))) {
      return false;
   }

   int64_t lo = (int64_t)dial_hz + config->bfo_hz - config->if_hz;
   if (mode == RR_SBITX_RX_CW) {
      lo -= config->cw_pitch_hz;
   } else if (mode == RR_SBITX_RX_CWR) {
      lo += config->cw_pitch_hz;
   }
   /* Existing native Si5351 driver supports 8 kHz to 100 MHz. */
   if (lo < 8000 || lo > 100000000) {
      return false;
   }
   out->clk2_hz = (uint32_t)lo;
   out->clk1_hz = config->bfo_hz;
   out->clk2_output = 2;
   out->clk1_output = 1;
   return true;
}

bool rr_sbitx_rx_profile_valid(const rr_sbitx_rx_config_t *config) {
   if (!config) {
      return false;
   }
   rr_sbitx_rx_plan_t plan;
   for (unsigned mode = RR_SBITX_RX_SSB; mode <= RR_SBITX_RX_CWR; mode++) {
      if (!rr_sbitx_rx_plan(config, config->rf_min_hz,
                            (rr_sbitx_rx_mode_t)mode, &plan) ||
          !rr_sbitx_rx_plan(config, config->rf_max_hz,
                            (rr_sbitx_rx_mode_t)mode, &plan)) {
         return false;
      }
   }
   return true;
}
