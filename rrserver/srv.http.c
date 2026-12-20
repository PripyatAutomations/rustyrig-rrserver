// librrprotocol/srv.http.c
//    This is part of rustyrig-fw.
// https://github.com/pripyatautomations/rustyrig-fw
//
// Do not pay money for this, except donations to the project, if you wish to.
// The software is not for sale. It is freely available, always.
//
// Licensed under MIT license, if built without mongoose or GPL if built with.
// Here we deal with http requests using mongoose
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <limits.h>
#include <arpa/inet.h>
#include <time.h>
#ifdef HOST_POSIX
#include <fcntl.h>
#include <errno.h>
#endif
#include <librustyaxe/core.h>
#include <librrprotocol/rrprotocol.h>
#include <librustyaxe/transport.mongoose.h>
#include <librrprotocol/server.events.h>
#include <librrprotocol/traffic.h>
#include <librrprotocol/media.health.h>
#include <librrprotocol/codecneg.h>
#include <librustyrig/audio.graph.h>
#include <rrserver/relay.h>
#include <rrserver/room.modes.h>
#include <librrprotocol/wire.h>
#include <librrprotocol/wire-version.h>
#include <librrprotocol/ws.serial.h>

extern time_t now;

// This defines a hard-coded fallback path for httpd root, if not set in config
#ifdef HOST_POSIX
#ifndef INSTALL_PREFIX
#define WWW_ROOT_FALLBACK "./www"
#define WWW_404_FALLBACK "./www/404.html"
#endif // !INSTALL_PREFIX
#else
#define WWW_ROOT_FALLBACK "fs:www/"
#define WWW_404_FALLBACK "fs:www/404.html"
#endif // HOST_POSIX.else

char www_root[PATH_MAX];
char www_fw_ver[128];
char www_headers[32768];
char www_404_path[PATH_MAX];
rrconn_t *http_client_list = NULL;

#if defined(USE_MONGOOSE)
extern struct mg_mgr mg_mgr;
extern struct mg_tls_opts tls_opts;
#endif // USE_MONGOOSE

static const char s_content_type[] = "Content-Type: ";
static const struct {
   const char *shortname;
   const char *msg;
} http_res_types[] = {{"7z", "application/x-7z-compressed\r\n"},
                      {"css", "text/css\r\n"},
                      {"htm", "text/html\r\n"},
                      {"html", "text/html\r\n"},
                      {"ico", "image/x-icon\r\n"},
                      {"js", "application/javascript\r\n"},
                      {"json", "application/json\r\n"},
                      {"jpg", "image/jpeg\r\n"},
                      {"mp3", "audio/mpeg\r\n"},
                      {"ogg", "audio/ogg\r\n"},
                      {"otf", "font/otf\r\n"},
                      {"png", "image/png\r\n"},
                      {"svg", "image/svg\r\n"},
                      {"tar", "application/x-tar\r\n"},
                      {"ttf", "font/ttf\r\n"},
                      {"txt", "text/plain\r\n"},
                      {"wasm", "application/wasm\r\n"},
                      {"webp", "image/webp\r\n"},
                      {"woff", "font/woff\r\n"},
                      {"woff2", "font/woff2\r\n"},
                      {"zip", "application/zip\r\n"},
                      {NULL, NULL}};

// Perform various checks on synthesized URLs to make sure the user isn't up to
// anything shady...
bool check_url(const char *path) {
   if (!path) {
      return true;
   }

   for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
      if (*p < 32 || *p == 127 || *p == '\\' || (*p == '.' && (p == (const unsigned char *)path || p[-1] == '/'))) {
         return true;
      }
   }

   return false;
}

// Returns HTTP Content-Type for the chosen short name (save some memory)
const char *http_content_type(const char *type) {
   if (!type) {
      return NULL;
   }

   int items = (sizeof(http_res_types) / sizeof(http_res_types[0]));

   for (int i = 0; i < items; i++) {
      // end of table marker?
      if (!http_res_types[i].shortname && !http_res_types[i].msg) {
         break;
      }

      if (!http_res_types[i].shortname || !http_res_types[i].msg) {
         continue;
      }

      // compare the short name
      if (strcasecmp(http_res_types[i].shortname, type) == 0) {
         return http_res_types[i].msg;
      }
   }

   return "text/plain\r\n";
}

#ifdef USE_MONGOOSE
// Filesystem bindings are local configuration; clients cannot escape their root
// through encoded traversal, hidden metadata, or a symlink to another directory.
static bool http_static_contained(const char *path) {
#ifdef HOST_POSIX
   char root[PATH_MAX], resolved[PATH_MAX];

   if (!realpath(www_root, root) || !realpath(path, resolved)) {
      return false;
   }
   size_t n = strlen(root);

   return !strcmp(root, "/") || (!strncmp(root, resolved, n) && (!resolved[n] || resolved[n] == '/'));
#else

   return true;
#endif
}

bool http_static(struct mg_http_message *msg, rrconn_t *cptr) {
   struct mg_http_serve_opts opts = http_opts;

   if (!msg || !cptr || !cptr->conn || !msg->uri.buf) {
      return true;
   }
   char path[4096], real_path[8192];
   int path_len = msg->uri.len < sizeof(path) ? mg_url_decode(msg->uri.buf, msg->uri.len, path, sizeof(path), 0) : -1;

   if (path_len <= 0 || (size_t)path_len >= sizeof(path) || memchr(path, '\0', (size_t)path_len) || path[0] != '/' || check_url(path)) {
      mg_http_reply(cptr->conn, 400, "Content-Type: text/plain\r\n", "Invalid path\n");

      return true;
   }

   if (!www_root[0]) {
      mg_http_reply(cptr->conn, 503, "", "Static content unavailable\n");

      return true;
   }
   int n = snprintf(real_path, sizeof(real_path), "%s%s", www_root, path);

   if (n < 0 || (size_t)n >= sizeof(real_path)) {
      mg_http_reply(cptr->conn, 400, "", "Invalid path\n");

      return true;
   }

   if (file_exists(real_path) || is_dir(real_path)) {
      if (!http_static_contained(real_path)) {
         mg_http_reply(cptr->conn, 403, "", "Forbidden\n");

         return true;
      }
   }
   // Mongoose may select these index/gzip alternatives when serving a
   // directory or compressed resource. Check those symlinks as well.
   const char *suffixes[] = {".gz", "/index.html", "/index.shtml", "/index.html.gz"};

   for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
      char candidate[8192];
      int length = snprintf(candidate, sizeof(candidate), "%s%s", real_path, suffixes[i]);

      if (length < 0 || (size_t)length >= sizeof(candidate)) {
         continue;
      }

      if (file_exists(candidate) && !http_static_contained(candidate)) {
         mg_http_reply(cptr->conn, 403, "", "Forbidden\n");

         return true;
      }
   }

   // Use Mongoose's MIME mapping and 404 handling.
   // Uploads, deletion, directory listing or SSI processing are NOT enabled by our serve options.
   mg_http_serve_dir(cptr->conn, msg, &opts);

   return true;
}

#endif /* USE_MONGOOSE: static HTTP serving */

static bool ws_handle_pong(rrconn_t *cptr, dict *d) {
   bool rv = true;

   if (!cptr || !d) {
      Log(LOG_CRAZY, "http.ws", "ws_handle_pong got cptr:<%p> dict<%p>", cptr, d);
      rv = false;
      goto cleanup;
   }
   char *ip = cptr->user_ip;
   int port = cptr->user_port;

   time_t msg_ts = dict_get_ulong(d, "msg.ts", 0);

   if (!msg_ts) {
      Log(LOG_WARN, "http.ws", "ws_handle_pong: PONG from user with no timestamp");
      rv = false;
      goto cleanup;
   } else {
      Log(LOG_CRAZY, "http.ws", "ws_handle_pong: PONG from user %s with ts:|%lu|", (*cptr->chatname ? cptr->chatname : "<UNAUTHENTICATED>"), msg_ts);
   }

   // RTT measurement: echo the monotonic ping.ts (real microseconds) back and diff it here
   long long ping_mono = dict_get_llong(d, "ping.ts", 0);
   long long current_mono = mono_us();

   if (ping_mono > 0 && ping_mono <= current_mono) {
      long long rtt_us = current_mono - ping_mono;

      if (rtt_us < 0) {
         rtt_us = 0; // shouldn't happen on a monotonic clock
      }
      long long rtt = rtt_us / 1000;
      cptr->latency_ms = rtt > INT_MAX ? INT_MAX : (int)rtt;
      last_ping_rtt_ms = rtt;
      cptr->ping_rtt_ms = rtt;
      rr_media_rtt_sample(cptr, rtt_us);
      /* Routine RTT samples already populate the connection/media health
       * state. Keep the diagnostic record available without flooding Normal. */
      Log(LOG_DEBUG, "ping", "RTT to user %s: %lld ms (%lld us) (global last_ping_rtt_ms=%lld)", cptr->chatname, rtt, rtt_us, last_ping_rtt_ms);

      // Let higher layers (audio/etc) track latency
      dict *lat = dict_new();
      dict_add_llong(lat, "latency.rtt", rtt);
      dict_add_llong(lat, "latency.rtt_us", rtt_us);
      event_emit_dict("latency", cptr, lat);
      dict_free(lat);
   }

   if (msg_ts <= 0 || msg_ts > now || now - msg_ts > HTTP_PING_TIME) {
      Log(LOG_DEBUG, "http.pong", "Late ping for cptr:<%p> from %s:%d ts: %li + %li (timeout) < now %li", cptr, ip, port, msg_ts, HTTP_PING_TIMEOUT, now);
      ws_kick_client(cptr, "Network Error: PING expired");
      rv = false;
      goto cleanup;
   } else {
      cptr->last_heard = now;
      // The pong response is valid, update the client's data
      cptr->last_ping = 0;
      cptr->ping_attempts = 0;
      Log(LOG_CRAZY, "http.pong", "Reset user %s last_heard to now:[%li] and last_ping to 0", (*cptr->chatname ? cptr->chatname : "<UNAUTHENTICATED>"), now);
   }

cleanup:

   return rv;
}

