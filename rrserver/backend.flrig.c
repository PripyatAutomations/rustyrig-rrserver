// SPDX-License-Identifier: GPL-2.0-only
/* Native flrig XML-RPC CAT backend: flrig owns the serial rig, not rigctld.
 * All I/O is serialized by rrserver's existing per-rig backend worker.
 * TX is separately opt-in; failed reads latch a TX inhibit. */
#include <rrserver/backend.h>
#include <rrserver/rig.properties.h>
#include <rrserver/backend.worker.h>
#include <librrprotocol/rrprotocol.h>
#include <librustyaxe/core.h>
#include "flrig.transport.h"
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <errno.h>
#include <stdatomic.h>

typedef struct {
   rr_flrig_transport_t http;
   rr_vfo_data_t state[MAX_VFOS];
   bool known[MAX_VFOS], supported[MAX_VFOS];
   bool ptt_known, ptt, connected;
   _Atomic bool tx_inhibit;
   bool startup_verified, fault_seen;
   char *model, *version;
   GPtrArray *modes;               /* Native flrig names for supported modes. */
   bool capabilities_probed;
   GMutex model_mutex; /* Also protects last error/version/response timestamp. */
   char last_error[192];
   long long last_reply_unix;
   guint failed_polls;
   bool ptt_requested;
   gint64 ptt_deadline_us, next_release_retry_us;
   gint64 last_watchdog_trigger_log_us, last_watchdog_retry_log_us;
   guint ptt_max_ms;
   float power, power_max;
   gboolean power_known;
   gint64 last_meter_us;
   GArray *bandwidths;
} flrig_t;

static flrig_t *fl(rr_backend_t *b) { return rr_backend_instance_data(b); }
bool rr_backend_flrig_tx_inhibited(const rr_backend_t *b) {
   if (!b || !b->type || strcmp(b->type->name, "flrig")) return false;
   const flrig_t *s = rr_backend_instance_data(b);
   return s && atomic_load(&s->tx_inhibit);
}
bool rr_backend_flrig_diagnostics(const rr_backend_t *b, rr_flrig_diagnostics_t *out) {
   if (!b || !out || !b->type || strcmp(b->type->name, "flrig")) return false;
   flrig_t *s = rr_backend_instance_data(b);
   if (!s) return false;
   memset(out, 0, sizeof(*out));
   g_mutex_lock(&s->model_mutex);
   g_strlcpy(out->version, s->version ? s->version : "", sizeof(out->version));
   g_strlcpy(out->last_error, s->last_error, sizeof(out->last_error));
   out->last_reply_unix = s->last_reply_unix;
   out->tx_inhibited = atomic_load(&s->tx_inhibit);
   g_mutex_unlock(&s->model_mutex);
   return true;
}
static bool ptt_read(rr_backend_t *b, bool *on);
static bool idx(rr_server_vfo_t *v, rr_vfo_t *n) {
   return v && rr_server_vfo_native_index(v, n) &&
          (*n == VFO_A || *n == VFO_B);
}
static const char *suffix(rr_vfo_t n) { return n == VFO_A ? "A" : "B"; }

static bool rpc(rr_backend_t *b, const char *method,
                const rr_flrig_xml_value_t *args, size_t count,
                rr_flrig_xml_value_t *result) {
   flrig_t *s = fl(b);
   if (!s) return false;
   char *error = NULL;
   bool ok = rr_flrig_transport_call(&s->http, method, args, count, result, &error);
   g_mutex_lock(&s->model_mutex);
   if (!ok)
      g_strlcpy(s->last_error, error ? error : "XML-RPC request failed", sizeof(s->last_error));
   else {
      s->last_error[0] = 0;
      s->last_reply_unix = g_get_real_time() / G_USEC_PER_SEC;
   }
   g_mutex_unlock(&s->model_mutex);
   if (!ok) {
      if (s->connected || !s->failed_polls)
         rr_backend_log(b, LOG_WARN, "backend.flrig", "%s: %s: %s",
                         rr_backend_instance_alias(b), method,
                         error ? error : "XML-RPC failed");
      s->connected = false;
      s->ptt_known = false;
      s->tx_inhibit = true;
      s->fault_seen = true;
   } else {
      s->connected = true;
   }
   g_free(error);
   return ok;
}
/* Optional XML-RPC methods may not exist on every flrig model/version.
 * Failure of discovery alone must not latch TX or declare CAT disconnected. */
