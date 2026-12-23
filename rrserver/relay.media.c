//      This is part of rustyrig-fw. https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
/* Session-local media translation, fragmentation and proxy TX liveness. */
#include "build_config.h"
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include <rrserver/relay.h>
#include <rrserver/media.direct.h>
#include <rrserver/media.h>
#include <rrserver/supervision.h>
#include <librrprotocol/ws.mediachan.h>
#include <librrprotocol/media.health.h>
#include <librrprotocol/server.events.h>
#include <librrprotocol/auth.h>
#include <librrprotocol/objects.h>
#include <librrprotocol/wire.h>
#include <rrserver/relay.h>
#include <rrserver/link.h>
#include <rrserver/objects.h>
#include <rrserver/globalstate.h>
#include <rrserver/rig.registry.h>
#include <rrserver/rig.rooms.h>
#include <rrserver/backend.h>
#include <rrserver/database.h>
#include <rrserver/discovery.h>
extern struct GlobalState rig;
#include <rrserver/relay.internal.h>
static uint32_t rr_relay_media_sequence;
static unsigned rr_relay_media_map_count;
extern bool rrserver_roomvoice_stream_reserved(rrconn_t *, unsigned);
bool rrserver_relay_roomvoice_stream_in_use(rrconn_t *, unsigned);
struct relay_media *rr_relay_media_maps;

/* Find or allocate a session-local stream mapping within the relay limits. */
struct relay_media *rr_relay_media_map(rrconn_t *client, const char *uuid, bool create) {
   /* A remote subscribe may omit its UUID. Reject before strcmp or strlen:
    * previously this dereferenced NULL while scanning existing mappings. */
   if (!client || !uuid || !*uuid || strlen(uuid) >= sizeof(((struct relay_media *)0)->uuid))
      return NULL;
   for (struct relay_media *m = rr_relay_media_maps; m; m = m->next) {
      if (m->client == client && !strcmp(m->uuid, uuid)) {
         return m;
      }
   }

   if (!create) return NULL;
   if (rr_relay_media_map_count >= MAX_RELAY_MEDIA) {
      static gint64 last_limit_log_us;
      const gint64 at=g_get_monotonic_time();
      if (!last_limit_log_us || at-last_limit_log_us>=5*G_USEC_PER_SEC) {
         Log(LOG_WARN,"relay.media",
             "Cannot allocate media mapping for channel %s: relay map limit reached (%u/%u). "
             "Remove stale channel subscriptions or raise the relay limit.",
             uuid,rr_relay_media_map_count,(unsigned)MAX_RELAY_MEDIA);
         last_limit_log_us=at;
      }
      return NULL;
   }
   struct relay_media *m = calloc(1, sizeof(*m));

   if (!m) {
      Log(LOG_WARN,"relay.media",
          "Cannot allocate relay media map for channel %s: out of memory",uuid);
      return NULL;
   }
   m->client = client;
   snprintf(m->uuid, sizeof(m->uuid), "%s", uuid);

   for (unsigned stream = 128; stream <= UINT8_MAX; stream++) {
      bool used = false;

      for (struct relay_media *p = rr_relay_media_maps; p; p = p->next) {
         if (p->client == client && p->stream == stream) {
            used = true;
         }
      }

      if (!used && !rrserver_relay_roomvoice_stream_in_use(client, stream) &&
          !rrserver_roomvoice_stream_reserved(client, stream)) {
         m->stream = stream;
         break;
      }
   }

   if (!m->stream) {
      Log(LOG_WARN,"relay.media",
          "Cannot map relay channel %s: no free media stream ID in 128-255 for this connection; "
          "unsubscribe an unused stream",uuid);
      free(m);
      return NULL;
   }
   m->next = rr_relay_media_maps;
   rr_relay_media_maps = m;
   rr_relay_media_map_count++;

   return m;
}

bool rrserver_relay_media_stream_in_use(rrconn_t *client, unsigned stream) {
   for (struct relay_media *m = rr_relay_media_maps; m; m = m->next)
      if (m->client == client && m->stream == stream) return true;
   return false;
}

/* Check a subscribed home-side audio stream against its session and room. */
bool rrserver_relay_media_valid(rrconn_t *client, const char *uuid, unsigned stream) {
   struct relay_media *m = rr_relay_media_map(client, uuid, false);

   return m && m->subsystem == RR_BINFRAME_SUBSYS_AUDIO && m->home && m->subscribed && m->stream == stream && ws_client_in_room(client, m->room);
}