/* Private rrprotocol peer-call signaling. This does not grant media:
 * an accepted call must subsequently obtain call-scoped media attachments
 * (not the shared rig channel registry). No client-supplied from/identity. */
#ifdef HOST_POSIX
#define RR_VOICE_MAX_CALLS 32
struct voice_invite {
   rrconn_t *caller, *callee;
   char id[33];
   time_t expires;
   bool accepted;
   uint64_t window_started[2];
   unsigned window_frames[2];
};
static struct voice_invite voice_invites[RR_VOICE_MAX_CALLS];
static void voice_notify(rrconn_t *receiver, const char *cmd, const char *id, const char *other) {
   if (!receiver || !receiver->authenticated || !receiver->is_ws) {
      return;
   }
   dict *reply = dict_new();
   if (!reply) {
      return;
   }
   dict_add(reply, "msg.type", "voice");
   dict_add(reply, "voice.cmd", cmd);
   dict_add(reply, "voice.call-id", id);
   dict_add(reply, "voice.peer", other);
   if (!strcmp(cmd, "accepted")) {
      for (unsigned i = 0; i < RR_VOICE_MAX_CALLS; i++) {
         const struct voice_invite *v = &voice_invites[i];
         if (strcmp(v->id, id) || !v->accepted) {
            continue;
         }
         unsigned base = 192u + 2u * i;
         bool caller = receiver == v->caller;
         if (!caller && receiver != v->callee) {
            break;
         }
         dict_add_uint(reply, "voice.tx-stream", base + (caller ? 0u : 1u));
         dict_add_uint(reply, "voice.rx-stream", base + (caller ? 1u : 0u));
         dict_add(reply, "voice.transport", "proxy-media");
         break;
      }
   }
   ws_send_dict(NULL, receiver, reply, WEBSOCKET_OP_TEXT);
   dict_free(reply);
}
static bool voice_online(rrconn_t *c) {
   if (!c) {
      return false;
   }
   for (rrconn_t *cur = http_client_list; cur; cur = cur->next) {
      if (cur == c) {
         return c->authenticated && c->is_ws && c->user && c->user->enabled;
      }
   }
   /* The signed mesh application relay maintains synthetic owner-side
    * rrconn sessions; their identity and route are checked independently. */
   return rrserver_relay_remote_session_live(c);
}
static void voice_expire(void) {
   for (unsigned i = 0; i < RR_VOICE_MAX_CALLS; i++) {
      struct voice_invite *v = &voice_invites[i];
      if (!v->id[0]) {
         continue;
      }
      if (v->expires <= now || !voice_online(v->caller) || !voice_online(v->callee)) {
         if (voice_online(v->caller)) {
            voice_notify(v->caller, "ended", v->id, "");
         }
         if (voice_online(v->callee)) {
            voice_notify(v->callee, "ended", v->id, "");
         }
         memset(v, 0, sizeof(*v));
      }
   }
}
static bool voice_signal(rrconn_t *sender, dict *request) {
   if (!sender || !sender->authenticated || !sender->user || !sender->user->enabled) {
      return false;
   }
   voice_expire();
   const char *cmd = dict_get(request, "voice.cmd", "");
   if (!strcmp(cmd, "offer")) {
      const char *target = dict_get(request, "voice.target", "");
      if (!*target || strlen(target) > 63 || !strcasecmp(target, sender->user->name)) {
         return false;
      }
      rrconn_t *callee = NULL;
      for (rrconn_t *c = http_client_list; c; c = c->next) {
         if (c != sender && voice_online(c) && c->user && !strcasecmp(c->user->name, target)) {
            callee = c;
            break;
         }
      }
      if (!callee) {
         ws_send_error(sender, "Voice recipient is not online on this server");
         return false;
      }
      unsigned caller_pending = 0;
      for (unsigned i = 0; i < RR_VOICE_MAX_CALLS; i++) {
         struct voice_invite *v = &voice_invites[i];
         if (v->id[0] && v->caller == sender) {
            caller_pending++;
         }
         if (v->id[0] && v->caller == sender && v->callee == callee) {
            voice_notify(sender, v->accepted ? "accepted" : "ringing", v->id, target);
            return true;
         }
      }
      /* One caller cannot exhaust the global invitation pool. */
      if (caller_pending >= 2) {
         ws_send_error(sender, "Voice call offer limit reached");
         return false;
      }
      struct voice_invite *slot = NULL;
      for (unsigned i = 0; i < RR_VOICE_MAX_CALLS; i++) {
         if (!voice_invites[i].id[0]) {
            slot = &voice_invites[i];
            break;
         }
      }
      if (!slot) {
         return false;
      }
      unsigned char random[16];
      /* /dev/urandom avoids getrandom() feature-test-macro dependencies
       * while still providing unpredictable, non-reusable call IDs. */
      int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
      if (fd < 0) {
         return false;
      }
      size_t got = 0;
      while (got < sizeof(random)) {
         ssize_t count = read(fd, random + got, sizeof(random) - got);
         if (count < 0 && errno == EINTR) {
            continue;
         }
         if (count <= 0) {
            break;
         }
         got += (size_t)count;
      }
      close(fd);
      if (got != sizeof(random)) {
         return false;
      }
      for (unsigned i = 0; i < sizeof(random); i++) {
         snprintf(slot->id + i * 2, 3, "%02x", random[i]);
      }
      slot->caller = sender;
      slot->callee = callee;
      slot->expires = now + 60;
      voice_notify(sender, "ringing", slot->id, target);
      voice_notify(callee, "offer", slot->id, sender->user->name);
      return true;
   }
   const char *id = dict_get(request, "voice.call-id", "");
   if (strlen(id) != 32) {
      return false;
   }
   for (unsigned i = 0; i < RR_VOICE_MAX_CALLS; i++) {
      struct voice_invite *v = &voice_invites[i];
      if (strcmp(v->id, id)) {
         continue;
      }
      if (sender != v->caller && sender != v->callee) {
         return false;
      }
      const char *other = sender == v->caller ? v->callee->user->name : v->caller->user->name;
      if (!strcmp(cmd, "accept") && sender == v->callee) {
         v->accepted = true;
         v->expires = now + 300;
         voice_notify(v->caller, "accepted", v->id, v->callee->user->name);
         voice_notify(v->callee, "accepted", v->id, v->caller->user->name);
         /* Intentionally no media grant until the private call channel
          * registry exists. Signaling alone never opens a microphone. */
         return true;
      }
      if (!strcmp(cmd, "decline") || !strcmp(cmd, "hangup")) {
         rrconn_t *other_client = sender == v->caller ? v->callee : v->caller;
         voice_notify(other_client, !strcmp(cmd, "decline") ? "declined" : "ended", v->id, sender->user->name);
         voice_notify(sender, "ended", v->id, other);
         memset(v, 0, sizeof(*v));
         return true;
      }
      return false;
   }
   return false;
}
/* A strictly call-scoped WS media path. Stream IDs 192..255 are
 * independent of rig media channels (1..MAX_MEDIA_CHANNELS). RTP grants
 * are not yet implemented; this is the bounded proxy-media fallback. */
static bool voice_media_frame(rrconn_t *sender, const struct rr_binframe *f) {
   if (!sender || !f || !sender->authenticated || !sender->user || f->hdr.subsystem != RR_BINFRAME_SUBSYS_AUDIO || f->hdr.direction != RR_BINFRAME_DIR_TX ||
       f->hdr.vfo != RR_BINFRAME_VFO_NA || f->hdr.rig != RR_BINFRAME_RIG_NA || memcmp(f->hdr.codec, "v0s1", 4) || f->len == 0 || f->len > 640 ||
       (f->len & 1u) || f->hdr.stream < 192) {
      return false;
   }
   unsigned index = (unsigned)(f->hdr.stream - 192) / 2u;
   if (index >= RR_VOICE_MAX_CALLS) {
      return false;
   }
   struct voice_invite *v = &voice_invites[index];
   if (!v->accepted || !v->id[0] || v->expires <= now || !voice_online(v->caller) || !voice_online(v->callee)) {
      return false;
   }
   unsigned side = (unsigned)(f->hdr.stream - 192) % 2u;
   rrconn_t *source = side ? v->callee : v->caller;
   rrconn_t *recipient = side ? v->caller : v->callee;
   if (sender != source || !recipient->is_ws) {
      return false;
   }
   uint64_t at = mono_us();
   if (!v->window_started[side] || at - v->window_started[side] >= 1000000u) {
      v->window_started[side] = at;
      v->window_frames[side] = 0;
   }
   /* Cap traffic to 64 PCM frames/s (20 ms nominal) per direction. */
   if (++v->window_frames[side] > 64) {
      return false;
   }
   uint8_t *packet = NULL;
   int n = rr_binframe_frame(&packet, RR_BINFRAME_SUBSYS_AUDIO, "v0s1", RR_BINFRAME_DIR_RX, RR_BINFRAME_VFO_NA, RR_BINFRAME_RIG_NA, f->hdr.stream, f->hdr.seq,
                             at, f->data, f->len);
   if (n < 0 || !packet) {
      return false;
   }
   bool sent = false;
   if (recipient->native_transport && rr_transport_state(recipient->native_transport) == RR_TRANSPORT_OPEN) {
      size_t queued = rr_transport_queued_bytes(recipient->native_transport);
      if ((size_t)n <= 8192u && queued <= 8192u - (size_t)n) {
         sent = rr_transport_send_binary_message(recipient->native_transport, packet, (size_t)n) == RR_TRANSPORT_OK;
      }
   }
#ifdef USE_MONGOOSE
   else if (recipient->conn) {
      struct mg_str frame = {(char *)packet, (size_t)n};
      /* The shared send helper enforces the realtime 8 KB queue bound. */
      sent = ws_send_to_cptr(NULL, recipient, &frame, WEBSOCKET_OP_BINARY);
   }
#endif
   free(packet);
   if (sent) {
      v->expires = now + 300;
   }
   return sent;
}

/* Ordinary-room voice is deliberately independent of all rig/SDR media.
 * Its one-speaker floor permits a compressed payload to be fanned out
 * without a decode/re-encode cycle or ever touching rig PTT.  Stream
 * numbers 128..159 are outside both rig media (1..64) and peer calls
 * (192..255). The existing audio router never consumes these frames. */