static bool rpc_optional(rr_backend_t *b, const char *method,
                         rr_flrig_xml_value_t *result) {
   flrig_t *s = fl(b);
   if (!s) return false;
   return rr_flrig_transport_call(&s->http, method, NULL, 0,
                                   result, NULL);
}
static bool call_text(rr_backend_t *b, const char *method, char **output) {
   rr_flrig_xml_value_t result = {0};
   if (!rpc(b, method, NULL, 0, &result)) return false;
   bool ok = false;
   if (result.type == RR_FLRIG_XML_STRING && result.text) {
      *output = g_strdup(result.text);
      ok = true;
   }
   rr_flrig_xml_value_clear(&result);
   return ok;
}
static bool call_int(rr_backend_t *b, const char *method, long long *n) {
   rr_flrig_xml_value_t result = {0};
   if (!rpc(b, method, NULL, 0, &result)) return false;
   bool ok = result.type == RR_FLRIG_XML_INT ||
             result.type == RR_FLRIG_XML_BOOL;
   if (ok) *n = result.integer;
   rr_flrig_xml_value_clear(&result);
   return ok;
}
static bool optional_number(rr_backend_t *b, const char *method, double *out) {
   rr_flrig_xml_value_t v = {0};
   if (!rpc_optional(b, method, &v)) return false;
   double n = NAN;
   if (v.type == RR_FLRIG_XML_INT || v.type == RR_FLRIG_XML_BOOL) n = v.integer;
   else if (v.type == RR_FLRIG_XML_DOUBLE) n = v.real;
   else if (v.type == RR_FLRIG_XML_STRING && v.text) {
      char *end = NULL;
      errno = 0;
      n = g_ascii_strtod(v.text, &end);
      if (end == v.text || !end || *end || errno) n = NAN;
   }
   rr_flrig_xml_value_clear(&v);
   if (!isfinite(n)) return false;
   *out = n;
   return true;
}
static bool set_value(rr_backend_t *b, const char *method,
                      rr_flrig_xml_value_t arg) {
   rr_flrig_xml_value_t response = {0};
   bool ok = rpc(b, method, &arg, 1, &response);
   rr_flrig_xml_value_clear(&response);
   return ok;
}
static rr_mode_t decode_mode(const char *name) {
   if (!name) return MODE_NONE;
   if (!strcasecmp(name, "CW") || !strcasecmp(name, "CWR")) return MODE_CW;
   if (!strcasecmp(name, "LSB")) return MODE_LSB;
   if (!strcasecmp(name, "USB")) return MODE_USB;
   if (!strcasecmp(name, "AM")) return MODE_AM;
   if (!strcasecmp(name, "FM") || !strcasecmp(name, "FMN")) return MODE_FM;
   if (!strcasecmp(name, "USB-D") || !strcasecmp(name, "DATA-U") ||
       !strcasecmp(name, "PKTUSB") || !strcasecmp(name, "DIGU"))
      return MODE_DU;
   if (!strcasecmp(name, "LSB-D") || !strcasecmp(name, "DATA-L") ||
       !strcasecmp(name, "PKTLSB") || !strcasecmp(name, "DIGL"))
      return MODE_DL;
   return MODE_NONE;
}
static const char *encode_mode(rr_mode_t mode) {
   switch (mode) {
      case MODE_CW: return "CW";
      case MODE_LSB: case MODE_ML: return "LSB";
      case MODE_USB: case MODE_MU: return "USB";
      case MODE_AM: return "AM";
      case MODE_FM: case MODE_MFM: case MODE_DFM: return "FM";
      case MODE_DU: return "USB-D";
      case MODE_DL: return "LSB-D";
      default: return NULL;
   }
}
/* Feature tables are gathered at low frequency, once per live session.
 * This is independent of CAT frequency/mode polling. */
