// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.rx.h>
#include <assert.h>

int main(void) {
   const rr_sbitx_rx_config_t config = {
      .bfo_hz = 40035000,
      .if_hz = 24000,
      .cw_pitch_hz = 700,
      .rf_min_hz = 100000,
      .rf_max_hz = 30000000,
   };
   rr_sbitx_rx_plan_t plan = {0};
   assert(rr_sbitx_rx_profile_valid(&config));
   assert(rr_sbitx_rx_plan(&config, 7100000, RR_SBITX_RX_SSB, &plan));
   assert(plan.clk2_hz == 47111000);
   assert(plan.clk1_hz == 40035000);
   assert(plan.clk2_output == 2 && plan.clk1_output == 1);
   assert(rr_sbitx_rx_plan(&config, 7100000, RR_SBITX_RX_CW, &plan));
   assert(plan.clk2_hz == 47110300);
   assert(rr_sbitx_rx_plan(&config, 7100000, RR_SBITX_RX_CWR, &plan));
   assert(plan.clk2_hz == 47111700);
   assert(!rr_sbitx_rx_plan(&config, 0, RR_SBITX_RX_SSB, &plan));
   assert(!rr_sbitx_rx_plan(&config, 31000000, RR_SBITX_RX_SSB, &plan));
   assert(!rr_sbitx_rx_plan(&config, 7100000, (rr_sbitx_rx_mode_t)99, &plan));
   rr_sbitx_rx_config_t bad = config;
   bad.bfo_hz = 0;
   assert(!rr_sbitx_rx_plan(&bad, 7100000, RR_SBITX_RX_SSB, &plan));
   assert(!rr_sbitx_rx_profile_valid(&bad));
   bad = config;
   bad.cw_pitch_hz = bad.if_hz;
   assert(!rr_sbitx_rx_plan(&bad, 7100000, RR_SBITX_RX_CW, &plan));
   bad = config;
   bad.rf_max_hz = 80000000;
   assert(!rr_sbitx_rx_profile_valid(&bad));
   bad = config;
   bad.bfo_hz = 0;
   assert(!rr_sbitx_rx_profile_valid(&bad));
   bad = config;
   bad.rf_min_hz = bad.rf_max_hz;
   assert(!rr_sbitx_rx_plan(&bad, 7100000, RR_SBITX_RX_SSB, &plan));
   return 0;
}
