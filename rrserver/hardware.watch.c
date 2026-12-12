// SPDX-License-Identifier: GPL-2.0-only
/* Read-only hardware monitoring. libudev reports USB/ALSA hotplug;
 * PulseAudio's subscription API reports PipeWire-Pulse cards, sinks, sources
 * and virtual endpoint changes. No systemd dependency and no device opened. */
#include "hardware.watch.h"
#include "sdr.local.h"
#include <rrserver/media.h>
#include <rrserver/relay.internal.h>
#include <rrserver/relay.h>
#include <rrserver/srv.send.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/http.h>
#include <librrprotocol/ws.mediachan.h>
#include <librustyaxe/core.h>
#include <librustyaxe/audio.host.h>
#include <librustyaxe/cfg.modules.h>
#include <glib.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <gmodule.h>

/* Optional libudev notifier lives in rustyrig-server-udev.so. Keep all
 * scanning/graph authority in the daemon so an absent plugin is safe. */
static GModule *udev_module;
static void *udev_context;
static void *(*udev_create)(void);
static unsigned (*udev_poll)(void *);
static void (*udev_destroy)(void *);
static gint64 udev_retry_due;
static void rrserver_udev_load(void) {
   if (udev_context || !g_module_supported()) return;
   gint64 now = g_get_monotonic_time();
   if (now < udev_retry_due) return;
   udev_retry_due = now + 60 * G_USEC_PER_SEC;
   const char *dir = cfg_get("path.modules");
   if (!dir || !*dir) dir = "/usr/lib/rustyrig/modules/rrserver";
   char *path = g_build_filename(dir, "rrserver-udev.so", NULL);
   GModule *module = g_module_open(path, G_MODULE_BIND_LOCAL);
   if (module) {
      void *(*create)(void) = NULL;
      unsigned (*poll_events)(void *) = NULL;
      void (*destroy)(void *) = NULL;
      if (g_module_symbol(module, "rrserver_udev_create", (gpointer *)&create) &&
          g_module_symbol(module, "rrserver_udev_poll", (gpointer *)&poll_events) &&
          g_module_symbol(module, "rrserver_udev_destroy", (gpointer *)&destroy) &&
          create && poll_events && destroy) {
         void *context = create();
         if (context) {
            udev_module = module;
            udev_context = context;
            udev_create = create;
            udev_poll = poll_events;
            udev_destroy = destroy;
            Log(LOG_INFO, "hardware.watch", "Optional udev monitor loaded from %s", path);
            g_free(path);
            return;
         }
      }
      g_module_close(module);
      Log(LOG_WARN, "hardware.watch", "Optional udev plugin could not initialize: %s", path);
   }
   g_free(path);
}
static gint64 usb_scan_due;
/* RustyAxe owns cached Pulse/ALSA discovery; rrserver only schedules it. */
static gint64 audio_scan_due;
static gboolean audio_refresh_notify;
/* Only tab viewers need inventory invalidations. Store pointer identities
 * without owning clients; always cross-check the live client list before
 * dereferencing or sending, so disconnects cannot retain an active viewer. */