/* Room voice uses the authoritative room owner's codec and speaker slots.
 * Bind the client's wire stream to the signed catalog authority, never to
 * a client-supplied destination. Each room has a unique home-side wire ID. */
typedef struct rr_relay_roomvoice {
   struct rr_relay_roomvoice *next;
   rrconn_t *client;
   char token[sizeof(((rrconn_t *)0)->token)];
   char owner[37], room[128];
   unsigned stream; /* home websocket ID */
   unsigned owner_stream; /* authoritative owner ID */
   uint64_t frame_window;
   unsigned frame_count;
   size_t window_bytes;
} rr_relay_roomvoice_t;
static rr_relay_roomvoice_t *roomvoice_maps;
static void roomvoice_forget(rrconn_t *client, const char *owner, const char *room) {
   rr_relay_roomvoice_t **cursor = &roomvoice_maps;
   while (*cursor) {
      rr_relay_roomvoice_t *entry = *cursor;
      if ((!client || client == entry->client) &&
          (!owner || !strcmp(owner, entry->owner)) &&
          (!room || !strcasecmp(room, entry->room))) {
         *cursor = entry->next;
         free(entry);
      } else {
         cursor = &entry->next;
      }
   }
}
/* Allocate a collision-free stream on the home websocket; preserve the
 * owner's independent wire index inside signed inter-node messages. */
unsigned rrserver_relay_roomvoice_mapping(rrconn_t *client, const char *owner,
                                          const char *room, unsigned owner_stream,
                                          bool remove) {
   if (!client) return 0;
   if (remove && (!room || !*room)) {
      roomvoice_forget(client, owner, NULL);
      return 0;
   }
   if (!owner || !*owner || !room || !*room ||
       strlen(owner) >= sizeof(((rr_relay_roomvoice_t *)0)->owner) ||
       strlen(room) >= sizeof(((rr_relay_roomvoice_t *)0)->room)) return 0;
   if (remove) {
      roomvoice_forget(client, owner, room);
      return 0;
   }
   if (owner_stream < 128 || owner_stream >= 160 || !client->authenticated ||
       !ws_client_in_room(client, room)) return 0;
   rr_relay_roomvoice_t *existing = NULL;
   for (rr_relay_roomvoice_t *p = roomvoice_maps; p; p = p->next)
      if (p->client == client && !strcmp(p->owner, owner) &&
          !strcasecmp(p->room, room)) {
             existing = p;
             break;
          }
   if (existing && existing->owner_stream == owner_stream &&
       !strcmp(existing->token, client->token)) return existing->stream;
   unsigned allocated = 0;
   /* Owner's original ID is used when unoccupied, retaining the fast path. */
   for (unsigned i = 0; i <= 32; i++) {
      unsigned candidate = i ? 128 + (i - 1) : owner_stream;
      if (candidate == owner_stream && i) continue;
      if (rrserver_roomvoice_stream_reserved(client, candidate)) continue;
      bool in_use = false;
      for (rr_relay_roomvoice_t *p = roomvoice_maps; p; p = p->next)
         if (p != existing && p->client == client && p->stream == candidate) {
            in_use = true; break;
         }
      for (struct relay_media *m = rr_relay_media_maps; m && !in_use; m = m->next)
         if (m->client == client && m->stream == candidate) in_use = true;
      if (!in_use) {
         allocated = candidate;
         break;
      }
   }
   if (!allocated) {
      Log(LOG_WARN, "roomvoice.mesh",
          "Cannot attach voice room %s owner=%s: stream IDs 128-159 are occupied for this client. "
          "Disconnect unused voice streams and try again.",room,owner);
      return 0;
   }
   rr_relay_roomvoice_t *entry = existing;
   if (!entry) {
      entry = calloc(1, sizeof(*entry));
      if (!entry) {
         Log(LOG_WARN,"roomvoice.mesh",
             "Cannot attach voice room %s owner=%s: out of memory allocating stream mapping",
             room,owner);
         return 0;
      }
      entry->next = roomvoice_maps;
      roomvoice_maps = entry;
   }
   entry->client = client;
   snprintf(entry->token, sizeof(entry->token), "%s", client->token);
   snprintf(entry->owner, sizeof(entry->owner), "%s", owner);
   snprintf(entry->room, sizeof(entry->room), "%s", room);
   entry->stream = allocated;
   entry->owner_stream = owner_stream;
   return allocated;
}
bool rrserver_relay_roomvoice_stream_in_use(rrconn_t *client, unsigned stream) {
   if (!client) return false;
   for (rr_relay_roomvoice_t *p = roomvoice_maps; p; p = p->next)
      if (p->client == client && p->stream == stream &&
          !strcmp(p->token, client->token)) return true;
   return false;
}
/* Signed owner replies may contain unmodified Opus frames. The room and
 * stream must match the authenticated owner mapping before translation. */
