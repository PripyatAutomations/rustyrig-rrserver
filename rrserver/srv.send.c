//
// ws.bcast.c
//    This is part of rustyrig-fw.
// https://github.com/pripyatautomations/rustyrig-fw
//
// Do not pay money for this, except donations to the project, if you wish to.
// The software is not for sale. It is freely available, always.
//
// Licensed under MIT license, if built without mongoose or GPL if built with.
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <limits.h>
#include <time.h>
#include <librustyaxe/core.h>
#include <librustyaxe/transport.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/server.events.h>
#include <librrprotocol/wire.h>
#include <librrprotocol/latency.h>
#include <rrserver/srv.send.h>

extern time_t now;

/* Server-owned protocol replies, independent of the selected transport. */
static bool ws_send_formatted(rrconn_t *client, const char *type, const char *field, const char *target, const char *format, va_list args) {
   if (!client || !format) {
      return false;
   }
   char message[HTTP_WS_MAX_MSG - 55];
   vsnprintf(message, sizeof(message), format, args);
   dict *reply = dict_new();

   if (!reply) {
      return false;
   }
   dict_add(reply, "msg.type", type);
   dict_add(reply, field, message);
   if (target && *target) {
      dict_add(reply, !strcmp(type, "error") ? "error.target" : "notice.target", target);
   }
   dict_add_ulong(reply, "msg.ts", now);
   bool sent = ws_send_dict(NULL, client, reply, WEBSOCKET_OP_TEXT);
   dict_free(reply);

   return sent;
}

bool ws_send_error(rrconn_t *client, const char *format, ...) {
   va_list args;
   va_start(args, format);
   bool sent = ws_send_formatted(client, "error", "error.msg", NULL, format, args);
   va_end(args);

   return sent;
}

bool ws_send_notice(rrconn_t *client, const char *format, ...) {
   va_list args;
   va_start(args, format);
   bool sent = ws_send_formatted(client, "notice", "notice.msg", NULL, format, args);
   va_end(args);

   return sent;
}

bool rrserver_send_target_error(rrconn_t *client, const char *target, const char *format, ...) {
   va_list args;
   va_start(args, format);
   bool sent = ws_send_formatted(client, "error", "error.msg", target, format, args);
   va_end(args);
   return sent;
}

bool rrserver_send_target_notice(rrconn_t *client, const char *target, const char *format, ...) {
   va_list args;
   va_start(args, format);
   bool sent = ws_send_formatted(client, "notice", "notice.msg", target, format, args);
   va_end(args);
   return sent;
}

bool ws_kick_client(rrconn_t *client, const char *reason) {
   if (!client || !client->active) {
      return false;
   }
   dict *reply = dict_new();

   if (reply) {
      dict_add(reply, "msg.type", "auth");
      dict_add(reply, "auth.error", reason ? reason : "Disconnected");
      dict_add_ulong(reply, "msg.ts", now);
      ws_send_dict(NULL, client, reply, WEBSOCKET_OP_TEXT);
      dict_free(reply);
   }

   /* Closing the transport queues its close event; session teardown owns removal from http_client_list and freeing the client. */
   if (!client->native_transport) {
      return false;
   }
   rr_transport_close(client->native_transport);

   return true;
}

#ifdef USE_MONGOOSE
// Broadcast a message to all WebSocket clients (using http_client_list)
void ws_broadcast(rrconn_t *sender, struct mg_str *msg_data, int data_type) {
   if (!msg_data) {
      return;
   }
   rrconn_t *current = http_client_list;
   while (current) {
      // NULL sender means it came from the server itself
      if ((current->is_ws && current->authenticated) && (current != sender)) {
         ws_send_to_cptr(sender, current, msg_data, data_type);
      }
      current = current->next;
   }
}

// Broadcast a message to all WebSocket clients with matching flags (using
// http_client_list)
void ws_broadcast_with_flags(u_int32_t flags, rrconn_t *sender, struct mg_str *msg_data, int data_type) {
   if (!msg_data) {
      return;
   }
   rrconn_t *current = http_client_list;
   while (current) {
      // NULL sender means it came from the server itself
      if (current && (current->is_ws && current->authenticated) && (current != sender)) {
         if (((flags & FLAG_STAFF) && current->user && has_priv(current->user->uid, "admin|owner")) || client_has_flag(current, flags & ~FLAG_STAFF)) {
            ws_send_to_cptr(sender, current, msg_data, data_type);
         }
      }
      current = current->next;
   }
}

