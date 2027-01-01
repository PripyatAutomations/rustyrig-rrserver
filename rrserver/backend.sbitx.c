// SPDX-License-Identifier: GPL-2.0-only
// Native sBitx v3 clock bring-up. No CAT or stock application dependency.
#include <stdlib.h>
#include <gio/gio.h>
#include <rrserver/media.h>
#include <string.h>
#include <librustyaxe/core.h>
#include <rrserver/globalstate.h>
#include <rrserver/backend.h>
#include <rrserver/backend.worker.h>
#include <rrserver/rig.properties.h>
#include <rrserver/si5351.h>
#include <rrserver/gpio.h>
#include <rrserver/sbitx.calibration.h>

extern struct GlobalState rig;
typedef struct {
   rr_sbitx_calibration_t cal;
   rr_hardware_device_t *osc;
   rr_hardware_device_t *lines[6];
   unsigned claimed_lines;
   uint32_t freq;
   bool ready;
   rr_mode_t mode;
   GSubprocess *rx;
   GThread *rx_thread;
   GCancellable *rx_cancel;
   gint rx_live;
   gint rx_allowed;
   struct rr_server_rig *owner;
   char *worker_path, *mixer, *pcm;
} sbitx_t;

static bool slot_a(rr_backend_t *b, rr_server_vfo_t *v) {
   rr_vfo_t index = VFO_NONE;
   return v && rr_server_vfo_owner(v) == b->owner &&
          rr_server_vfo_native_index(v, &index) && index == VFO_A;
}

/* The reader owns no backend pointer: only the rig and instance state,
 * which remain alive until destroy joins this thread. */
static gpointer rx_reader(gpointer opaque) {
   sbitx_t *s = opaque;
   GInputStream *in = g_subprocess_get_stdout_pipe(s->rx);
   int16_t samples[320];
   while (!g_cancellable_is_cancelled(s->rx_cancel)) {
      gsize got = 0;
      GError *error = NULL;
      bool ok = g_input_stream_read_all(in, samples, sizeof(samples), &got,
                                        s->rx_cancel, &error);
      g_clear_error(&error);
      if (!ok || got != sizeof(samples)) break;
      if (!g_atomic_int_get(&s->rx_allowed)) continue;
      g_atomic_int_set(&s->rx_live, 1);
      rrserver_media_rx_pcm(s->owner, samples, sizeof(samples));
   }
   g_atomic_int_set(&s->rx_live, 0);
   if (!g_cancellable_is_cancelled(s->rx_cancel))
      Log(LOG_WARN, "backend.sbitx", "RX worker stopped producing PCM");
   return NULL;
}

static void rx_stop(sbitx_t *s) {
   g_atomic_int_set(&s->rx_allowed, 0);
   if (s->rx_cancel) g_cancellable_cancel(s->rx_cancel);
   if (s->rx) g_subprocess_force_exit(s->rx);
   if (s->rx_thread) g_thread_join(s->rx_thread);
   if (s->rx) g_subprocess_wait(s->rx, NULL, NULL);
   s->rx_thread = NULL;
   g_clear_object(&s->rx);
   g_clear_object(&s->rx_cancel);
   g_atomic_int_set(&s->rx_live, 0);
}

static bool rx_start(sbitx_t *s, rr_mode_t mode) {
   GError *error = NULL;
   s->rx = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, &error,
                          s->worker_path, "--rx-pcm", s->mixer, s->pcm,
                          mode == MODE_LSB ? "lsb" : "usb", NULL);
   if (!s->rx) {
      Log(LOG_WARN, "backend.sbitx", "Cannot launch RX worker: %s",
          error ? error->message : "unknown error");
      g_clear_error(&error);
      return false;
   }
   s->rx_cancel = g_cancellable_new();
   g_atomic_int_set(&s->rx_allowed, 1);
   s->rx_thread = g_thread_new("sbitx-rx", rx_reader, s);
   return true;
}

static bool tune(sbitx_t *s, uint32_t hz) {
   uint32_t lo;
   if (!s->ready || !rr_sbitx_rx_lo(hz, s->cal.bfo_hz, &lo)) return false;
   if (!rr_si5351_tune(s->osc, 2, lo)) {
      s->ready = false;
      rx_stop(s);
      return false;
   }
   s->freq = hz;
   return true;
}

/* The board profile uses explicitly mapped physical active-high outputs.
 * Resolve/validate the whole set before requesting any line. */
static bool board_rx_claim(rr_backend_t *b, sbitx_t *s) {
   static const char *keys[] = {
      "sbitx.gpio.pa", "sbitx.gpio.tx", "sbitx.gpio.lpf-a",
      "sbitx.gpio.lpf-b", "sbitx.gpio.lpf-c", "sbitx.gpio.lpf-d"
   };
   for (unsigned i = 0; i < 6; i++) {
      const char *id = rr_backend_config_get(b, keys[i]);
      bool output, active_low, safe;
      s->lines[i] = id ? rr_hardware_find(rig.hardware, id) : NULL;
      if (!rr_gpio_metadata(s->lines[i], NULL, &output, &active_low, &safe) ||
          !output || active_low || safe) {
         Log(LOG_CRIT, "backend.sbitx", "Missing or unsafe active-high output mapping %s", keys[i]);
         return false;
      }
      for (unsigned j = 0; j < i; j++)
         if (s->lines[i] == s->lines[j]) return false;
   }
   for (unsigned i = 0; i < 6; i++) {
      if (!rr_hardware_claim(s->lines[i], rr_backend_instance_alias(b))) return false;
      s->claimed_lines++;
      if (!rr_gpio_write(s->lines[i], false) || rr_gpio_read(s->lines[i]) != 0) return false;
   }
   return true;
}

