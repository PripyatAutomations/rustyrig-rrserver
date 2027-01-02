// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_RF_BLOCKS_H
#define RRSERVER_RF_BLOCKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* RF paths describe physical coax and contacts, never PCM graph links.
 * Control pins describe commands/events. The backend must verify actual
 * hardware state; neither wiring nor a control pulse grants TX. */
typedef enum {
   RR_RF_RADIO = 1,
   RR_RF_ANTENNA,
   RR_RF_SWITCH,
   RR_RF_TUNER,
   RR_RF_FILTER_BANK,
   RR_RF_AMPLIFIER,
   RR_RF_DUMMY_LOAD,
   RR_RF_SWR_METER,
   RR_RF_SBITX_RF,
   RR_RF_SBITX_LPF,
   RR_RF_SBITX_TX_GATE,
   RR_RF_ROTATOR
} rr_rf_kind_t;

typedef enum {
   RR_RF_PORT_RF = 1,      /* Coax connection: no generated samples. */
   RR_RF_PORT_CONTROL,     /* Command or event, not RF power. */
   RR_RF_PORT_STATUS       /* Readback/fault data. */
} rr_rf_port_type_t;

typedef enum {
   RR_RF_CONTROL_NONE = 0,
   RR_RF_CONTROL_GPIO,
   RR_RF_CONTROL_RPC,
   RR_RF_CONTROL_CAT,
   RR_RF_CONTROL_SERIAL,
   RR_RF_CONTROL_MANUAL,
   RR_RF_CONTROL_GRAPH_EVENT /* validated event/RPC ingress, not physical proof */
} rr_rf_control_type_t;

typedef enum {
   RR_RF_UNCONFIGURED = 0,
   RR_RF_INACTIVE,
   RR_RF_READY_RX,
   RR_RF_READY_TX,
   RR_RF_TRANSITIONING,
   RR_RF_FAULT
} rr_rf_status_t;

typedef struct {
   const char *name;
   rr_rf_port_type_t type;
   bool input;
} rr_rf_pin_t;

typedef struct {
   rr_rf_kind_t kind;
   const char *type_id;
   const char *title;
   const char *description;
   const rr_rf_pin_t *pins;
   size_t pin_count;
   bool physical;
   bool tx_interlock_required;
} rr_rf_descriptor_t;

/* Hardware binding is intentionally separate from the RF-path descriptor.
 * A remote RPC acknowledgment or GPIO line readback does not necessarily
 * prove mechanical contact position or an acceptable antenna load. */
typedef struct {
   rr_rf_control_type_t type;
   const char *resource;          /* Explicit GPIO block ID, RPC endpoint, etc. */
   bool verified_feedback;
   bool tx_safe_confirmed;        /* Independent commissioning evidence. */
} rr_rf_control_binding_t;

size_t rr_rf_catalog_count(void);
const rr_rf_descriptor_t *rr_rf_catalog_get(size_t index);
const rr_rf_descriptor_t *rr_rf_catalog_find(const char *type_id);
bool rr_rf_descriptor_valid(const rr_rf_descriptor_t *descriptor);
bool rr_rf_binding_valid(const rr_rf_descriptor_t *descriptor,
                         const rr_rf_control_binding_t *binding);

/* A physical cable connects two RF pins only. This deliberately does not
 * perform a network or DSP graph connection, or enable any transmitter. */
bool rr_rf_pins_can_connect(const rr_rf_descriptor_t *a, size_t a_pin,
                            const rr_rf_descriptor_t *b, size_t b_pin);

typedef struct {
   const rr_rf_descriptor_t *descriptor;
   rr_rf_control_binding_t control;
   rr_rf_status_t status;
   bool fault_latched;
   bool tx_interlocked;     /* True until independently released. */
} rr_rf_instance_t;

bool rr_rf_instance_init(rr_rf_instance_t *instance,
                         const rr_rf_descriptor_t *descriptor,
                         const rr_rf_control_binding_t *binding);
bool rr_rf_instance_report(rr_rf_instance_t *instance,
                           rr_rf_status_t observed);
bool rr_rf_instance_can_tx(const rr_rf_instance_t *instance);
void rr_rf_instance_trip(rr_rf_instance_t *instance);

#endif