bool rrserver_relay_roomvoice_translate_reply(rrconn_t *client,
                                              const char *owner,
                                              const char *room, dict *reply) {
   if (!client || !owner || !room || !reply) return false;
   rr_relay_roomvoice_t *entry = NULL;
   for (rr_relay_roomvoice_t *p = roomvoice_maps; p; p = p->next)
      if (p->client == client && !strcmp(p->owner, owner) &&
          !strcasecmp(p->room, room) &&
          !strcmp(p->token, client->token)) {
             entry = p;
             break;
          }
   if (!entry || !client->authenticated || !ws_client_in_room(client, room))
      return false;
   const char *encoded = dict_get(reply, "roomvoice.data", "");
   size_t encoded_size = strlen(encoded);
   if (!encoded_size || encoded_size > 5600 || encoded_size % 4) return false;
   gsize size = 0;
   uint8_t *raw = g_base64_decode(encoded, &size);
   struct rr_binframe f;
   bool valid = raw && size >= RR_BINFRAME_HDR_LEN &&
                size <= RR_BINFRAME_HDR_LEN + 4096 &&
                !rr_binframe_parse(raw, size, &f) &&
                size == RR_BINFRAME_HDR_LEN + f.len &&
                f.hdr.stream == entry->owner_stream &&
                f.hdr.direction == RR_BINFRAME_DIR_RX &&
                f.hdr.subsystem == RR_BINFRAME_SUBSYS_AUDIO;
   uint8_t *translated = NULL;
   int length = valid ? rr_binframe_frame(&translated, f.hdr.subsystem,
               f.hdr.codec, f.hdr.direction, f.hdr.vfo, f.hdr.rig,
               entry->stream, f.hdr.seq, f.hdr.ts, f.data, f.len) : -1;
   g_free(raw);
   if (length <= 0 || !translated) {
      free(translated);
      return false;
   }
   char *result = g_base64_encode(translated, (gsize)length);
   free(translated);
   if (!result) return false;
   dict_add(reply, "roomvoice.data", result);
   g_free(result);
   return true;
}
bool rrserver_relay_roomvoice_incoming(rrconn_t *client,
                                      const void *frame, size_t bytes, unsigned stream) {
   for (rr_relay_roomvoice_t *entry = roomvoice_maps; entry; entry = entry->next) {
      if (entry->client != client || entry->stream != stream) {
         continue;
      }
      /* Mapping found: never fall through to another local voice stream. */
      if (!client->authenticated || !client->user || !frame ||
          bytes < RR_BINFRAME_HDR_LEN || bytes > 4192 ||
          strcmp(entry->token, client->token) ||
          !ws_client_in_room(client, entry->room) ||
          !rrserver_relay_room_is_remote(entry->room)) {
         return true;
      }
      struct catalog *authority = rr_relay_room_catalog(entry->room);
      if (!authority || strcmp(authority->owner, entry->owner)) {
         return true;
      }
      /* Bound signing CPU and queued mesh traffic before an untrusted
       * microphone can generate arbitrary control-plane requests. */
      uint64_t at = mono_us();
      if (!entry->frame_window || at - entry->frame_window >= 1000000u) {
         entry->frame_window = at;
         entry->frame_count = 0;
         entry->window_bytes = 0;
      }
      if (++entry->frame_count > 100 || bytes > SIZE_MAX - entry->window_bytes ||
          entry->window_bytes + bytes > 262144) {
         return true;
      }
      entry->window_bytes += bytes;
      struct relay_client *origin = rr_relay_client_for(client, true);
      if (!origin) {
         return true;
      }
      struct rr_binframe original;
      if (rr_binframe_parse(frame, bytes, &original) ||
          original.hdr.stream != entry->stream ||
          original.hdr.subsystem != RR_BINFRAME_SUBSYS_AUDIO ||
          original.hdr.direction != RR_BINFRAME_DIR_TX ||
          bytes != RR_BINFRAME_HDR_LEN + original.len) return true;
      uint8_t *translated = NULL;
      int converted = rr_binframe_frame(&translated, original.hdr.subsystem,
               original.hdr.codec, original.hdr.direction, original.hdr.vfo,
               original.hdr.rig, entry->owner_stream, original.hdr.seq,
               original.hdr.ts, original.data, original.len);
      if (converted <= 0 || !translated) {
         free(translated);
         return true;
      }
      char *encoded = g_base64_encode(translated, (gsize)converted);
      free(translated);
      dict *message = dict_new();
      if (encoded && message) {
         dict_add(message, "msg.type", "roomvoice");
         dict_add(message, "roomvoice.cmd", "frame");
         dict_add(message, "roomvoice.room", entry->room);
         dict_add(message, "roomvoice.data", encoded);
         dict_add_ulong(message, "relay.deadline", time(NULL) + 2);
         if (!rr_relay_packet(entry->owner, "request", origin->id,
                              client->user->name, message)) {
            static uint64_t last_failure_log;
            if (!last_failure_log || at - last_failure_log >= 5000000u) {
               Log(LOG_WARN, "roomvoice.mesh",
                   "Dropping room voice frames: authenticated relay to %s unavailable", entry->room);
               last_failure_log = at;
            }
         }
      }
      dict_free(message);
      g_free(encoded);
      return true;
   }
   return false;
}
/* Remove matching mappings and notify subscribed clients before freeing them. */
void rr_relay_media_forget(rrconn_t *client, const char *owner, const char *room) {
   roomvoice_forget(client, owner, room);
   struct relay_media **p = &rr_relay_media_maps;
   while (*p) {
      struct relay_media *m = *p;

      if ((!client || m->client == client) && (!owner || !strcmp(m->owner, owner)) && (!room || !strcmp(m->room, room))) {
         if (m->subscribed) {
            dict *d = dict_new();

            if (d) {
               dict_add(d, "msg.type", "media");
               dict_add(d, "media.cmd", "chan-remove");
               dict_add(d, "media.chan-uuid", m->uuid);
               ws_send_dict(NULL, m->client, d, WEBSOCKET_OP_TEXT);
               dict_free(d);
            }
         }
         *p = m->next;
         free(m->frame);
         free(m);
         rr_relay_media_map_count--;
      } else {
         p = &m->next;
      }
   }
}