#define RR_ROOMVOICE_ROOMS 32
#define RR_ROOMVOICE_PEERS 128
#define RR_ROOMVOICE_STREAM_FIRST 128
typedef struct {
   rrconn_t *client;
   unsigned room_index;
   char session[96], codecs[192];
   unsigned bandwidth_kbps;
   bool hq_capable;
   bool keyed;
   uint64_t keyed_at;
} rr_roomvoice_peer;
typedef struct {
   char room[128], codec[5];
   unsigned bandwidth_kbps;
   unsigned sample_rate; /* Opus decoder clock 16k or 48k. */
   uint64_t frame_window;
   unsigned frame_count;
   size_t window_bytes;
   rr_audio_graph_t *graph; /* Live clone of the room-voice graph template. */
   unsigned max_speakers, frame_rate_limit, ceiling_kbps;
} rr_roomvoice_room;
/* Immutable per-room clone of a transparent compressed-voice routing
 * topology: source -> mixer -> broadcast. Clients mix the separately
 * identified decoded streams so the server can skip transcoding. */
static bool roomvoice_graph_clone(rr_roomvoice_room *room) {
   if (!room || room->graph) {
      return false;
   }
   rr_audio_graph_t *graph = rr_audio_graph_new();
   if (!graph) {
      return false;
   }
   bool valid = rr_audio_graph_add_node(graph, "roomvoice.source", RR_AG_SOURCE) &&
                rr_audio_graph_add_node(graph, "roomvoice.mixer", RR_AG_MIXER) &&
                rr_audio_graph_add_node(graph, "roomvoice.broadcast", RR_AG_SINK) &&
                rr_audio_graph_add_link(graph, "roomvoice.source", "roomvoice.mixer", RR_AG_NORMAL) &&
                rr_audio_graph_add_link(graph, "roomvoice.mixer", "roomvoice.broadcast", RR_AG_NORMAL);
   if (!valid) {
      rr_audio_graph_free(graph);
      return false;
   }
   rr_audio_graph_set_health(graph, "roomvoice.source", RR_AG_HEALTHY);
   rr_audio_graph_set_health(graph, "roomvoice.mixer", RR_AG_HEALTHY);
   room->graph = graph;
   int sources = cfg_get_int("roomvoice.template.max-speakers", 4);
   int rate = cfg_get_int("roomvoice.template.frames-per-second", 64);
   int ceiling = cfg_get_int("roomvoice.template.bandwidth-ceiling-kbps", 8192);
   room->max_speakers = sources >= 1 && sources <= 16 ? (unsigned)sources : 4;
   room->frame_rate_limit = rate >= 10 && rate <= 100 ? (unsigned)rate : 64;
   room->ceiling_kbps = ceiling >= 24 && ceiling <= 8192 ? (unsigned)ceiling : 8192;
   return true;
}
static void roomvoice_graph_destroy(rr_roomvoice_room *room) {
   if (room && room->graph) {
      rr_audio_graph_free(room->graph);
      room->graph = NULL;
   }
}
static bool roomvoice_media_frame(rrconn_t *sender, const struct rr_binframe *frame);
static rr_roomvoice_peer roomvoice_peers[RR_ROOMVOICE_PEERS];
static rr_roomvoice_room roomvoice_rooms[RR_ROOMVOICE_ROOMS];

/* Home-side relay stream allocator must not reuse a local room slot already
 * occupied by this websocket session. */
bool rrserver_roomvoice_stream_reserved(rrconn_t *client, unsigned stream) {
   if (!client || stream < RR_ROOMVOICE_STREAM_FIRST ||
       stream >= RR_ROOMVOICE_STREAM_FIRST + RR_ROOMVOICE_ROOMS) return false;
   unsigned index = stream - RR_ROOMVOICE_STREAM_FIRST;
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; i++) {
      rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (peer->client == client && peer->room_index == index &&
          !strcmp(peer->session, client->token) && roomvoice_rooms[index].room[0])
         return true;
   }
   return false;
}

static bool roomvoice_allowed_room(const char *room) {
   if (!room || !ws_room_name_valid(room) || (*room != '#' && *room != '&')) {
      return false;
   }
   if (!strncasecmp(room, "#sdr-", 5) || ws_room_rig_base(room) ||
       ws_room_rig_namespace(room) || ws_room_vfo_mask(room)) {
      return false;
   }
   /* Receiver namespaces can exist under a site name before a VFO
    * descriptor arrives. Never enable room voice in those reserved rooms. */
   for (const char *part = room; *part; ++part) {
      if (!strncasecmp(part, "-sdr", 4)) {
         return false;
      }
   }
   return true;
}
static bool roomvoice_peer_live(const rr_roomvoice_peer *peer) {
   return peer->client && voice_online(peer->client) &&
          !strcmp(peer->session, peer->client->token) &&
          peer->room_index < RR_ROOMVOICE_ROOMS &&
          roomvoice_rooms[peer->room_index].room[0] &&
          roomvoice_allowed_room(roomvoice_rooms[peer->room_index].room) &&
          ws_client_in_room(peer->client, roomvoice_rooms[peer->room_index].room);
}
/* A room can relay several Opus speakers without decoding or recompressing:
 * each speaker has a distinct receiver-side decoder/mixer input. */
static unsigned roomvoice_active_count(unsigned index) {
   unsigned count = 0;
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      const rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (peer->client && peer->room_index == index && peer->keyed &&
          roomvoice_peer_live(peer) &&
          rrserver_room_may_speak(roomvoice_rooms[index].room, peer->client)) {
         count++;
      }
   }
   return count;
}
static unsigned roomvoice_max_speakers(const rr_roomvoice_room *room) {
   return room && room->max_speakers ? room->max_speakers : 4;
}
static void roomvoice_floor_reset(unsigned index) {
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (peer->client && peer->room_index == index) {
         peer->keyed = false;
         peer->keyed_at = 0;
      }
   }
}
static void roomvoice_notify(rrconn_t *peer, const rr_roomvoice_room *room,
                             unsigned index, const char *cmd, const char *reason) {
   if (!voice_online(peer)) {
      return;
   }
   dict *d = dict_new();
   if (!d) {
      return;
   }
   dict_add(d, "msg.type", "roomvoice");
   dict_add(d, "roomvoice.cmd", cmd);
   dict_add(d, "roomvoice.room", room->room);
   dict_add(d, "roomvoice.codec", room->codec);
   dict_add_bool(d, "roomvoice.hq-requested",
                 rrserver_room_high_quality(room->room));
   dict_add_uint(d, "roomvoice.sample-rate",
                 room->sample_rate ? room->sample_rate : 16000u);
   dict_add_uint(d, "roomvoice.stream", RR_ROOMVOICE_STREAM_FIRST + index);
   unsigned speakers = roomvoice_active_count(index);
   unsigned per_speaker = room->bandwidth_kbps / (speakers ? speakers : 1u);
   dict_add_uint(d, "roomvoice.bandwidth-kbps", per_speaker);
   dict_add_uint(d, "roomvoice.speakers", speakers);
   bool keyed = false;
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      const rr_roomvoice_peer *p = &roomvoice_peers[i];
      if (p->client == peer && p->room_index == index && roomvoice_peer_live(p)) {
         keyed = p->keyed;
         break;
      }
   }
   dict_add_bool(d, "roomvoice.talk", keyed);
   if (reason) {
      dict_add(d, "roomvoice.reason", reason);
   }
   ws_send_dict(NULL, peer, d, WEBSOCKET_OP_TEXT);
   dict_free(d);
}
static void roomvoice_broadcast(unsigned index, const char *cmd, const char *reason) {
   rr_roomvoice_room *room = &roomvoice_rooms[index];
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (peer->client && peer->room_index == index && roomvoice_peer_live(peer)) {
         roomvoice_notify(peer->client, room, index, cmd, reason);
      }
   }
}
/* Release one decoder track for every listener when its source leaves.
 * No speaker identity comes from a client-supplied media packet. */
static void roomvoice_speaker_left(unsigned index, unsigned speaker) {
   if (index >= RR_ROOMVOICE_ROOMS || !speaker || speaker > RR_ROOMVOICE_PEERS) {
      return;
   }
   rr_roomvoice_room *room = &roomvoice_rooms[index];
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (!peer->client || peer->room_index != index || !roomvoice_peer_live(peer)) {
         continue;
      }
      dict *d = dict_new();
      if (!d) {
         continue;
      }
      dict_add(d, "msg.type", "roomvoice");
      dict_add(d, "roomvoice.cmd", "speaker-left");
      dict_add(d, "roomvoice.room", room->room);
      dict_add_uint(d, "roomvoice.stream", RR_ROOMVOICE_STREAM_FIRST + index);
      dict_add_uint(d, "roomvoice.speaker", speaker);
      ws_send_dict(NULL, peer->client, d, WEBSOCKET_OP_TEXT);
      dict_free(d);
   }
}
/* Recalculate from real joined peers AND the server's configured encoders.
 * No unknown/test/PCM codec is eligible; a failed intersection disables TX. */