static void discover_capabilities(rr_backend_t *b) {
   flrig_t *s = fl(b);
   if (!s || s->capabilities_probed) return;
   s->capabilities_probed = true;
   rr_flrig_xml_value_t r = {0};
   if (rpc_optional(b, "rig.get_modes", &r) && r.type == RR_FLRIG_XML_ARRAY) {
      g_ptr_array_set_size(s->modes, 0);
      for (size_t i = 0; i < r.item_count && i < 128; i++) {
         if (r.items[i].type == RR_FLRIG_XML_STRING && r.items[i].text &&
             *r.items[i].text)
            g_ptr_array_add(s->modes, g_strdup(r.items[i].text));
      }
      rr_backend_log(b, LOG_INFO, "backend.flrig",
                     "%s: discovered %u native flrig mode names",
                     rr_backend_instance_alias(b), s->modes->len);
   }
   rr_flrig_xml_value_clear(&r);
   if (rpc_optional(b, "rig.get_bws", &r) && r.type == RR_FLRIG_XML_ARRAY) {
      g_array_set_size(s->bandwidths, 0);
      for (size_t i = 0; i < r.item_count && i < 256; i++) {
         const rr_flrig_xml_value_t *item = &r.items[i];
         const char *value = item->type == RR_FLRIG_XML_STRING ? item->text : NULL;
         char *end = NULL;
         long hz = value ? strtol(value, &end, 10) :
                   item->type == RR_FLRIG_XML_INT ? item->integer : 0;
         if (hz > 0 && hz <= 65535 && (!value || (end != value && !*end))) {
            int width = (int)hz;
            g_array_append_val(s->bandwidths, width);
         }
      }
      rr_backend_log(b, LOG_INFO, "backend.flrig",
                     "%s: discovered %u numeric bandwidth choices",
                     rr_backend_instance_alias(b), s->bandwidths->len);
   }
   rr_flrig_xml_value_clear(&r);
   if (rpc_optional(b, "rig.get_pwrmax", &r)) {
      double maximum = 0;
      if (r.type == RR_FLRIG_XML_STRING && r.text) maximum = g_ascii_strtod(r.text, NULL);
      else if (r.type == RR_FLRIG_XML_INT) maximum = r.integer;
      else if (r.type == RR_FLRIG_XML_DOUBLE) maximum = r.real;
      if (isfinite(maximum) && maximum > 0 && maximum <= 1500)
         s->power_max = (float)maximum;
   }
   rr_flrig_xml_value_clear(&r);
   if (rpc_optional(b, "main.get_version", &r) &&
       r.type == RR_FLRIG_XML_STRING && r.text) {
      g_mutex_lock(&s->model_mutex);
      g_free(s->version);
      s->version = g_strdup(r.text);
      g_mutex_unlock(&s->model_mutex);
      rr_backend_log(b, LOG_INFO, "backend.flrig",
                     "%s: flrig version %s", rr_backend_instance_alias(b), s->version);
   }
   rr_flrig_xml_value_clear(&r);
   if (rpc_optional(b, "rig.get_xcvr", &r) &&
       r.type == RR_FLRIG_XML_STRING && r.text) {
      g_mutex_lock(&s->model_mutex);
      if (!s->model) s->model = g_strdup(r.text);
      g_mutex_unlock(&s->model_mutex);
   }
   rr_flrig_xml_value_clear(&r);
}
static const char *supported_mode_name(flrig_t *s, rr_mode_t mode) {
   if (s && s->modes && s->modes->len) {
      for (guint i = 0; i < s->modes->len; i++) {
         const char *native = g_ptr_array_index(s->modes, i);
         if (decode_mode(native) == mode) return native;
      }
      return NULL; /* The radio did not advertise this mode. */
   }
   return encode_mode(mode);
}

