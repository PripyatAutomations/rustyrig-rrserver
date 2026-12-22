/* SPDX-License-Identifier: GPL-2.0-only */
/* Best-effort live diagnostic tail, not the durable audit or syslog sink.
 * Never fan out a Log() call synchronously into a media transport. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <glib.h>
#include <librustyaxe/core.h>
#include <librustyaxe/transport.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/ws.binframe.h>
#include <rrserver/connection.state.h>

#define HOSTLOG_LIMIT 64
#define HOSTLOG_PROTECTED_LIMIT 16
#define HOSTLOG_MESSAGE_MAX 1536
#define HOSTLOG_POLL_US 100000
#define HOSTLOG_MAX_AGE_US (3 * G_USEC_PER_SEC)
#define HOSTLOG_BACKLOG_MAX 16384
/* At most two short frames per subscriber per 100 ms. The budget is
 * deliberately small; media and control share this ordered transport. */
#define HOSTLOG_FRAMES_PER_POLL 2

typedef struct {
   logpriority_t priority;
   gint64 queued_us;
   time_t timestamp;
   char subsystem[64];
   char message[HOSTLOG_MESSAGE_MAX + 1];
} hostlog_record_t;

static GMutex hostlog_lock;
static GQueue ordinary = G_QUEUE_INIT, important = G_QUEUE_INIT;
static volatile gint subscribers, dropped;
static gint64 next_poll, next_report;
static uint32_t sequence;

static bool hostlog_eligible(rrconn_t *client) {
   return rrserver_client_can_send_binary(client) && client->user &&
      client_has_flag(client, FLAG_SYSLOG) && has_priv(client->user->uid, "admin|owner");
}

static bool hostlog_cb(logpriority_t priority, const char *subsys, const char *fmt, va_list ap) {
   if (!g_atomic_int_get(&subscribers) || priority < LOG_CRIT || priority > LOG_DEBUG ||
       !subsys || !fmt || !strcmp(subsys, "hostlog.delivery")) {
      return false;
   }
   /* Callback may originate outside the core if asynchronous logging was
    * disabled. No client list access or transport work is allowed here. */
   if (!g_mutex_trylock(&hostlog_lock)) {
      g_atomic_int_inc(&dropped);
      return false;
   }
   GQueue *queue = priority <= LOG_WARN ? &important : &ordinary;
   unsigned limit = priority <= LOG_WARN ? HOSTLOG_PROTECTED_LIMIT : HOSTLOG_LIMIT;
   if (queue->length >= limit) {
      g_atomic_int_inc(&dropped);
   } else {
      hostlog_record_t *r = g_new0(hostlog_record_t, 1);
      r->priority = priority;
      r->queued_us = g_get_monotonic_time();
      r->timestamp = (time_t)(g_get_real_time() / G_USEC_PER_SEC);
      g_strlcpy(r->subsystem, subsys, sizeof(r->subsystem));
      int length = vsnprintf(r->message, sizeof(r->message), fmt, ap);
      if (length < 0) {
         g_free(r);
      } else {
         if ((size_t)length >= sizeof(r->message)) {
            const char notice[] = " [truncated; see server log/syslog]";
            memcpy(r->message + sizeof(r->message) - sizeof(notice), notice, sizeof(notice));
         }
         g_queue_push_tail(queue, r);
      }
   }
   g_mutex_unlock(&hostlog_lock);
   return false;
}

/* Called on the server core, after ordinary reactor work. No catch-up
 * bursts: a delayed poll simply advances to the next interval. */
void hostlog_poll(void) {
   static bool polling;
   const gint64 now_us = g_get_monotonic_time();
   if (polling || now_us < next_poll) {
      return;
   }
   polling = true;
   next_poll = now_us + HOSTLOG_POLL_US;
   unsigned count = 0;
   /* Check current privileges, not a cached authorization decision. */
   for (rrconn_t *cur = http_client_list; cur; cur = cur->next) {
      if (hostlog_eligible(cur)) {
         count++;
      }
   }
   g_atomic_int_set(&subscribers, count != 0);
   if (!count) {
      g_mutex_lock(&hostlog_lock);
      g_queue_clear_full(&ordinary, g_free);
      g_queue_clear_full(&important, g_free);
      g_mutex_unlock(&hostlog_lock);
   } else {
      for (unsigned i = 0; i < HOSTLOG_FRAMES_PER_POLL; i++) {
         g_mutex_lock(&hostlog_lock);
         hostlog_record_t *r = g_queue_pop_head(&important);
         if (!r) {
            r = g_queue_pop_head(&ordinary);
         }
         g_mutex_unlock(&hostlog_lock);
         if (!r) {
            break;
         }
         if (now_us - r->queued_us > HOSTLOG_MAX_AGE_US) {
            g_atomic_int_inc(&dropped);
            g_free(r);
            continue;
         }
         uint8_t *frame = NULL;
         int flen = rr_logframe_frame(&frame, r->priority, r->subsystem, r->message,
             strlen(r->message), ++sequence, (uint64_t)r->timestamp);
         if (flen > 0 && frame) {
            for (rrconn_t *cur = http_client_list; cur; cur = cur->next) {
               if (!hostlog_eligible(cur)) {
                  continue;
               }
               if (rr_transport_queued_bytes(cur->native_transport) > HOSTLOG_BACKLOG_MAX ||
                   rr_transport_send_binary_message(cur->native_transport, frame, (size_t)flen) != RR_TRANSPORT_OK) {
                  g_atomic_int_inc(&dropped);
               }
            }
         } else {
            g_atomic_int_inc(&dropped);
         }
         free(frame);
         g_free(r);
      }
   }
   if (now_us >= next_report && g_atomic_int_get(&dropped)) {
      gint lost = g_atomic_int_exchange(&dropped, 0);
      next_report = now_us + 30 * G_USEC_PER_SEC;
      /* Do not put this report back into its own queue. The full log
       * remains available from the independent server destinations. */
      Log(LOG_WARN, "hostlog.delivery",
          "Live log tail skipped %d records/deliveries (rate, age or transport backlog); inspect server log/syslog for full diagnostics.",
          lost);
   }
   polling = false;
}
void hostlog_init(void) {
   log_add_callback(hostlog_cb, LOG_CALLBACK_FILTERED);
}
void hostlog_stop(void) {
   g_atomic_int_set(&subscribers, 0);
   g_mutex_lock(&hostlog_lock);
   g_queue_clear_full(&ordinary, g_free);
   g_queue_clear_full(&important, g_free);
   g_mutex_unlock(&hostlog_lock);
}