static void roomvoice_recompute(unsigned index, const char *reason) {
   rr_roomvoice_room *room = &roomvoice_rooms[index];
   if (!room->room[0]) {
      return;
   }
   rr_room_voice_peer_t common[RR_ROOMVOICE_PEERS + 1];
   unsigned count = 0;
   const char *configured = cfg_get_exp("codecs.allowed");
   if (!configured || !*configured) {
      free((void *)configured);
      room->codec[0] = '\0';
      roomvoice_floor_reset(index);
      roomvoice_broadcast(index, "changed", "No configured compressed room codec");
      return;
   }
   common[count++] = (rr_room_voice_peer_t){.codecs = configured, .bandwidth_kbps = room->ceiling_kbps ? room->ceiling_kbps : 8192};
   bool all_hq = true;
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (peer->client && peer->room_index == index && roomvoice_peer_live(peer)) {
         all_hq &= peer->hq_capable;
         common[count++] = (rr_room_voice_peer_t){
            .codecs = peer->codecs, .bandwidth_kbps = peer->bandwidth_kbps
         };
      }
   }
   rr_room_voice_choice_t selection;
   bool available = count > 1 && rr_room_voice_select(common, count, room->codec, &selection);
   free((void *)configured);
   if (!available) {
      room->codec[0] = '\0';
      roomvoice_floor_reset(index);
      room->bandwidth_kbps = 0;
      roomvoice_broadcast(index, "changed", "No mutually supported compressed codec; voice muted");
      return;
   }
   unsigned rate = rrserver_room_high_quality(room->room) &&
                   all_hq && !strcmp(selection.codec, "opus") &&
                   selection.bandwidth_kbps >= 96 ? 48000u : 16000u;
   if (selection.changed || room->bandwidth_kbps != selection.bandwidth_kbps ||
       room->sample_rate != rate) {
      /* A codec, clock, or bitrate change invalidates all old frames.
       * Reset room PTT before advertising the new common format. */
      roomvoice_floor_reset(index);
      memcpy(room->codec, selection.codec, sizeof(room->codec));
      room->bandwidth_kbps = selection.bandwidth_kbps;
      room->sample_rate = rate;
      roomvoice_broadcast(index, "changed", reason ? reason : "Room codec or bandwidth changed");
   }
}
/* A +H/-H transition must renegotiate active listeners, not only the
 * catalog. Never preserve a keyed microphone across a sample-clock change. */
void rrserver_roomvoice_mode_changed(const char *name) {
   if (!name) return;
   for (unsigned i = 0; i < RR_ROOMVOICE_ROOMS; ++i) {
      if (roomvoice_rooms[i].room[0] &&
          !strcasecmp(roomvoice_rooms[i].room, name)) {
         roomvoice_recompute(i, "Room +H audio quality preference changed");
         roomvoice_broadcast(i, "status", "Room audio quality policy updated");
      }
   }
}
/* MODE +m/-v/-o can revoke speech instantly, including for an
 * already-keyed speaker. Do not wait for the periodic PTT timeout poll. */
void rrserver_roomvoice_permissions_changed(const char *name) {
   if (!name) {
      return;
   }
   for (unsigned i = 0; i < RR_ROOMVOICE_ROOMS; ++i) {
      rr_roomvoice_room *room = &roomvoice_rooms[i];
      if (!room->room[0] || strcasecmp(room->room, name)) {
         continue;
      }
      bool revoked = false;
      for (unsigned j = 0; j < RR_ROOMVOICE_PEERS; ++j) {
         rr_roomvoice_peer *peer = &roomvoice_peers[j];
         if (!peer->client || peer->room_index != i || !peer->keyed ||
             rrserver_room_may_speak(room->room, peer->client)) {
            continue;
         }
         peer->keyed = false;
         peer->keyed_at = 0;
         roomvoice_speaker_left(i, j + 1);
         revoked = true;
      }
      if (revoked) {
         roomvoice_broadcast(i, "status",
            "Room moderation/voice privilege changed; microphone released");
      }
   }
}
static void roomvoice_cleanup(void) {
   bool dirty[RR_ROOMVOICE_ROOMS] = {0};
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (peer->client && !roomvoice_peer_live(peer)) {
         unsigned index = peer->room_index;
         memset(peer, 0, sizeof(*peer));
         roomvoice_speaker_left(index, i + 1);
         dirty[index] = true;
      }
   }
   for (unsigned i = 0; i < RR_ROOMVOICE_ROOMS; ++i) {
      if (!dirty[i]) {
         continue;
      }
      bool occupied = false;
      for (unsigned j = 0; j < RR_ROOMVOICE_PEERS; ++j) {
         occupied |= roomvoice_peers[j].client && roomvoice_peers[j].room_index == i;
      }
      if (occupied) {
         roomvoice_recompute(i, "Participant left; recalculated common codec");
         roomvoice_broadcast(i, "status", "Room membership changed");
      } else {
         roomvoice_graph_destroy(&roomvoice_rooms[i]);
         memset(&roomvoice_rooms[i], 0, sizeof(roomvoice_rooms[i]));
      }
   }
}
static bool roomvoice_signal(rrconn_t *client, dict *request) {
   if (!voice_online(client)) {
      return false;
   }
   roomvoice_cleanup();
   const char *cmd = dict_get(request, "roomvoice.cmd", "");
   const char *name = dict_get(request, "roomvoice.room", "");
   if (!roomvoice_allowed_room(name) || !ws_client_in_room(client, name)) {
      ws_send_error(client, "Room voice requires membership in a non-rig/non-SDR room");
      return false;
   }
   /* The home server may know the room from an authenticated mesh JOIN,
    * but only the catalog owner may allocate a room voice graph. A local
    * second mixer would silently split the same room across nodes. */
   if (rrserver_relay_room_is_remote(name)) {
      ws_send_error(client, "Room voice owner mismatch: request must be relayed to authoritative node");
      return false;
   }
   unsigned index = RR_ROOMVOICE_ROOMS;
   for (unsigned i = 0; i < RR_ROOMVOICE_ROOMS; ++i) {
      if (roomvoice_rooms[i].room[0] && !strcasecmp(roomvoice_rooms[i].room, name)) {
         index = i;
         break;
      }
   }
   rr_roomvoice_peer *membership = NULL;
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      if (roomvoice_peers[i].client == client &&
          roomvoice_peers[i].room_index == index &&
          !strcmp(roomvoice_peers[i].session, client->token)) {
         membership = &roomvoice_peers[i];
         break;
      }
   }
   if (!strcmp(cmd, "join")) {
      /* Each room maintains an independent membership and voice floor. */
      const char *codecs = dict_get(request, "roomvoice.codecs", "");
      unsigned kbps = dict_get_uint(request, "roomvoice.bandwidth-kbps", 0);
      if (!*codecs || strlen(codecs) >= sizeof(roomvoice_peers[0].codecs) ||
          kbps < 24 || kbps > 8192) {
         ws_send_error(client, "Room voice needs explicit codec capabilities and bandwidth (24..8192 kbps)");
         return false;
      }
      if (client->media_codecs[0]) {
         /* A room cannot claim support for a codec omitted from media.capab. */
         char *intersection = codec_filter_common(codecs, client->media_codecs);
         bool identical = intersection && !strcmp(intersection, codecs);
         free(intersection);
         if (!identical) {
            ws_send_error(client, "Room codec list must be a subset of negotiated media capabilities");
            return false;
         }
      }
      if (index == RR_ROOMVOICE_ROOMS) {
         for (unsigned i = 0; i < RR_ROOMVOICE_ROOMS; ++i) {
            if (!roomvoice_rooms[i].room[0] &&
                !rrserver_relay_roomvoice_stream_in_use(client, RR_ROOMVOICE_STREAM_FIRST + i) &&
                !rrserver_relay_media_stream_in_use(client, RR_ROOMVOICE_STREAM_FIRST + i)) {
               index = i;
               break;
            }
         }
      }
      if (index == RR_ROOMVOICE_ROOMS) {
         ws_send_error(client, "Room voice limit reached or wire stream is occupied");
         return false;
      }
      if (rrserver_relay_roomvoice_stream_in_use(client, RR_ROOMVOICE_STREAM_FIRST + index) ||
          rrserver_relay_media_stream_in_use(client, RR_ROOMVOICE_STREAM_FIRST + index)) {
         ws_send_error(client, "Room voice stream conflicts with an existing remote room");
         return false;
      }
      if (!membership) {
         for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
            if (!roomvoice_peers[i].client) {
               membership = &roomvoice_peers[i];
               break;
            }
         }
      }
      if (!membership) {
         ws_send_error(client, "Room voice participant limit reached");
         return false;
      }
      /* Validate the proposed member before mutating an established room.
       * If there is no common codec, existing listeners keep their format. */
      rr_room_voice_peer_t peers[RR_ROOMVOICE_PEERS + 2];
      unsigned count = 0;
      const char *server_codecs = cfg_get_exp("codecs.allowed");
      peers[count++] = (rr_room_voice_peer_t){.codecs = server_codecs, .bandwidth_kbps = 8192};
      for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
         rr_roomvoice_peer *p = &roomvoice_peers[i];
         if (p != membership && p->client && p->room_index == index && roomvoice_peer_live(p)) {
            peers[count++] = (rr_room_voice_peer_t){.codecs = p->codecs, .bandwidth_kbps = p->bandwidth_kbps};
         }
      }
      peers[count++] = (rr_room_voice_peer_t){.codecs = codecs, .bandwidth_kbps = kbps};
      rr_room_voice_choice_t selection;
      bool compatible = rr_room_voice_select(peers, count, roomvoice_rooms[index].codec, &selection);
      free((void *)server_codecs);
      if (!compatible) {
         ws_send_error(client, "No shared compressed voice codec at the requested bandwidth");
         return false;
      }
      if (!roomvoice_rooms[index].room[0]) {
         if (!roomvoice_graph_clone(&roomvoice_rooms[index])) {
            ws_send_error(client, "Could not instantiate room voice mixer template");
            return false;
         }
         snprintf(roomvoice_rooms[index].room, sizeof(roomvoice_rooms[index].room), "%s", name);
      }
      membership->client = client;
      membership->room_index = index;
      snprintf(membership->session, sizeof(membership->session), "%s", client->token);
      snprintf(membership->codecs, sizeof(membership->codecs), "%s", codecs);
      membership->bandwidth_kbps = kbps;
      /* Legacy clients never opt into 48 kHz, so joining one safely
       * renegotiates the room back to the 16 kHz Opus clock. */
      membership->hq_capable = dict_get_bool(request, "roomvoice.hq-capable", false);
      roomvoice_recompute(index, "Participant joined; voice format renegotiated");
      roomvoice_notify(client, &roomvoice_rooms[index], index, "joined", NULL);
      return true;
   }
   if (!membership || index == RR_ROOMVOICE_ROOMS) {
      ws_send_error(client, "Join room voice before using its PTT");
      return false;
   }
   rr_roomvoice_room *room = &roomvoice_rooms[index];
   if (!strcmp(cmd, "frame")) {
      /* Audio frames over mesh travel inside the signed owner-directed
       * application envelope. Direct users must use bounded binary WS. */
      if (!rrserver_relay_remote_session_live(client)) {
         return false;
      }
      const char *encoded = dict_get(request, "roomvoice.data", "");
      size_t chars = strlen(encoded);
      if (!chars || chars > 5600 || chars % 4 ||
          strspn(encoded, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != chars) {
         return false;
      }
      gsize length = 0;
      uint8_t *packet = g_base64_decode(encoded, &length);
      struct rr_binframe frame;
      bool valid = packet && length >= RR_BINFRAME_HDR_LEN &&
                   length <= RR_BINFRAME_HDR_LEN + 4095 &&
                   !rr_binframe_parse(packet, length, &frame) &&
                   length == RR_BINFRAME_HDR_LEN + frame.len &&
                   frame.hdr.stream == RR_ROOMVOICE_STREAM_FIRST + index &&
                   frame.hdr.direction == RR_BINFRAME_DIR_TX;
      bool sent = valid && roomvoice_media_frame(client, &frame);
      g_free(packet);
      return sent;
   }
   if (!strcmp(cmd, "leave")) {
      bool was_speaker = membership->keyed;
      roomvoice_notify(client, room, index, "left", NULL);
      unsigned speaker = (unsigned)(membership - roomvoice_peers) + 1;
      memset(membership, 0, sizeof(*membership));
      roomvoice_speaker_left(index, speaker);
      roomvoice_cleanup();
      bool occupied = false;
      for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
         occupied |= roomvoice_peers[i].client && roomvoice_peers[i].room_index == index;
      }
      if (occupied) {
         roomvoice_recompute(index, "Participant left; voice codec upgraded if possible");
         roomvoice_broadcast(index, "status", was_speaker ? "Room PTT released" : "Participant left");
      } else {
         roomvoice_graph_destroy(room);
         memset(room, 0, sizeof(*room));
      }
      return true;
   }
   if (!strcmp(cmd, "talk")) {
      bool keyed = dict_get_bool(request, "roomvoice.talk", false);
      unsigned speakers = roomvoice_active_count(index);
      if (keyed && !rrserver_room_may_speak(name, client)) {
         ws_send_error(client, "Room is moderated (+m); +v or +o voice privilege required");
         return false;
      }
      if (keyed && (!room->codec[0] || (!membership->keyed &&
           (speakers >= roomvoice_max_speakers(room) ||
            (speakers + 1) * 24u > room->bandwidth_kbps)))) {
         ws_send_error(client, "Room voice is full or lacks shared voice bandwidth");
         return false;
      }
      if (!keyed && !membership->keyed) {
         return true; /* Duplicate release is harmless. */
      }
      membership->keyed = keyed;
      membership->keyed_at = keyed ? mono_us() : 0;
      if (!keyed) {
         roomvoice_speaker_left(index, (unsigned)(membership - roomvoice_peers) + 1);
      }
      roomvoice_broadcast(index, "status", keyed ? "Room voice microphone active" : "Room voice microphone released");
      return true;
   }
   if (!strcmp(cmd, "status")) {
      roomvoice_notify(client, room, index, "status", NULL);
      return true;
   }
   return false;
}
/* Expire vanished room members even without another join/leave request.
 * Room voice must never retain a stuck microphone floor indefinitely. */