static bool create(rr_backend_t *b) {
   flrig_t *s = g_new0(flrig_t, 1);
   const char *host = rr_backend_config_get(b, "flrig.host");
   s->http.host = g_strdup(host && *host ? host : "127.0.0.1");
   int port = rr_backend_config_get_int(b, "flrig.port", 12345);
   int timeout = rr_backend_config_get_int(b, "flrig.timeout-ms", 2000);
   if (port < 1 || port > 65535 || timeout < 100 || timeout > 30000 ||
       strchr(s->http.host, '/') || strchr(s->http.host, '@')) {
      g_free(s->http.host);
      g_free(s);
      return true;
   }
   g_mutex_init(&s->model_mutex);
   s->modes = g_ptr_array_new_with_free_func(g_free);
   s->bandwidths = g_array_new(FALSE, FALSE, sizeof(int));
   s->ptt_max_ms = rr_backend_ptt_watchdog_ms(b);
   s->http.port = (uint16_t)port;
   s->http.timeout_ms = (unsigned)timeout;
   s->http.parser = rr_flrig_xml_parser();
   s->supported[VFO_A] = s->supported[VFO_B] = true;
   s->tx_inhibit = true;
   rr_backend_instance_set_data(b, s);
   /* The generic rig property surface is shared by all backends. Only
    * describe values this flrig adapter can actually observe. */
   rr_property_descriptor_t meter = {.name = RR_PROP_SIGNAL, .type = VAL_STR,
                                     .readable = true, .writable = false};
   (void)rr_rig_property_define(b->owner, &meter);
   meter.name = "meter.swr";
   (void)rr_rig_property_define(b->owner, &meter);
   meter.name = "meter.power-watts";
   meter.unit = "W";
   (void)rr_rig_property_define(b->owner, &meter);
   rr_backend_log(b, LOG_INFO, "backend.flrig",
                  "%s: flrig XML-RPC %s:%u (%s XML), PTT watchdog=%u ms "
                  "(flrig.ptt-max-ms); TX initially inhibited",
                  rr_backend_instance_alias(b), s->http.host, s->http.port,
                  s->http.parser->name, s->ptt_max_ms);
   return false;
}
static void destroy(rr_backend_t *b) {
   flrig_t *s = fl(b);
   if (!s) return;
   /* On orderly shutdown, only request OFF; never allow shutdown to key up. */
   rr_flrig_xml_value_t response = {0};
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_INT, .integer = 0};
   if (!rr_flrig_transport_call(&s->http, "rig.set_ptt", &arg, 1, &response, NULL))
      rr_backend_log(b, LOG_WARN, "backend.flrig",
                     "%s: PTT release unconfirmed at shutdown",
                     rr_backend_instance_alias(b));
   rr_flrig_xml_value_clear(&response);
   g_free(s->http.host);
   g_free(s->model);
   g_free(s->version);
   g_ptr_array_unref(s->modes);
   g_array_unref(s->bandwidths);
   g_mutex_clear(&s->model_mutex);
   g_free(s);
   rr_backend_instance_set_data(b, NULL);
}
static bool supported(rr_backend_t *b, rr_server_vfo_t *v) {
   rr_vfo_t n;
   flrig_t *s = fl(b);
   return s && idx(v, &n) && s->supported[n];
}
static rr_vfo_data_t *poll_state(rr_backend_t *b, rr_server_vfo_t *v) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   if (!s || !idx(v, &n) || !s->supported[n]) return NULL;
   char method[40], *frequency = NULL, *mode_name = NULL;
   g_snprintf(method, sizeof(method), "rig.get_vfo%s", suffix(n));
   rr_flrig_xml_value_t raw_frequency = {0};
   bool ok = n == VFO_B ? rpc_optional(b, method, &raw_frequency) :
                            rpc(b, method, NULL, 0, &raw_frequency);
   if (!ok) goto maybe_unsupported_b;
   if (raw_frequency.type == RR_FLRIG_XML_STRING)
      frequency = g_strdup(raw_frequency.text);
   else if (raw_frequency.type == RR_FLRIG_XML_INT)
      frequency = g_strdup_printf("%lld", raw_frequency.integer);
   else if (raw_frequency.type == RR_FLRIG_XML_DOUBLE &&
            isfinite(raw_frequency.real) && raw_frequency.real > 0 &&
            raw_frequency.real < INT32_MAX)
      frequency = g_strdup_printf("%.0f", raw_frequency.real);
   rr_flrig_xml_value_clear(&raw_frequency);
   if (!frequency) goto failed;
   g_snprintf(method, sizeof(method), "rig.get_mode%s", suffix(n));
   if (n == VFO_B) {
      rr_flrig_xml_value_t raw_mode = {0};
      ok = rpc_optional(b, method, &raw_mode);
      if (ok && raw_mode.type == RR_FLRIG_XML_STRING && raw_mode.text)
         mode_name = g_strdup(raw_mode.text);
      rr_flrig_xml_value_clear(&raw_mode);
      ok = ok && mode_name != NULL;
   } else ok = call_text(b, method, &mode_name);
   if (!ok) goto maybe_unsupported_b;
   char *end = NULL;
   errno = 0;
   long long hz = g_ascii_strtoll(frequency, &end, 10);
   rr_mode_t mode = decode_mode(mode_name);
   if (end == frequency || *end || errno || hz <= 0 || hz > INT32_MAX)
      goto failed;
   /* A model-specific mode name must not make good CAT frequency/PTT
    * observations look like a disconnected transceiver. */
   rr_vfo_data_t *state = calloc(1, sizeof(*state));
   if (!state) goto failed;
   state->id = n;
   state->freq = (int)hz;
   state->mode = mode;
   state->width = s->state[n].width;
   s->known[n] = true;
   s->state[n] = *state;
   s->failed_polls = 0;
   /* Only a clean first connection may arm TX eligibility after observing
    * PTT OFF. A connection fault keeps the inhibit latched until an explicit
    * verified PTT-OFF operation, never merely a successful reconnect. */
   if (!s->startup_verified && !s->fault_seen) {
      bool on = true;
      if (ptt_read(b, &on)) {
         s->startup_verified = true;
         if (!on) s->tx_inhibit = false;
      }
   }
   discover_capabilities(b);
   /* Meter refresh is intentionally slower than frequency/mode/PTT
    * polling and only uses optional RPCs, so unsupported meters never
    * cause a spurious CAT link failure. */
   gint64 now = g_get_monotonic_time();
   if (n == VFO_A && now - s->last_meter_us >= 2500000) {
      s->last_meter_us = now;
      static const struct {const char *method, *property;} metrics[] = {
         {"rig.get_smeter", RR_PROP_SIGNAL},
         {"rig.get_SWR", "meter.swr"},
         {"rig.get_pwrmeter", "meter.power-watts"}
      };
      for (guint i = 0; i < G_N_ELEMENTS(metrics); i++) {
         rr_flrig_xml_value_t m = {0};
         if (rpc_optional(b, metrics[i].method, &m) &&
             m.type == RR_FLRIG_XML_STRING && m.text) {
            dict_value_t observation = {.s = (char *)m.text};
            rr_backend_property_observe(b, NULL, metrics[i].property,
                                        VAL_STR, &observation);
         }
         rr_flrig_xml_value_clear(&m);
      }
      double watts = 0;
      if (optional_number(b, "rig.get_power", &watts) && watts >= 0 &&
          watts <= 1500) {
         s->power = (float)watts;
         s->power_known = true;
      }
   }
   dict_value_t freq_obs = {.l = (long)hz};
   rr_backend_property_observe(b, v, RR_PROP_VFO_FREQUENCY, VAL_LONG, &freq_obs);
   if (mode != MODE_NONE) {
      dict_value_t mode_obs = {.s = (char *)vfo_mode_name(mode)};
      rr_backend_property_observe(b, v, RR_PROP_VFO_MODE, VAL_STR, &mode_obs);
   } else {
      rr_backend_property_unavailable(b, v, RR_PROP_VFO_MODE);
      rr_backend_log(b, LOG_DEBUG, "backend.flrig",
                     "%s: flrig native mode '%s' has no RustyRig mapping",
                     rr_backend_instance_alias(b), mode_name);
   }
   g_free(frequency);
   g_free(mode_name);
   return state;
