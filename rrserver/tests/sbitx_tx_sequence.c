// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.tx-sequence.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

typedef struct {
   char trace[128];
   unsigned count, fail_step;
   bool muted, relay, power, watchdog;
   double drive;
} fixture_t;

static bool step(fixture_t *f, char label) {
   size_t n = strlen(f->trace);
   f->trace[n] = label;
   f->trace[n + 1] = 0;
   f->count++;
   return f->count != f->fail_step;
}
static bool mute(void *ctx, bool on) {
   fixture_t *f = ctx;
   f->muted = on;
   return step(f, on ? 'M' : 'm');
}
static bool band(void *ctx, uint32_t hz) {
   assert(hz == 7100000);
   return step(ctx, 'B');
}
static bool relay(void *ctx, bool on) {
   fixture_t *f = ctx;
   f->relay = on;
   return step(f, on ? 'R' : 'r');
}
static bool pa_power(void *ctx, bool on) {
   fixture_t *f = ctx;
   f->power = on;
   return step(f, on ? 'P' : 'p');
}
static bool filter_off(void *ctx) {
   return step(ctx, 'f');
}
static bool restore_rx_band(void *ctx) {
   return step(ctx, 'Q');
}
static bool settle(void *ctx) {
   return step(ctx, 'S');
}
static bool drive(void *ctx, double scale) {
   fixture_t *f = ctx;
   f->drive = scale;
   return step(f, scale > 0 ? 'D' : 'd');
}
static bool watchdog(void *ctx, bool on) {
   fixture_t *f = ctx;
   f->watchdog = on;
   return step(f, on ? 'W' : 'w');
}
static bool refresh(void *ctx) {
   return step(ctx, 'H');
}
static rr_sbitx_tx_sequence_t instance(fixture_t *f) {
   rr_sbitx_tx_sequence_t s = {0};
   s.io.context = f;
   s.io.rx_mute = mute;
   s.io.select_band = band;
   s.io.filter_off = filter_off;
   s.io.restore_rx_band = restore_rx_band;
   s.io.relay = relay;
   s.io.pa_power = pa_power;
   s.io.settle = settle;
   s.io.drive = drive;
   s.io.watchdog = watchdog;
   s.io.watchdog_refresh = refresh;
   return s;
}
int main(void) {
   fixture_t f = {0};
   rr_sbitx_tx_sequence_t s = instance(&f);
   assert(!rr_sbitx_tx_sequence_key(&s, 7100000, .004, false));
   assert(!f.count);
   assert(!rr_sbitx_tx_sequence_key(&s, 7100000, 0, true));
   assert(!f.count);
   assert(rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   assert(!strcmp(f.trace, "WMfRSBHPD") && s.keyed);
   assert(!rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   assert(rr_sbitx_tx_sequence_heartbeat(&s));
   assert(rr_sbitx_tx_sequence_dekey(&s));
   assert(!strcmp(f.trace, "WMfRSBHPDHdprfwQm"));
   assert(!s.keyed && !s.faulted && !f.relay && !f.power && !f.watchdog && !f.muted && f.drive == 0.);
   assert(rr_sbitx_tx_sequence_trip(&s));
   assert(s.faulted && !rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));

   /* Each failed key-up step must attempt to turn everything off
    * and latch the fault, including a drive callback that asserted
    * output before reporting an error. */
   for (unsigned failed = 1; failed <= 9; failed++) {
      memset(&f, 0, sizeof(f));
      f.fail_step = failed;
      s = instance(&f);
      assert(!rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
      assert(!s.keyed && s.faulted);
      assert(!f.relay && !f.power && !f.watchdog &&
             !f.muted && f.drive == 0.);
      assert(strstr(f.trace, "dprfwQm") != NULL);
   }

   memset(&f, 0, sizeof(f));
   s = instance(&f);
   assert(rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   f.fail_step = f.count + 1; /* drive-off returns failure */
   assert(!rr_sbitx_tx_sequence_dekey(&s));
   assert(s.faulted && !s.keyed && s.rx_muted);
   assert(!f.relay && !f.power && f.watchdog);
   assert(!rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));

   memset(&f, 0, sizeof(f));
   s = instance(&f);
   assert(rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   f.fail_step = f.count + 1;
   assert(!rr_sbitx_tx_sequence_heartbeat(&s));
   assert(s.faulted && !s.keyed && !f.relay && !f.power && !f.watchdog && f.drive == 0.);
   memset(&f, 0, sizeof(f));
   s = instance(&f);
   s.io.watchdog = NULL;
   assert(!rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   assert(f.count == 0);
   s.io.watchdog = watchdog;
   s.io.watchdog_refresh = NULL;
   assert(!rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   assert(f.count == 0);
   /* An incomplete TX installation must still turn an explicitly
    * configured relay off on key-up or shutdown. Missing optional
    * modules cannot prevent the de-key attempt. */
   memset(&f, 0, sizeof(f));
   f.relay = true;
   s = (rr_sbitx_tx_sequence_t){0};
   s.io.context = &f;
   s.io.relay = relay;
   assert(!rr_sbitx_tx_sequence_dekey(&s));
   assert(!f.relay && s.faulted);
   assert(!strcmp(f.trace, "r"));
   /* A failed filter safe-off must not disarm the external watchdog. */
   memset(&f, 0, sizeof(f));
   s = instance(&f);
   assert(rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   f.fail_step = f.count + 4; /* filter-off after drive/power/relay */
   assert(!rr_sbitx_tx_sequence_dekey(&s));
   assert(s.faulted && !s.keyed && f.watchdog);

   /* A failed RX-band restoration must leave RX muted and latch TX. */
   memset(&f, 0, sizeof(f));
   s = instance(&f);
   assert(rr_sbitx_tx_sequence_key(&s, 7100000, .004, true));
   f.fail_step = f.count + 6; /* RX band restoration, after watchdog off */
   assert(!rr_sbitx_tx_sequence_dekey(&s));
   assert(s.faulted && s.rx_muted && !f.watchdog);
   assert(strstr(f.trace, "dprfwQ") != NULL);
   assert(strstr(f.trace, "dprfwQm") == NULL);


   puts("PASS: sBitx TX sequence, watchdog, rollback and latched faults");
   return 0;
}