void rrserver_roomvoice_poll(const char *event, const char *payload,
                             rrconn_t *client, void *user) {
   (void)event; (void)payload; (void)client; (void)user;
   static uint64_t last_poll;
   uint64_t at = mono_us();
   if (last_poll && at >= last_poll && at - last_poll < 1000000u) {
      return;
   }
   last_poll = at;
   roomvoice_cleanup();
   int configured = cfg_get_int("roomvoice.max-ptt-seconds", 180);
   unsigned timeout = configured > 0 && configured <= 1800 ? (unsigned)configured : 180u;
   for (unsigned i = 0; i < RR_ROOMVOICE_ROOMS; ++i) {
      rr_roomvoice_room *room = &roomvoice_rooms[i];
      bool expired = false;
      for (unsigned p = 0; p < RR_ROOMVOICE_PEERS; ++p) {
         rr_roomvoice_peer *peer = &roomvoice_peers[p];
         if (peer->client && peer->room_index == i && peer->keyed &&
             (!rrserver_room_may_speak(room->room, peer->client) ||
              (peer->keyed_at && at >= peer->keyed_at &&
               at - peer->keyed_at > (uint64_t)timeout * 1000000u))) {
            peer->keyed = false;
            peer->keyed_at = 0;
            roomvoice_speaker_left(i, p + 1);
            expired = true;
         }
      }
      if (expired) {
         roomvoice_broadcast(i, "status", "Room microphone time limit reached");
      }
   }
}
static bool roomvoice_media_frame(rrconn_t *sender, const struct rr_binframe *frame) {
   if (!voice_online(sender) || !frame || frame->hdr.subsystem != RR_BINFRAME_SUBSYS_AUDIO ||
       frame->hdr.direction != RR_BINFRAME_DIR_TX || frame->hdr.vfo != RR_BINFRAME_VFO_NA ||
       frame->hdr.rig != RR_BINFRAME_RIG_NA || frame->hdr.stream < RR_ROOMVOICE_STREAM_FIRST ||
       frame->hdr.stream >= RR_ROOMVOICE_STREAM_FIRST + RR_ROOMVOICE_ROOMS ||
       !frame->len || frame->len > 4095) {
      return false;
   }
   unsigned index = frame->hdr.stream - RR_ROOMVOICE_STREAM_FIRST;
   rr_roomvoice_room *room = &roomvoice_rooms[index];
   if (!room->room[0] || !room->codec[0] || !room->graph ||
       !rr_audio_graph_input(room->graph, "roomvoice.broadcast") ||
       memcmp(frame->hdr.codec, room->codec, 4) ||
       !ws_client_in_room(sender, room->room)) {
      return false;
   }
   /* A stale or reused connection must not inherit an earlier PTT grant. */
   unsigned speaker_id = 0;
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      const rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (peer->client == sender && peer->room_index == index &&
          peer->keyed && roomvoice_peer_live(peer) &&
          rrserver_room_may_speak(room->room, sender)) {
         speaker_id = i + 1;
         break;
      }
   }
   if (!speaker_id) {
      return false;
   }
   uint64_t at = mono_us();
   if (!room->frame_window || at - room->frame_window >= 1000000u) {
      room->frame_window = at;
      room->frame_count = 0;
      room->window_bytes = 0;
   }
   /* Respect the slowest participant's declared bitrate as well as FPS. */
   if (++room->frame_count > room->frame_rate_limit * roomvoice_max_speakers(room) ||
       frame->len > SIZE_MAX - room->window_bytes ||
       (room->window_bytes + frame->len) * 8u >
          (size_t)room->bandwidth_kbps * 1000u) {
      return false;
   }
   room->window_bytes += frame->len;
   /* One-byte speaker identity multiplexes compressed, unmodified Opus.
    * Receivers each own a decoder and connect it to their local room mixer.
    * Never forward the sending microphone back to its own speaker. */
   uint8_t payload[4097];
   size_t encoded_length = 0;
   if (!rr_room_voice_payload_wrap(payload, sizeof(payload), speaker_id,
                                   frame->data, frame->len, &encoded_length)) {
      return false;
   }
   uint8_t *packet = NULL;
   int n = rr_binframe_frame(&packet, RR_BINFRAME_SUBSYS_AUDIO, room->codec,
                            RR_BINFRAME_DIR_RX, RR_BINFRAME_VFO_NA, RR_BINFRAME_RIG_NA,
                            frame->hdr.stream, frame->hdr.seq, at, payload, encoded_length);
   if (n < 0 || !packet) {
      return false;
   }
   bool delivered = false;
   for (unsigned i = 0; i < RR_ROOMVOICE_PEERS; ++i) {
      rr_roomvoice_peer *peer = &roomvoice_peers[i];
      if (!peer->client || peer->client == sender || peer->room_index != index ||
          !roomvoice_peer_live(peer)) {
         continue;
      }
      rrconn_t *target = peer->client;
      if (rrserver_relay_remote_session_live(target)) {
         /* Synthetic mesh recipient: the server sends the very same
          * compressed framed packet via a signed relay reply. */
         char *encoded = g_base64_encode(packet, (gsize)n);
         dict *message = dict_new();
         if (encoded && message) {
            dict_add(message, "msg.type", "roomvoice");
            dict_add(message, "roomvoice.cmd", "frame");
            dict_add(message, "roomvoice.room", room->room);
            dict_add(message, "roomvoice.data", encoded);
            delivered |= ws_send_dict(NULL, target, message, WEBSOCKET_OP_TEXT);
         }
         dict_free(message);
         g_free(encoded);
      } else if (target->native_transport && rr_transport_state(target->native_transport) == RR_TRANSPORT_OPEN) {
         size_t queued = rr_transport_queued_bytes(target->native_transport);
         if ((size_t)n <= 8192u && queued <= 8192u - (size_t)n) {
            delivered |= rr_transport_send_binary_message(target->native_transport, packet,
                                                           (size_t)n) == RR_TRANSPORT_OK;
         }
      }
#ifdef USE_MONGOOSE
      else if (target->conn) {
         struct mg_str bytes = {(char *)packet, (size_t)n};
         delivered |= ws_send_to_cptr(NULL, target, &bytes, WEBSOCKET_OP_BINARY);
      }
#endif
   }
   free(packet);
   return delivered;
}
#endif

