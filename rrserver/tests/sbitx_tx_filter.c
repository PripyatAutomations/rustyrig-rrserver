// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.tx-filter.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
   char trace[128];
   unsigned count, fail_step;
   bool active[5];
} fixture_t;

static bool write_lpf(void *context, rr_sbitx_lpf_t filter, bool active) {
   fixture_t *f = context;
   assert(filter >= RR_SBITX_LPF_A && filter <= RR_SBITX_LPF_D);
   size_t pos = strlen(f->trace);
   assert(pos + 2 < sizeof(f->trace));
   f->trace[pos] = active ? 'A' + filter - RR_SBITX_LPF_A
                          : 'a' + filter - RR_SBITX_LPF_A;
   f->trace[pos + 1] = 0;
   f->count++;
   bool succeeded = f->count != f->fail_step;
   if (succeeded) {
      f->active[filter] = active;
   }
   return succeeded;
}

int main(void) {
   fixture_t f = {0};
   rr_sbitx_tx_filter_t filter = {
      .context = &f, .write = write_lpf
   };
   assert(rr_sbitx_tx_filter_select(&filter, 7100000u));
   assert(filter.selected == RR_SBITX_LPF_C);
   assert(!strcmp(f.trace, "abcdC"));
   assert(f.active[RR_SBITX_LPF_C]);
   unsigned operations = f.count;
   /* RX tuning within 40 m must not click relays unnecessarily. */
   assert(rr_sbitx_rf_filter_tune(&filter, 7200000u));
   assert(f.count == operations);
   /* Crossing into 20 m must break before make. */
   assert(rr_sbitx_rf_filter_tune(&filter, 14200000u));
   assert(filter.selected == RR_SBITX_LPF_B);
   assert(!f.active[RR_SBITX_LPF_C]);
   assert(f.active[RR_SBITX_LPF_B]);
   assert(!strcmp(f.trace, "abcdCabcdB"));
   assert(rr_sbitx_tx_filter_off(&filter));
   assert(!f.active[RR_SBITX_LPF_C] &&
          !f.active[RR_SBITX_LPF_B] &&
          filter.selected == RR_SBITX_LPF_NONE);

   memset(&f, 0, sizeof(f));
   filter = (rr_sbitx_tx_filter_t){.context = &f, .write = write_lpf};
   f.fail_step = 3;
   assert(!rr_sbitx_tx_filter_select(&filter, 14200000u));
   assert(filter.faulted && filter.selected == RR_SBITX_LPF_NONE);
   assert(!rr_sbitx_tx_filter_select(&filter, 14200000u));
   for (int i = 1; i <= 4; i++) {
      assert(!f.active[i]);
   }

   memset(&f, 0, sizeof(f));
   filter = (rr_sbitx_tx_filter_t){.context = &f, .write = write_lpf};
   f.fail_step = 5;
   assert(!rr_sbitx_tx_filter_select(&filter, 7100000u));
   assert(filter.faulted && filter.selected == RR_SBITX_LPF_NONE);
   for (int i = 1; i <= 4; i++) {
      assert(!f.active[i]);
   }
   assert(!rr_sbitx_tx_filter_select(&filter, 31000000u));

   puts("PASS: sBitx TX LPF break-before-make and safe-off fault rollback");
   return 0;
}