void ws_broadcast_audio(rrconn_t *sender, struct mg_str *msg_data, int data_type, u_int32_t channel) {
   if (!msg_data) {
      return;
   }
   rrconn_t *current = http_client_list;
   while (current) {
      // NULL sender means it came from the server itself
      if ((current->is_ws && current->authenticated) && (current != sender)) {
         // XXX: Compare the connection's codec
         //         if (current->rx_codecs[
         //         mg_ws_send(current->conn, msg_data->buf, msg_data->len, data_type);
      }
      current = current->next;
   }
}

#endif // defined(USE_MONGOOSE)

bool send_global_alert(const char *sender, const char *data) {
   if (!data) {
      return false;
   }
   const char *escaped_msg = escape_html(data);

   dict *alert_msg = dict_new();
   dict_add(alert_msg, "msg.type", "alert");
   dict_add(alert_msg, "alert.from", sender);
   dict_add(alert_msg, "alert.msg", escaped_msg);
   dict_add_ulong(alert_msg, "alert.ts", now);

   ws_broadcast_dict(NULL, alert_msg, WEBSOCKET_OP_TEXT);
   free((char *)escaped_msg);
   dict_free(alert_msg);

   return true;
}

/* Application reliable-control backlog. Temporary socket backpressure must
 * not throw away the authenticated session, nor reorder protocol replies.
 * Limit both bytes and messages per client to avoid unbounded growth. */
#define RR_SEND_PENDING_BYTES (2u * 1024u * 1024u)
#define RR_SEND_PENDING_FRAMES 1024u
typedef struct {
   rr_transport_t *transport;
   GQueue *frames; /* GBytes with serialized wire JSON */
   size_t bytes;
} rr_send_pending_t;
static GHashTable *send_pending;

static void send_pending_free(gpointer ptr) {
   rr_send_pending_t *p = ptr;
   if (!p) return;
   g_queue_free_full(p->frames, (GDestroyNotify)g_bytes_unref);
   g_free(p);
}

static rr_send_pending_t *send_pending_lookup(rrconn_t *client) {
   return send_pending ? g_hash_table_lookup(send_pending, client) : NULL;
}

static bool send_pending_append(rrconn_t *client, const char *wire, size_t len) {
   if (!client || !client->native_transport || !wire || !len) return false;
   rr_send_pending_t *p = send_pending_lookup(client);
   if (p && p->transport != client->native_transport) {
      g_hash_table_remove(send_pending, client);
      p = NULL;
   }
   if (!p) {
      p = g_new0(rr_send_pending_t, 1);
      p->frames = g_queue_new();
      p->transport = client->native_transport;
      if (!send_pending)
         send_pending = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, send_pending_free);
      g_hash_table_insert(send_pending, client, p);
   }
   if (len > RR_SEND_PENDING_BYTES - p->bytes ||
       g_queue_get_length(p->frames) >= RR_SEND_PENDING_FRAMES) {
      Log(LOG_WARN, "rrproto.srv",
          "Reliable control backlog limit reached; rejecting message (%zu bytes, queued=%zu bytes, frames=%u)",
          len, p->bytes, g_queue_get_length(p->frames));
      return false;
   }
   g_queue_push_tail(p->frames, g_bytes_new(wire, len));
   p->bytes += len;
   if (g_queue_get_length(p->frames) == 1)
      Log(LOG_INFO, "rrproto.srv", "Transport busy; deferring reliable control reply (%zu bytes)", len);
   return true;
}

/* No borrowed rrconn_t references survive their protocol.session.closed
 * event; poll and send callbacks run on the server's owning main context. */
void rrserver_send_pending_closed(const char *event, const char *data, rrconn_t *client, void *user) {
   (void)event; (void)data; (void)user;
   if (client && send_pending) g_hash_table_remove(send_pending, client);
}

