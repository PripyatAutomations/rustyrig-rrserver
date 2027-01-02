// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.blocks.h>
#include <errno.h>
#include <string.h>

#define PIN(name, type, input) {name, type, input}
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static const rr_rf_pin_t radio[] = {
   PIN("ANT", RR_RF_PORT_RF, false),
   PIN("PTT", RR_RF_PORT_CONTROL, true),
   PIN("FREQUENCY", RR_RF_PORT_CONTROL, false),
   PIN("TX ACTIVE", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t antenna[] = {
   PIN("FEED", RR_RF_PORT_RF, true)
};
static const rr_rf_pin_t two_port[] = {
   PIN("RF IN", RR_RF_PORT_RF, true),
   PIN("RF OUT", RR_RF_PORT_RF, false),
   PIN("BYPASS", RR_RF_PORT_CONTROL, true),
   PIN("READY", RR_RF_PORT_STATUS, false),
   PIN("FAULT", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t switch_pins[] = {
   PIN("ANT COMMON", RR_RF_PORT_RF, false),
   PIN("RADIO 1", RR_RF_PORT_RF, true),
   PIN("RADIO 2", RR_RF_PORT_RF, true),
   PIN("SELECT", RR_RF_PORT_CONTROL, true),
   PIN("TX REQUEST", RR_RF_PORT_CONTROL, true),
   PIN("BAND", RR_RF_PORT_CONTROL, true),
   PIN("POSITION", RR_RF_PORT_STATUS, false),
   PIN("TX PERMITTED", RR_RF_PORT_STATUS, false),
   PIN("FAULT", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t tuner[] = {
   PIN("TX/RX", RR_RF_PORT_RF, true),
   PIN("ANT", RR_RF_PORT_RF, false),
   PIN("TUNE", RR_RF_PORT_CONTROL, true),
   PIN("BYPASS", RR_RF_PORT_CONTROL, true),
   PIN("BAND", RR_RF_PORT_CONTROL, true),
   PIN("TUNED", RR_RF_PORT_STATUS, false),
   PIN("SWR", RR_RF_PORT_STATUS, false),
   PIN("FAULT", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t load[] = {
   PIN("RF", RR_RF_PORT_RF, true),
   PIN("TEMPERATURE", RR_RF_PORT_STATUS, false),
   PIN("FAULT", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t meter[] = {
   PIN("RF IN", RR_RF_PORT_RF, true),
   PIN("RF OUT", RR_RF_PORT_RF, false),
   PIN("FORWARD W", RR_RF_PORT_STATUS, false),
   PIN("REFLECTED W", RR_RF_PORT_STATUS, false),
   PIN("SWR", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t rotator[] = {
   PIN("BEARING", RR_RF_PORT_CONTROL, true),
   PIN("ELEVATION", RR_RF_PORT_CONTROL, true),
   PIN("STOP", RR_RF_PORT_CONTROL, true),
   PIN("PARK", RR_RF_PORT_CONTROL, true),
   PIN("AZ ACTUAL", RR_RF_PORT_STATUS, false),
   PIN("EL ACTUAL", RR_RF_PORT_STATUS, false),
   PIN("MOVING", RR_RF_PORT_STATUS, false),
   PIN("FAULT", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t sbitx_rf[] = {
   PIN("ANT", RR_RF_PORT_RF, false),
   PIN("TX REQUEST", RR_RF_PORT_CONTROL, true),
   PIN("RX READY", RR_RF_PORT_STATUS, false),
   PIN("TX INHIBIT", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t sbitx_lpf[] = {
   PIN("RF IN", RR_RF_PORT_RF, true),
   PIN("RF OUT", RR_RF_PORT_RF, false),
   PIN("FREQUENCY", RR_RF_PORT_CONTROL, true),
   PIN("A/B/C/D", RR_RF_PORT_STATUS, false),
   PIN("FAULT", RR_RF_PORT_STATUS, false)
};
static const rr_rf_pin_t sbitx_gate[] = {
   PIN("TX IN", RR_RF_PORT_RF, true),
   PIN("PA OUT", RR_RF_PORT_RF, false),
   PIN("PTT", RR_RF_PORT_CONTROL, true),
   PIN("DE / V2+", RR_RF_PORT_STATUS, false),
   PIN("TX LINE", RR_RF_PORT_STATUS, false),
   PIN("TX POWER", RR_RF_PORT_STATUS, false),
   PIN("FAULT", RR_RF_PORT_STATUS, false)
};

static const rr_rf_descriptor_t catalog[] = {
   {RR_RF_RADIO, "rf.radio", "Radio RF Port",
    "Physical radio antenna connection", radio, COUNT(radio), true, true},
   {RR_RF_ANTENNA, "rf.antenna", "Antenna",
    "Physical feedline and antenna reference", antenna, COUNT(antenna), true, false},
   {RR_RF_SWITCH, "rf.switch", "Antenna Switch",
    "SPDT, relay bank or rotary switching", switch_pins, COUNT(switch_pins), true, true},
   {RR_RF_TUNER, "rf.tuner", "Antenna Tuner",
    "External manual, GPIO, RPC or CAT controlled ATU", tuner, COUNT(tuner), true, true},
   {RR_RF_FILTER_BANK, "rf.filter", "RF Filter Bank",
    "Bandpass, lowpass, highpass and bypass filtering", two_port, COUNT(two_port), true, true},
   {RR_RF_AMPLIFIER, "rf.amplifier", "RF Amplifier",
    "External amplifier with standby and PTT interlock", two_port, COUNT(two_port), true, true},
   {RR_RF_DUMMY_LOAD, "rf.load", "Dummy Load",
    "Physical test load with configured power rating", load, COUNT(load), true, false},
   {RR_RF_SWR_METER, "rf.swr", "Power / SWR Meter",
    "RF through-port with telemetry", meter, COUNT(meter), true, false},
   {RR_RF_SBITX_RF, "rf.sbitx.radio", "sBitx RF Path",
    "Native DE and V2+ radio physical RF port", sbitx_rf, COUNT(sbitx_rf), true, true},
   {RR_RF_SBITX_LPF, "rf.sbitx.lpf", "sBitx LPF Bank",
    "A/B/C/D switched filtering shared by RX and TX",
    sbitx_lpf, COUNT(sbitx_lpf), true, true},
   {RR_RF_ROTATOR, "rf.rotator", "Antenna Rotator",
    "Physical azimuth / optional elevation drive with position feedback",
    rotator, COUNT(rotator), true, false},
   {RR_RF_SBITX_TX_GATE, "rf.sbitx.tx", "sBitx TX Gate",
    "Board-specific TX_LINE, DE TX_POWER, watchdog and PA inhibit",
    sbitx_gate, COUNT(sbitx_gate), true, true}
};

size_t rr_rf_catalog_count(void) {
   return COUNT(catalog);
}

const rr_rf_descriptor_t *rr_rf_catalog_get(size_t index) {
   return index < COUNT(catalog) ? &catalog[index] : NULL;
}

const rr_rf_descriptor_t *rr_rf_catalog_find(const char *type_id) {
   if (!type_id) {
      return NULL;
   }
   for (size_t i = 0; i < COUNT(catalog); i++) {
      if (!strcmp(type_id, catalog[i].type_id)) {
         return &catalog[i];
      }
   }
   return NULL;
}

bool rr_rf_descriptor_valid(const rr_rf_descriptor_t *descriptor) {
   if (!descriptor || !descriptor->physical ||
       !descriptor->type_id || !*descriptor->type_id ||
       !descriptor->pins || !descriptor->pin_count) {
      return false;
   }
   for (size_t i = 0; i < descriptor->pin_count; i++) {
      if (!descriptor->pins[i].name || !*descriptor->pins[i].name ||
          descriptor->pins[i].type < RR_RF_PORT_RF ||
          descriptor->pins[i].type > RR_RF_PORT_STATUS) {
         return false;
      }
   }
   return true;
}

bool rr_rf_binding_valid(const rr_rf_descriptor_t *descriptor,
                         const rr_rf_control_binding_t *binding) {
   if (!rr_rf_descriptor_valid(descriptor) || !binding) {
      return false;
   }
   if (binding->type == RR_RF_CONTROL_NONE) {
      return !binding->resource || !*binding->resource;
   }
   if (binding->type < RR_RF_CONTROL_GPIO ||
       binding->type > RR_RF_CONTROL_GRAPH_EVENT) {
      return false;
   }
   if (binding->type == RR_RF_CONTROL_MANUAL) {
      return !binding->resource || !*binding->resource;
   }
   return binding->resource && *binding->resource;
}

bool rr_rf_pins_can_connect(const rr_rf_descriptor_t *a, size_t a_pin,
                            const rr_rf_descriptor_t *b, size_t b_pin) {
   return rr_rf_descriptor_valid(a) && rr_rf_descriptor_valid(b) &&
          a_pin < a->pin_count && b_pin < b->pin_count &&
          a->pins[a_pin].type == RR_RF_PORT_RF &&
          b->pins[b_pin].type == RR_RF_PORT_RF &&
          a != b && a->pins[a_pin].input != b->pins[b_pin].input;
}

bool rr_rf_instance_init(rr_rf_instance_t *instance,
                         const rr_rf_descriptor_t *descriptor,
                         const rr_rf_control_binding_t *binding) {
   if (!instance || !rr_rf_binding_valid(descriptor, binding)) {
      errno = EINVAL;
      return false;
   }
   memset(instance, 0, sizeof(*instance));
   instance->descriptor = descriptor;
   instance->control = *binding;
   instance->status = RR_RF_UNCONFIGURED;
   instance->tx_interlocked = true;
   return true;
}

bool rr_rf_instance_report(rr_rf_instance_t *instance,
                           rr_rf_status_t observed) {
   if (!instance || !instance->descriptor ||
       observed < RR_RF_UNCONFIGURED || observed > RR_RF_FAULT) {
      errno = EINVAL;
      return false;
   }
   if (observed == RR_RF_FAULT) {
      rr_rf_instance_trip(instance);
      return true;
   }
   if (instance->fault_latched ||
       (observed == RR_RF_READY_TX &&
        (!instance->control.verified_feedback ||
         !instance->control.tx_safe_confirmed))) {
      errno = EPERM;
      return false;
   }
   instance->status = observed;
   /* Status never changes a physical TX inhibit by itself. */
   return true;
}

bool rr_rf_instance_can_tx(const rr_rf_instance_t *instance) {
   return instance && instance->descriptor &&
          !instance->fault_latched && !instance->tx_interlocked &&
          instance->status == RR_RF_READY_TX &&
          instance->control.verified_feedback &&
          instance->control.tx_safe_confirmed;
}

void rr_rf_instance_trip(rr_rf_instance_t *instance) {
   if (!instance) {
      return;
   }
   instance->status = RR_RF_FAULT;
   instance->fault_latched = true;
   instance->tx_interlocked = true;
}