/* Fragment and encode a bounded media frame into link application messages. */
static bool media_packet(const char *dest, const char *kind, const char *session, const char *username, const char *uuid, const char *room,
                         const uint8_t *frame, size_t length, bool setup) {
   if (!length || length > 65535) {
      return false;
   }
   uint32_t sequence = ++rr_relay_media_sequence;

   for (size_t offset = 0; offset < length; offset += RELAY_MEDIA_CHUNK) {
      size_t size = length - offset;

      if (size > RELAY_MEDIA_CHUNK) {
         size = RELAY_MEDIA_CHUNK;
      }
      char *encoded = g_base64_encode(frame + offset, size);
      dict *d = dict_new();

      if (!d || !encoded) {
         dict_free(d);
         g_free(encoded);

         return false;
      }
      dict_add(d, "msg.type", "media");
      dict_add(d, "media.cmd", "frame");
      dict_add(d, "media.chan-uuid", uuid);
      dict_add(d, "media.room", room);
      dict_add_bool(d, "media.setup", setup);
      dict_add(d, "media.data", encoded);
      dict_add_ulong(d, "media.fragment", offset);
      dict_add_ulong(d, "media.total", length);
      dict_add_ulong(d, "media.frame-seq", sequence);
      dict_add_ulong(d, "relay.deadline", now + 2);
      bool ok = rr_relay_packet(dest, kind, session, username, d);
      dict_free(d);
      g_free(encoded);

      if (!ok) {
         return false;
      }
   }

   return true;
}