static GHashTable *audio_viewers;
void rrserver_hardware_audio_subscribe(void *client, bool enabled) {
   if (!client)
      return;
   if (!audio_viewers)
      audio_viewers = g_hash_table_new(g_direct_hash, g_direct_equal);
   if (enabled)
      g_hash_table_add(audio_viewers, client);
   else
      g_hash_table_remove(audio_viewers, client);
}
static void hardware_notify(const char *what) {
   /* Signed catalog reconciliation runs on the main loop, after callbacks. */
   rr_relay_catalog_dirty = true;
   dict *message = dict_new();
   if (!message) {
      return;
   }
   if (!strcmp(what, "sdr")) {
      dict_add(message, "msg.type", "sdr");
      dict_add(message, "sdr.cmd", "result");
      dict_add(message, "sdr.target", "server-sdr-devices");
      dict_add(message, "sdr.action", "changed");
      dict_add(message, "sdr.data", "{}");
   } else {
      dict_add(message, "msg.type", "talk");
      dict_add(message, "talk.cmd", "admin");
      dict_add(message, "talk.target", "audio-devices");
      dict_add(message, "talk.action", "changed");
      /* The same generation is used by the global catalog and the
       * authoritative Add Sound Device picker. Clients can invalidate
       * stale selections without guessing which node rescanned. */
      char revision_data[96];
      g_snprintf(revision_data, sizeof(revision_data),
                 "{\"revision\":%llu,\"complete\":true}",
                 (unsigned long long)rr_audio_host_inventory_revision());
      dict_add(message, "talk.data", revision_data);
   }
   for (rrconn_t *client = http_client_list; client; client = client->next) {
      /* SDR availability is consumed by the directory independently.
       * Hardware audio inventory is private to active SrvRouting viewers. */
      if (client->authenticated && client->is_ws &&
          (!strcmp(what, "sdr") || (audio_viewers && g_hash_table_contains(audio_viewers, client)))) {
         ws_send_dict(NULL, client, message, WEBSOCKET_OP_TEXT);
      }
   }
   dict_free(message);
}
typedef struct {
   rrserver_audio_hardware_visit_fn visit;
   void *user;
} audio_scan_t;
static void audio_row(const rr_audio_host_device_t *src, void *userdata) {
   audio_scan_t *s = userdata;
   if (!src || !s || !s->visit) {
      return;
   }
   rrserver_audio_hardware_t row = {0};
   if (!strcmp(src->backend, "alsa")) {
      g_strlcpy(row.kind, !strcmp(src->direction, "capture") ? "alsa-capture" : "alsa-playback", sizeof(row.kind));
   } else if (!strcmp(src->backend, "pulse")) {
      g_strlcpy(row.kind,
                !strcmp(src->direction, "capture")    ? "audio-source"
                : !strcmp(src->direction, "playback") ? "audio-sink"
                                                      : "audio-card",
                sizeof(row.kind));
   } else {
      return;
   }
   g_strlcpy(row.name, src->name, sizeof(row.name));
   g_strlcpy(row.backend, src->backend, sizeof(row.backend));
   g_strlcpy(row.direction, src->direction, sizeof(row.direction));
   /* Stable backend-qualified IDs, never ephemeral ALSA/Pulse indexes. */
   g_snprintf(row.uri, sizeof(row.uri), "%s://%s", src->backend, src->name);
   g_strlcpy(row.description, src->description, sizeof(row.description));
   g_strlcpy(row.state, src->state, sizeof(row.state));
   s->visit(&row, s->user);
}
void rrserver_hardware_audio_foreach(rrserver_audio_hardware_visit_fn visit, void *user) {
   if (!visit) {
      return;
   }
   audio_scan_t scan = {.visit = visit, .user = user};
   rr_audio_host_inventory_foreach(audio_row, &scan);
}
/* Device-specific USB and ALSA/Sound hotplug discovery now runs in the
 * optional udev plugin, which returns only a category bitmask. */
