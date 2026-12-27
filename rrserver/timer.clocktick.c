//
// rrserver/timer.clocktick.c: Periodic (1hz) timer
//    This is part of rustyrig-fw.
// https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
//
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <librustyaxe/core.h>
#include <libfwdspmgr/fwdsp-mgr.h>

#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/wire.h>
#include <rrserver/faults.h>
#include <rrserver/ptt.h>
#include <rrserver/thermal.h>
#include <rrserver/backend.h>
#include <rrserver/media.h>
#include <rrserver/supervision.h>
#include <rrserver/performance.h>
#include <rrserver/relay.h>
#include <rrserver/link.h>
#include <rrserver/connection.state.h>

extern struct timespec loop_start; // main.c
extern struct timespec mono_now;
extern int cfg_backend_announce_interval; // main.c: how many times to skip
// announcing unless diff

static time_t be_poll_last = 0;
static int clock_expire_http_iter = 0;
static int clock_expire_fwdsp_iter = 0;
static rr_vfo_data_t last_vfo_state[MAX_VFOS];

void timer_profile_dump_fn(void *arg) {
   (void)arg;
#ifdef USE_PROFILING
   event_profile_dump();
   rr_wire_profile_dump();
   rr_relay_catalog_profile_dump();
#endif
   /* The published inventory is sampled state, not a logging side effect. */
   rrserver_performance_sample();
}

/* Sample cluster health every minute; report healthy state every 15 minutes. This reads the same
 * authenticated neighbor and catalog samples as Resource Explorer. It
 * neither walks the network nor emits any new probes or announcements. */
typedef struct {
   unsigned known, online, degraded, flaps, auth_errors;
   long long max_rtt_ms;
} rr_cluster_health_counts_t;

static void rr_cluster_health_neighbor(const char *subject, const char *site,
                                        bool online, unsigned flaps,
                                        unsigned auth_errors, long long rtt_ms,
                                        long long avg_rtt_ms, long long max_rtt_ms,
                                        unsigned samples, unsigned high_streak,
                                        bool latency_degraded, void *context) {
   (void)subject;
   (void)site;
   (void)avg_rtt_ms;
   (void)samples;
   (void)high_streak;
   rr_cluster_health_counts_t *counts = context;
   counts->known++;
   if (online) {
      counts->online++;
      if (latency_degraded) {
         counts->degraded++;
      }
      if (rtt_ms >= 0 && rtt_ms > counts->max_rtt_ms) {
         counts->max_rtt_ms = rtt_ms;
      }
   }
   counts->flaps += flaps;
   counts->auth_errors += auth_errors;
   if (max_rtt_ms > counts->max_rtt_ms && online) {
      counts->max_rtt_ms = max_rtt_ms;
   }
}

static void rr_cluster_health_minute(void) {
   static gint64 previous_us;
   static gint64 last_report_us;
   static unsigned previous_flaps, previous_auth_errors;
   static bool was_unhealthy, have_previous_counters;
   const gint64 current_us = g_get_monotonic_time();
   if (!previous_us) {
      previous_us = current_us;
      return;
   }
   if (current_us - previous_us < 60 * G_USEC_PER_SEC) {
      return;
   }
   previous_us = current_us;
   if (!cfg_get_bool("log.health-summary", true)) {
      last_report_us = 0;
      return;
   }

   rr_cluster_health_counts_t neighbors = {0};
   rrserver_links_health_foreach(rr_cluster_health_neighbor, &neighbors);
   unsigned sessions = 0;
   for (rrconn_t *client = http_client_list; client; client = client->next) {
      if (rrserver_client_is_connected(client)) {
         sessions++;
      }
   }
   rr_catalog_profile_info_t catalog = {0};
   const bool catalog_available = rr_relay_catalog_profile_summary(&catalog);
   const unsigned offline = neighbors.known - neighbors.online;
   /* Cumulative flaps/auth errors are not themselves persistent faults:
    * notify on an increase, not for the entire daemon lifetime. */
   const bool new_link_fault = have_previous_counters &&
      (neighbors.flaps > previous_flaps ||
       neighbors.auth_errors > previous_auth_errors);
   previous_flaps = neighbors.flaps;
   previous_auth_errors = neighbors.auth_errors;
   have_previous_counters = true;
   const bool unhealthy = offline || neighbors.degraded || new_link_fault ||
      (catalog_available && catalog.ack_timeouts);
   const bool recovered = was_unhealthy && !unhealthy;
   was_unhealthy = unhealthy;
   /* Preserve the 60s sampling cadence and fresh Resource Explorer data,
    * without 60s INFO spam in an otherwise healthy cluster. */
   if (!unhealthy && !recovered && last_report_us &&
       current_us - last_report_us < 15 * 60 * G_USEC_PER_SEC)
      return;
   last_report_us = current_us;
   const int level = unhealthy ? LOG_WARN : LOG_INFO;
   const char *state = unhealthy ? "UNHEALTHY" : recovered ? "RECOVERED" : "HEALTHY";
   if (catalog_available) {
      Log(level, "cluster.health",
          "Cluster health [%s] (60s sample, 15m healthy reporting): authenticated_clients=%u "
          "mesh_neighbors=%u online=%u offline=%u degraded=%u "
          "rtt_max_ms=%lld link_flaps=%u link_auth_errors=%u; "
          "catalog_entries=%llu pending_snapshots=%llu pending_acks=%llu "
          "ack_timeouts_last_%llus=%llu. "
          "Inspect Resource Explorer > Performance/Links for per-peer detail.",
          state, sessions, neighbors.known, neighbors.online,
          neighbors.known - neighbors.online, neighbors.degraded,
          neighbors.max_rtt_ms, neighbors.flaps, neighbors.auth_errors,
          (unsigned long long)catalog.catalog_entries,
          (unsigned long long)catalog.pending_snapshots,
          (unsigned long long)catalog.pending_acks,
          (unsigned long long)catalog.sample_seconds,
          (unsigned long long)catalog.ack_timeouts);
   } else {
      Log(level, "cluster.health",
          "Cluster health [%s] (60s sample, 15m healthy reporting): authenticated_clients=%u "
          "mesh_neighbors=%u online=%u offline=%u degraded=%u "
          "rtt_max_ms=%lld link_flaps=%u link_auth_errors=%u; "
          "catalog counters not sampled yet.",
          state, sessions, neighbors.known, neighbors.online,
          neighbors.known - neighbors.online, neighbors.degraded,
          neighbors.max_rtt_ms, neighbors.flaps, neighbors.auth_errors);
   }
}