void rrserver_send_pending_poll(const char *event, const char *data, rrconn_t *client, void *user) {
   (void)event; (void)data; (void)client; (void)user;
   if (!send_pending || !g_hash_table_size(send_pending)) return;
   GHashTableIter it;
   gpointer key, value;
   g_hash_table_iter_init(&it, send_pending);
   while (g_hash_table_iter_next(&it, &key, &value)) {
      rrconn_t *dest = key;
      rr_send_pending_t *p = value;
      if (!dest->native_transport || dest->native_transport != p->transport ||
          rr_transport_state(p->transport) != RR_TRANSPORT_OPEN) {
         g_hash_table_iter_remove(&it);
         continue;
      }
      /* Bound work per reactor turn; let other authenticated sessions,
       * audio and heartbeat events run before trying more frames. */
      unsigned delivered = 0;
      bool failed = false;
      while (!g_queue_is_empty(p->frames) && delivered < 8) {
         GBytes *frame = g_queue_peek_head(p->frames);
         gsize len = 0;
         const void *wire = g_bytes_get_data(frame, &len);
         int result = rr_transport_send_message(p->transport, wire, len);
         if (result == RR_TRANSPORT_BACKPRESSURE) break;
         if (result != RR_TRANSPORT_OK) {
            Log(LOG_WARN, "rrproto.srv",
                "Deferred protocol reply failed (transport status=%d); remaining replies discarded", result);
            failed = true;
            break;
         }
         p->bytes -= len;
         g_bytes_unref(g_queue_pop_head(p->frames));
         delivered++;
      }
      if (failed) {
         g_hash_table_iter_remove(&it);
      } else if (g_queue_is_empty(p->frames)) {
         Log(LOG_DEBUG, "rrproto.srv", "Reliable control backlog drained (%u frames in last poll)", delivered);
         g_hash_table_iter_remove(&it);
      }
   }
}

/* Keep a quarter of the 256 KiB native client queue available for
 * authentication, heartbeat and other reliable control replies. No page
 * is discarded permanently: directory clients retry missing chunks. */
bool rrserver_directory_chunk_ready(rrconn_t *client) {
   if (!client || !client->native_transport ||
       rr_transport_state(client->native_transport) != RR_TRANSPORT_OPEN)
      return false;
   size_t queued = rr_transport_queued_bytes(client->native_transport);
   rr_send_pending_t *pending = send_pending_lookup(client);
   size_t deferred = pending ? pending->bytes : 0;
   if (queued > 192u * 1024u || deferred) {
      Log(LOG_INFO, "receiver.directory",
          "Pausing SDR catalog page (transport=%zu B, deferred=%zu B); client can retry missing chunks",
          queued, deferred);
      return false;
   }
   return true;
}