/* Validate and assemble an ordered, bounded fragment into its mapping. */
bool rr_relay_media_reassemble(struct relay_media *m, dict *d) {
   unsigned long total = dict_get_ulong(d, "media.total", 0), offset = dict_get_ulong(d, "media.fragment", 65536);
   uint32_t sequence = dict_get_ulong(d, "media.frame-seq", 0);
   const char *encoded = dict_get(d, "media.data", "");
   size_t encoded_length = strlen(encoded);

   if (!total || total > 65535 || offset >= total || offset % RELAY_MEDIA_CHUNK || encoded_length > ((RELAY_MEDIA_CHUNK + 2) / 3) * 4 || encoded_length % 4 ||
       strspn(encoded, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != encoded_length) {
      return false;
   }
   gsize size;
   uint8_t *bytes = g_base64_decode(encoded, &size);
   size_t expected = total - offset;

   if (expected > RELAY_MEDIA_CHUNK) {
      expected = RELAY_MEDIA_CHUNK;
   }

   if (size != expected) {
      g_free(bytes);

      return false;
   }

   if (!offset) {
      free(m->frame);
      m->frame = malloc(total);
      m->size = total;
      m->received = 0;
      m->sequence = sequence;
      m->started = mono_us();
      m->setup = dict_get_bool(d, "media.setup", false);
   }

   if (!m->frame || m->size != total || m->sequence != sequence || offset != m->received || m->setup != dict_get_bool(d, "media.setup", false) ||
       (uint64_t)mono_us() - m->started > (m->setup ? 1000000 : 100000)) {
      g_free(bytes);

      return false;
   }
   memcpy(m->frame + offset, bytes, size);
   m->received += size;
   g_free(bytes);

   return m->received == total;
}

/* Relay outgoing binary media through the owning client mapping. */
void rr_relay_media_outgoing(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   if (length != sizeof(rr_media_binary_t)) {
      return;
   }
   struct remote_session *remote = rr_relay_remote_for(client);

   if (!remote) {
      return;
   }
   rr_media_binary_t *io = (rr_media_binary_t *)data;

   if (io->handled) {
      return;
   }
   struct rr_binframe frame;

   if (rr_binframe_parse(io->frame, io->length, &frame)) {
      return;
   }
   unsigned id = frame.hdr.stream;

   if (!id || id > MAX_MEDIA_CHANNELS) {
      return;
   }
   struct rr_mediachan *channel = &media_channels[id - 1];

   if (!channel->uuid[0] || !media_client_in_channel_room(client, channel) ||
       !chan_id_in_array(channel->direction == RR_BINFRAME_DIR_TX ? client->tx_channels : client->rx_channels, MAX_RX_CHANNELS, id)) {
      return;
   }
   io->handled = true;
   io->result = media_packet(remote->origin, "reply", remote->id, NULL, channel->uuid, channel->room, io->frame, io->length, io->setup);
}

/* Count relayed TX activity without per-frame log floods. */
static void tx_trace(const char *stage, const char *uuid, const char *room, unsigned source, unsigned target, size_t bytes) {
   static gint64 last_log;
   static unsigned observed;
   observed++;
   gint64 at = g_get_monotonic_time();

   if (last_log && at - last_log < 5 * G_USEC_PER_SEC) {
      return;
   }
   Log(LOG_INFO, "relay.media", "TX %s: channel=%s room=%s stream=%u owner_stream=%u bytes=%zu frames_since_last=%u", stage, uuid ? uuid : "?",
       room ? room : "?", source, target, bytes, observed);
   observed = 0;
   last_log = at;
}

/* Translate and forward incoming client media for a remote owner. */
void rr_relay_media_incoming(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   if (length != sizeof(rr_media_binary_t) || rr_relay_applying || rr_relay_remote_for(client)) {
      return;
   }
   rr_media_binary_t *io = (rr_media_binary_t *)data;
   struct rr_binframe frame;

   if (rr_binframe_parse(io->frame, io->length, &frame)) {
      return;
   }

   for (struct relay_media *m = rr_relay_media_maps; m; m = m->next) {
      if (m->client != client || m->stream != frame.hdr.stream) {
         continue;
      }
      io->handled = true;

      if (!m->subscribed || m->direction != RR_BINFRAME_DIR_TX || !ws_client_in_room(client, m->room) || !client->user) {
         tx_trace("blocked (subscription/direction/room/user)", m->uuid, m->room, frame.hdr.stream, m->owner_stream, io->length);

         return;
      }
      struct relay_client *origin = rr_relay_client_for(client, false);
      uint8_t *copy = malloc(io->length);

      if (!origin || !copy) {
         free(copy);

         return;
      }
      memcpy(copy, io->frame, io->length);
      copy[11] = m->owner_stream;
      io->result = media_packet(m->owner, "request", origin->id, client->user->name, m->uuid, m->room, copy, io->length, io->setup);
      tx_trace(io->result ? "forwarded" : "forward failed", m->uuid, m->room, frame.hdr.stream, m->owner_stream, io->length);
      free(copy);

      return;
   }
}

/* Propagate authoritative remote talker changes to interested listeners. */
void rr_relay_remote_talker(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   if (length != sizeof(rr_server_talker_t)) {
      return;
   }
   rr_server_talker_t *query = (rr_server_talker_t *)data;

   if (query->client) {
      return;
   }

   for (struct remote_session *r = rr_relay_remotes; r; r = r->next) {
      if (r->client.authenticated && r->client.is_ptt) {
         query->client = &r->client;

         return;
      }
   }
}

/* Translate remote stream discovery into per-client channel mappings. */
void rr_relay_media_catalog(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   if (length != sizeof(rr_media_catalog_t)) {
      return;
   }
   const rr_media_catalog_t *change = data;

   for (struct remote_session *r = rr_relay_remotes; r; r = r->next) {
      if (!r->client.authenticated) {
         continue;
      }

      if (change->removed) {
         r->proxy_tx[change->channel - media_channels] = false;

         if (media_client_in_channel_room(&r->client, change->channel)) {
            media_send_chan_removed(&r->client, change->channel);
         }
      } else {
         for (unsigned i = 0; i < MAX_MEDIA_CHANNELS; i++) {
            if (media_channels[i].uuid[0] && media_client_in_channel_room(&r->client, &media_channels[i])) {
               media_send_available(&r->client, &media_channels[i]);
            }
         }
      }
   }
}

/* Forward producer state through the same signed session reply path as
 * subscriptions. Never broadcast it to an unrelated room or subscriber. */
void rr_relay_media_pause(const char *event, const void *data, size_t length,
                          rrconn_t *client, void *user) {
   (void)event;
   (void)client;
   (void)user;
   if (length != sizeof(rrserver_media_pause_event_t)) {
      return;
   }
   const rrserver_media_pause_event_t *state = data;
   for (struct remote_session *r = rr_relay_remotes; r; r = r->next) {
      rrserver_media_send_rx_pause(&r->client, state->channel, state->paused);
   }
}

/* Report whether relay subscriptions require a local media channel. */
void rr_relay_media_demand(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   if (length != sizeof(rr_media_demand_t)) {
      return;
   }
   rr_media_demand_t *d = (rr_media_demand_t *)data;
   unsigned id = d->channel - media_channels + 1;

   for (struct remote_session *r = rr_relay_remotes; r; r = r->next) {
      if (chan_id_in_array(d->channel->direction == RR_BINFRAME_DIR_TX ? r->client.tx_channels : r->client.rx_channels,
                           d->channel->direction == RR_BINFRAME_DIR_TX ? MAX_TX_CHANNELS : MAX_RX_CHANNELS, id) &&
          media_client_in_channel_room(&r->client, d->channel)) {
         d->interested = true;

         return;
      }
   }
}

/* Fan out a local media frame only to interested remote branches. */
void rr_relay_media_fanout(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   if (length != sizeof(rr_media_fanout_t)) {
      return;
   }
   const rr_media_fanout_t *f = data;
   unsigned id = f->channel - media_channels + 1;

   for (struct remote_session *r = rr_relay_remotes; r; r = r->next) {
      if ((f->target && f->target != &r->client) || f->exclude == &r->client ||
          !chan_id_in_array(f->channel->direction == RR_BINFRAME_DIR_TX ? r->client.tx_channels : r->client.rx_channels,
                            f->channel->direction == RR_BINFRAME_DIR_TX ? MAX_TX_CHANNELS : MAX_RX_CHANNELS, id) ||
          !media_client_in_channel_room(&r->client, f->channel)) {
         continue;
      }
      uint8_t *copy = malloc(f->length);

      if (!copy) {
         continue;
      }
      memcpy(copy, f->frame, f->length);
      struct rr_binframe parsed;

      if (rr_binframe_parse(copy, f->length, &parsed)) {
         free(copy);
         continue;
      }
      rr_binframe_pack_hdr(copy, f->length, parsed.hdr.subsystem, parsed.hdr.codec, parsed.hdr.direction, parsed.hdr.vfo, parsed.hdr.rig, parsed.hdr.stream,
                           rr_media_next_sequence(&r->client, &parsed.hdr), parsed.len, parsed.hdr.ts);
      rr_media_binary_t outgoing = {.frame = copy, .length = f->length, .setup = f->setup};
      event_emit_binary(RR_MEDIA_BINARY_EVENT, &r->client, &outgoing, sizeof(outgoing));
      free(copy);
   }
}

/* Check whether a remote session still has a matching proxy TX subscription. */
bool rr_relay_proxy_tx_subscribed(struct remote_session *r, const char *room) {
   rrconn_t *client = &r->client;

   if (!room || !client->authenticated || !client->user || !client->user->enabled || client->user->is_muted || client->user->password_change_required ||
       (client->user->password_expires && client->user->password_expires <= now)) {
      return false;
   }

   for (unsigned i = 0; i < MAX_MEDIA_CHANNELS; i++) {
      struct rr_mediachan *channel = &media_channels[i];

      if (r->proxy_tx[i] && channel->uuid[0] && channel->subsystem == RR_BINFRAME_SUBSYS_AUDIO && channel->direction == RR_BINFRAME_DIR_TX &&
          !strcmp(channel->room, room) && media_client_in_channel_room(client, channel) && chan_id_in_array(client->tx_channels, MAX_TX_CHANNELS, i + 1)) {
         return true;
      }
   }

   return false;
}

/* Room-owned watchdog duration. The backend block's flrig.ptt-max-ms
 * governs flrig rigs, with a five-minute default; other backends use
 * ptt.watchdog-ms. Never infer a live TX grant from this timeout. */
uint64_t rr_relay_proxy_tx_timeout_us(const char *room) {
   rr_server_rig_t *radio = room ? rrserver_rig_for_room(room) : NULL;
   rr_backend_t *backend = radio ? rr_server_rig_backend(radio) : NULL;
   int milliseconds = 300000;
   if (backend) {
      const char *key = backend->type && backend->type->name &&
                        !strcmp(backend->type->name, "flrig")
                        ? "flrig.ptt-max-ms" : "ptt.watchdog-ms";
      milliseconds = rr_backend_config_get_int(backend, key, 300000);
   }
   return (uint64_t)CLAMP(milliseconds, 1000, 300000) * 1000;
}

/* Check accepted-audio liveness and remaining proxy TX authority. */
bool rrserver_relay_proxy_tx_active(rrconn_t *client, const char *room, uint64_t at) {
   struct remote_session *r = rr_relay_remote_for(client);

   if (!r || !client->is_ptt || !rr_relay_proxy_tx_subscribed(r, room) || strcmp(client->ptt_room, room) || !rr_relay_cat_authorized(client, room, "ptt") ||
       !rrserver_supervision_allowed(client)) {
      return false;
   }
   uint64_t heard = r->proxy_frame > r->proxy_started ? r->proxy_frame : r->proxy_started;

   return heard && at >= heard && at - heard < rr_relay_proxy_tx_timeout_us(room);
}

/* Only frames accepted by the authoritative codec, room, permission and PTT checks keep proxy TX live. Neither control traffic nor incomplete fragments count.
 * PARITY: rustyrig-www/js/webui.audio.js:webui_append_tx_samples uses this WS path. */
void rr_relay_proxy_tx_frame(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   struct remote_session *r = rr_relay_remote_for(client);
   struct rr_binframe frame;

   if (!r || !client->is_ptt || rr_binframe_parse(data, length, &frame) || frame.hdr.subsystem != RR_BINFRAME_SUBSYS_AUDIO ||
       frame.hdr.direction != RR_BINFRAME_DIR_TX || !frame.hdr.stream || frame.hdr.stream > MAX_MEDIA_CHANNELS || !frame.len ||
       !r->proxy_tx[frame.hdr.stream - 1]) {
      return;
   }
   r->proxy_frame = mono_us();
}