// Here we do the things that aren't terribly time sensitive, with about a 1hz interval
void timer_clock_tick_fn(void *arg) {
   now = time(NULL);

   // Drain persistent callsign helper startup output without blocking media.
   ws_callsign_lookup_poll();

   rrserver_media_recording_tick();
   rrserver_supervision_tick();
   rr_cluster_health_minute();

   // Check thermals
   if (are_we_on_fire()) {
      rr_ptt_set_all_off_reason("thermal");
      rr_ptt_set_blocked(true);
      Log(LOG_CRIT, "core", "Radio is on fire?! Halted TX!");
   }

   // Has the TOT expired?
   if (global_tot_time > 0 && global_tot_time <= now) {
      rrconn_t *talker = whos_talking();
      const unsigned limit_ms = rr_backend_ptt_watchdog_ms(rr_backend_for_ptt());
      Log(LOG_AUDIT, "ptt",
          "TX duration expired: backend watchdog limit=%u ms; "
          "releasing PTT (no separate rig.tot timer). "
          "Inspect the rig backend block PTT limit and backend logs.",
          limit_ms);
      // rr_ptt_set_all_off() also clears the talker's is_ptt/ptt_vfo, so
      // whos_talking() doesn't keep returning them after TOT.
      rr_ptt_set_all_off_reason("timeout");
      global_tot_time = 0;
      char msgbuf[HTTP_WS_MAX_MSG + 1];
      prepare_msg(msgbuf, sizeof(msgbuf), "TOT expired, halting TX! PTT User: %s", (talker ? talker->chatname : "**UNKNOWN***"));
      send_global_alert("***SERVER***", msgbuf);

      // Tell clients TX was halted by TOT so they can flag it in their UI.
      // NOTE: sent AFTER rr_ptt_set_all_off() so the confirmed cat.state.ptt
      // echo doesn't overwrite the client's TOT warning state.
      dict *tot_msg = dict_new();
      dict_add(tot_msg, "msg.type", "ptt.tot-expired");
      dict_add_int(tot_msg, "ptt.tot.secs", (int)((limit_ms + 999u) / 1000u));
      dict_add_ulong(tot_msg, "msg.ts", now);

      if (talker) {
         dict_add(tot_msg, "ptt.tot.user", talker->chatname);

         if (talker->ptt_vfo >= 0 && talker->ptt_vfo < MAX_VFOS) {
            rr_vfo_t vfo = talker->ptt_vfo;
            dict_add(tot_msg, "ptt.tot.vfo", vfo_name(vfo));
            dict_add_long(tot_msg, "ptt.tot.freq", vfos[vfo].freq);
            dict_add(tot_msg, "ptt.tot.mode", vfo_mode_name(rr_get_mode(vfo)));
            dict_add_int(tot_msg, "ptt.tot.width", rr_get_width(vfo));
         }
      }
      ws_broadcast_dict(NULL, tot_msg, WEBSOCKET_OP_TEXT);
      dict_free(tot_msg);
   }
   // Send pings, drop dead connections, etc

   // Only expire fwdsp sessions every 10 seconds
   if (clock_expire_fwdsp_iter >= 30) {
      // deal with timed out en/decoders
      fwdsp_sweep_expired();
      clock_expire_fwdsp_iter = 0;
   } else {
      clock_expire_fwdsp_iter++;
   }

   // Only expire http sessions every third seconds
   if (clock_expire_http_iter >= 30) {
      http_expire_sessions();
      clock_expire_http_iter = 0;
   } else {
      clock_expire_http_iter++;
   }

   bool force_send_state = false;

   // Should we send rig state announcements?
   if ((be_poll_last + cfg_backend_announce_interval) <= now) {
      // Yes, we must send it
      force_send_state = true;
   }

   // save the vfo state for the next check
   for (int i = 0; i < MAX_VFOS; i++) {
      last_vfo_state[i] = vfos[i];
   }

   //   if (force_send_state || vfo_diff(vfos[i], last_vfo_state[i])) {
   if (force_send_state) {
      // send a cat.state message
      // Update the last polled time
      be_poll_last = now;
   }
}