bool ws_send_dict(rrconn_t *sender, rrconn_t *dest, dict *d, int data_type) {
   if (d && dest && data_type == WEBSOCKET_OP_TEXT) {
      rr_server_io_t send = {.message = d};
      event_emit_binary(RR_SERVER_SEND_EVENT, dest, &send, sizeof(send));

      if (send.handled) {
         if (!send.result) {
            Log(LOG_WARN, "rrproto.srv", "Send intercepted and rejected by application handler (destination=%p, type=%s)", (void *)dest,
                dict_get(d, "msg.type", "(missing)"));
         }

         return send.result;
      }
   }

   /* Only validate and log transport facts here. Higher-level applications own presentation of errors through the server send event boundary. */
   if (!d) {
      Log(LOG_WARN, "rrproto.srv", "Send rejected: NULL message dictionary (destination=%p, frame=%d)", (void *)dest, data_type);

      return false;
   }

   if (!dest) {
      Log(LOG_WARN, "rrproto.srv", "Send rejected: no destination for message type=%s (frame=%d)", dict_get(d, "msg.type", "(missing)"), data_type);

      return false;
   }

   if (dest->native_transport && rr_transport_state(dest->native_transport) == RR_TRANSPORT_CLOSING) {
      return false; /* Already logged the reason; do not flood during teardown. */
   }
   if (!dest->native_transport || rr_transport_state(dest->native_transport) != RR_TRANSPORT_OPEN) {
      Log(LOG_WARN, "rrproto.srv", "Send rejected: destination has no active transport (destination=%p, type=%s, frame=%d)", (void *)dest,
          dict_get(d, "msg.type", "(missing)"), data_type);

      return false;
   }

   if (data_type != WEBSOCKET_OP_TEXT) {
      Log(LOG_WARN, "rrproto.srv", "Send rejected: dictionary requires TEXT frame (destination=%p, type=%s, frame=%d, expected=%d)", (void *)dest,
          dict_get(d, "msg.type", "(missing)"), data_type, WEBSOCKET_OP_TEXT);

      return false;
   }

   if (dest->server && !dest->is_ws) {
      /* Non-WebSocket transports must be handled by the embedding app above. */
      return false;
   }
   const char *jp = rr_wire_encode_peer(d, dest);

   if (!jp) {
      Log(LOG_WARN, "rrproto.srv", "Send rejected: wire serialization failed (destination=%p, type=%s)", (void *)dest, dict_get(d, "msg.type", "(missing)"));

      return false;
   }

   Log(LOG_CRAZY, "ws.proto", "Sending dict <%p> to conn <%p> (%zu bytes)", (void *)d, (void *)dest, strlen(jp));

   size_t len = strlen(jp);
   rr_send_pending_t *pending = send_pending_lookup(dest);
   /* Never let a newly generated message overtake deferred protocol data. */
   int status = pending && !g_queue_is_empty(pending->frames)
                 ? RR_TRANSPORT_BACKPRESSURE
                 : rr_transport_send_message(dest->native_transport, jp, len);
   bool sent = status == RR_TRANSPORT_OK;
   if (status == RR_TRANSPORT_BACKPRESSURE) {
      sent = send_pending_append(dest, jp, len);
      if (sent) status = RR_TRANSPORT_OK; /* Accepted for eventual delivery. */
   }

   if (!sent) {
      Log(LOG_WARN, "rrproto.srv", "Transport send failed (destination=%p, type=%s, command=%s, action=%s, status=%d, bytes=%zu, state=%d, queued=%zu)", (void *)dest,
          dict_get(d, "msg.type", "(missing)"), dict_get(d, "talk.cmd", ""), dict_get(d, "talk.action", ""),
          status, len, (int)rr_transport_state(dest->native_transport), rr_transport_queued_bytes(dest->native_transport));
      /* Failure propagates to the caller. Queue pressure never tears down a
       * healthy session. Callers can retry or abort their own operation. */
   }

   if (sent && dest->server) {
      rr_latency_sent(dest, d, mono_us());
   }
   free((void *)jp);

   return sent;
}

// Broadcast a message to all WebSocket clients (using http_client_list)
void ws_broadcast_dict(rrconn_t *sender, dict *d, int data_type) {
   if (d && data_type == WEBSOCKET_OP_TEXT) {
      rr_server_publish_t publish = {.message = d};
      event_emit_binary(RR_SERVER_PUBLISH_EVENT, sender, &publish, sizeof(publish));
   }

   if (!d) {
      return;
   }
   rrconn_t *current = http_client_list;
   while (current) {
      // NULL sender means it came from the server itself
      if ((current->is_ws && current->authenticated) && (current != sender)) {
         ws_send_dict(NULL, current, d, data_type);
      }
      current = current->next;
   }
}

// Broadcast a message to all WebSocket clients with matching flags (using
// http_client_list)
void ws_broadcast_dict_with_flags(u_int32_t flags, rrconn_t *sender, dict *d, int data_type) {
   if (!d) {
      return;
   }
   rrconn_t *current = http_client_list;
   while (current) {
      // NULL sender means it came from the server itself
      if (current && (current->is_ws && current->authenticated) && (current != sender)) {
         if (((flags & FLAG_STAFF) && current->user && has_priv(current->user->uid, "admin|owner")) || client_has_flag(current, flags & ~FLAG_STAFF)) {
            ws_send_dict(NULL, current, d, data_type);
         }
      }
      current = current->next;
   }
}