void rrserver_hardware_watch_init(void) {
   rrserver_udev_load();
   if (!udev_context)
      Log(LOG_INFO, "hardware.watch", "udev plugin absent; periodic hardware reconciliation enabled");
   audio_scan_due = g_get_monotonic_time();
   usb_scan_due = 0; /* sdr.local already enumerated at startup */
}
static void usb_events(void) {
   if (!udev_context || !udev_poll) return;
   unsigned changes = udev_poll(udev_context);
   gint64 next = g_get_monotonic_time() + 450000;
   if (changes & 1u) usb_scan_due = next;
   if (changes & 2u) audio_scan_due = next;
}
static bool sdr_watch_fingerprint_row(const rrserver_sdr_device_t *device, void *user) {
   GString *inventory = user;
   g_string_append_printf(inventory, "%u:%s:%s:%s\n", device->index, device->serial, device->manufacturer, device->product);
   return false;
}
static char *sdr_watch_fingerprint(void) {
   GString *inventory = g_string_new(NULL);
   rrserver_sdr_local_devices_foreach(sdr_watch_fingerprint_row, inventory, NULL, 0);
   return g_string_free(inventory, FALSE);
}
bool rrserver_hardware_audio_load_backends(void) {
   /* Installed modules may have appeared after rrserver started (or a
    * startup path was transiently unavailable). An inventory request is
    * the safe control-thread opportunity to retry. Never override noload
    * or imply that having an audio session requires opening a device. */
   static const struct { const char *provider, *module; } backends[] = {
      {"pulse", "librustyaxe-pulse"}, {"alsa", "librustyaxe-alsa"}
   };
   bool available = false;
   for (unsigned i = 0; i < G_N_ELEMENTS(backends); i++) {
      const char *provider = backends[i].provider;
      const char *module = backends[i].module;
      /* A remote rig server commonly installs only ALSA. Honor explicit
       * module exclusions without trying to load them or warning that the
       * client's Pulse environment differs from the server's. */
      const char *mode = cfg_modules_options(module);
      if (mode && (!strcmp(mode, "noload") || !strcmp(mode, "off") || !strcmp(mode, "disabled")))
         continue;
      if (rr_audio_host_available(provider)) {
         available = true;
         continue;
      }
      Log(LOG_INFO, "audio.device", "Initializing %s host audio provider (%s)", provider, module);
      if (rr_autoload_optional_module(module) && rr_audio_host_available(provider)) {
         available = true;
         Log(LOG_INFO, "audio.device", "%s host audio provider registered (%s)", provider, module);
      } else {
         const char *dir = cfg_get("path.audio-modules");
         if (!dir || !*dir)
            dir = "/usr/lib/rustyrig/modules/audio";
         char *file = g_strdup_printf("%s.so", module);
         char *path = g_build_filename(dir, file, NULL);
         const bool readable=path && access(path,R_OK)==0;
         Log(LOG_WARN,"audio.device",
             "Host audio provider %s unavailable: %s (%s). %s",
             provider,path ? path : "(no module path)",
             readable ? "module file present" : "module file missing",
             readable ? "The shared object exists but was not registered; inspect module/audio.host logs for dlopen or ABI errors, and check matching librustyaxe packages."
                      : "Install the matching librustyaxe audio backend package or check path.audio-modules.");
         g_free(path);
         g_free(file);
      }
   }
   return available;
}
bool rrserver_hardware_audio_refresh(void) {
   /* libRustyAxe enumerates on a worker. No direct ALSA/Pulse call here. */
   if (!rr_audio_host_inventory_request()) {
      Log(LOG_WARN, "audio.device", "Unable to request asynchronous ALSA/Pulse device inventory refresh");
      return false;
   }
   Log(LOG_INFO, "audio.device", "ALSA/Pulse device inventory refresh requested");
   audio_refresh_notify = TRUE;
   return true;
}
void rrserver_hardware_watch_poll(void) {
   rrserver_media_host_audio_poll();
   usb_events();
   gint64 now = g_get_monotonic_time();
   static gint64 fallback_at;
   /* ALSA refresh remains periodic; SDR needs startup/hotplug/manual
    * scans only while the monitor is healthy. Without it, reconcile once
    * per minute as a fallback for missed USB devices. */
   if (now >= fallback_at) {
      fallback_at = now + 60 * G_USEC_PER_SEC;
      if (!udev_context) {
         rrserver_udev_load(); /* install a missing plugin without restart */
         usb_scan_due = now;
      }
      audio_scan_due = now;
   }
   if (usb_scan_due && now >= usb_scan_due) {
      usb_scan_due = 0;
      char error[256] = {0};
      char *before = sdr_watch_fingerprint();
      if (rrserver_sdr_local_devices_rescan(error, sizeof(error))) {
         char *after = sdr_watch_fingerprint();
         if (g_strcmp0(before, after)) {
            hardware_notify("sdr");
         }
         g_free(after);
      } else if (*error) {
         Log(LOG_WARN, "hardware.watch", "USB RTL-SDR rescan: %s", error);
      }
      g_free(before);
   }
   const uint64_t revision_before = rr_audio_host_inventory_revision();
   const gboolean changed = rr_audio_host_inventory_poll();
   const uint64_t revision_after = rr_audio_host_inventory_revision();
   /* A backend may have been refused while an inventory worker was active.
    * Retry only after that worker has completed, then rescan to populate the
    * newly registered provider. This also recovers optional modules installed
    * while rrserver is running without needing a process restart. */
   if (revision_after != revision_before &&
       (!rr_audio_host_available("alsa") || !rr_audio_host_available("pulse"))) {
      const bool had_alsa = rr_audio_host_available("alsa");
      const bool had_pulse = rr_audio_host_available("pulse");
      (void)rrserver_hardware_audio_load_backends();
      if ((!had_alsa && rr_audio_host_available("alsa")) ||
          (!had_pulse && rr_audio_host_available("pulse"))) {
         (void)rrserver_hardware_audio_refresh();
      }
   }
   if (changed || (audio_refresh_notify && revision_after != revision_before)) {
      audio_refresh_notify = FALSE;
      Log(LOG_INFO, "audio.device", "ALSA/Pulse device inventory updated (revision=%llu, alsa=%s, pulse=%s)",
          (unsigned long long)revision_after,
          rr_audio_host_available("alsa") ? "loaded" : "unavailable",
          rr_audio_host_available("pulse") ? "loaded" : "unavailable");
      hardware_notify("audio");
   }
   if (audio_scan_due && now >= audio_scan_due) {
      audio_scan_due = 0;
      (void)rr_audio_host_inventory_request();
   }
}
void rrserver_hardware_watch_fini(void) {
   if (udev_context && udev_destroy)
      udev_destroy(udev_context);
   udev_context = NULL;
   if (udev_module) g_module_close(udev_module);
   udev_module = NULL;
   udev_create = NULL;
   udev_poll = NULL;
   udev_destroy = NULL;
   rr_audio_host_inventory_shutdown();
   audio_refresh_notify = FALSE;
   audio_scan_due = 0;
   usb_scan_due = 0;
}