maybe_unsupported_b:
   /* Some flrig configurations expose only A. Confirm that A still answers
    * before classifying B as unsupported rather than a disconnected radio. */
   if (n == VFO_B) {
      rr_flrig_xml_value_t a = {0};
      bool a_live = rpc_optional(b, "rig.get_vfoA", &a);
      rr_flrig_xml_value_clear(&a);
      if (a_live) {
         s->supported[VFO_B] = false;
         s->known[VFO_B] = false;
         rr_backend_log(b, LOG_INFO, "backend.flrig",
                        "%s: VFO B not independently readable; disabling B",
                        rr_backend_instance_alias(b));
         rr_backend_property_unavailable(b, v, RR_PROP_VFO_FREQUENCY);
         rr_backend_property_unavailable(b, v, RR_PROP_VFO_MODE);
         g_free(frequency);
         g_free(mode_name);
         return NULL;
      }
      /* Hardware no longer responds even on A: latch the same fail-safe
       * TX inhibit as the primary VFO's authoritative poll. */
      rr_flrig_xml_value_t latch = {0};
      (void)rpc(b, "rig.get_vfoA", NULL, 0, &latch);
      rr_flrig_xml_value_clear(&latch);
   }
failed:
   s->failed_polls++;
   s->known[n] = false;
   s->tx_inhibit = true;
   rr_backend_property_unavailable(b, v, RR_PROP_VFO_FREQUENCY);
   rr_backend_property_unavailable(b, v, RR_PROP_VFO_MODE);
   g_free(frequency);
   g_free(mode_name);
   return NULL;
}
static bool ptt_read(rr_backend_t *b, bool *on) {
   flrig_t *s = fl(b);
   long long n = -1;
   if (!s || !call_int(b, "rig.get_ptt", &n) || (n != 0 && n != 1)) {
      if (s) {
         s->ptt_known = false;
         s->tx_inhibit = true;
      }
      return false;
   }
   s->ptt_known = true;
   s->ptt = n != 0;
   *on = s->ptt;
   return true;
}
static bool ptt_get(rr_backend_t *b, rr_server_vfo_t *v) {
   (void)v;
   flrig_t *s = fl(b);
   bool state = true;
   return !s || !ptt_read(b, &state) || state;
}
static bool ptt_set(rr_backend_t *b, rr_server_vfo_t *v, bool on) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   if (!s || !idx(v, &n)) return true;
   if (on) {
      bool currently_on = true;
      if (!rr_backend_config_get_bool(b, "flrig.tx-enabled", false) ||
          s->tx_inhibit || !ptt_read(b, &currently_on) || currently_on)
         return true;
   }
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_INT, .integer = on ? 1 : 0};
   if (on) s->ptt_requested = true; /* Conservatively assume RF may have keyed. */
   if (!set_value(b, "rig.set_ptt", arg)) return true;
   bool observed = true;
   if (!ptt_read(b, &observed) || observed != on) {
      s->tx_inhibit = true;
      if (on) {
         /* The key-up command was accepted but its state could not be
          * verified. Best-effort emergency OFF before reporting failure;
          * TX remains inhibited even if that release also fails. */
         rr_flrig_xml_value_t off = {.type = RR_FLRIG_XML_INT, .integer = 0};
         (void)set_value(b, "rig.set_ptt", off);
      }
      return true;
   }
   if (!on) {
      s->ptt_requested = false;
      s->ptt_deadline_us = 0;
      s->next_release_retry_us = 0;
      s->tx_inhibit = false; /* Verified OFF releases the latch. */
      s->fault_seen = false;
      s->startup_verified = true;
   } else {
      s->ptt_deadline_us = g_get_monotonic_time() +
                           (gint64)s->ptt_max_ms * 1000;
   }
   return false;
}
/* A best-effort CAT watchdog on the existing per-rig worker. Once rrserver
 * has requested PTT ON, a link failure or exceeded TX window must not permit
 * automatic re-key. This cannot replace a physical hardware watchdog. */
