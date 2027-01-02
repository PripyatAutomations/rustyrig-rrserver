// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.tuner.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
   char operations[64];
   bool inhibit;
   bool fail_readback;
   rr_rf_tuner_state_t observed;
} fixture_t;
static void record(fixture_t *fixture, char value) {
   size_t length = strlen(fixture->operations);
   assert(length + 2 < sizeof(fixture->operations));
   fixture->operations[length] = value;
   fixture->operations[length + 1] = 0;
}
static bool inhibit(void *context, bool active) {
   fixture_t *fixture = context;
   assert(active);
   record(fixture, 'I');
   fixture->inhibit = true;
   return true;
}
static bool bypass(void *context, bool active) {
   fixture_t *fixture = context;
   assert(active && fixture->inhibit);
   record(fixture, 'B');
   fixture->observed = RR_RF_TUNER_BYPASS;
   return true;
}
static bool tune(void *context, uint32_t hz) {
   fixture_t *fixture = context;
   assert(fixture->inhibit && hz == 7100000u);
   record(fixture, 'T');
   fixture->observed = RR_RF_TUNER_TUNING;
   return true;
}
static bool readback(void *context, rr_rf_tuner_state_t *state) {
   fixture_t *fixture = context;
   record(fixture, 'R');
   if (fixture->fail_readback) {
      return false;
   }
   *state = fixture->observed;
   return true;
}
int main(void) {
   fixture_t fixture = {0};
   rr_rf_tuner_io_t io = {
      .context = &fixture, .inhibit_tx = inhibit,
      .command_bypass = bypass, .command_tune = tune,
      .readback = readback
   };
   rr_rf_tuner_t tuner;
   assert(rr_rf_tuner_init(&tuner, RR_RF_CONTROL_GPIO, &io));
   assert(tuner.tx_inhibited && !rr_rf_tuner_ready(&tuner));
   assert(rr_rf_tuner_bypass(&tuner));
   assert(!strcmp(fixture.operations, "IIBR"));
   assert(!rr_rf_tuner_ready(&tuner));
   assert(rr_rf_tuner_tune(&tuner, 7100000u));
   assert(tuner.state == RR_RF_TUNER_TUNING);
   assert(!rr_rf_tuner_ready(&tuner));
   fixture.observed = RR_RF_TUNER_TUNED;
   assert(rr_rf_tuner_refresh(&tuner));
   assert(rr_rf_tuner_ready(&tuner));
   assert(tuner.tx_inhibited); /* Tune success never grants PTT. */
   fixture.fail_readback = true;
   assert(!rr_rf_tuner_refresh(&tuner));
   assert(tuner.faulted && !rr_rf_tuner_ready(&tuner));
   assert(!rr_rf_tuner_tune(&tuner, 7100000u));

   rr_rf_tuner_t manual;
   assert(rr_rf_tuner_init(&manual, RR_RF_CONTROL_MANUAL, NULL));
   assert(!rr_rf_tuner_ready(&manual));
   assert(!rr_rf_tuner_bypass(&manual));
   assert(!rr_rf_tuner_tune(&manual, 7100000u));
   assert(!rr_rf_tuner_init(&manual, RR_RF_CONTROL_RPC, NULL));
   puts("PASS: RF ATU tune/bypass, readback, manual inventory and TX inhibit");
   return 0;
}