//
// Handle a TEXT ws message
//
bool ws_process_dict(rrconn_t *cptr, dict *d) {
   bool result = false;
   bool ping_pong = false; // ping?/pong! message?
   const char *msg_type = dict_get(d, "msg.type", NULL);
   time_t msg_ts = dict_get_ulong(d, "msg.ts", 0);

   if (!msg_type) {
      // Old protocol
      Log(LOG_CRIT, "rrproto.core", "ws_txtframe_process: msg_type unset!");
      ws_send_error(cptr, "Invalid command: <missing msg.type>");

      return false;
   }

   if (!ws_auth_refresh(cptr)) {
      ws_send_error(cptr, "Account database unavailable; try again later");

      return false;
   }

   if (cptr->authenticated && cptr->user && cptr->user->password_expires > 0 && cptr->user->password_expires <= now) {
      ws_kick_client(cptr, "Password expired; ask an administrator to reset it");

      return false;
   }

   if (cptr->authenticated && cptr->user && cptr->user->password_change_required) {
      const char *command = dict_get(d, "talk.cmd", "");
      const char *tail = dict_get(d, "talk.data", "");
      bool password_change = !strcasecmp(msg_type, "talk") && !strcasecmp(command, "user") && !strncasecmp(tail, "pass ", 5);

      if (!password_change && strcasecmp(msg_type, "auth") && strcasecmp(msg_type, "pong") && strcasecmp(msg_type, "hello")) {
         ws_send_error(cptr, "Password change required: /user pass %s <new-password>", cptr->user->name);

         return false;
      }

      if (password_change) {
         // Even staff with a temporary password may only change their own password.
         char target[128];

         if (sscanf(tail + 5, "%127s", target) != 1 || strcasecmp(target, cptr->user->name)) {
            ws_send_error(cptr, "Change your own password before using other commands");

            return false;
         }
      }
   }

   // Unauthenticated clients may only send auth commands (login/pass), pong
   // (in reply to the server's own keep-alive pings) and hello (client
   // version negotiation on connect). Everything else - including client
   // pings, which are an easy DoS/amplification vector - is denied.
   // PARITY: rustyrig-www/js/webui.js (send_ping / webui.auth.js login flow)
   if (!cptr->authenticated && strcasecmp(msg_type, "auth") != 0 && strcasecmp(msg_type, "pong") != 0 && strcasecmp(msg_type, "hello") != 0 &&
       strcasecmp(msg_type, "cap") != 0) {
      Log(LOG_AUDIT, "auth", "Denied %s from unauthenticated client %s on cptr:<%p> from %s:%d", msg_type,
          (cptr->chatname[0] != '\0' ? cptr->chatname : "(unknown)"), cptr, cptr->user_ip, cptr->user_port);

      // Don't reply to ping at all (no amplification); tell the client
      // why anything else was rejected.
      if (strcasecmp(msg_type, "ping") != 0) {
         ws_send_error(cptr, "Not authenticated");
      }
      goto cleanup;
   }

   rr_server_io_t route = {.message = d};
   event_emit_binary(RR_SERVER_ROUTE_EVENT, cptr, &route, sizeof(route));
   if (!strcmp(msg_type, "receiver-directory")) {
      Log(route.handled ? LOG_INFO : LOG_WARN, "receiver.directory",
          "Directory request received: provider=%.40s command=%.24s page=%u handled=%s result=%s",
          dict_get(d, "directory.provider", "kiwi"), dict_get(d, "directory.cmd", ""),
          (unsigned)dict_get_int(d, "directory.page", 0), route.handled ? "yes" : "no", route.result ? "yes" : "no");
   }

   if (route.handled) {
      return route.result;
   }

   if (!strcmp(msg_type, "receiver-directory")) {
      /* A failed directory cache initialization leaves no registered
       * handler. Return a terminal, provider-scoped response instead of
       * "Invalid command", which caused the client to retry in bursts. */
      dict *unavailable = dict_new();
      if (unavailable) {
         dict_add(unavailable, "msg.type", "receiver-directory");
         dict_add(unavailable, "directory.cmd", "unavailable");
         dict_add(unavailable, "directory.provider", dict_get(d, "directory.provider", "kiwi"));
         dict_add(unavailable, "directory.request", dict_get(d, "directory.request", ""));
         dict_add(unavailable, "directory.error", "Receiver directory provider unavailable on this server; check receiver.directory logs");
         ws_send_dict(NULL, cptr, unavailable, WEBSOCKET_OP_TEXT);
         dict_free(unavailable);
      }
      return true;
   }

   if (!strcmp(msg_type, "cap")) {
      const char *cmd = dict_get(d, "cap.cmd", "");
      const char *requested = dict_get(d, "cap.features", "");
      dict *answer = dict_new();

      if (!answer) {
         goto cleanup;
      }
      dict_add(answer, "msg.type", "cap");
      dict_add_int(answer, "cap.version", RR_PROTOCOL_VERSION);
      bool accepted = false;

      if (!strcmp(cmd, "ls")) {
         dict_add(answer, "cap.cmd", "ls");
         dict_add(answer, "cap.features", RR_WIRE_BASE_FEATURES " " RR_WIRE_OPTIONAL_FEATURE " " RR_WIRE_INVENTORY_DELTA_FEATURE " " RR_WIRE_ROOM_TREE_FEATURE);
      } else if (!strcmp(cmd, "req")) {
         bool valid = rr_wire_feature_request_valid(dict_get_int(d, "cap.version", 0), requested,
                                                    RR_WIRE_FEATURE_BASELINE | RR_WIRE_FEATURE_OPTIONAL_META | RR_WIRE_FEATURE_INVENTORY_DELTA | RR_WIRE_FEATURE_ROOM_TREE);
         accepted = valid && *requested;
         dict_add(answer, "cap.cmd", accepted ? "ack" : "nak");
         dict_add(answer, "cap.features", requested);

         if (!valid || !*requested) {
            dict_add(answer, "cap.reason", "unsupported-feature");
         }
      } else {
         dict_free(answer);
         goto cleanup;
      }
      result = ws_send_dict(NULL, cptr, answer, WEBSOCKET_OP_TEXT);
      if (!strcmp(cmd, "req") && result && accepted)
         rr_wire_peer_set(cptr, rr_wire_feature_mask(requested));
      dict_free(answer);
   } else if (!strcmp(msg_type, "object") || !strcmp(msg_type, "property")) {
      extern bool rr_object_server_request(rrconn_t *, dict *);
      result = rr_object_server_request(cptr, d);
   } else if (!strcmp(msg_type, "file")) {
      event_emit_dict("file.request", cptr, d);
      result = true;
   } else if (strcasecmp(msg_type, "serial") == 0) {
      event_emit_dict("serial.request", cptr, d);
      result = true;
   } else if (strcasecmp(msg_type, "modem") == 0) {
      event_emit_dict("modem.request", cptr, d);
      result = true;
   } else if (strcasecmp(msg_type, "alert") == 0) {
      const char *alert_from = dict_get(d, "alert.from", "*** SERVER ***");
      result = true;
   } else if (strcasecmp(msg_type, "error") == 0) {
      const char *error_msg = dict_get(d, "error.msg", NULL);
      result = true;
   } else if (strcasecmp(msg_type, "auth") == 0) {
      result = ws_handle_auth_msg(cptr, d);
   } else if (strcasecmp(msg_type, "cat") == 0) {
      // RIG CONTROL/STATE RELATED
      // If this msg contains a cat.cmd it's a client command (freq/mode/ptt
      // etc) - route it to the rigctl handler. Messages without a cat.cmd
      // are state broadcasts from the server and don't need processing here.
      if (dict_get(d, "cat.cmd", NULL)) {
         result = ws_handle_rigctl_msg(cptr, d);
      }
   } else if (strcasecmp(msg_type, "hello") == 0) {
      const char *hello_hwver = dict_get(d, "hello.hwver", "generic");
      const char *hello_swver = dict_get(d, "hello.swver", NULL);
      Log(LOG_DEBUG, "ws", "Got HELLO from client at cptr:<%p>: swver=%s, hwver=%s", cptr, hello_swver, (hello_hwver ? hello_hwver : "generic"));
      free(cptr->cli_version);
      cptr->cli_version = malloc(HTTP_UA_LEN);

      if (cptr->cli_version) {
         memset(cptr->cli_version, 0, HTTP_UA_LEN);
         snprintf(cptr->cli_version, HTTP_UA_LEN, "%s@%s", (hello_swver ? hello_swver : "unknown"), (hello_hwver ? hello_hwver : "generic"));
      }
      // hello.role marks connections which are not ordinary chat users (e.g.
      // video-source webcams); they get their own flag and are excluded from
      // the user list so they don't show up alongside normal users.
      // PARITY: librrprotocol/cli.main.c ws_send_hello() (client side sender)
      const char *hello_role = dict_get(d, "hello.role", NULL);

      if (hello_role && strcasecmp(hello_role, "video-source") == 0) {
         client_set_flag(cptr, FLAG_VIDEO_SOURCE);
         Log(LOG_INFO, "ws", "Client at cptr:<%p> announced hello.role: video-source", cptr);
      }
      event_emit_dict("hello", cptr, d);
      result = (cptr->cli_version != NULL);
#ifdef HOST_POSIX
   } else if (!strcmp(msg_type, "voice")) {
      result = voice_signal(cptr, d);
   } else if (!strcmp(msg_type, "roomvoice")) {
      result = roomvoice_signal(cptr, d);
#endif
   } else if (strcasecmp(msg_type, "media") == 0) {
      // AUDIO/VIDEO MEDIA RELATED. media.cmd values are handled by the
      // codec negotiation (cli/srv media handlers) and the media channel
      // (subscribe) protocol in ws.mediachan.c
      const char *media_cmd = dict_get(d, "media.cmd", NULL);

      if (!media_cmd) {
         Log(LOG_DEBUG, "ws.media", "media message without media.cmd from %s", cptr->chatname);
         goto cleanup;
      }

      // Channel subscription commands: list/subscribe/unsubscribe and the
      // media source registration/receiver feedback and codec capabilities.
      // codecneg/ws.media paths.
      if (strcasecmp(media_cmd, "capab") == 0 || strcasecmp(media_cmd, "list") == 0 || strcasecmp(media_cmd, "subscribe") == 0 ||
          strcasecmp(media_cmd, "unsubscribe") == 0 || strcasecmp(media_cmd, "source") == 0 || strcasecmp(media_cmd, "profile") == 0 ||
          strcasecmp(media_cmd, "feedback") == 0 || strcasecmp(media_cmd, "codec") == 0) {
         result = ws_handle_mediachan_msg(cptr, d);
         goto cleanup;
      }
      Log(LOG_WARN, "ws.media", "Invalid media command |%s| from %s", media_cmd, cptr->chatname);
      ws_send_error(cptr, "Invalid command: media.%s", media_cmd);
   } else if (strcasecmp(msg_type, "ping") == 0) {
      // PING request
      const char *ping = dict_get(d, "ping", NULL);
      time_t ping_ts = dict_get_time_t(d, "msg.ts", 0);

      if (ping_ts) {
         dict *pong = dict_new();
         dict_add(pong, "msg.type", "pong");
         dict_add_ulong(pong, "msg.ts", ping_ts);

         if (dict_get_type(d, "ping.ts") != VAL_END) {
            dict_add_llong(pong, "ping.ts", dict_get_llong(d, "ping.ts", 0));
         }
         ws_send_dict(NULL, cptr, pong, WEBSOCKET_OP_TEXT);
         dict_free(pong);
         result = true;
      } else {
         // XXX: for now just complain
         Log(LOG_DEBUG, "srv.http", "PING with no TS from cptr:<%p>", cptr);
      }
      goto cleanup;
   } else if (strcasecmp(msg_type, "pong") == 0) {
      if (msg_ts && cptr) {
         result = ws_handle_pong(cptr, d);
         goto cleanup;
      }

   } else if (strcasecmp(msg_type, "rehash") == 0) {
      // Reload server config & user db. Restricted to admin/owner privs.
      // PARITY: rustyrig-www/js/webui (send msg.type:rehash on /rehash)
      if (!cptr->authenticated || !cptr->user || !(has_priv(cptr->user->uid, "admin|owner"))) {
         Log(LOG_AUDIT, "auth", "Denied rehash request from %s on cptr:<%p> from %s:%d", (cptr->chatname[0] != '\0' ? cptr->chatname : "(unauthenticated)"),
             cptr, cptr->user_ip, cptr->user_port);
         dict *err = dict_new();
         dict_add(err, "msg.type", "error");
         dict_add(err, "error.msg", "You don't have permission to rehash");
         dict_add_ulong(err, "msg.ts", now);
         ws_send_dict(NULL, cptr, err, WEBSOCKET_OP_TEXT);
         dict_free(err);
         goto cleanup;
      }
      Log(LOG_INFO, "http.ws", "Rehash requested by %s", cptr->chatname);
      event_emit_dict("rehash", cptr, d);
      result = true;
   } else if (strcasecmp(msg_type, "quit") == 0) {
      const char *talk_reason = dict_get(d, "quit.reason", NULL);
      int sessions = dict_get_int(d, "quit.sessions", 0);
      result = true;
   } else if (strcasecmp(msg_type, "talk") == 0) {
      // CHAT RELATED
      result = ws_handle_chat_msg(cptr, d);
   } else {
      Log(LOG_WARN, "http.ws", "Invalid command |%s| from %s", msg_type, (cptr->chatname[0] ? cptr->chatname : "(unknown)"));
      ws_send_error(cptr, "Invalid command: %s", msg_type);
      result = false;
   }

   // Update last heard time
   if (!ping_pong) {
      cptr->last_heard = now;
   }

cleanup:

   return result;
}