static void flrig_idle(rr_backend_t *b) {
   flrig_t *s = fl(b);
   if (!s || !s->ptt_requested) return;
   gint64 now = g_get_monotonic_time();
   if (now < s->next_release_retry_us) return;
   if (s->connected && s->ptt_deadline_us && now < s->ptt_deadline_us)
      return;
   s->next_release_retry_us = now + 2000000;
   const gboolean connection_lost = !s->connected;
   const gint64 keyed_us = s->ptt_deadline_us ?
      now - (s->ptt_deadline_us - (gint64)s->ptt_max_ms * 1000) : -1;
   if (!s->last_watchdog_trigger_log_us ||
       now - s->last_watchdog_trigger_log_us >= 30 * G_USEC_PER_SEC) {
      s->last_watchdog_trigger_log_us = now;
      rr_backend_log(b, LOG_WARN, "backend.flrig",
                     "%s: PTT safety watchdog triggered: reason=%s "
                     "elapsed_tx_ms=%lld configured_limit_ms=%u "
                     "flrig_connected=%s. Requesting verified PTT OFF; "
                     "automatic re-key is inhibited. "
                     "Inspect flrig connectivity and the backend block's "
                     "flrig.ptt-max-ms setting.",
                     rr_backend_instance_alias(b),
                     connection_lost ? "FLRIG_CONNECTION_LOST" : "TX_TIME_LIMIT",
                     keyed_us >= 0 ? (long long)(keyed_us / 1000) : -1LL,
                     s->ptt_max_ms, s->connected ? "yes" : "no");
   }
   s->tx_inhibit = true;
   rr_server_vfo_t *vfo = rr_server_vfo_find_alias(b->owner, "A");
   if (!vfo) vfo = rr_server_vfo_find_alias(b->owner, "B");
   if (!vfo || ptt_set(b, vfo, false)) {
      if (!s->last_watchdog_retry_log_us ||
          now - s->last_watchdog_retry_log_us >= 10 * G_USEC_PER_SEC) {
         s->last_watchdog_retry_log_us = now;
         rr_backend_log(b, LOG_WARN, "backend.flrig",
                        "%s: PTT watchdog release still unconfirmed; "
                        "radio may remain keyed. Inspect flrig communication and "
                        "verify RF is OFF before attempting another TX",
                        rr_backend_instance_alias(b));
      }
   } else {
      rr_backend_log(b, LOG_WARN, "backend.flrig",
                     "%s: PTT watchdog verified OFF; TX grant revoked. "
                     "Use Clear PTT Error to request backend OFF verification; "
                     "a new PTT grant is required before RF transmission",
                     rr_backend_instance_alias(b));
      s->tx_inhibit = true;
      rr_backend_worker_verified_watchdog_off(b);
   }
}
static int cw_check(rr_backend_t *b, rr_server_vfo_t *v, bool starting) {
   (void)starting;
   flrig_t *s = fl(b);
   rr_vfo_t n;
   if (!s || !idx(v, &n) || !s->known[n] || s->tx_inhibit ||
       !rr_backend_config_get_bool(b, "flrig.tx-enabled", false))
      return -1;
   return s->state[n].mode == MODE_CW ? 1 : 0;
}
static bool frequency_set(rr_backend_t *b, rr_server_vfo_t *v, int hz) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   if (!s || !idx(v, &n) || hz <= 0) return true;
   char method[40];
   g_snprintf(method, sizeof(method), "rig.set_vfo%s", suffix(n));
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_DOUBLE, .real = hz};
   if (!set_value(b, method, arg)) return true;
   g_snprintf(method, sizeof(method), "rig.get_vfo%s", suffix(n));
   rr_flrig_xml_value_t readback = {0};
   if (!rpc(b, method, NULL, 0, &readback)) return true;
   double observed = NAN;
   if (readback.type == RR_FLRIG_XML_DOUBLE) observed = readback.real;
   else if (readback.type == RR_FLRIG_XML_INT) observed = readback.integer;
   else if (readback.type == RR_FLRIG_XML_STRING && readback.text) {
      char *end = NULL;
      observed = g_ascii_strtod(readback.text, &end);
      if (end == readback.text || !end || *end) observed = NAN;
   }
   rr_flrig_xml_value_clear(&readback);
   if (!isfinite(observed) || fabs(observed - hz) > 10.) {
      rr_backend_log(b, LOG_WARN, "backend.flrig",
                     "%s: frequency write was not confirmed by flrig",
                     rr_backend_instance_alias(b));
      return true;
   }
   s->state[n].freq = (int)lround(observed);
   return false;
}
static float frequency_get(rr_backend_t *b, rr_server_vfo_t *v) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   return s && idx(v, &n) && s->known[n] ? s->state[n].freq : 0;
}
static rr_mode_t mode_get(rr_backend_t *b, rr_server_vfo_t *v) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   return s && idx(v, &n) && s->known[n] ? s->state[n].mode : MODE_NONE;
}
static const char *mode_str(rr_backend_t *b, rr_server_vfo_t *v) {
   return vfo_mode_name(mode_get(b, v));
}
static bool mode_set(rr_backend_t *b, rr_server_vfo_t *v, rr_mode_t mode) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   const char *name = supported_mode_name(s, mode);
   if (!s || !idx(v, &n) || !name) return true;
   char method[40];
   g_snprintf(method, sizeof(method), "rig.set_mode%s", suffix(n));
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_STRING, .text = name};
   if (!set_value(b, method, arg)) return true;
   g_snprintf(method, sizeof(method), "rig.get_mode%s", suffix(n));
   char *observed = NULL;
   bool confirmed = call_text(b, method, &observed) && decode_mode(observed) == mode;
   if (!confirmed)
      rr_backend_log(b, LOG_WARN, "backend.flrig",
                     "%s: requested mode %s not confirmed by flrig",
                     rr_backend_instance_alias(b), name);
   g_free(observed);
   if (!confirmed) return true;
   s->state[n].mode = mode;
   return false;
}
static bool split_mode(rr_backend_t *b, rr_server_vfo_t *v, const char *args) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   if (!s || !idx(v, &n) || !args || (strcmp(args, "1") && strcmp(args, "0")))
      return true;
   const int desired = *args == '1';
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_INT, .integer = desired};
   if (!set_value(b, "rig.set_verify_split", arg)) return true;
   long long observed = -1;
   if (!call_int(b, "rig.get_split", &observed) || observed != desired)
      return true;
   dict_value_t value = {.i = desired};
   rr_backend_property_observe(b, v, "split", VAL_INT, &value);
   return false;
}
static bool vfo_swap(rr_backend_t *b, rr_server_vfo_t *v) {
   flrig_t *s = fl(b);
   if (!s || !v) return true;
   rr_flrig_xml_value_t response = {0};
   bool ok = rpc(b, "rig.swap", NULL, 0, &response);
   rr_flrig_xml_value_clear(&response);
   if (ok) {
      s->known[VFO_A] = s->known[VFO_B] = false;
   }
   return !ok;
}
static bool power_set(rr_backend_t *b, rr_server_vfo_t *v, float watts) {
   flrig_t *s = fl(b);
   if (!s || !v || !isfinite(watts) || watts < 0 ||
       (s->power_max > 0 && watts > s->power_max)) return true;
   int target = (int)lroundf(watts);
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_INT, .integer = target};
   if (!set_value(b, "rig.set_verify_power", arg)) return true;
   double actual;
   if (!optional_number(b, "rig.get_power", &actual) ||
       fabs(actual - target) > 1.) return true;
   s->power = (float)actual;
   s->power_known = true;
   return false;
}
static float power_get(rr_backend_t *b, rr_server_vfo_t *v) {
   (void)v;
   flrig_t *s = fl(b);
   return s && s->power_known ? s->power : 0.f;
}
static float power_max(rr_backend_t *b, rr_server_vfo_t *v) {
   (void)v;
   flrig_t *s = fl(b);
   return s ? s->power_max : 0.f;
}
/* flrig bandwidth values may be returned as an array (L/U pair on
 * some rigs), rather than a scalar. Only the first numeric element is
 * interpreted as the nominal passband width in Hz. */
