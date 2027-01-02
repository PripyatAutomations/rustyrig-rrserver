// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.rx-clock.h>
#include <assert.h>
#include <errno.h>

typedef struct {
   unsigned output[32];
   uint32_t frequency[32];
   unsigned count;
   unsigned fail_at;
} fake_clock_t;

static bool fake_set(void *context, unsigned output, uint32_t hz) {
   fake_clock_t *fake = context;
   unsigned n = fake->count++;
   assert(n < 32);
   fake->output[n] = output;
   fake->frequency[n] = hz;
   if (fake->fail_at && fake->fail_at == n + 1) {
      errno = EIO;
      return false;
   }
   return true;
}

/* Standalone link substitutes for the hardware registry and device driver.
 * No actual I2C or GPIO operations are performed by this test. */
static const char *owner = "";
const char *rr_hardware_owner(const rr_hardware_device_t *device) {
   (void)device;
   return owner;
}
bool rr_si5351_tune(rr_hardware_device_t *device, unsigned output, uint32_t hz) {
   (void)device;
   (void)output;
   (void)hz;
   return true;
}

int main(void) {
   rr_sbitx_rx_plan_t plan = {
      .clk1_hz = 40035000, .clk2_hz = 47111000,
      .clk1_output = 1, .clk2_output = 2
   };
   fake_clock_t fake = {0};
   rr_sbitx_rx_clock_t clock = {.context = &fake, .set = fake_set};
   assert(rr_sbitx_rx_clock_start(&clock, &plan));
   assert(clock.active && fake.count == 3);
   assert(fake.output[0] == 2 && fake.frequency[0] == 0);
   assert(fake.output[1] == 1 && fake.frequency[1] == plan.clk1_hz);
   assert(fake.output[2] == 2 && fake.frequency[2] == plan.clk2_hz);
   plan.clk2_hz++;
   assert(rr_sbitx_rx_clock_retune(&clock, &plan));
   assert(fake.count == 4 && fake.output[3] == 2);
   assert(rr_sbitx_rx_clock_stop(&clock));
   assert(!clock.active && fake.count == 6);
   assert(fake.output[4] == 2 && fake.frequency[4] == 0);
   assert(fake.output[5] == 1 && fake.frequency[5] == 0);

   for (unsigned failed = 1; failed <= 3; failed++) {
      fake = (fake_clock_t){.fail_at = failed};
      clock = (rr_sbitx_rx_clock_t){.context = &fake, .set = fake_set};
      assert(!rr_sbitx_rx_clock_start(&clock, &plan));
      assert(!clock.active);
      assert(fake.count >= failed + 2);
      assert(fake.output[fake.count - 2] == 2);
      assert(fake.output[fake.count - 1] == 1);
      assert(fake.frequency[fake.count - 2] == 0);
      assert(fake.frequency[fake.count - 1] == 0);
   }
   fake = (fake_clock_t){0};
   clock = (rr_sbitx_rx_clock_t){.context = &fake, .set = fake_set};
   assert(rr_sbitx_rx_clock_start(&clock, &plan));
   fake.fail_at = fake.count + 1;
   assert(!rr_sbitx_rx_clock_retune(&clock, &plan));
   assert(!clock.active);
   assert(fake.frequency[fake.count - 2] == 0);
   assert(fake.frequency[fake.count - 1] == 0);

   /* The real adapter rejects an unclaimed device and CLK0. */
   assert(!rr_sbitx_rx_clock_si5351((void *)1, 2, 47111000));
   owner = "sbitx-A";
   assert(!rr_sbitx_rx_clock_si5351((void *)1, 0, 47111000));
   assert(rr_sbitx_rx_clock_si5351((void *)1, 2, 47111000));
   plan.clk2_output = 0;
   fake = (fake_clock_t){0};
   clock = (rr_sbitx_rx_clock_t){.context = &fake, .set = fake_set};
   assert(!rr_sbitx_rx_clock_start(&clock, &plan));
   assert(fake.count == 0);
   return 0;
}