//
// Handle a websocket request
//
/* Server-side v2 binary frame dispatch. Keep the complete envelope for authenticated TX audio; the media worker validates rig/room access. */
bool ws_binframe_process_mg(rrconn_t *client, const char *data, size_t len) {
   if (!client || !data || len < RR_BINFRAME_HDR_LEN) {
      return false;
   }
   struct rr_binframe frame;

   if (rr_binframe_parse((const uint8_t *)data, len, &frame) < 0 || len != RR_BINFRAME_HDR_LEN + frame.len) {
      return false;
   }

   if (frame.hdr.subsystem == RR_BINFRAME_SUBSYS_MODEM && !memcmp(frame.hdr.codec, RR_SERIAL_FRAME_CODEC, 4)) {
      if (!client->authenticated || frame.hdr.direction != RR_BINFRAME_DIR_TX || frame.hdr.vfo != RR_BINFRAME_VFO_NA || frame.hdr.rig != RR_BINFRAME_RIG_NA ||
          !frame.hdr.stream || !frame.len || frame.len > RR_SERIAL_BLOCK_MAX) {
         return false;
      }
      event_emit_binary(RR_SERIAL_FRAME_EVENT, client, data, len);

      return true;
   }

   if (frame.hdr.subsystem == RR_BINFRAME_SUBSYS_FILE) {
      /* Upload data only: no room-based fanout or synthetic peer routing may
       * inject FILE frames directly into an owner-side filesystem. */
      if (!client->authenticated || !client->native_transport || frame.hdr.direction != RR_BINFRAME_DIR_TX || frame.hdr.vfo != RR_BINFRAME_VFO_NA ||
          frame.hdr.rig != RR_BINFRAME_RIG_NA || frame.hdr.stream != RR_BINFRAME_STREAM_NONE || memcmp(frame.hdr.codec, "fl01", 4)) {
         return false;
      }
      event_emit_binary("media.frame.file.upload", client, frame.data, frame.len);
      return true;
   }

#ifdef HOST_POSIX
   if (frame.hdr.subsystem == RR_BINFRAME_SUBSYS_AUDIO &&
       frame.hdr.stream >= RR_ROOMVOICE_STREAM_FIRST &&
       frame.hdr.stream < RR_ROOMVOICE_STREAM_FIRST + RR_ROOMVOICE_ROOMS &&
       frame.hdr.rig == RR_BINFRAME_RIG_NA && frame.hdr.vfo == RR_BINFRAME_VFO_NA) {
      if (rrserver_relay_roomvoice_incoming(client, data, len, frame.hdr.stream)) {
         return true; /* Remote owner, signed mesh relay handles the frame. */
      }
      return roomvoice_media_frame(client, &frame);
   }
   if (frame.hdr.subsystem == RR_BINFRAME_SUBSYS_AUDIO && frame.hdr.stream >= 192 && frame.hdr.direction == RR_BINFRAME_DIR_TX &&
       frame.hdr.rig == RR_BINFRAME_RIG_NA && frame.hdr.vfo == RR_BINFRAME_VFO_NA && !memcmp(frame.hdr.codec, "v0s1", 4)) {
      return voice_media_frame(client, &frame);
   }
#endif
   if (frame.hdr.subsystem == RR_BINFRAME_SUBSYS_AUDIO && frame.hdr.direction == RR_BINFRAME_DIR_TX) {
      if (!client->authenticated) {
         return false;
      }
      event_emit_binary("media.frame.tx.channel", client, data, len);

      return true;
   }

   return false;
}

/* Backend-independent entry point for complete WebSocket messages. */
bool ws_handle_payload(rrconn_t *cptr, const void *data, size_t len, bool binary) {
   if (!cptr || !data || !len) {
      return false;
   }
   rr_traffic_count(cptr, false, binary, len);

   if (binary) {
      return ws_binframe_process_mg(cptr, data, len);
   }

   if (len > HTTP_WS_MAX_MSG || memchr(data, '\0', len)) {
      Log(LOG_WARN, "http.ws", "Dropping oversized or NUL-containing text frame");

      return false;
   }
   char buf[HTTP_WS_MAX_MSG + 1];
   memcpy(buf, data, len);
   buf[len] = '\0';
   rr_wire_diagnostic_t diagnostic;
   dict *d = rr_wire_decode_ex(buf, &diagnostic);

   if (!d) {
      /* The direct WSS decoder runs before admin/media handlers. Keep a
       * bounded operation-level rejection trace so a direct/relay
       * discrepancy cannot masquerade as a graph or audio failure. Never
       * log the JSON body, passwords, tokens or property values. */
      Log(LOG_WARN, "rrproto.wire",
          "Rejected inbound %s WebSocket control: status=%d operation=%.71s request=%.64s bytes=%zu user=%.64s",
          cptr->native_transport ? "native" : "legacy",
          (int)diagnostic.status,
          diagnostic.operation[0] ? diagnostic.operation : "(unresolved)",
          diagnostic.request[0] ? diagnostic.request : "(none)",
          len, cptr->authenticated ? cptr->chatname : "(unauthenticated)");
      if (diagnostic.status == RR_WIRE_UNSUPPORTED) {
         /* No arbitrary fields reach dispatch. Only authenticated clients
          * receive an unsupported-operation reply. */
         if (cptr->authenticated) {
            dict *reply = dict_new();
            if (reply) {
               dict_add(reply, "msg.type", "error");
               dict_add(reply, "error.code", "unsupported-operation");
               dict_add(reply, "error.msg", "Operation is not supported by this server");
               if (diagnostic.request[0]) dict_add(reply, "request.id", diagnostic.request);
               ws_send_dict(NULL, cptr, reply, WEBSOCKET_OP_TEXT);
               dict_free(reply);
            }
         }
         return false;
      }
      ws_send_error(cptr, "Invalid RustyRig wire message");

      return false;
   }
   const char *family = dict_get(d, "msg.type", "");
   const char *auth = dict_get(d, "auth.cmd", "");
   if (!strcmp(family, "auth") && (!strcmp(auth, "login") || !strcmp(auth, "pass")) &&
       (rr_wire_peer_features(cptr) & RR_WIRE_FEATURE_BASELINE) != RR_WIRE_FEATURE_BASELINE) {
      ws_send_error(cptr, "Required protocol capabilities must be negotiated before login");
      dict_free(d);
      return false;
   }
   bool accepted = ws_process_dict(cptr, d);
   dict_free(d);

   return accepted;
}

#ifdef USE_MONGOOSE
bool ws_handle(rrconn_t *cptr, struct mg_ws_message *msg) {
   if (!msg || !msg->data.buf) {
      return false;
   }

   if (cptr && cptr->conn && (cptr->conn->is_closing || cptr->conn->is_draining)) {
      return false;
   }
   unsigned opcode = msg->flags & 0x0F;

   if (opcode != WEBSOCKET_OP_TEXT && opcode != WEBSOCKET_OP_BINARY) {
      return false;
   }

   return ws_handle_payload(cptr, msg->data.buf, msg->data.len, opcode == WEBSOCKET_OP_BINARY);
}

#endif

