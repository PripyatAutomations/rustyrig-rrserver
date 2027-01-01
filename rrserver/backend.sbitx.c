// SPDX-License-Identifier: GPL-2.0-only
// Native sBitx v3 clock bring-up. No CAT or stock application dependency.
#include <stdlib.h>
#include <string.h>
#include <librustyaxe/core.h>
#include <rrserver/globalstate.h>
#include <rrserver/backend.h>
#include <rrserver/backend.worker.h>
#include <rrserver/rig.properties.h>
#include <rrserver/si5351.h>
#include <rrserver/sbitx.calibration.h>

extern struct GlobalState rig;
typedef struct {
   rr_sbitx_calibration_t cal;
   rr_hardware_device_t *osc;
   uint32_t freq;
   bool ready;
} sbitx_t;

static bool slot_a(rr_backend_t *b, rr_server_vfo_t *v) {
   rr_vfo_t index = VFO_NONE;
   return v && rr_server_vfo_owner(v) == b->owner &&
          rr_server_vfo_native_index(v, &index) && index == VFO_A;
}

static bool tune(sbitx_t *s, uint32_t hz) {
   uint32_t lo;
   if (!s->ready || !rr_sbitx_rx_lo(hz, s->cal.bfo_hz, &lo)) return false;
   if (!rr_si5351_tune(s->osc, 2, lo)) {
      s->ready = false;
      return false;
   }
   s->freq = hz;
   return true;
}

static bool create(rr_backend_t *b) {
   // This milestone does not control the board's TX GPIO or PA. Require
   // explicit external hardware inhibition before touching any clock.
   if (!rr_backend_config_get_bool(b, "sbitx.external-tx-inhibit", false)) {
      Log(LOG_CRIT, "backend.sbitx", "Clock bring-up requires physical TX inhibit");
      return true;
   }
   sbitx_t *s = calloc(1, sizeof(*s));
   if (!s) return true;
   char *path = rr_backend_config_get_exp(b, "sbitx.calibration-file");
   bool ok = rr_sbitx_calibration_load(path, &s->cal);
   free(path);
   if (!ok) {
      Log(LOG_CRIT, "backend.sbitx", "Missing or invalid saved calibration");
      goto fail;
   }
   const char *id = rr_backend_config_get(b, "sbitx.oscillator");
   s->osc = id ? rr_hardware_find(rig.hardware, id) : NULL;
   if (!s->osc || strcmp(rr_hardware_driver(s->osc), "si5351a") ||
       !rr_hardware_claim(s->osc, rr_backend_instance_alias(b))) {
      Log(LOG_CRIT, "backend.sbitx", "Cannot claim configured Si5351A");
      goto fail;
   }
   s->ready = rr_si5351_tune(s->osc, 1, s->cal.bfo_hz);
   if (!tune(s, rr_backend_config_get_int(b, "vfo.A.frequency-hz", 14074000))) {
      Log(LOG_CRIT, "backend.sbitx", "Clock initialization failed");
      if (!rr_hardware_release(s->osc, rr_backend_instance_alias(b)))
         Log(LOG_CRIT, "backend.sbitx", "Clock release unconfirmed");
      goto fail;
   }
   rr_backend_instance_set_data(b, s);
   Log(LOG_INFO, "backend.sbitx", "BFO %u Hz; %zu calibrated TX bands imported; clock-only RX bring-up, TX inhibited", s->cal.bfo_hz, s->cal.count);
   return false;
fail:
   rr_sbitx_calibration_clear(&s->cal);
   free(s);
   return true;
}

static void destroy(rr_backend_t *b) {
   sbitx_t *s = rr_backend_instance_data(b);
   if (!s) return;
   if (!rr_hardware_release(s->osc, rr_backend_instance_alias(b)))
      Log(LOG_CRIT, "backend.sbitx", "Clock release unconfirmed");
   rr_sbitx_calibration_clear(&s->cal);
   free(s);
   rr_backend_instance_set_data(b, NULL);
}
static bool supported(rr_backend_t *b, rr_server_vfo_t *v) {
   return rr_backend_instance_data(b) && slot_a(b, v);
}
static bool freq_set(rr_backend_t *b, rr_server_vfo_t *v, int hz) {
   return !supported(b, v) || hz <= 0 || !tune(rr_backend_instance_data(b), hz);
}
static float freq_get(rr_backend_t *b, rr_server_vfo_t *v) {
   sbitx_t *s = rr_backend_instance_data(b);
   return supported(b, v) && s->ready ? (float)s->freq : 0;
}
static bool ptt_set(rr_backend_t *b, rr_server_vfo_t *v, bool active) {
   return !supported(b, v) || active;
}
static bool ptt_get(rr_backend_t *b, rr_server_vfo_t *v) {
   (void)b; (void)v;
   return false;
}
static rr_vfo_data_t *poll(rr_backend_t *b, rr_server_vfo_t *v) {
   sbitx_t *s = rr_backend_instance_data(b);
   if (!supported(b, v) || !s->ready) return NULL;
   dict_value_t value = {.l = s->freq};
   rr_backend_property_observe(b, v, RR_PROP_VFO_FREQUENCY, VAL_LONG, &value);
   rr_vfo_data_t *r = calloc(1, sizeof(*r));
   if (!r) return NULL;
   r->id = VFO_A;
   r->freq = s->freq;
   r->mode = MODE_NONE;
   return r;
}
static const char *manufacturer(rr_backend_t *b) { (void)b; return "HF Signals"; }
static const char *model(rr_backend_t *b) { (void)b; return "sBitx v3"; }
static const rr_backend_funcs_t api = {
   .create = create, .destroy = destroy, .poll_state = poll,
   .vfo_supported = supported, .freq_set = freq_set, .freq_get = freq_get,
   .ptt_set = ptt_set, .ptt_get = ptt_get,
   .manufacturer = manufacturer, .model_name = model
};
static const rr_backend_type_t type = {
   .name = "sbitx", .description = "Native sBitx v3 (clock bring-up only)",
   .uses_property_state = true, .api = &api
};
void rr_backend_sbitx_register(void) { rr_backend_type_register(&type); }
