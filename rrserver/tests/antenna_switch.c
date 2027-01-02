// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/antenna.switch.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
   char log[256];
   unsigned selected, permits;
   bool inhibit;
   bool fail_verify, fail_select, fail_permit, tx_still_on;
} rig_t;

static void record(rig_t *rig, char event) {
   size_t n = strlen(rig->log);
   assert(n + 2 < sizeof(rig->log));
   rig->log[n] = event;
   rig->log[n + 1] = 0;
}
static bool inhibit_all(void *ctx, bool enabled) {
   rig_t *rig = ctx;
   record(rig, enabled ? 'I' : 'i');
   rig->inhibit = enabled;
   if (enabled) {
      rig->permits = 0;
   }
   return true;
}
static bool select_port(void *ctx, unsigned port) {
   rig_t *rig = ctx;
   assert(rig->inhibit && rig->permits == 0);
   record(rig, 'S');
   if (rig->fail_select) {
      return false;
   }
   rig->selected = port;
   return true;
}
static bool verify_port(void *ctx, unsigned port) {
   rig_t *rig = ctx;
   record(rig, 'V');
   return !rig->fail_verify && rig->selected == port;
}
static bool tx_is_off(void *ctx, unsigned port) {
   rig_t *rig = ctx;
   assert(port >= 1 && port <= 2);
   record(rig, 'T');
   return !rig->tx_still_on;
}
static bool permit_port(void *ctx, unsigned port, bool permitted) {
   rig_t *rig = ctx;
   record(rig, permitted ? 'P' : 'p');
   if (rig->fail_permit) {
      return false;
   }
   if (permitted) {
      assert(rig->inhibit);
      rig->permits = port;
   } else {
      rig->permits = 0;
   }
   return true;
}
static rr_antsw_t initialize(rig_t *rig, rr_antsw_topology_t topology) {
   rr_antsw_t sw = {0};
   rr_antsw_config_t config = {
      .topology = topology,
      .policy = RR_ANTSW_FOLLOW_TX,
      .radios = 2,
      .park_port = topology == RR_ANTSW_SPDT ? 1u : 0u,
      .default_rx_port = 1
   };
   rr_antsw_io_t io = {
      .context = rig,
      .select = select_port,
      .verify = verify_port,
      .inhibit_all = inhibit_all,
      .permit_tx = permit_port,
      .tx_is_off = tx_is_off
   };
   assert(rr_antsw_init(&sw, &config, &io));
   assert(rig->selected == 1 && sw.selected_port == 1);
   return sw;
}
int main(void) {
   bool coils[RR_ANTSW_MAX_RADIOS] = {0};
   rr_antsw_config_t wiring = {
      .topology = RR_ANTSW_SPDT, .radios = 2, .park_port = 1
   };
   assert(rr_antsw_relay_plan(&wiring, 1, 1, coils));
   assert(!coils[0]);
   assert(rr_antsw_relay_plan(&wiring, 2, 1, coils));
   assert(coils[0]);
   assert(rr_antsw_relay_plan(&wiring, 1, 2, coils));
   assert(coils[0]);
   assert(!rr_antsw_relay_plan(&wiring, 0, 1, coils));
   wiring.topology = RR_ANTSW_ONE_HOT;
   wiring.radios = 4;
   assert(rr_antsw_relay_plan(&wiring, 3, 0, coils));
   assert(!coils[0] && !coils[1] && coils[2] && !coils[3]);
   assert(rr_antsw_relay_plan(&wiring, 0, 0, coils));
   for (unsigned i = 0; i < RR_ANTSW_MAX_RADIOS; i++) {
      assert(!coils[i]);
   }
   wiring.topology = RR_ANTSW_ROTARY;
   assert(!rr_antsw_relay_plan(&wiring, 2, 0, coils));

   rig_t rig = {0};
   rr_antsw_t sw = initialize(&rig, RR_ANTSW_SPDT);
   assert(rr_antsw_select_rx(&sw, 1));
   assert(rr_antsw_request_tx(&sw, 2));
   assert(rig.permits == 2 && rig.selected == 2);
   assert(!rr_antsw_request_tx(&sw, 1));
   assert(!rr_antsw_select_rx(&sw, 1));
   assert(rr_antsw_release_tx(&sw));
   assert(rig.permits == 0 && rig.selected == 1);
   assert(!sw.tx_granted && !sw.faulted);
   assert(!strcmp(rig.log, "ITTSVTTSVTTSVTTSVPpITTTSV"));

   memset(&rig, 0, sizeof(rig));
   sw = initialize(&rig, RR_ANTSW_ONE_HOT);
   rig.fail_verify = true;
   assert(!rr_antsw_request_tx(&sw, 2));
   assert(sw.faulted && sw.selected_port == 0 && rig.permits == 0);
   assert(!rr_antsw_request_tx(&sw, 1));

   memset(&rig, 0, sizeof(rig));
   sw = initialize(&rig, RR_ANTSW_ONE_HOT);
   assert(rr_antsw_request_tx(&sw, 2));
   rig.tx_still_on = true;
   assert(!rr_antsw_release_tx(&sw));
   assert(sw.faulted && !sw.tx_granted && rig.selected == 2);

   memset(&rig, 0, sizeof(rig));
   sw = initialize(&rig, RR_ANTSW_ONE_HOT);
   sw.config.policy = RR_ANTSW_PER_BAND;
   assert(rr_antsw_set_band_port(&sw, 7, 2));
   assert(rr_antsw_select_band(&sw, 7));
   assert(sw.rx_port == 2 && rig.selected == 2);
   assert(!rr_antsw_select_band(&sw, 8));

   memset(&rig, 0, sizeof(rig));
   sw = initialize(&rig, RR_ANTSW_ROTARY);
   assert(rr_antsw_request_tx(&sw, 2));
   assert(rr_antsw_emergency_inhibit(&sw));
   assert(rig.permits == 0 && sw.faulted && !sw.tx_granted);
   assert(rig.selected == 2); /* No relay changes under fault. */

   puts("PASS: shared antenna interlock, exclusive TX, RX restore and fault");
   return 0;
}