static int flrig_bw_value(const rr_flrig_xml_value_t *v) {
   if (!v) return 0;
   if (v->type == RR_FLRIG_XML_ARRAY)
      return v->item_count ? flrig_bw_value(&v->items[0]) : 0;
   if (v->type == RR_FLRIG_XML_INT)
      return v->integer > 0 && v->integer <= UINT16_MAX ? (int)v->integer : 0;
   if (v->type == RR_FLRIG_XML_STRING && v->text) {
      char *end = NULL;
      errno = 0;
      long n = strtol(v->text, &end, 10);
      return !errno && end != v->text && end && !*end &&
             n > 0 && n <= UINT16_MAX ? (int)n : 0;
   }
   return 0;
}
static uint16_t flrig_width_read(rr_backend_t *b, rr_vfo_t index) {
   char method[32];
   g_snprintf(method, sizeof(method), "rig.get_bw%s", suffix(index));
   rr_flrig_xml_value_t response = {0};
   if (!rpc_optional(b, method, &response)) return 0;
   int width = flrig_bw_value(&response);
   rr_flrig_xml_value_clear(&response);
   return (uint16_t)width;
}
static uint16_t width_get(rr_backend_t *b, rr_server_vfo_t *v) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   if (!s || !idx(v, &n) || !s->supported[n]) return 0;
   uint16_t width = flrig_width_read(b, n);
   if (width) s->state[n].width = width;
   return width;
}
static bool width_set(rr_backend_t *b, rr_server_vfo_t *v, const char *value) {
   flrig_t *s = fl(b);
   rr_vfo_t n;
   if (!s || !idx(v, &n) || !s->supported[n] || !value) return true;
   char *end = NULL;
   errno = 0;
   long requested = strtol(value, &end, 10);
   if (errno || end == value || !end || *end ||
       requested <= 0 || requested > UINT16_MAX) return true;
   /* set_verify_bandwidth operates on the *current* VFO. Never write
    * to A by accident when a client requested a change to B. */
   char *active = NULL;
   bool selected = call_text(b, "rig.get_AB", &active) &&
                   active && active[0] == (n == VFO_A ? 'A' : 'B') &&
                   active[1] == 0;
   g_free(active);
   if (!selected) {
      rr_backend_log(b, LOG_WARN, "backend.flrig",
                     "%s: bandwidth write refused: requested VFO is not confirmed active",
                     rr_backend_instance_alias(b));
      return true;
   }
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_INT, .integer = requested};
   if (!set_value(b, "rig.set_verify_bandwidth", arg)) return true;
   uint16_t observed = flrig_width_read(b, n);
   /* flrig may round to the closest available width. Accept only its
    * advertised values and report a real readback, never a guessed width. */
   bool advertised = false;
   for (guint i = 0; observed && i < s->bandwidths->len; i++)
      if (g_array_index(s->bandwidths, int, i) == observed) advertised = true;
   if (!observed || (s->bandwidths->len && !advertised)) {
      rr_backend_log(b, LOG_WARN, "backend.flrig",
                     "%s: bandwidth write not confirmed by flrig",
                     rr_backend_instance_alias(b));
      return true;
   }
   s->state[n].width = observed;
   return false;
}
static int widths_get(rr_backend_t *b, rr_server_vfo_t *v, int *out, int max) {
   flrig_t *s = fl(b);
   if (!s || !v || !out || max <= 0) return 0;
   int count = 0;
   for (guint i = 0; i < s->bandwidths->len && count < max; i++) {
      int hz = g_array_index(s->bandwidths, int, i);
      bool duplicate = false;
      for (int j = 0; j < count; j++) if (out[j] == hz) duplicate = true;
      if (!duplicate) out[count++] = hz;
   }
   return count;
}
static bool speaker_control(rr_backend_t *b, const char *name, int percent) {
   if (!name || strcmp(name, RR_PROP_SPEAKER_VOLUME) ||
       percent < 0 || percent > 100) return true;
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_INT, .integer = percent};
   if (!set_value(b, "rig.set_verify_volume", arg)) return true;
   double observed;
   return !optional_number(b, "rig.get_volume", &observed) ||
          fabs(observed - percent) > 1.;
}