static void board_rx_release(rr_backend_t *b, sbitx_t *s) {
   /* Keep PA and relay inactive while retiring the filter outputs. */
   for (unsigned i = 0; i < s->claimed_lines; i++)
      if (!rr_gpio_write(s->lines[i], false))
         Log(LOG_CRIT, "backend.sbitx", "Cannot restore GPIO %s to RX", rr_hardware_id(s->lines[i]));
   while (s->claimed_lines) {
      rr_hardware_device_t *line = s->lines[--s->claimed_lines];
      if (!rr_hardware_release(line, rr_backend_instance_alias(b)))
         Log(LOG_CRIT, "backend.sbitx", "GPIO release unconfirmed: %s", rr_hardware_id(line));
   }
}

static bool create(rr_backend_t *b) {
   // Keep external inhibition until the complete board has been validated.
   if (!rr_backend_config_get_bool(b, "sbitx.external-tx-inhibit", false)) {
      Log(LOG_CRIT, "backend.sbitx", "Clock bring-up requires physical TX inhibit");
      return true;
   }
   sbitx_t *s = calloc(1, sizeof(*s));
   if (!s) return true;
   s->owner = b->owner;
   s->mode = MODE_USB;
   s->worker_path = rr_backend_config_get_exp(b, "sbitx.worker-path");
   if (!s->worker_path || !*s->worker_path) {
      g_free(s->worker_path);
      s->worker_path = g_strdup("/usr/libexec/rustyrig/rrsbitx");
   }
   s->mixer = g_strdup(rr_backend_config_get(b, "sbitx.codec-mixer"));
   s->pcm = g_strdup(rr_backend_config_get(b, "sbitx.codec-pcm"));
   if (!s->mixer || !*s->mixer || !s->pcm || !*s->pcm) {
      Log(LOG_CRIT, "backend.sbitx", "Explicit codec mixer and PCM required");
      goto fail;
   }
   char *path = rr_backend_config_get_exp(b, "sbitx.calibration-file");
   bool ok = rr_sbitx_calibration_load(path, &s->cal);
   free(path);
   if (!ok) {
      Log(LOG_CRIT, "backend.sbitx", "Missing or invalid saved calibration");
      goto fail;
   }
   if (!board_rx_claim(b, s)) {
      Log(LOG_CRIT, "backend.sbitx", "Cannot establish receive GPIO state");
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
   if (!rx_start(s, s->mode)) {
      rr_hardware_release(s->osc, rr_backend_instance_alias(b));
      goto fail;
   }
   rr_backend_instance_set_data(b, s);
   Log(LOG_INFO, "backend.sbitx", "BFO %u Hz; %zu calibrated TX bands imported; RX worker launched, TX inhibited", s->cal.bfo_hz, s->cal.count);
   return false;
fail:
   board_rx_release(b, s);
   rr_sbitx_calibration_clear(&s->cal);
   g_free(s->worker_path);
   g_free(s->mixer);
   g_free(s->pcm);
   free(s);
   return true;
}

static void destroy(rr_backend_t *b) {
   sbitx_t *s = rr_backend_instance_data(b);
   if (!s) return;
   rx_stop(s);
   if (!rr_hardware_release(s->osc, rr_backend_instance_alias(b)))
      Log(LOG_CRIT, "backend.sbitx", "Clock release unconfirmed");
   board_rx_release(b, s);
   rr_sbitx_calibration_clear(&s->cal);
   g_free(s->worker_path);
   g_free(s->mixer);
   g_free(s->pcm);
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
static rr_mode_t mode_get(rr_backend_t *b, rr_server_vfo_t *v) {
   sbitx_t *s = rr_backend_instance_data(b);
   return supported(b, v) && s->ready ? s->mode : MODE_NONE;
}
static bool mode_set(rr_backend_t *b, rr_server_vfo_t *v, rr_mode_t mode) {
   sbitx_t *s = rr_backend_instance_data(b);
   if (!supported(b, v) || !s->ready || (mode != MODE_USB && mode != MODE_LSB)) return true;
   rx_stop(s);
   if (!rx_start(s, mode)) return true;
   s->mode = mode;
   return false;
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
   r->mode = s->mode;
   dict_value_t mode = {.s = vfo_mode_name(s->mode)};
   rr_backend_property_observe(b, v, RR_PROP_VFO_MODE, VAL_STR, &mode);
   return r;
}
static const char *manufacturer(rr_backend_t *b) { (void)b; return "HF Signals"; }
static const char *model(rr_backend_t *b) { (void)b; return "sBitx v3"; }
static const rr_backend_funcs_t api = {
   .create = create, .destroy = destroy, .poll_state = poll,
   .vfo_supported = supported, .freq_set = freq_set, .freq_get = freq_get,
   .mode_set = mode_set, .mode_get = mode_get,
   .ptt_set = ptt_set, .ptt_get = ptt_get,
   .manufacturer = manufacturer, .model_name = model
};
static const rr_backend_type_t type = {
   .name = "sbitx", .description = "Native sBitx v3 (experimental RX)",
   .uses_property_state = true, .api = &api
};
void rr_backend_sbitx_register(void) { rr_backend_type_register(&type); }
