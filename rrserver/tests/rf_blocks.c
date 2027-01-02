// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.blocks.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
   assert(rr_rf_catalog_count() >= 12u);
   for (size_t i = 0; i < rr_rf_catalog_count(); i++) {
      const rr_rf_descriptor_t *desc = rr_rf_catalog_get(i);
      assert(rr_rf_descriptor_valid(desc));
      assert(rr_rf_catalog_find(desc->type_id) == desc);
      for (size_t j = i + 1; j < rr_rf_catalog_count(); j++) {
         const rr_rf_descriptor_t *other = rr_rf_catalog_get(j);
         assert(strcmp(desc->type_id, other->type_id));
      }
   }
   assert(!rr_rf_catalog_get(rr_rf_catalog_count()));
   const rr_rf_descriptor_t *radio = rr_rf_catalog_find("rf.radio");
   const rr_rf_descriptor_t *antenna = rr_rf_catalog_find("rf.antenna");
   const rr_rf_descriptor_t *sw = rr_rf_catalog_find("rf.switch");
   const rr_rf_descriptor_t *sbitx = rr_rf_catalog_find("rf.sbitx.radio");
   const rr_rf_descriptor_t *lpf = rr_rf_catalog_find("rf.sbitx.lpf");
   const rr_rf_descriptor_t *gate = rr_rf_catalog_find("rf.sbitx.tx");
   assert(radio && antenna && sw && sbitx && lpf && gate);
   const rr_rf_descriptor_t *rotator = rr_rf_catalog_find("rf.rotator");
   assert(rotator && rotator->kind == RR_RF_ROTATOR);
   assert(!rotator->tx_interlock_required);
   assert(rotator->pin_count == 8u);
   for (size_t pin = 0; pin < rotator->pin_count; pin++) {
      assert(rotator->pins[pin].type != RR_RF_PORT_RF);
   }
   assert(rr_rf_pins_can_connect(radio, 0, antenna, 0));
   assert(rr_rf_pins_can_connect(radio, 0, sw, 1));
   assert(!rr_rf_pins_can_connect(radio, 1, sw, 1));
   assert(!rr_rf_pins_can_connect(radio, 0, radio, 0));
   assert(!rr_rf_pins_can_connect(radio, 0, sw, 3));
   assert(rr_rf_pins_can_connect(sbitx, 0, lpf, 0));
   assert(!rr_rf_pins_can_connect(gate, 3, lpf, 0));

   rr_rf_control_binding_t gpio = {
      .type = RR_RF_CONTROL_GPIO,
      .resource = "antenna_switch_gpio",
      .verified_feedback = false,
      .tx_safe_confirmed = false
   };
   rr_rf_instance_t instance;
   assert(rr_rf_binding_valid(sw, &gpio));
   assert(rr_rf_instance_init(&instance, sw, &gpio));
   assert(instance.tx_interlocked);
   assert(rr_rf_instance_report(&instance, RR_RF_READY_RX));
   assert(!rr_rf_instance_report(&instance, RR_RF_READY_TX));
   assert(!rr_rf_instance_can_tx(&instance));
   gpio.verified_feedback = true;
   gpio.tx_safe_confirmed = true;
   assert(rr_rf_instance_init(&instance, sw, &gpio));
   assert(rr_rf_instance_report(&instance, RR_RF_READY_TX));
   /* Even commissioned metadata never releases the TX interlock. */
   assert(!rr_rf_instance_can_tx(&instance));
   rr_rf_instance_trip(&instance);
   assert(instance.fault_latched && instance.tx_interlocked);
   assert(!rr_rf_instance_report(&instance, RR_RF_READY_RX));

   rr_rf_control_binding_t rpc = {
      .type = RR_RF_CONTROL_RPC, .resource = "server/antenna/route"
   };
   assert(rr_rf_binding_valid(sw, &rpc));
   rpc.resource = NULL;
   assert(!rr_rf_binding_valid(sw, &rpc));
   rr_rf_control_binding_t event = {
      .type = RR_RF_CONTROL_GRAPH_EVENT,
      .resource = "server.rf.switch.select"
   };
   assert(rr_rf_binding_valid(sw, &event));
   event.resource = NULL;
   assert(!rr_rf_binding_valid(sw, &event));
   rr_rf_control_binding_t manual = {.type = RR_RF_CONTROL_MANUAL};
   assert(rr_rf_binding_valid(antenna, &manual));
   puts("PASS: physical RF block catalog, typed pins and TX-fail-closed status");
   return 0;
}