static const char *model_name(rr_backend_t *b) {
   flrig_t *s = fl(b);
   if (!s) return "flrig-controlled transceiver";
   g_mutex_lock(&s->model_mutex);
   const char *name = s->model ? s->model : "flrig-controlled transceiver";
   g_mutex_unlock(&s->model_mutex);
   return name; /* Immutable until the worker has stopped at teardown. */
}
static const rr_backend_funcs_t api = {
   .create = create, .destroy = destroy, .idle = flrig_idle, .poll_state = poll_state,
   .vfo_supported = supported, .ptt_set = ptt_set, .ptt_get = ptt_get,
   .cw_tx_check = cw_check, .freq_set = frequency_set, .freq_get = frequency_get,
   .mode_get = mode_get, .mode_set = mode_set, .mode_get_str = mode_str,
   .split_mode = split_mode, .vfo_swap = vfo_swap,
   .power_set = power_set, .power_get = power_get, .power_max = power_max,
   .width_get = width_get, .width_set = width_set,
   .widths_get = widths_get, .rig_control_set = speaker_control,
   .model_name = model_name
};
static const rr_backend_type_t type = {
   .name = "flrig", .description = "Native flrig XML-RPC CAT",
   .uses_property_state = true, .api = &api
};
void rr_backend_flrig_register(void) { rr_backend_type_register(&type); }
