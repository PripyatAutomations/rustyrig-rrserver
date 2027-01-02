// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.rx-clock.h>
#include <rrserver/si5351.h>
#include <errno.h>

/* Keep this narrow: our hardware path can only touch CLK1 and CLK2. */
static bool valid(const rr_sbitx_rx_plan_t *plan) {
   return plan && plan->clk1_output == 1 && plan->clk2_output == 2 &&
          plan->clk1_hz >= 8000 && plan->clk1_hz <= 100000000 &&
          plan->clk2_hz >= 8000 && plan->clk2_hz <= 100000000;
}

static bool disable(rr_sbitx_rx_clock_t *clock) {
   /* Attempt both disables even if the first one fails. */
   bool second = clock->set(clock->context, 2, 0);
   bool first = clock->set(clock->context, 1, 0);
   clock->active = false;
   return second && first;
}

bool rr_sbitx_rx_clock_start(rr_sbitx_rx_clock_t *clock,
                              const rr_sbitx_rx_plan_t *plan) {
   if (!clock || !clock->set || !valid(plan) || clock->active) {
      errno = EINVAL;
      return false;
   }
   /* Ensure the receive first LO is off before programming the BFO. */
   if (!clock->set(clock->context, 2, 0) ||
       !clock->set(clock->context, 1, plan->clk1_hz) ||
       !clock->set(clock->context, 2, plan->clk2_hz)) {
      int saved = errno ? errno : EIO;
      (void)disable(clock);
      errno = saved;
      return false;
   }
   clock->active = true;
   return true;
}

bool rr_sbitx_rx_clock_retune(rr_sbitx_rx_clock_t *clock,
                               const rr_sbitx_rx_plan_t *plan) {
   if (!clock || !clock->set || !clock->active || !valid(plan)) {
      errno = EINVAL;
      return false;
   }
   /* A failed frequency update takes both RX oscillators offline. */
   if (!clock->set(clock->context, 2, plan->clk2_hz)) {
      int saved = errno ? errno : EIO;
      (void)disable(clock);
      errno = saved;
      return false;
   }
   return true;
}

bool rr_sbitx_rx_clock_stop(rr_sbitx_rx_clock_t *clock) {
   if (!clock || !clock->set) {
      errno = EINVAL;
      return false;
   }
   return disable(clock);
}

bool rr_sbitx_rx_clock_si5351(void *context, unsigned output,
                               uint32_t frequency_hz) {
   if (!context || (output != 1 && output != 2)) {
      errno = EINVAL;
      return false;
   }
   rr_hardware_device_t *device = context;
   if (!rr_hardware_owner(device)[0]) {
      errno = EPERM;
      return false;
   }
   return rr_si5351_tune(device, output, frequency_hz);
}