/*
 * Release PTT before an authenticated WebSocket client disappears. Keep this separate from the Mongoose callback so the disconnect safety path can be exercised
 * without a live socket in regression tests.
 */

#ifdef USE_MONGOOSE
///// Main HTTP callback
void ws_http_cb(struct mg_connection *c, int ev, void *ev_data) {
   if (!c) {
      return;
   }
   struct mg_http_message *hm = (struct mg_http_message *)ev_data;

   // Try to find the cptr for this mg_connection. We only create one on
   // connection-establishing events (OPEN/ACCEPT/HTTP_MSG) - creating one
   // for ANY event re-added clients after MG_EV_CLOSE freed them, leaking
   // unauthenticated entries.
   rrconn_t *cptr = http_find_client_by_c(c);

   if (ev == MG_EV_OPEN) {
      // The listening socket itself fires MG_EV_OPEN when mg_http_listen()
      // creates it. It is not a client - never register it, it never closes
      // and would otherwise linger as a permanent UNAUTHENTICATED entry.
      if (c->is_listening) {
         return;
      }

      if (!cptr) {
         cptr = http_add_client(c, false);
      }

      if (cptr && cfg_get_bool("net.http.hex-dump", false)) {
         cptr->conn->is_hexdumping = 1;
      }
   } else if (ev == MG_EV_CONNECT) {
      if (!cptr) {
         Log(LOG_CRIT, "ws.core", "ws_http_cb MG_EV_CONNECT with no client for conn:<%p>", c);

         return;
      }

      if (cptr->conn->is_tls) {
         Log(LOG_DEBUG, "http", "Initializing TLS");
         struct mg_tls_opts opts = {0};
         opts.ca = mg_str("*");
         mg_tls_init(cptr->conn, &opts);
      }
   } else if (ev == MG_EV_ACCEPT) {
      char peer_ip[64];
      mg_snprintf(peer_ip, sizeof(peer_ip), "%M", mg_print_ip, &c->rem);
      rr_server_admission_t admission = {c->fn_data ? "https" : "http", peer_ip, NULL, true};
      event_emit_binary(RR_SERVER_ADMISSION_EVENT, cptr, &admission, sizeof(admission));

      if (!admission.allowed) {
         c->is_closing = 1;

         return;
      }

      if (c->is_listening) {
         // defensive: listeners never fire ACCEPT
         return;
      }

      if (!cptr) {
         cptr = http_add_client(c, false);
      }

      if (!cptr) {
         Log(LOG_CRIT, "ws.core", "ws_http_cb failed to http_add_client(%p)", c);

         return;
      }
      char *ip = cptr->user_ip;
      int port = cptr->user_port;
      Log(LOG_CRAZY, "http", "Accepted connection on cptr:<%p> from %s:%d", cptr, ip, port);

      if (cptr && cptr->conn && cptr->conn->fn_data) {
         Log(LOG_CRAZY, "http", "Init TLS for cptr:<%p> from %s:%d", cptr, ip, port);
         mg_tls_init(cptr->conn, &tls_opts);
      }
   } else if (ev == MG_EV_HTTP_MSG) {
      if (!cptr) {
         Log(LOG_CRAZY, "http.core", "ACCEPT: mg_ev_http_msg cptr doesn't exist, creating");
         cptr = http_add_client(c, false);
      }

      if (!cptr) {
         Log(LOG_CRIT, "ws.core", "ws_http_cb failed to http_add_client(%p)", c);

         return;
      }

      // Save the user-agent the first time
      if (!cptr->user_agent) {
         if (hm) {
            struct mg_str *ua_hdr = mg_http_get_header(hm, "User-Agent");

            if (ua_hdr) {
               if (!http_client_set_user_agent(cptr, ua_hdr->buf, ua_hdr->len)) {
                  Log(LOG_CRIT, "http.core", "Unable to save HTTP User-Agent");
                  c->is_closing = 1;

                  return;
               }
               Log(LOG_DEBUG, "http.core", "New session cptr:<%p> User-Agent: %s (%zu)", cptr, cptr->user_agent, strlen(cptr->user_agent));
            }
         }
      }

      if (cptr->user_agent && is_http_banned(cptr->user_agent)) {
         Log(LOG_INFO, "http", "Rejecting banned User-Agent: %s", cptr->user_agent);
         mg_http_reply(c, 403, "Content-Type: text/plain\r\n", "Forbidden\n");

         return;
      }

      rr_server_http_t request = {.connection = c, .request = hm};
      event_emit_binary(RR_SERVER_HTTP_EVENT, cptr, &request, sizeof(request));

      if (request.handled) {
         if (request.detach_client) {
            http_detach_client(c);
         }

         return;
      }

      // Send the request to our HTTP router
      if (hm && !http_dispatch_route(hm, cptr)) {
         Log(LOG_CRAZY, "http.core", "fall through to http_static");
         http_static(hm, cptr);
      }
   } else if (ev == MG_EV_WS_OPEN) {
      if (!cptr) {
         Log(LOG_CRIT, "ws.core", "ws_http_cb MG_EV_WS_OPEN with no client for conn:<%p>", c);

         return;
      }
      char *ip = cptr->user_ip;
      int port = cptr->user_port;

      Log(LOG_CRAZY, "http.core", "WS OPEN for cptr:<%p>", cptr);
      Log(LOG_DEBUG, "http", "Conn cptr:<%p> from %s:%d upgraded to ws with cptr:<%p>", cptr, ip, port, cptr);
      cptr->is_ws = true;

      if (!cptr->native_transport) {
         cptr->native_transport = rr_transport_mongoose_adopt(c, NULL, NULL);

         if (cptr->native_transport) {
            rr_transport_mongoose_open(cptr->native_transport);
         }
      }
      dict *d = dict_new();
      dict_add(d, "msg.type", "hello");
      dict_add_ulong(d, "msg.ts", now);
      dict_add(d, "hello.swver", VERSION);
      dict_add_uint(d, "hello.protocol", RR_PROTOCOL_VERSION);
      dict_add(d, "hello.hwver", HARDWARE);
      ws_send_dict(NULL, cptr, d, WEBSOCKET_OP_TEXT);
      dict_free(d);
   } else if (ev == MG_EV_WS_MSG) {
      if (!cptr) {
         Log(LOG_CRIT, "ws.core", "ws_http_cb MG_EV_WS_MSG with no client for conn:<%p>", c);

         return;
      }
      struct mg_ws_message *msg = (struct mg_ws_message *)ev_data;
      ws_handle(cptr, msg);
   } else if (ev == MG_EV_CLOSE) {
      if (!cptr) {
         // Already removed (or never added) - nothing to clean up
         return;
      }
      const bool refresh_media = cptr->is_ws && cptr->authenticated;
      event_emit("serial.session.closed", cptr, NULL);
      char resp_buf[HTTP_WS_MAX_MSG + 1];
      const char *ip = cptr ? cptr->user_ip : "(unknown)";
      Log(LOG_DEBUG, "http", "http_cb MG_EV_CLOSE for cptr:<%p> ip:%s", cptr, ip);

      // make sure we're not accessing unsafe memory
      if (cptr && cptr->user && cptr->chatname[0] != '\0') {
         char *ip = cptr->user_ip;
         int port = cptr->user_port;

         // Does the user hold PTT? If so, release the keyed VFO before the
         // connection is removed from the client list.
         ws_release_ptt_on_disconnect(cptr);

         // sessions are decremented in http_remove_client() (srv.client.c) when
         // the client is unlinked from the list; doing it here as well caused
         // a double decrement on authenticated WS clients.
         Log(LOG_CRAZY, "http", "Departing user %s had %d sessions", cptr->chatname, cptr->user->sessions);

         // We want to deal with sessions
         if (cptr->user->sessions < 0) {
            Log(LOG_CRIT, "http", "Likely bug in %s in %s:%d- cptr->user->sessions < 1: %d", __FUNCTION__, __FILE__, __LINE__, cptr->user->sessions);
         }

         if (cptr->active) {
            // blorp out a quit to all connected users
            dict *rig_msg = dict_new();
            dict_add(rig_msg, "msg.type", "talk");
            dict_add(rig_msg, "talk.cmd", "quit");
            dict_add(rig_msg, "talk.ip", ip);
            dict_add(rig_msg, "talk.reason", "connection closed");
            dict_add(rig_msg, "talk.user", cptr->chatname);
            dict_add_int(rig_msg, "talk.sessions", cptr->user->sessions);
            dict_add_ulong(rig_msg, "msg.ts", now);
            ws_broadcast_dict(NULL, rig_msg, WEBSOCKET_OP_TEXT);
            dict_free(rig_msg);
            Log(LOG_AUDIT, "auth", "User %s on cptr:<%p> from %s:%d disconnected (%d sessions)", cptr->chatname, cptr, ip, port, cptr->user->sessions);
         }
      } else {
         if (!cptr) {
            Log(LOG_CRIT, "ws.core", "ws_http_cb(): cptr is null!?");

            return;
         }
         char *ip = cptr->user_ip;
         int port = cptr->user_port;

         // This one makes a BUNCH of noise due to webui loading
         Log(LOG_CRAZY, "auth", "Unauthenticated client on cptr:<%p> from %s:%d disconnected", cptr, ip, port);
      }

      if (cptr->native_transport) {
         rr_transport_mongoose_closed(cptr->native_transport);
         rr_transport_mongoose_release(cptr->native_transport);
         cptr->native_transport = NULL;
      }

      if (cptr->conn) {
         http_remove_client(cptr->conn);
      }

      // The departing client's TX subscription/capability no longer
      // constrains shared channel codec selection. Re-announce channel state
      // to the remaining clients after it has been removed from the list.
      if (refresh_media) {
         media_send_available_all(NULL);
      }
   }
}

#endif // USE_MONGOOSE

// Combine some common, safe string handling into one call
bool prepare_msg(char *buf, size_t len, const char *fmt, ...) {
   if (!buf || !fmt) {
      return false;
   }
   va_list ap;
   memset(buf, 0, len);
   va_start(ap, fmt);
   vsnprintf(buf, len, fmt, ap);
   va_end(ap);

   return true;
}
