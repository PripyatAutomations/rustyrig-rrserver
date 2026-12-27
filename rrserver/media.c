//
// rrserver/media.c: media channel provisioning
//    This is part of rustyrig-fw.
// https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
//
// The server owns media provisioning. Shared rigs expose one RX/TX pair
// (VFO_NA); audio.per-vfo opts into a pair per supported VFO. Control VFOs
// remain independent of the audio channel count.
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <librustyaxe/core.h>
#include <librustyaxe/audio.host.h>
#include <rustyrig/audio-device-uri.h>
#include <librustyaxe/transport.h>
#include <librrprotocol/media.health.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/codecneg.h>
#include <librrprotocol/ws.mediachan.h>
#include <libfwdspmgr/fwdsp-mgr.h>
#include <libfwdspmgr/fwdsp-ctl.h>
#include <rrserver/backend.h>
#include <rrserver/media.h>
#include <rrscript/audio.h>
#include <librustyaxe/event-bus.h>
#include <rrbridge/spectrum.wire.h>
#include "audio.routing.h"
#include "ic.worker-id.h"
#include <librustyrig/audio.engine.h>
#include <librustyrig/audio.graph.h>
#include <librustyrig/tci.iq.h>
#include <librustyrig/tci.spectrum.h>
/* UUID plus the same public block suffix used by Remote Routing. */
static void server_pcm_account_rig(const char *uuid, const char *suffix, bool output, size_t frames) {
   if (!uuid || !suffix) {
      return;
   }
   char key[64];
   if (g_snprintf(key, sizeof(key), "%s.%s", uuid, suffix) < (int)sizeof(key)) {
      rr_audio_graph_pcm_account(key, output, frames);
   }
}
static void server_pcm_account_named(const char *name, const char *suffix, bool output, size_t frames) {
   if (!name || !suffix) {
      return;
   }
   char key[64];
   if (g_snprintf(key, sizeof(key), "%s%s", name, suffix) < (int)sizeof(key)) {
      rr_audio_graph_pcm_account(key, output, frames);
   }
}
#include <librustyrig/audio.pulse-profiles.h>
#include <libfwdspmgr/pipeline.recipe.h>
#include <libfwdspmgr/compound.recipe.h>
#include <unistd.h>
#include <rrserver/connection.state.h>
#include <rrserver/serial.h>
#include <rrserver/recording.h>
#include <rrserver/bridge.access.h>
#include <rrserver/rig.registry.h>
#include <rrserver/globalstate.h>
extern struct GlobalState rig;
#include <rrserver/cfg.rig.h>
#include <rrpb/loader.h>
#include <rrpb/handoff.h>
#include <rrpb/watch.h>
#include <rrserver/ptt.h>

extern time_t now;

struct media_record_log_state {
   char uuid[64];
   bool active;
};
static struct media_record_log_state media_record_logs[MAX_MEDIA_CHANNELS];

static time_t rig_rx_write_warned[MAX_MEDIA_CHANNELS];
static bool rig_rx_pcm_queued_logged[MAX_MEDIA_CHANNELS];
static const char *rig_tx_graph_issue[MAX_MEDIA_CHANNELS];
static char rig_tx_report_uuid[MAX_MEDIA_CHANNELS][sizeof(((struct rr_mediachan *)0)->uuid)];
static time_t rig_tx_pcm_seen[MAX_MEDIA_CHANNELS];
static guint64 rig_tx_pcm_buffers[MAX_MEDIA_CHANNELS];
static guint64 rig_tx_pcm_nonzero_buffers[MAX_MEDIA_CHANNELS];
static guint64 rig_tx_pcm_mixer_buffers[MAX_MEDIA_CHANNELS];


static bool media_always_record(const struct rr_mediachan *channel) {
   uint32_t mask = channel->vfo == RR_BINFRAME_VFO_NA ? ws_room_vfo_mask(channel->room) : channel->vfo < 26 ? UINT32_C(1) << channel->vfo : 0;

   for (unsigned vfo = 0; vfo < 26; vfo++) {
      if (!(mask & (UINT32_C(1) << vfo))) {
         continue;
      }
      char key[64];
      snprintf(key, sizeof(key), "record.always.vfo_%c", 'a' + vfo);

      if (cfg_get_bool(key, false)) {
         return true;
      }
   }

   return false;
}

// Receiver demand requires a user: joined rig rooms or local/relayed RX
// subscribers. Neither discovery nor always-recording may claim idle hardware.
bool rrserver_media_rx_requested(rr_server_rig_t *radio) {
   if (!radio || !rr_server_rig_backend(radio)) return false;
   if (rrserver_audio_routing_tone_demand(rr_server_rig_id(radio)) &&
       rrserver_audio_routing_current_rig(rr_server_rig_id(radio)).capture_to_rx) {
      return true;
   }
   if (rrserver_serial_rx_demand(radio)) {
      return true;
   }
   uint8_t index = rr_rig_registry_media_index(rig.rigs, radio);

   if (index == RR_BINFRAME_RIG_NA) {
      return false;
   }

   for (int i = 0; i < MAX_MEDIA_CHANNELS; i++) {
      struct rr_mediachan *channel = &media_channels[i];

      if (!channel->uuid[0] || channel->rig != index || channel->subsystem != RR_BINFRAME_SUBSYS_AUDIO || channel->direction != RR_BINFRAME_DIR_RX) {
         continue;
      }

      /* Joined local users already constitute demand. Avoid a second policy check and a relay query for every channel on every server poll. */
      for (rrconn_t *client = http_client_list; client; client = client->next) {
         if (rrserver_client_is_connected(client) && !client->is_server && media_client_in_channel_room(client, channel)) {
            return true;
         }
      }

      if (ws_media_channel_has_subscribers(channel)) {
         return true;
      }
   }

   return false;
}

/* Device ownership and all PCM paths are controlled solely by the
 * revisioned routing graph. No per-rig INI endpoint fallback exists. */
/* Registry tombstones are guarded before any hot-plug capture callback
 * dereferences the rig identity, including legacy 16k callbacks. */
static GMutex server_audio_lock;
/* All mixer clocks enter as readers at the beginning of a rendered PCM
 * buffer. The control publisher takes the writer gate BEFORE the producer
 * host lock, drains all in-flight output callbacks, then swaps route state
 * under route_lock. A clock callback arriving during publication drops one
 * output block instead of applying two routing generations to one buffer.
 * Do not hold this gate while joining mixer workers on shutdown. */
static GRWLock server_pcm_output_gate;
static gsize server_pcm_output_gate_ready;
static void server_pcm_output_gate_init(void) {
   if (g_once_init_enter(&server_pcm_output_gate_ready)) {
      g_rw_lock_init(&server_pcm_output_gate);
      g_once_init_leave(&server_pcm_output_gate_ready, 1);
   }
}
static bool server_pcm_output_begin(void) {
   server_pcm_output_gate_init();
   return g_rw_lock_reader_trylock(&server_pcm_output_gate);
}
static void server_pcm_output_end(void) {
   g_rw_lock_reader_unlock(&server_pcm_output_gate);
}
/* IC workers are exclusively reconciled on the server's GLib manager
 * context, never inside PCM callbacks or under the routing epoch lock. */
static gboolean server_ic_reconcile(gpointer unused);
static void server_ic_schedule(void);
static void server_ic_shutdown(void);
static void server_ic_routes_clear(void);
static void server_ic_rx_pcm(const char *rig_uuid,const int16_t *mono,size_t frames,unsigned rate);
static volatile gint server_audio_route_epoch;
static void server_audio_rebind_hosts_locked(gint generation);
void rrserver_media_audio_route_epoch_begin(void) {
   server_pcm_output_gate_init();
   /* Output workers may call into routing and media. Drain their read-side
    * critical sections before taking server_audio_lock to avoid inversion. */
   g_rw_lock_writer_lock(&server_pcm_output_gate);
   g_mutex_lock(&server_audio_lock);
}
void rrserver_media_audio_route_epoch_end(bool committed) {
   if (committed) {
      /* Revoke all TCI TX audio assembled under the previous graph's
       * L/R cables while the publication writer gate is held. */
      rr_backend_tci_tx_route_epoch_changed();
      const gint generation = g_atomic_int_add(&server_audio_route_epoch, 1) + 1;
      server_audio_rebind_hosts_locked(generation);
   }
   /* Revoke old IC routes while the same exclusive epoch gate still
    * covers worker callbacks. There must be no window where the new PCM
    * document is active but a previous revision's IC edges can deliver. */
   if(committed) server_ic_routes_clear();
   g_mutex_unlock(&server_audio_lock);
   g_rw_lock_writer_unlock(&server_pcm_output_gate);
   if(committed) server_ic_schedule();
}
/* Reuse for graph-owned capture lanes and script PCM sources. */
static bool server_audio_stream_format_ready(rr_audio_engine_t *engine,
                                              const char *id,
                                              const rr_pcm_stream_format_t *format);
static GHashTable *server_audio_hosts;
static GHashTable *server_audio_detached;
static gint server_audio_stopping;
static GHashTable *server_script_sources;
static GHashTable *server_ic_workers; /* owned name -> definition/revision */
typedef struct {
   char source[128], target[128];
   char rig_uuid[64]; /* Only for an explicit native destination. */
   unsigned rate;
} server_ic_pcm_route_t;
static server_ic_pcm_route_t server_ic_routes[RR_AUDIO_ROUTE_MAX_IC_LINKS];
static unsigned server_ic_route_count;
static GMutex server_ic_route_lock;
static volatile gint server_ic_queued; /* Bound main-context PCM input queue. */
static void server_rx_channel_pcm(rr_server_rig_t *radio, const void *pcm,
                                  size_t bytes, unsigned rate,
                                  unsigned channels, bool decoded_tx);
static void media_feed_rx_format(rr_server_rig_t *radio, const void *samples,
                                 size_t len, bool talkback,
                                 unsigned rate, unsigned channels);
static void server_ic_tx_hq_pcm(const char *uuid,const char *source,
                               const void *pcm,size_t bytes,unsigned rate);
static GHashTable *server_ic_attempts; /* identity+revision -> last attempt usec */
static guint server_ic_reconcile_source;
static guint server_ic_retry_source;
/* Control-thread-only physical I/O reconciliation, never from a PCM
 * callback or while the graph publisher holds server_audio_lock. */
static guint graph_io_reconcile_source;
static bool graph_io_runtime_initialized;
static gboolean graph_io_reconcile(gpointer unused);
typedef struct {
   char definition[160];
   uint64_t revision;
   unsigned rate;
   gint64 started_us;
   gboolean ready;
} server_ic_running_t;
/* fwdsp has a short flat processor namespace. Preserve human-readable
 * IDs for ordinary ic.N instances; encode nested instance paths with a
 * stable digest, never truncate (which could alias unrelated workers). */
static void server_ic_routes_clear(void) {
   g_mutex_lock(&server_ic_route_lock);
   server_ic_route_count=0;
   g_mutex_unlock(&server_ic_route_lock);
}
/* This callback executes in fwdsp's manager reactor, never a real-time PCM
 * callback. Copy only the validated, current-generation ready connections
 * under a short lock, then fan out through explicit processor stdin frames.
 * A missing cable, failed worker, or incompatible rate is always silence. */
/* Audio-source clocks must never write to a child pipe. Queue the captured
 * mono buffer to the fwdsp manager's GLib context with bounded backlog,
 * and revoke it immediately if graph publication changes the epoch. */
typedef struct {
   char worker[80];
   gint epoch;
   size_t bytes;
   int16_t samples[960];
} server_ic_pcm_feed_t;
static gboolean server_ic_feed_idle(gpointer data) {
   server_ic_pcm_feed_t *work=data;
   const bool current=!g_atomic_int_get(&server_audio_stopping) &&
      work->epoch==g_atomic_int_get(&server_audio_route_epoch);
   if(current) {
      const bool ready=fwdsp_audio_native_processor_ready(work->worker);
      if(!ready || !fwdsp_processor_write(work->worker,work->samples,work->bytes)) {
         static gint64 last_rejected_us;
         const gint64 at=g_get_monotonic_time();
         if(!last_rejected_us || at-last_rejected_us>=5*G_USEC_PER_SEC) {
            Log(LOG_WARN,"audio.ic",
                "Server IC PCM input dropped: worker=%s ready=%d bytes=%zu. "
                "Inspect processor stderr, worker state and graph source wiring.",
                work->worker,(int)ready,work->bytes);
            last_rejected_us=at;
         }
      } else {
         server_pcm_account_named("proc.", work->worker, false, work->bytes / sizeof(int16_t));
      }
   }
   g_atomic_int_add(&server_ic_queued,-1);
   return G_SOURCE_REMOVE;
}
static void server_ic_rx_pcm(const char *uuid,const int16_t *mono,size_t frames,unsigned rate) {
   if(!uuid || !mono || !frames || g_atomic_int_get(&server_audio_stopping))
      return;
   char id[128];
   if(rate!=16000 && rate!=44100 && rate!=48000) return;
   g_snprintf(id,sizeof(id),"%s.%s",uuid,
              rate==16000?"mix.rx.lq":"mix.rx.hq");
   char workers[RR_AUDIO_ROUTE_MAX_IC_LINKS][80];
   unsigned count=0;
   g_mutex_lock(&server_ic_route_lock);
   for(unsigned i=0;i<server_ic_route_count;i++)
      if(!strcmp(server_ic_routes[i].source,id) &&
         server_ic_routes[i].rate==rate &&
         !g_str_has_prefix(server_ic_routes[i].target,"native:"))
         g_strlcpy(workers[count++],server_ic_routes[i].target,
                   sizeof(workers[0]));
   g_mutex_unlock(&server_ic_route_lock);
   /* Host devices and decoder taps may publish >20 ms at once. Split the
    * exact samples into bounded worker frames rather than discarding them. */
   for(unsigned i=0;i<count;i++) {
      for(size_t offset=0;offset<frames;offset+=960) {
         if(g_atomic_int_get(&server_ic_queued)>=64) {
            static gint64 last_overflow_us;
            const gint64 at=g_get_monotonic_time();
            if(!last_overflow_us || at-last_overflow_us>=5*G_USEC_PER_SEC) {
               Log(LOG_WARN,"audio.ic",
                   "Server IC input queue full (64 chunks): source=%s worker=%s "
                   "rate=%u Hz; PCM dropped. Inspect worker latency and graph clock.",
                   id,workers[i],rate);
               last_overflow_us=at;
            }
            break;
         }
         const size_t n=MIN(frames-offset,(size_t)960);
         server_ic_pcm_feed_t *work=g_new0(server_ic_pcm_feed_t,1);
         g_strlcpy(work->worker,workers[i],sizeof(work->worker));
         work->epoch=g_atomic_int_get(&server_audio_route_epoch);
         work->bytes=n*sizeof(int16_t);
         memcpy(work->samples,mono+offset,work->bytes);
         g_atomic_int_inc(&server_ic_queued);
         g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,server_ic_feed_idle,
                         work,g_free);
      }
   }
}
/* fwdsp emits callbacks from its manager context, with borrowed PCM.
 * Native network codec consumers are explicit 16 kHz mono S16LE sinks.
 * Neither this adapter nor a published IC can assert RF PTT. */
static void server_ic_output_forward(const char *name,const void *pcm,
                                     size_t bytes,void *unused) {
   (void)unused;
   if(!name || !pcm || !bytes || (bytes&1) ||
      g_atomic_int_get(&server_audio_stopping) ||
      !server_pcm_output_begin()) return;
   char source[80];
   if(g_snprintf(source,sizeof(source),"proc.%s",name)>=(int)sizeof(source)) {
      server_pcm_output_end();
      return;
   }
   rr_audio_graph_pcm_account(source, TRUE, bytes / sizeof(int16_t));
   server_ic_pcm_route_t targets[RR_AUDIO_ROUTE_MAX_IC_LINKS];
   unsigned count=0;
   g_mutex_lock(&server_ic_route_lock);
   for(unsigned i=0;i<server_ic_route_count;i++)
      if(!strcmp(server_ic_routes[i].source,source))
         targets[count++]=server_ic_routes[i];
   g_mutex_unlock(&server_ic_route_lock);
   for(unsigned i=0;i<count;i++) {
      if(targets[i].rig_uuid[0]) {
         if(!strcmp(targets[i].target,"native:tx-hq")) {
            server_ic_tx_hq_pcm(targets[i].rig_uuid,source,
                                pcm,bytes,targets[i].rate);
         } else {
            rr_server_rig_t *radio=rig.rigs?
               rr_rig_registry_find_uuid(rig.rigs,targets[i].rig_uuid):NULL;
            if(radio && (targets[i].rate==16000 ||
                         targets[i].rate==44100 || targets[i].rate==48000))
               media_feed_rx_format(radio,pcm,bytes,false,targets[i].rate,1);
         }
      } else {
         if(fwdsp_processor_write(targets[i].target,pcm,bytes)) {
            server_pcm_account_named("proc.", targets[i].target, false, bytes / sizeof(int16_t));
         } else {
            static gint64 last_ic_write_warn_us;
            const gint64 now_us=g_get_monotonic_time();
            if(!last_ic_write_warn_us ||
               now_us-last_ic_write_warn_us>=5*G_USEC_PER_SEC) {
               Log(LOG_WARN,"audio.ic",
                   "IC PCM output could not reach next worker: from=%s to=%s rate=%u bytes=%zu; "
                   "check child readiness and explicit worker cable",
                   source,targets[i].target,targets[i].rate,bytes);
               last_ic_write_warn_us=now_us;
            }
         }
      }
   }
   server_pcm_output_end();
}
/* Collapse native graph switch nodes into the same executable IC PCM edges.
 * All intermediate links are already typed/rate-checked by the shared
 * document validator. Keep exact source/destination IDs and do not create
 * additional PCM paths or authorize PTT. Only one chosen lane passes each
 * switch; Off feeds no worker. */
static const rr_audio_route_addon_t *server_ic_switch_find(
   const rr_audio_route_document_t *doc, const char *id, unsigned *index) {
   for(unsigned i=0;doc && id && i<doc->addon_count;i++) {
      if(strcmp(doc->addons[i].id,id) ||
         !rr_audio_route_switch_config(&doc->addons[i],NULL,NULL,NULL))
         continue;
      if(index) *index=i;
      return &doc->addons[i];
   }
   return NULL;
}
static bool server_ic_switch_expand(const rr_audio_route_document_t *doc,
   const rr_audio_route_ic_link_t *edge,
   const rr_audio_route_ic_link_t *original,
   bool *visited, unsigned depth, rr_audio_route_ic_link_t *out,
   unsigned *count) {
   unsigned index=0, selected=0, rate=0;
   char direction=0;
   const rr_audio_route_addon_t *sw=server_ic_switch_find(doc,edge->target,&index);
   if(!sw) {
      if(*count>=RR_AUDIO_ROUTE_MAX_IC_LINKS) return false;
      rr_audio_route_ic_link_t *flat=&out[(*count)++];
      *flat=*original;
      g_strlcpy(flat->target,edge->target,sizeof(flat->target));
      g_strlcpy(flat->target_pin,edge->target_pin,sizeof(flat->target_pin));
      return true;
   }
   if(depth>=RR_AUDIO_ROUTE_MAX_ADDONS || visited[index] ||
      !rr_audio_route_switch_config(sw,&direction,&rate,&selected))
      return false; /* A graph cycle cannot become a PCM feedback loop. */
   if(!selected) return true; /* Off is a disconnected path. */
   char selected_input[16], selected_output[16];
   if(direction=='O') {
      g_strlcpy(selected_input,"IN",sizeof(selected_input));
      g_snprintf(selected_output,sizeof(selected_output),"OUT%u",selected);
   } else {
      g_snprintf(selected_input,sizeof(selected_input),"IN%u",selected);
      g_strlcpy(selected_output,"OUT",sizeof(selected_output));
   }
   if(strcmp(edge->target_pin,selected_input))
      return true; /* Unselected input is never fed to an output. */
   visited[index]=true;
   bool ok=true;
   for(unsigned i=0;i<doc->ic_link_count && ok;i++) {
      const rr_audio_route_ic_link_t *next=&doc->ic_links[i];
      if(strcmp(next->source,sw->id) ||
         strcmp(next->source_pin,selected_output))
         continue;
      ok=server_ic_switch_expand(doc,next,original,visited,depth+1,out,count);
   }
   visited[index]=false;
   return ok;
}
static void server_ic_routes_publish(const rr_audio_route_document_t *doc) {
   server_ic_pcm_route_t next[RR_AUDIO_ROUTE_MAX_IC_LINKS]={0};
   rr_audio_route_ic_link_t flat[RR_AUDIO_ROUTE_MAX_IC_LINKS]={0};
   unsigned count=0, flat_count=0;
   bool valid=doc!=NULL;
   for(unsigned i=0;valid && i<doc->ic_link_count;i++) {
      const rr_audio_route_ic_link_t *edge=&doc->ic_links[i];
      if(server_ic_switch_find(doc,edge->source,NULL))
         continue; /* The switch is reached via its real upstream edge. */
      bool visited[RR_AUDIO_ROUTE_MAX_ADDONS]={0};
      valid=server_ic_switch_expand(doc,edge,edge,visited,0,flat,&flat_count);
   }
   if(!valid) {
      Log(LOG_WARN,"audio.switch",
          "Server switch path exceeds safe graph depth/capacity or loops; "
          "all switch worker routes disabled until graph is repaired.");
      flat_count=0;
   }
   for(unsigned i=0;i<flat_count && count<RR_AUDIO_ROUTE_MAX_IC_LINKS;i++) {
      const rr_audio_route_ic_link_t *edge=&flat[i];
      const server_ic_running_t *src=server_ic_workers?
         g_hash_table_lookup(server_ic_workers,edge->source):NULL;
      const server_ic_running_t *dst=server_ic_workers?
         g_hash_table_lookup(server_ic_workers,edge->target):NULL;
      if(src && src->ready && !dst) {
         for(unsigned j=0;j<doc->rig_count;j++) {
            char endpoint[128];
            const gboolean hq=src->rate==44100 || src->rate==48000;
            const char *destination=NULL;
            g_snprintf(endpoint,sizeof(endpoint),"%s.mix.tx.hq",
                       doc->rigs[j].uuid);
            if(hq && !strcmp(edge->target,endpoint) &&
               !strcmp(edge->target_pin,"PCM IN"))
               destination="native:tx-hq";
            g_snprintf(endpoint,sizeof(endpoint),"%s.%s",
                       doc->rigs[j].uuid,
                       hq?"transport.pcm.in.hq":"transport.pcm.in");
            if(!destination && !strcmp(edge->target,endpoint) &&
               !strcmp(edge->target_pin,"PCM IN"))
               destination="native:network-codec";
            if(!destination) continue;
            rrserver_ic_processor_name(edge->source,next[count].source);
            g_strlcpy(next[count].target,destination,
                      sizeof(next[count].target));
            g_strlcpy(next[count].rig_uuid,doc->rigs[j].uuid,
                      sizeof(next[count].rig_uuid));
            next[count].rate=src->rate;
            count++;
            break;
         }
      } else if(dst && dst->ready && !src) {
         for(unsigned j=0;j<doc->rig_count;j++) {
            char endpoint[128];
            const gboolean hq=dst->rate==44100 || dst->rate==48000;
            g_snprintf(endpoint,sizeof(endpoint),"%s.%s",doc->rigs[j].uuid,
                       hq?"mix.rx.hq":"mix.rx.lq");
            if(strcmp(edge->source,endpoint) ||
               (dst->rate!=16000 && !hq)) continue;
            g_strlcpy(next[count].source,edge->source,sizeof(next[count].source));
            rrserver_ic_processor_name(edge->target,next[count].target);
            next[count].rate=dst->rate;
            count++;
            break;
         }
      } else if(src && dst && src->ready && dst->ready &&
                src->rate && src->rate==dst->rate) {
         rrserver_ic_processor_name(edge->source,next[count].source);
         rrserver_ic_processor_name(edge->target,next[count].target);
         next[count].rate=src->rate;
         count++;
      }
   }
   g_mutex_lock(&server_ic_route_lock);
   if(count) memcpy(server_ic_routes,next,count*sizeof(next[0]));
   server_ic_route_count=count;
   g_mutex_unlock(&server_ic_route_lock);
}
static gboolean server_ic_reconcile(gpointer unused) {
   (void)unused;
   server_ic_reconcile_source=0;
   if(g_atomic_int_get(&server_audio_stopping)) return G_SOURCE_REMOVE;
   size_t count=rrserver_audio_routing_ic_hosts(NULL,0);
   rrserver_ic_host_info_t *desired=g_new0(rrserver_ic_host_info_t,MAX(count,1));
   const size_t host_capacity=count;
   count=MIN(rrserver_audio_routing_ic_hosts(desired,host_capacity),host_capacity);
   rr_audio_route_document_t *doc=g_new0(rr_audio_route_document_t,1);
   const gboolean have_doc=rrserver_audio_routing_sink_snapshot(doc);
   rr_compound_catalog_t *catalog=have_doc && doc->compound_catalog[0] ?
      rr_compound_catalog_parse(doc->compound_catalog,NULL,0):NULL;
   if(!have_doc) {
      g_free(doc);g_free(desired);
      return G_SOURCE_REMOVE;
   }
   if(!server_ic_workers)
      server_ic_workers=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
   /* A child may have exited unexpectedly since last reconciliation.
    * Check the manager's real PID inventory; cached desired state is not
    * evidence that the subprocess remains alive. */
   size_t live_count=fwdsp_stats_snapshot(NULL,0);
   fwdsp_worker_stats_t *live=g_new0(fwdsp_worker_stats_t,MAX(live_count,1));
   const size_t live_cap=live_count;
   live_count=MIN(fwdsp_stats_snapshot(live,live_cap),live_cap);
   /* Retire only workers whose exact instance and definition no longer
    * exist in the active graph. Unrelated media processors are untouched. */
   GHashTableIter it;
   gpointer key,value;
   g_hash_table_iter_init(&it,server_ic_workers);
   while(g_hash_table_iter_next(&it,&key,&value)) {
      const char *name=key;
      server_ic_running_t *running=value;
      gboolean keep=FALSE,alive=FALSE;
      char worker_name[80];
      rrserver_ic_processor_name(name,worker_name);
      for(size_t j=0;j<live_count;j++)
         if(!strcmp(live[j].name,worker_name)) alive=TRUE;
      for(size_t j=0;j<count;j++)
         if(!strcmp(desired[j].instance_path,name) &&
            !strcmp(desired[j].definition_id,running->definition) &&
            desired[j].definition_revision==running->revision &&
            !strcmp(desired[j].provider,"gst-host")) keep=TRUE;
      if(keep && alive) {
         const gboolean ready=fwdsp_audio_native_processor_ready(worker_name);
         if(ready && !running->ready)
            Log(LOG_DEBUG,"audio.ic",
                "IC worker READY: instance=%s process=%s rate=%u Hz; "
                "reconciling saved typed graph cables (no automatic wiring)",
                name,worker_name,running->rate);
         running->ready=ready;
         /* A PID is not a ready pipeline. Retire stuck startup attempts;
          * the existing per-revision retry backoff applies to replacements. */
         if(!ready && g_get_monotonic_time()-running->started_us>10*G_TIME_SPAN_SECOND) {
            Log(LOG_WARN,"audio.ic",
                "IC worker startup timed out: instance=%s process=%s "
                "elapsed>10s; retiring unready process. "
                "Check GStreamer initialization, missing elements and pipeline stderr.",
                name,worker_name);
            alive=FALSE;
         }
      }
      if(!keep || !alive) {
         char worker[80];
         rrserver_ic_processor_name(name,worker);
         (void)fwdsp_processor_stop(worker);
         g_hash_table_iter_remove(&it);
         Log(keep ? LOG_WARN : LOG_DEBUG,"audio.ic",
             "IC worker retired: instance=%s process=%s reason=%s; "
             "saved graph wiring %s",
             name,worker,keep?"process stopped or not READY":"instance/revision removed",
             keep?"will be retried after backoff":"is no longer active");
      }
   }
   for(size_t i=0;i<count;i++) {
      const rrserver_ic_host_info_t *host=&desired[i];
      if(strcmp(host->provider,"gst-host") ||
         g_hash_table_contains(server_ic_workers,host->instance_path))
         continue;
      /* A broken plugin or unavailable fwdsp must not spawn/exit in a
       * 2-second tight loop. A changed definition revision gets an
       * independent retry key and can be attempted immediately. */
      if(!server_ic_attempts)
         server_ic_attempts=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
      gchar *attempt_key=g_strdup_printf("%s:%s:0x%llx",
          host->instance_path,host->definition_id,
          (unsigned long long)host->definition_revision);
      gint64 *attempted=g_hash_table_lookup(server_ic_attempts,attempt_key);
      const gint64 tick=g_get_monotonic_time();
      if(attempted && tick-*attempted<15*G_TIME_SPAN_SECOND) {
         g_free(attempt_key);
         continue;
      }
      gint64 *stamp=g_new(gint64,1);
      *stamp=tick;
      g_hash_table_replace(server_ic_attempts,attempt_key,stamp);
      char reason[256]={0};
      unsigned rate=0;
      char *pipeline=catalog?rr_pipeline_compound_gst_compile(catalog,
         host->definition_id,&rate,reason,sizeof(reason)):NULL;
      if(!pipeline) {
         Log(LOG_WARN,"audio.ic","IC %s not started: %s",
             host->instance_path,*reason?reason:
             "requires one PCM input/output and a connected linear GStreamer chain");
         continue;
      }
      char worker[80];
      rrserver_ic_processor_name(host->instance_path,worker);
      /* Native mode provides the same readiness contract at every PCM rate. */
      gboolean started=fwdsp_audio_native_processor_start(worker,pipeline,
                                           server_ic_output_forward,NULL);
      if(started) {
         server_ic_running_t *running=g_new0(server_ic_running_t,1);
         g_strlcpy(running->definition,host->definition_id,sizeof(running->definition));
         running->revision=host->definition_revision;
         running->rate=rate;
         running->started_us=g_get_monotonic_time();
         g_hash_table_insert(server_ic_workers,g_strdup(host->instance_path),running);
         Log(LOG_DEBUG,"audio.ic","Spawned isolated %u Hz GStreamer IC %s (%s rev 0x%llx); awaiting PLAYING; pins disconnected",
             rate,host->instance_path,host->definition_id,
             (unsigned long long)host->definition_revision);
      } else {
         Log(LOG_WARN,"audio.ic",
             "IC worker could not start: instance=%s definition=%s "
             "revision=0x%llx PCM-rate=%u Hz; retry after 15s. "
             "Check fwdsp child capacity, GStreamer plugin availability and pipeline stderr.",
             host->instance_path,host->definition_id,
             (unsigned long long)host->definition_revision,rate);
      }
      g_free(pipeline);
   }
   server_ic_routes_publish(doc);
   rr_compound_catalog_free(catalog);
   g_free(doc);
   g_free(desired);
   g_free(live);
   return G_SOURCE_REMOVE;
}
static void server_ic_schedule(void) {
   if(!g_atomic_int_get(&server_audio_stopping) && !server_ic_reconcile_source)
      server_ic_reconcile_source=g_idle_add(server_ic_reconcile,NULL);
}
static gboolean server_ic_retry(gpointer unused) {
   (void)unused;
   if(g_atomic_int_get(&server_audio_stopping)) {
      server_ic_retry_source=0;
      return G_SOURCE_REMOVE;
   }
   server_ic_schedule();
   return G_SOURCE_CONTINUE;
}
static void server_ic_shutdown(void) {
   server_ic_routes_clear();
   if(server_ic_retry_source) {
      g_source_remove(server_ic_retry_source);
      server_ic_retry_source=0;
   }
   if(server_ic_reconcile_source) {
      g_source_remove(server_ic_reconcile_source);
      server_ic_reconcile_source=0;
   }
   if(server_ic_attempts) {
      g_hash_table_destroy(server_ic_attempts);
      server_ic_attempts=NULL;
   }
   if(server_ic_workers) {
      GHashTableIter it;
      gpointer key,value;
      g_hash_table_iter_init(&it,server_ic_workers);
      while(g_hash_table_iter_next(&it,&key,&value)) {
         char worker[80];
         rrserver_ic_processor_name((const char *)key,worker);
         (void)fwdsp_processor_stop(worker);
      }
      g_hash_table_destroy(server_ic_workers);
      server_ic_workers=NULL;
   }
}

/* The server's admitted talker owns one rig/VFO. Shared RX follows that rig's TX. */
static bool media_rx_has_talker(rr_server_rig_t *radio, const struct rr_mediachan *channel) {
   rrconn_t *talker = whos_talking();

   return radio && rig.ptt_rig == radio && talker && (channel->vfo == RR_BINFRAME_VFO_NA || talker->ptt_vfo == 'A' + channel->vfo);
}

static void media_feed_rx_format(rr_server_rig_t *radio, const void *samples,
                                 size_t len, bool talkback,
                                 unsigned rate, unsigned channels) {
   const uint8_t index = rr_rig_registry_media_index(rig.rigs, radio);
   /* One PTT snapshot selects exactly one source for the existing RX
    * channel. We never create another talkback subscription or pause the
    * receiver's decoders. */
   rrconn_t *talker = whos_talking();
   const bool keyed = talker && rig.ptt_rig == radio;
   const unsigned tx_vfo = keyed && talker->ptt_vfo >= 'A' &&
      talker->ptt_vfo <= 'Z' ? (unsigned)(talker->ptt_vfo - 'A') :
      RR_BINFRAME_VFO_NA;

   for (int i = 0; i < MAX_MEDIA_CHANNELS; i++) {
      struct rr_mediachan *channel = &media_channels[i];

      if (!channel->uuid[0] || channel->subsystem != RR_BINFRAME_SUBSYS_AUDIO || channel->direction != RR_BINFRAME_DIR_RX || channel->rig != index ||
          !channel->codec[0] || index == RR_BINFRAME_RIG_NA) {
         continue;
      }
      rr_audio_codec_format_t wire_pcm = {0};
      if (rr_audio_codec_format(channel->codec, &wire_pcm)) {
         if (wire_pcm.pcm_rate_hz != rate ||
             wire_pcm.pcm_channels != channels) continue;
      } else if (rate != 16000 || channels != 1) {
         /* Custom/legacy encoder recipes retain the canonical 16k mono
          * contract unless they acquire explicit format descriptors. */
         continue;
      }

      /* A keyed half-duplex rig produces no physical RX audio, even
       * on its other VFO. Talkback uses the same channel UUID, encoder,
       * subscription and decoder/recorder fanout as ordinary radio RX. */
      if (!rrserver_media_halfduplex_rx_select(
             keyed, tx_vfo, channel->vfo, talkback)) {
         continue;
      }

      /* Synthetic test codecs own their fwdsp source; never inject a second graph PCM source. */
      if (channel->codec[3] == 'T' || channel->codec[3] == 'P') {
         continue;
      }

      if (!ws_media_channel_has_subscribers(channel) && !media_always_record(channel)) {
         continue;
      }

      /* The graph's network-transport sink owns this encoder. A cached
       * fwdsp instance is not necessarily a live worker: it can have exited,
       * lost its input pipe or reached zero references during negotiation.
       * Retire invalid workers before attempting to feed their stdin. */
      struct fwdsp_subproc *encoder =
         fwdsp_find_channel_instance(channel->codec, true, channel->uuid);
      if (encoder && (encoder->process.pid <= 0 || encoder->fw_stdin < 0)) {
         Log(LOG_WARN, "media.encoder",
             "Restarting unhealthy RX encoder %.4s channel=%s pid=%ld input-fd=%d",
             channel->codec, channel->uuid, (long)encoder->process.pid,
             encoder->fw_stdin);
         fwdsp_codec_stop_channel_immediate(channel->codec, true, channel->uuid);
         encoder = NULL;
      }
      if (!encoder || encoder->refcount <= 0) {
         if (fwdsp_codec_start(channel->codec, true, channel->uuid) < 0) {
            if (rig_rx_write_warned[i] == 0 || now < rig_rx_write_warned[i] ||
                now - rig_rx_write_warned[i] >= 5) {
               rig_rx_write_warned[i] = now;
               Log(LOG_WARN, "media.encoder",
                   "Cannot start graph RX encoder %.4s channel=%s room=%s",
                   channel->codec, channel->uuid, channel->room);
            }
            continue;
         }
      }

      const bool queued=fwdsp_write_channel_samples(
         channel->codec, true, channel->uuid, samples, len);
      if (queued && !rig_rx_pcm_queued_logged[i]) {
         rig_rx_pcm_queued_logged[i]=true;
         Log(LOG_DEBUG,"media.encoder",
             "First encoded RX source PCM queued: codec=%.4s channel=%s rate=%u channels=%u bytes=%zu talkback=%s",
             channel->codec,channel->uuid,rate,channels,len,
             talkback?"yes":"no");
      }
      if (!queued &&
          (rig_rx_write_warned[i] == 0 || now < rig_rx_write_warned[i] || now - rig_rx_write_warned[i] >= 5)) {
         rig_rx_write_warned[i] = now;
         char description[512];
         struct fwdsp_subproc *current =
            fwdsp_find_channel_instance(channel->codec, true, channel->uuid);
         Log(LOG_WARN, "media.encoder",
             "Graph %s PCM rejected by %.4s RX encoder: %s (rate=%u channels=%u bytes=%zu worker=%s pid=%ld stdin=%d refs=%d)",
             talkback ? "talkback" : "rig RX", channel->codec,
             media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)),
             rate, channels, len, current ? "found" : "missing",
             current ? (long)current->process.pid : -1L,
             current ? current->fw_stdin : -1,
             current ? current->refcount : 0);
      }
   }
}

/* Every RF RX and decoded talker buffer targets this same RX-channel
 * encoder, subject to the committed graph cable and PTT source selector.
 * Preserve the producer's native PCM contract; mismatched RX codecs are
 * not silently resampled or converted. */
static void server_rx_channel_pcm(rr_server_rig_t *radio, const void *pcm,
                                  size_t bytes, unsigned rate,
                                  unsigned channels, bool decoded_tx) {
   if (!radio || !pcm || !bytes || !channels ||
       bytes % (sizeof(int16_t) * channels)) {
      return;
   }
   char id[128];
   rr_audio_route_port_descriptor_t port;
   if (!rr_audio_route_transport_id(rr_server_rig_id(radio), id, sizeof(id)) ||
       !rr_audio_route_transport_port_format_at(
          id, false, rate, channels, 0, &port) ||
       port.output || port.rate_hz != rate) {
      return;
   }
   server_pcm_account_rig(rr_server_rig_id(radio), "transport.rx", false,
                          bytes / (sizeof(int16_t) * channels));
   media_feed_rx_format(radio, pcm, bytes, decoded_tx, rate, channels);
}

/* Same headless 16 kHz PCM mixer used in rrclient. Each rig has its own
 * stream/clock; no two radios are ever mixed accidentally.  The execution
 * host owns endpoints and the server owns graph state. */
typedef struct {
   rr_server_rig_t *radio;
   rr_audio_engine_t *engine;        /* RX 16k PCM bus; fwdsp codecs remain 16k */
   rr_audio_engine_t *transport_mix; /* capture and ordinary 16k sources -> one fwdsp feed */
   rr_audio_engine_t *aux_mix;       /* ordinary 16k PCM consumer/mixer; modem adapter is one endpoint */
   rr_audio_engine_t *rx_hq;         /* Native-rate RX sound-card mixer */
   volatile gint graph_capture_mask; /* Active graph microphone destination L/R */
   rr_audio_engine_t *tx_hq;         /* 16k TX sources -> native sound-card rate */
   /* Control-thread publication binds a complete immutable-by-epoch
    * matrix and route to the actual running PCM host. Every output clock
    * holds server_pcm_output_gate as reader while consuming this state. */
   rr_audio_route_matrix_t execution_matrix;
   rrserver_audio_route_t execution_route;
   unsigned execution_tci_rx_mask; /* Committed typed TCI RX L/R cables. */
   unsigned execution_tci_tx_mask; /* Independently patched TX L/R lanes. */
   rr_ag_rate_transition_t *execution_graph; /* Retained prepared DSP epoch. */
   gint execution_generation;
   bool execution_bound;
   unsigned hq_rate;

} rr_server_audio_host_t;
/* A physical sound-card node owns ONE fwdsp playback worker and one
 * native-rate clock, regardless of how many rigs feed its speaker pins.
 * Rig callbacks only publish per-lane PCM; the sink thread mixes and
 * writes precisely one interleaved frame per device clock tick. */
static unsigned server_audio_rate(rr_server_rig_t *radio);

/* Independent graph capture cards are unrelated to per-rig hardware
 * backends. The card exists once, and its lanes feed selected HQ mixers. */
typedef struct {
   char rig_uuid[64], stream_id[48];
   unsigned source_channel, target_channel, gain_percent;
   guint64 accepted_frames, rejected_frames; /* 15s physical RX diagnosis */
   const char *reported_rejection;
} rr_graph_capture_lane_t;
typedef struct {
   char name[256], pcm_key[64];
   unsigned rate, channels;
   GPtrArray *lanes; /* rr_graph_capture_lane_t */
   rr_audio_host_endpoint_t *native;
   bool observed_ready, first_pcm_logged;
   bool software_generator;
   rrpb_live_generator generator; /* Pinned module execution, never builtin DSP. */
   double generator_params[5];
   gint64 stats_at_us;
   guint64 pcm_buffers, nonzero_buffers, admitted_frames, rejected_frames;
} rr_graph_capture_t;
static GPtrArray *graph_captures;
/* Capture inventory is published by the core and borrowed by the worker.
 * Never close endpoints or join a worker while holding this lock. */
static GMutex graph_capture_lock;
static GThread *graph_audio_thread;
static GMutex graph_audio_wait_lock;
static GCond graph_audio_wait;
static void graph_capture_poll_locked(void);
static gint64 graph_audio_last_tick_us, graph_audio_stats_start_us;
static guint64 graph_audio_tick_count, graph_audio_late_ticks, graph_audio_skipped_ticks;
static gboolean graph_audio_clock_degraded;
#define GRAPH_AUDIO_PERIOD_US 20000
static guint graph_audio_max_gap_ms;
static guint64 graph_audio_work_total_us, graph_audio_slow_work;
static guint graph_audio_max_work_us;
/* The capture graph owns stable IDs, clocks, routing and PTT policy.
 * Only oscillator/noise state lives in the dynamically replaceable module. */
#ifndef RRPB_MODULE_DIR
#error "Server graph generators require a packaged patchbay module directory"
#endif
static rrpb_registry *graph_generator_registry;
static rrpb_watch *graph_generator_watch;
static guint graph_generator_reload_source;
static gboolean graph_generator_reload_tick(gpointer unused);
static const char *graph_generator_type(const char *name) {
   static const char *const names[]={
      "sine","two-tone","sweep","white","pink","silence"
   };
   static const char *const types[]={
      "rr-core:generator/sine","rr-core:generator/two-tone",
      "rr-core:generator/sweep","rr-core:generator/white",
      "rr-core:generator/pink","rr-core:generator/silence"
   };
   if(!name || !g_str_has_prefix(name,"testgen:"))return NULL;
   for(unsigned i=0;i<G_N_ELEMENTS(names);i++) {
      const char *id=name+8;
      size_t len=strlen(names[i]);
      if(strncmp(id,names[i],len) || id[len]!=':')continue;
      id+=len+1;
      if(!*id || *id=='0')return NULL;
      for(const char *p=id;*p;p++)
         if(*p<'0' || *p>'9')return NULL;
      return types[i];
   }
   return NULL;
}
static uint32_t graph_generator_seed(const char *id) {
   uint32_t hash=UINT32_C(2166136261);
   for(const unsigned char *p=(const unsigned char *)id;*p;p++)
      hash=(hash^*p)*UINT32_C(16777619);
   return hash;
}
static bool graph_generator_registry_ready(void) {
   if(!graph_generator_registry)
      graph_generator_registry=rrpb_registry_new(NULL);
   if(!graph_generator_registry)return false;
   unsigned rejected=0;
   (void)rrpb_registry_scan(graph_generator_registry,RRPB_MODULE_DIR,&rejected);
   if(rejected)Log(LOG_WARN,"audio.plugins",
      "Rejected %u incompatible server generator modules",rejected);
   return true;
}
static bool graph_generator_attach(rr_graph_capture_t *card) {
   if(!card || !card->generator.type_id || !graph_generator_registry_ready())
      return false;
   rrpb_lease *lease=rrpb_registry_acquire(graph_generator_registry,
                                            card->generator.type_id);
   const rrpb_generator_api_v1 *api=rrpb_lease_generator(lease);
   void *instance=api && api->create ?
      api->create(card->generator.type_id,card->rate,card->channels,
                  card->generator.seed):NULL;
   const double *p=card->generator_params;
   if(!instance || !api->configure ||
      !api->configure(instance,p[0],p[1],p[2],p[3],p[4])) {
      if(api && instance)api->destroy(instance);
      rrpb_lease_release(lease);
      return false;
   }
   card->generator.lease=lease;
   card->generator.instance=instance;
   return true;
}
static void graph_generator_modules_changed(unsigned loaded,unsigned rejected,
                                            void *user) {
   (void)user;
   if(rejected)Log(LOG_WARN,"audio.plugins",
      "Rejected %u installed server generator modules",rejected);
   if(loaded && !graph_generator_reload_source)
      graph_generator_reload_source=g_timeout_add_seconds(
         1,graph_generator_reload_tick,NULL);
}
/* Called from the running server reactor context, never a PCM worker or
 * administrative graph-save callback with a dormant main context. */
void rrserver_media_native_generators_start(void) {
   if(!graph_generator_registry_ready() || graph_generator_watch)return;
   GError *error=NULL;
   graph_generator_watch=rrpb_watch_new(
       graph_generator_registry,RRPB_MODULE_DIR,
       graph_generator_modules_changed,NULL,&error);
   if(error) {
      Log(LOG_WARN,"audio.plugins",
          "Server generator module watcher unavailable: %s",error->message);
      g_error_free(error);
   }
}
void rrserver_media_host_audio_poll(void);
static rr_server_audio_host_t *server_audio_host_get_locked(rr_server_rig_t *);
static void server_audio_sync_rx_gains(rr_server_audio_host_t *);

/* Bind a newly validated route to an already running per-rig PCM host.
 * Called under server_audio_lock and the output gate's writer lock on
 * publication (or before first host exposure during initial creation).
 * No mixer callback reads route_doc; old generations finish before these
 * value copies are made, and no DSP is freed on the audio thread. */
/* Two fixed graph processors already have real FIR DSP in these mixers.
 * Bind them by source identity and exact native clocks. Never accept an
 * unrecognized prepared processor as if a running effect exists. */
static bool server_audio_bind_fixed_dsp(rr_server_audio_host_t *host,
                                        const rr_ag_rate_transition_t *graph,
                                        const char *uuid) {
   rr_audio_stream_status_t capture = {0}, playback = {0};
   if (!host || !rr_audio_engine_stream_status(host->engine, "rig.rx.hq", &capture) ||
       !rr_audio_engine_stream_status(host->tx_hq, "rig.tx.16", &playback) ||
       capture.source.sample_rate_hz != host->hq_rate ||
       capture.mixer_rate_hz != 16000 || !capture.resampling ||
       playback.source.sample_rate_hz != 16000 ||
       playback.mixer_rate_hz != host->hq_rate || !playback.resampling)
      return false;
   if (!graph) return false; /* No executable graph, no PCM binding. */
   const rr_audio_graph_snapshot_t *snapshot =
      rr_audio_graph_rate_transition_graph(graph);
   if (!snapshot || snapshot->node_count > RR_AUDIO_GRAPH_MAX_NODES)
      return false;
   char prefix[96];
   g_snprintf(prefix, sizeof(prefix), "%s.", uuid);
   for (guint i = 0; i < snapshot->node_count; i++) {
      const rr_ag_view_node_t *node = &snapshot->nodes[i];
      if (node->type != RR_AG_PROCESSOR ||
          !g_str_has_prefix(node->id, prefix)) continue;
      const char *suffix = node->id + strlen(prefix);
      if (!strcmp(suffix, "capture.src.lq") ||
          !strcmp(suffix, "playback.src.hq")) continue; /* Bound to live engine FIRs. */
      /* Other executable processors need an explicit prepare, process and
       * retire adapter before publication; don't invent a live binding. */
      return false;
   }
   return true;
}
static bool server_audio_bind_host_locked(rr_server_audio_host_t *host,
                                           gint generation) {
   if (!host || !host->radio) return false;
   const char *uuid = rr_server_rig_id(host->radio);
   rr_audio_route_matrix_t matrix = {0};
   if (!uuid || !rrserver_audio_routing_plan_rig(uuid, &matrix)) {
      host->execution_bound = false;
      return false;
   }
   rr_ag_rate_transition_t *graph =
      rrserver_audio_routing_active_rate_transition_ref();
   if (!server_audio_bind_fixed_dsp(host, graph, uuid)) {
      rr_audio_graph_rate_transition_free(graph);
      host->execution_bound = false;
      return false;
   }
   rrserver_audio_route_t route = rrserver_audio_routing_current_rig(uuid);
   rr_ag_rate_transition_t *old = host->execution_graph;
   host->execution_matrix = matrix;
   host->execution_route = route;
   host->execution_tci_rx_mask=
      (rrserver_audio_routing_tci_rx_channel(uuid,0)?
       RR_AG_CHANNEL_LEFT:0u) |
      (rrserver_audio_routing_tci_rx_channel(uuid,1)?
       RR_AG_CHANNEL_RIGHT:0u);
   host->execution_tci_tx_mask=
      (rrserver_audio_routing_tci_tx_channel(uuid,0)?
       RR_AG_CHANNEL_LEFT:0u) |
      (rrserver_audio_routing_tci_tx_channel(uuid,1)?
       RR_AG_CHANNEL_RIGHT:0u);
   host->execution_graph = graph;
   host->execution_generation = generation;
   host->execution_bound = true;
   /* The publication writer gate has already drained all old callbacks. */
   rr_audio_graph_rate_transition_free(old);
   return true;
}
static void server_audio_rebind_hosts_locked(gint generation) {
   if (!server_audio_hosts) return;
   GHashTableIter iter;
   gpointer key, value;
   g_hash_table_iter_init(&iter, server_audio_hosts);
   while (g_hash_table_iter_next(&iter, &key, &value)) {
      rr_server_audio_host_t *host = value;
      const bool bound = server_audio_bind_host_locked(host, generation);
      /* Drop pre-publication PCM before any new route can play. */
      rr_audio_engine_reset_all(host->engine);
      rr_audio_engine_reset_all(host->rx_hq);
      rr_audio_engine_reset_all(host->transport_mix);
      rr_audio_engine_reset_all(host->aux_mix);
      rr_audio_engine_reset_all(host->tx_hq);
      if (!bound)
         Log(LOG_WARN, "audio.graph", "Rig host failed to bind PCM routing generation %d", generation);
   }
}

static bool graph_capture_connected(const char *uuid);
/* The RustyAxe device worker never calls a mixer. Drain its bounded
 * capture queue here on the server core context and fan out independent
 * source channels into each explicitly wired rig's HQ L/R mixer lane. */
/* The core creates and detaches hosts. The capture worker must never
 * walk the mutable rig registry or create a host. A host in this table
 * owns a live rig until detach removes it under server_audio_lock. */
static rr_server_audio_host_t *graph_capture_host_locked(const char *uuid) {
   if (!server_audio_hosts) {
      return NULL;
   }
   GHashTableIter iter;
   gpointer value;
   g_hash_table_iter_init(&iter, server_audio_hosts);
   while (g_hash_table_iter_next(&iter, NULL, &value)) {
      rr_server_audio_host_t *host = value;
      if (host->radio && !g_ascii_strcasecmp(rr_server_rig_id(host->radio), uuid)) {
         return host;
      }
   }
   return NULL;
}
static void graph_capture_pcm(const int16_t *pcm, size_t frames, void *userdata) {
   rr_graph_capture_t *capture = userdata;
   if (!capture || !pcm || !frames || frames > 4096 || g_atomic_int_get(&server_audio_stopping)) {
      return;
   }
   if (!capture->first_pcm_logged) {
      capture->first_pcm_logged = true;
      Log(LOG_DEBUG, "audio.device", "SrvRouting %s %s: first %zu PCM frames; %u rig lane(s)",
          capture->software_generator ? "generator" : "physical capture",
          capture->name, frames, capture->lanes->len);
   }
   /* Diagnostic counters distinguish rendered/nonzero source PCM from
    * actual mixer admission, without dumping PCM or adding hidden edges. */
   capture->pcm_buffers++;
   rr_audio_graph_pcm_account(capture->pcm_key, TRUE, frames);
   gboolean nonzero = FALSE;
   for (size_t i = 0; i < frames * capture->channels; i++)
      if (pcm[i]) {
         nonzero = TRUE;
         break;
      }
   if (nonzero) capture->nonzero_buffers++;
   /* One bounded scratch lane on the core stack. No per-tick heap
    * allocation even when multiple rigs share the same capture card. */
   int16_t mono[4096];
   g_mutex_lock(&server_audio_lock);
   for (guint i = 0; i < capture->lanes->len; i++) {
      rr_graph_capture_lane_t *lane = g_ptr_array_index(capture->lanes, i);
      /* A capture worker can outlive a graph revision until reload.
       * Never deliver its old source lane to a newly wired RX mixer. */
      if (!rrserver_audio_routing_capture_edge_live(lane->rig_uuid, capture->name,
            capture->rate, capture->channels, lane->source_channel, lane->target_channel, lane->gain_percent))
         continue;
      rr_server_audio_host_t *host = graph_capture_host_locked(lane->rig_uuid);
      if (!host || !host->rx_hq) {
         continue;
      }
      rr_pcm_channel_view_s16_t channel = {0};
      if (!rr_pcm_channel_view_interleaved_s16(&channel, pcm,
                                               capture->channels, lane->source_channel))
         continue;
      for (size_t n = 0; n < frames; n++) {
         gint sample = channel.samples[n * channel.stride];
         mono[n] = (int16_t)CLAMP(sample * (gint)lane->gain_percent / 100, -32768, 32767);
      }
      server_audio_sync_rx_gains(host);
      /* The graph edge is valid, but the executable mixer can still
       * reject a missing/muted input. Retain diagnostics per explicit
       * cable so the next 15s report names the actual rejecting stream. */
      if (rr_audio_engine_push_pcm(host->rx_hq, lane->stream_id, mono, frames)) {
         capture->admitted_frames += frames;
         lane->accepted_frames += frames;
         /* Mixer input totals count accepted frames per explicitly wired lane. */

      } else {
         capture->rejected_frames += frames;
         lane->rejected_frames += frames;
      }
   }
   g_mutex_unlock(&server_audio_lock);
   const gint64 now_us = g_get_monotonic_time();
   if (!capture->stats_at_us) capture->stats_at_us = now_us;
   if (now_us - capture->stats_at_us >= 15000000) {
      /* Idle/squelched audio is normally silent. Only a failed route is a warning. */
      Log(LOG_DEBUG,
          "audio.graph.capture",
          "%s %s: pcm-buffers=%llu nonzero-buffers=%llu mixer-admitted-frames=%llu rejected-frames=%llu rate=%u channels=%u",
          capture->software_generator ? "Generator" : "Capture", capture->name,
          (unsigned long long)capture->pcm_buffers,
          (unsigned long long)capture->nonzero_buffers,
          (unsigned long long)capture->admitted_frames,
          (unsigned long long)capture->rejected_frames,
          capture->rate, capture->channels);
      /* Never invent a replacement source or resurrect a disconnected
       * route. Report the actual graph stream, route, rate and health. */
      g_mutex_lock(&server_audio_lock);
      for (guint i = 0; i < capture->lanes->len; i++) {
         rr_graph_capture_lane_t *lane = g_ptr_array_index(capture->lanes, i);
         if (!lane->rejected_frames) {
            if (lane->accepted_frames) {
               lane->reported_rejection = NULL;
            }
            lane->accepted_frames = 0;
            continue;
         }
         rr_server_audio_host_t *host = graph_capture_host_locked(lane->rig_uuid);
         rr_audio_stream_status_t status = {0};
         const bool stream_exists = host && host->rx_hq &&
            rr_audio_engine_stream_status(host->rx_hq, lane->stream_id, &status);
         const char *reason = !host ? "rig-host-missing" :
            !host->rx_hq ? "hq-mixer-missing" :
            !stream_exists ? "capture-stream-missing" :
            status.route == 'M' ? "capture-route-disconnected" :
            status.source.channels != 1 || status.source.sample_rate_hz != capture->rate ?
               "capture-stream-format-mismatch" : "capture-queue-rejected";
         if (g_strcmp0(lane->reported_rejection, reason)) {
            lane->reported_rejection = reason;
            const char *next = !host || !host->rx_hq ? "Check the rig's RX mixer in Remote Routing." :
               !stream_exists || status.route == 'M' ? "Refresh Remote Routing and verify the capture cable and mixer input." :
               status.source.channels != 1 || status.source.sample_rate_hz != capture->rate ?
                  "Match the input format or add an explicit resampler in the graph." :
                  "Check capture queue and mixer timing with Audio devices / no sound.";
            Log(LOG_WARN, "audio.graph.capture",
                "Capture %s: RX mixer rejected PCM for rig %s, input %s (%s). %s",
                capture->name, lane->rig_uuid,
                lane->stream_id, reason, next);
         }
         Log(LOG_DEBUG, "audio.graph.capture",
             "Capture %s lane=%s rig=%s source-ch=%u target-ch=%u "
             "15s-admitted=%llu 15s-rejected=%llu "
             "reason=%s registered=%s route=%c rate=%u mixer-rate=%u "
             "queued-frames=%zu execution-bound=%s",
             capture->name, lane->stream_id, lane->rig_uuid,
             lane->source_channel, lane->target_channel,
             (unsigned long long)lane->accepted_frames,
             (unsigned long long)lane->rejected_frames,
             reason, stream_exists ? "yes" : "no",
             stream_exists ? status.route : '?',
             stream_exists ? status.source.sample_rate_hz : 0,
             stream_exists ? status.mixer_rate_hz : 0,
             stream_exists ? status.queued_frames : 0,
             host && host->execution_bound ? "yes" : "no");
         lane->accepted_frames = lane->rejected_frames = 0;
      }
      g_mutex_unlock(&server_audio_lock);
      capture->stats_at_us = now_us;
      capture->pcm_buffers = capture->nonzero_buffers = 0;
      capture->admitted_frames = capture->rejected_frames = 0;
   }
}
static gboolean graph_audio_tick(gpointer unused) {
   (void)unused;
   if (g_atomic_int_get(&server_audio_stopping)) return G_SOURCE_CONTINUE;
   const gint64 now_us = g_get_monotonic_time();
   if (!graph_audio_stats_start_us) graph_audio_stats_start_us = now_us;
   if (graph_audio_last_tick_us) {
      const gint64 gap_us = now_us - graph_audio_last_tick_us;
      if (gap_us > 30000) graph_audio_late_ticks++;
      if (gap_us > 0)
         graph_audio_max_gap_ms = MAX(graph_audio_max_gap_ms, (guint)(gap_us / 1000));
   }
   graph_audio_last_tick_us = now_us;
   graph_audio_tick_count++;
   const gint64 elapsed_us = now_us - graph_audio_stats_start_us;
   if (elapsed_us >= 30000000) {
      const guint64 expected = (guint64)(elapsed_us / GRAPH_AUDIO_PERIOD_US);
      const gboolean degraded = graph_audio_skipped_ticks > expected / 100 ||
         graph_audio_max_gap_ms >= 100 || graph_audio_slow_work != 0;
      /* Report state changes at operator-visible priority. Detailed clock
       * counters remain available every window in the audio diagnostics. */
      const int level = degraded != graph_audio_clock_degraded ?
         (degraded ? LOG_WARN : LOG_INFO) : LOG_DEBUG;
      Log(level, "audio.graph",
          "Graph clock %s: ticks=%llu expected=%llu skipped-periods=%llu "
          "late-over-30ms=%llu max-gap=%u ms work-total-ms=%llu "
          "work-max-us=%u work-over-20ms=%llu target=20 ms%s",
          degraded ? "degraded" : "healthy",
          (unsigned long long)graph_audio_tick_count,
          (unsigned long long)expected,
          (unsigned long long)graph_audio_skipped_ticks,
          (unsigned long long)graph_audio_late_ticks, graph_audio_max_gap_ms,
          (unsigned long long)(graph_audio_work_total_us / 1000),
          graph_audio_max_work_us,
          (unsigned long long)graph_audio_slow_work,
          degraded ? (graph_audio_slow_work ?
             "; inspect PCM graph work duration" :
             "; capture worker missed audio deadlines; inspect CPU scheduling and lock contention") : "");
      graph_audio_clock_degraded = degraded;
      graph_audio_stats_start_us = now_us;
      graph_audio_tick_count = graph_audio_late_ticks = graph_audio_skipped_ticks = 0;
      graph_audio_max_gap_ms = 0;
      graph_audio_work_total_us = graph_audio_slow_work = 0;
      graph_audio_max_work_us = 0;
   }
   /* A dedicated worker owns physical PCM draining and generation.
    * The core only publishes/retires the endpoint inventory. */
   g_mutex_lock(&graph_capture_lock);
   graph_capture_poll_locked();
   for (guint i = 0; graph_captures && i < graph_captures->len; i++) {
      rr_graph_capture_t *card = g_ptr_array_index(graph_captures, i);
      if (!card->software_generator || !card->lanes->len) {
         continue;
      }
      int16_t pcm[960 * 2];
      const unsigned frames = card->rate / 50u;
      const rrpb_generator_api_v1 *api=rrpb_lease_generator(card->generator.lease);
      if(frames && frames<=960 && card->channels<=2) {
         /* Keep the saved graph producer alive but silent when its module
          * is absent. Never execute a hidden builtin generator. */
         if(!api || !card->generator.instance ||
            !api->render(card->generator.instance,pcm,frames))
            memset(pcm,0,frames*card->channels*sizeof(*pcm));
         graph_capture_pcm(pcm,frames,card);
      }
   }
   g_mutex_unlock(&graph_capture_lock);
   /* Includes time waiting for graph/host locks. No catch-up burst
    * when the OS or another worker misses a deadline. */
   const gint64 work_us = g_get_monotonic_time() - now_us;
   if (work_us > 0) {
      graph_audio_work_total_us += (guint64)work_us;
      graph_audio_max_work_us = MAX(graph_audio_max_work_us,
                                   (guint)MIN(work_us, (gint64)G_MAXUINT));
      if (work_us > 20000) graph_audio_slow_work++;
   }
   return G_SOURCE_CONTINUE;
}
/* Absolute monotonic deadlines; a missed period is counted, never
 * replayed as a burst of stale generator samples. The condition variable
 * also lets shutdown wake the thread immediately. */
static gpointer graph_audio_worker(gpointer unused) {
   (void)unused;
   gint64 due = g_get_monotonic_time() + GRAPH_AUDIO_PERIOD_US;
   g_mutex_lock(&graph_audio_wait_lock);
   while (!g_atomic_int_get(&server_audio_stopping)) {
      while (!g_atomic_int_get(&server_audio_stopping) &&
             g_get_monotonic_time() < due) {
         g_cond_wait_until(&graph_audio_wait, &graph_audio_wait_lock, due);
      }
      if (g_atomic_int_get(&server_audio_stopping)) {
         break;
      }
      g_mutex_unlock(&graph_audio_wait_lock);
      const gint64 start = g_get_monotonic_time();
      const guint64 missed = start > due ?
         (guint64)((start - due) / GRAPH_AUDIO_PERIOD_US) : 0;
      graph_audio_skipped_ticks += missed;
      graph_audio_tick(NULL);
      due += (gint64)(missed + 1) * GRAPH_AUDIO_PERIOD_US;
      const gint64 end = g_get_monotonic_time();
      if (due <= end) {
         const guint64 overrun = (guint64)((end - due) / GRAPH_AUDIO_PERIOD_US) + 1;
         graph_audio_skipped_ticks += overrun;
         due += (gint64)overrun * GRAPH_AUDIO_PERIOD_US;
      }
      g_mutex_lock(&graph_audio_wait_lock);
   }
   g_mutex_unlock(&graph_audio_wait_lock);
   return NULL;
}

static void graph_capture_retire(GPtrArray *old) {
   if (!old) {
      return;
   }
   for (guint i = 0; i < old->len; i++) {
      rr_graph_capture_t *card = g_ptr_array_index(old, i);
      if (card->native) rr_audio_host_endpoint_close(card->native);
      card->native = NULL;
      g_mutex_lock(&server_audio_lock);
      for (guint n = 0; n < card->lanes->len; n++) {
         rr_graph_capture_lane_t *edge = g_ptr_array_index(card->lanes, n);
         rr_server_rig_t *radio = rr_rig_registry_find_uuid(rig.rigs, edge->rig_uuid);
         rr_server_audio_host_t *host = radio && server_audio_hosts ? g_hash_table_lookup(server_audio_hosts, radio) : NULL;
         if (host && host->rx_hq) {
            rr_audio_engine_remove_stream(host->rx_hq, edge->stream_id);
         }
      }
      g_mutex_unlock(&server_audio_lock);
      g_ptr_array_unref(card->lanes);
      if(card->generator.instance) {
         const rrpb_generator_api_v1 *api=rrpb_lease_generator(card->generator.lease);
         if(api)api->destroy(card->generator.instance);
      }
      rrpb_lease_release(card->generator.lease);
      g_free(card);
   }
   /* One wired mic lane should be full-level, not half-level. Reset the
    * lane mask when graph sources leave, before new streams are added. */
   g_mutex_lock(&server_audio_lock);
   if (server_audio_hosts) {
      GHashTableIter iter;
      gpointer value;
      g_hash_table_iter_init(&iter, server_audio_hosts);
      while (g_hash_table_iter_next(&iter, NULL, &value)) {
         rr_server_audio_host_t *host = value;
         g_atomic_int_set(&host->graph_capture_mask, 0);
      }
   }
   g_mutex_unlock(&server_audio_lock);
   g_ptr_array_unref(old);
}
static void graph_capture_stop(void) {
   /* Wait for the current tick to leave the borrowed inventory, then
    * retire it outside the publication lock. */
   g_mutex_lock(&graph_capture_lock);
   GPtrArray *old = graph_captures;
   graph_captures = NULL;
   g_mutex_unlock(&graph_capture_lock);
   graph_capture_retire(old);
}
static bool graph_capture_start(void) {
   rr_audio_route_document_t *doc = g_new0(rr_audio_route_document_t, 1);
   if (!rrserver_audio_routing_sink_snapshot(doc)) {
      g_free(doc);
      return false;
   }
   GPtrArray *fresh = g_ptr_array_new();
   bool ok = true;
   for (unsigned i = 0; i < doc->capture_count && ok; i++) {
      const rr_audio_route_capture_node_t *node = &doc->captures[i];
      unsigned count = 0;
      for (unsigned e = 0; e < doc->capture_edge_count; e++) {
         if (doc->capture_edges[e].capture_index == i) {
            count++;
         }
      }
      if (!count) {
         Log(LOG_DEBUG, "routing", "Capture %s: saved but not connected to any rig RX input (worker intentionally inactive)", node->name);
         continue;
      }
      rr_graph_capture_t *card = g_new0(rr_graph_capture_t, 1);
      g_strlcpy(card->name, node->name, sizeof(card->name));
      rr_audio_graph_pcm_device_key(card->name, card->pcm_key);
      card->rate = node->sample_rate_hz;
      card->channels = node->channels;
      const char *generator_type=graph_generator_type(card->name);
      card->software_generator=generator_type!=NULL;
      if(card->software_generator) {
         const double defaults[]={.10,
            !strcmp(generator_type,"rr-core:generator/two-tone")?700.:1000.,
            1900.,3000.,5.};
         memcpy(card->generator_params,
                node->generator_configured ? node->generator_params : defaults,
                sizeof(card->generator_params));
         card->generator.type_id=generator_type;
         card->generator.rate=card->rate;
         card->generator.channels=card->channels;
         card->generator.seed=graph_generator_seed(card->name);
         if(!graph_generator_attach(card))
            Log(LOG_WARN,"audio.testgen",
                "Graph generator %s has no compatible native module; output MISSING/silent",
                card->name);
      }
      card->lanes = g_ptr_array_new_with_free_func(g_free);
      for (unsigned e = 0; e < doc->capture_edge_count; e++) {
         const rr_audio_route_capture_edge_t *source = &doc->capture_edges[e];
         if (source->capture_index != i) {
            continue;
         }
         rr_server_rig_t *radio = rr_rig_registry_find_uuid(rig.rigs, source->rig_uuid);
         if (!radio) {
            Log(LOG_WARN, "routing", "Capture %s: rig %s is missing", card->name, source->rig_uuid);
            ok = false;
            break;
         }
         rr_graph_capture_lane_t *edge = g_new0(rr_graph_capture_lane_t, 1);
         g_strlcpy(edge->rig_uuid, source->rig_uuid, sizeof(edge->rig_uuid));
         g_snprintf(edge->stream_id, sizeof(edge->stream_id), "graph.capture.%u.%u", i, e);
         edge->source_channel = source->source_channel;
         edge->target_channel = source->target_channel;
         edge->gain_percent = source->gain_percent;
         const rr_pcm_stream_format_t fmt = {.sample_rate_hz = card->rate, .channels = 1, .format = RR_PCM_S16LE};
         g_mutex_lock(&server_audio_lock);
         rr_server_audio_host_t *host = server_audio_host_get_locked(radio);
         const bool disabled = !rr_server_rig_backend(radio);
         const bool wired = disabled || (host && host->rx_hq && server_audio_stream_format_ready(host->rx_hq, edge->stream_id, &fmt) &&
                            rr_audio_engine_route(host->rx_hq, edge->stream_id, edge->target_channel ? 'R' : 'L'));
         if (wired && host) {
            g_atomic_int_or(&host->graph_capture_mask, (gint)(1u << edge->target_channel));
         }
         g_mutex_unlock(&server_audio_lock);
         if (!wired) {
            Log(LOG_WARN, "routing", "Capture %s: cannot wire rig %s", card->name, source->rig_uuid);
            g_free(edge);
            ok = false;
            break;
         }
         g_ptr_array_add(card->lanes, edge);
      }
      if (ok && card->software_generator)
         Log(card->generator.instance ? LOG_DEBUG : LOG_WARN, "audio.testgen",
             "Graph generator %s %s at %u Hz / %u ch; %u explicit RX cable(s); "
             "level=%.1f%% frequency=%.1f Hz second=%.1f Hz sweep-end=%.1f Hz duration=%.2fs",
             card->name,card->generator.instance ? "module ready" : "MISSING (silent)",
             card->rate, card->channels, count,
             card->generator_params[0]*100.,card->generator_params[1],
             card->generator_params[2],card->generator_params[3],
             card->generator_params[4]);
      if (ok && !card->software_generator) {
         const char *device = NULL;
         const bool alsa = !strcmp(rr_audio_device_uri_backend(card->name, &device), "alsa");
         if (!device || !*device || !strcmp(device, "default")) {
            device = NULL;
         }
         const rr_audio_host_pcm_format_t fmt = {.sample_rate = card->rate, .channels = card->channels};
         char dsp_name[32];
         g_snprintf(dsp_name, sizeof(dsp_name), "rrserver-card%u", i);
         const char *provider = alsa ? "alsa" : "pulse";
         if (!rr_audio_host_available(provider)) {
            Log(LOG_WARN, "audio.device",
                "Capture %s: %s provider not registered (cached inventory does not mean it is loaded); "
                "check librustyaxe audio module load and rrserver runtime user", card->name, provider);
         }
         card->native = rr_audio_host_endpoint_new_named(provider, device, RR_AUDIO_HOST_CAPTURE, &fmt, dsp_name);
         if (!card->native) {
            Log(LOG_WARN, "routing",
                "Capture %s: failed opening %s device '%s' at %u Hz / %u channel(s) with %u RX edge(s); "
                "check server audio session, permissions, format, and exclusive-device contention",
                card->name, provider, device ? device : "default", card->rate, card->channels, count);
            ok = false;
         } else {
            Log(LOG_INFO, "routing", "Capture %s: queued %s device '%s' open at %u Hz / %u channel(s), %u RX edge(s); awaiting physical readiness",
                card->name, provider, device ? device : "default", card->rate, card->channels, count);
         }
      }
      g_ptr_array_add(fresh, card); /* also clean up partially wired cards */
   }
   g_free(doc);
   if (!ok) {
      /* An incomplete graph must never be visible to the worker, even
       * for one tick before the core closes the partially opened cards. */
      graph_capture_retire(fresh);
      return false;
   }
   g_mutex_lock(&graph_capture_lock);
   graph_captures = fresh;
   g_mutex_unlock(&graph_capture_lock);
   return true;
}
/* The generator handoff API operates on a contiguous set of live states.
 * Cards stay host-owned; copy the committed leases back BEFORE releasing the
 * PCM capture lock, otherwise the next audio tick could use a retired DSO. */
typedef struct {
   rrpb_live_generator *states;
   rr_graph_capture_t **cards;
   size_t count;
} graph_generator_handoff_ctx;
static bool graph_generator_suspend(void *user) {
   if(rr_ptt_any_active() || g_atomic_int_get(&server_audio_stopping))
      return false;
   g_mutex_lock(&graph_capture_lock);
   if(rr_ptt_any_active() || g_atomic_int_get(&server_audio_stopping)) {
      g_mutex_unlock(&graph_capture_lock);
      return false;
   }
   (void)user;
   return true;
}
static void graph_generator_resume(void *user) {
   graph_generator_handoff_ctx *ctx=user;
   for(size_t i=0;i<ctx->count;i++)
      ctx->cards[i]->generator=ctx->states[i];
   g_mutex_unlock(&graph_capture_lock);
}
/* Watch callback posts this onto the reactor context; no scanner, loader,
 * allocation or state migration ever runs on the 20 ms PCM worker. */
static gboolean graph_generator_reload_tick(gpointer unused) {
   (void)unused;
   if(rr_ptt_any_active() || g_atomic_int_get(&server_audio_stopping))
      return G_SOURCE_CONTINUE;
   size_t count=0,missing=0;
   g_mutex_lock(&graph_capture_lock);
   for(guint i=0;graph_captures && i<graph_captures->len;i++) {
      const rr_graph_capture_t *c=g_ptr_array_index(graph_captures,i);
      if(c->software_generator && c->generator.instance)count++;
   }
   graph_generator_handoff_ctx ctx={0};
   ctx.states=g_new0(rrpb_live_generator,count ? count:1);
   ctx.cards=g_new0(rr_graph_capture_t *,count ? count:1);
   for(guint i=0;graph_captures && i<graph_captures->len;i++) {
      rr_graph_capture_t *c=g_ptr_array_index(graph_captures,i);
      if(!c->software_generator || !c->generator.instance)continue;
      ctx.cards[ctx.count]=c;
      ctx.states[ctx.count++]=c->generator;
   }
   g_mutex_unlock(&graph_capture_lock);
   int swapped=0;
   char *error=NULL;
   if(ctx.count) {
      rrpb_graph_barrier barrier={
         .suspend=graph_generator_suspend,
         .resume=graph_generator_resume,.user=&ctx
      };
      swapped=rrpb_generator_handoff(graph_generator_registry,
                                     ctx.states,ctx.count,&barrier,&error);
   }
   if(swapped<0) {
      Log(LOG_WARN,"audio.plugins",
          "Server generator hot replacement rolled back: %s",
          error ? error : "unknown error");
   }
   g_free(error);
   g_free(ctx.states);
   g_free(ctx.cards);
   /* Previously unavailable providers can activate without deleting the
    * saved graph block or its existing audio wires. */
   g_mutex_lock(&graph_capture_lock);
   for(guint i=0;graph_captures && i<graph_captures->len;i++) {
      rr_graph_capture_t *c=g_ptr_array_index(graph_captures,i);
      if(c->software_generator && !c->generator.instance &&
         graph_generator_attach(c))
         missing++;
   }
   g_mutex_unlock(&graph_capture_lock);
   if(swapped>0 || missing)
      Log(LOG_INFO,"audio.plugins",
          "Server generator modules refreshed: %d upgraded, %zu missing activated",
          swapped,missing);
   if(graph_generator_registry)
      (void)rrpb_registry_collect(graph_generator_registry);
   graph_generator_reload_source=0;
   return G_SOURCE_REMOVE;
}
static void graph_capture_poll_locked(void) {
   /* Called exclusively by the 20 ms capture executor. */
   for (guint i = 0; graph_captures && i < graph_captures->len; i++) {
      rr_graph_capture_t *card = g_ptr_array_index(graph_captures, i);
      /* Software generators are rendered by the same executor. */
      if (card->native) {
         const bool ready = rr_audio_host_endpoint_ready(card->native);
         if (ready != card->observed_ready) {
            Log(ready ? LOG_INFO : LOG_WARN, "audio.device", "SrvRouting capture %s physical device %s",
                card->name, ready ? "ready" : "disconnected; retrying");
            card->observed_ready = ready;
         }
         rr_audio_host_endpoint_drain(card->native, graph_capture_pcm, card, 8);
      }
   }
}
/* Compatibility entry point: the dedicated worker owns all draining. */
/* Only report the actual queue belonging to each named execution boundary.
 * Inactive or multi-input stages without a unique observation remain unknown. */
static void server_pcm_queue(const char *uuid, const char *suffix,
                             rr_audio_engine_t *engine, const char *stream) {
   rr_audio_stream_status_t st = {0};
   if (!engine || !rr_audio_engine_stream_status(engine, stream, &st) ||
       st.route == 'M') {
      return;
   }
   char id[64];
   if (g_snprintf(id, sizeof(id), "%s.%s", uuid, suffix) >= (int)sizeof(id)) return;
   rr_audio_graph_pcm_queue_account(id, st.mixer_rate_hz, st.queued_frames,
      st.queue_range_valid, st.queue_min_frames, st.queue_max_frames,
      st.dropped_frames, st.starvation_events);
}
static void server_pcm_mixer(const char *uuid, const char *suffix, rr_audio_engine_t *engine) {
   rr_audio_mixer_observation_t st = {0};
   char id[64];
   if (!rr_audio_engine_mixer_observation(engine, &st) ||
       g_snprintf(id, sizeof(id), "%s.%s", uuid, suffix) >= (int)sizeof(id)) return;
   rr_audio_graph_pcm_account_set(id, st.input_frames, st.output_frames);
   if (st.queue_known) {
      rr_audio_graph_pcm_queue_account(id, st.rate_hz, st.queued_frames,
         st.queue_range_valid, st.queue_min_frames, st.queue_max_frames,
         st.dropped_frames, st.starvation_events);
   }
}
void rrserver_media_host_audio_poll(void) {
   g_mutex_lock(&server_audio_lock);
   if (server_audio_hosts) {
      GHashTableIter iter;
      gpointer value;
      g_hash_table_iter_init(&iter, server_audio_hosts);
      while (g_hash_table_iter_next(&iter, NULL, &value)) {
         rr_server_audio_host_t *host = value;
         if (!host->execution_bound) continue;
         const char *id = rr_server_rig_id(host->radio);
         server_pcm_mixer(id, "mix.rx.hq", host->rx_hq);
         server_pcm_mixer(id, "mix.rx.lq", host->engine);
         server_pcm_mixer(id, "mix.tx.hq", host->tx_hq);
         server_pcm_queue(id, "resample.rx.lq", host->engine, "rig.rx.hq");
         server_pcm_queue(id, "gain.codec", host->transport_mix, "capture.16");
         server_pcm_queue(id, "gain.modem", host->aux_mix, "capture.16");
      }
   }
   g_mutex_unlock(&server_audio_lock);
}

typedef struct {
   char rig_uuid[64];
   unsigned source_channel, sink_channel, gain_percent;
   int16_t *samples; /* 20ms mono at the physical card clock */
   bool ready;
} rr_graph_sink_lane_t;
typedef struct {
   GMutex lock;
   GThread *thread;
   bool stopping;
   unsigned rate, channels, frames, lane_count;
    rr_audio_host_endpoint_t *native;
   char worker[80];
   char device[256]; /* Exact graph-owned physical endpoint identity. */
   char pcm_key[64];
   rr_graph_sink_lane_t *lanes;
   bool observed_ready;
} rr_graph_sink_t;
static GMutex graph_sinks_lock;
static GPtrArray *graph_sinks;

static gpointer graph_sink_clock(gpointer data) {
   rr_graph_sink_t *sink = data;
   const size_t samples = (size_t)sink->frames * sink->channels;
   int16_t *output = g_new0(int16_t, samples);
   rr_audio_channel_edge_t *edges = g_new0(rr_audio_channel_edge_t, MAX(sink->lane_count, 1u));
   gint64 next = g_get_monotonic_time();
   gint64 stats_at = next;
   guint64 periods = 0, ready_lane_periods = 0, audible_periods = 0;
   guint64 submitted_periods = 0, device_ready_periods = 0;
   while (true) {
      gint64 now = g_get_monotonic_time();
      if (now < next) {
         g_usleep((gulong)(next - now));
      }
      next += 20000;
      now = g_get_monotonic_time();
      if (next < now - 20000) {
         next = now + 20000;
      }
      const bool epoch_valid = server_pcm_output_begin();
      g_mutex_lock(&sink->lock);
      if (sink->native) {
         const bool ready = rr_audio_host_endpoint_ready(sink->native);
         if (ready != sink->observed_ready) {
            Log(ready ? LOG_INFO : LOG_WARN, "audio.device", "SrvRouting playback worker %s physical device %s",
                sink->worker, ready ? "ready" : "disconnected; retrying");
            sink->observed_ready = ready;
         }
      }
      if (sink->stopping) {
         g_mutex_unlock(&sink->lock);
         if (epoch_valid) server_pcm_output_end();
         break;
      }
      unsigned ready_lanes = 0;
      for (unsigned i = 0; i < sink->lane_count; i++) {
         rr_graph_sink_lane_t *lane = &sink->lanes[i];
         /* The publication writer gate excludes a concurrent graph swap.
          * A stale sink worker can never replay an old TX edge after Apply. */
         const bool live = epoch_valid && rrserver_audio_routing_sink_edge_live(
            lane->rig_uuid, sink->device, sink->rate, sink->channels, lane->source_channel,
            lane->sink_channel, lane->gain_percent);
         if (lane->ready && live) ready_lanes++;
         if (!lane->ready || !live)
            memset(lane->samples, 0, sink->frames * sizeof(int16_t));
         lane->ready = false;
         edges[i] = (rr_audio_channel_edge_t){
            .pcm = lane->samples, .source_channels = 1, .source_channel = 0, .sink_channel = lane->sink_channel, .gain_percent = lane->gain_percent};
      }
      /* Drop any buffered pre-publication lanes on a skipped clock tick.
       * Still write a silent buffer so physical playback stays clocked. */
      bool mixed = true;
      if (epoch_valid)
         mixed = rr_audio_channels_mix_s16(output, sink->frames, sink->channels, edges, sink->lane_count);
      else
         memset(output, 0, samples * sizeof(*output));
      g_mutex_unlock(&sink->lock);
      bool nonzero_output = false;
      if (mixed && ready_lanes)
         for (size_t k = 0; k < samples; k++)
            if (output[k]) {
               nonzero_output = true;
               break;
            }
      const bool device_ready = sink->native &&
         rr_audio_host_endpoint_ready(sink->native);
      const bool submitted = mixed && sink->native &&
         rr_audio_host_endpoint_submit(sink->native, output, sink->frames);
      if (epoch_valid) server_pcm_output_end();
      periods++;
      ready_lane_periods += ready_lanes;
      if (nonzero_output) audible_periods++;
      if (device_ready) device_ready_periods++;
      if (submitted) {
         submitted_periods++;
         rr_audio_graph_pcm_account(sink->pcm_key, FALSE, sink->frames);
      }
      /* The TX mixer queue is not the physical soundcard. Report the
       * final sink stage so a silent transmitter can be diagnosed as
       * no incoming PCM, all-zero output, unopened hardware or queueing. */
      const gint64 report_now = g_get_monotonic_time();
      if (report_now - stats_at >= 15000000) {
         Log(LOG_DEBUG, "audio.graph.playback",
             "Sink %s: periods=%llu live-lane-periods=%llu nonzero-output=%llu device-ready=%llu queued=%llu (%u Hz/%u ch)",
             sink->device,
             (unsigned long long)periods,
             (unsigned long long)ready_lane_periods,
             (unsigned long long)audible_periods,
             (unsigned long long)device_ready_periods,
             (unsigned long long)submitted_periods,
             sink->rate, sink->channels);
         periods = ready_lane_periods = audible_periods = 0;
         device_ready_periods = submitted_periods = 0;
         stats_at = report_now;
      }
      if (!submitted) {
         Log(LOG_WARN, "audio.device",
             "Playback stopped on %s (%u Hz/%u ch): %s. %s",
             sink->device, sink->rate, sink->channels,
             mixed ? "device did not accept PCM" : "channel mix failed",
             mixed ? "Check that the output is present and available on the server, then retry the sound card."
                   : "Check the configured channel mapping and rate in Remote Routing.");
         break;
      }
   }
   g_free(edges);
   g_free(output);
   return NULL;
}

static void graph_sink_stop(rr_graph_sink_t *sink) {
   if (!sink) {
      return;
   }
   g_mutex_lock(&sink->lock);
   sink->stopping = true;
   g_mutex_unlock(&sink->lock);
   if (sink->thread) {
      g_thread_join(sink->thread);
   }
   rr_audio_host_endpoint_close(sink->native);
   sink->native = NULL;
   for (unsigned i = 0; i < sink->lane_count; i++) {
      g_free(sink->lanes[i].samples);
   }
   g_free(sink->lanes);
   g_mutex_clear(&sink->lock);
   g_free(sink);
}

/* A virtual sound-device block owns real Pulse/PipeWire sink/source
 * objects, unlike the rrserver-dspN *client stream labels* used by physical
 * endpoints. No local GUI/device is involved: this runs on rrserver.
 * The three modules mirror the already-established rrclient-vrig export:
 * app playback -> TX sink monitor -> patchbay capture,
 * patchbay playback -> internal RX sink -> public RX recording source.
 * This does not grant PTT or create an implicit radio connection. */
typedef struct {
   bool active;
   uint32_t module[3];
} rr_server_virtual_device_t;
static rr_server_virtual_device_t server_virtual_devices[RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES];
static bool server_virtual_devices_initialized;
static void server_virtual_devices_init(void) {
   if (server_virtual_devices_initialized) return;
   for (unsigned slot = 0; slot < RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES; slot++)
      for (unsigned i = 0; i < 3; i++)
         server_virtual_devices[slot].module[i] = UINT32_MAX;
   server_virtual_devices_initialized = true;
}
static bool server_virtual_device_stop(unsigned slot) {
   if (slot >= RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES) return false;
   server_virtual_devices_init();
   rr_server_virtual_device_t *v = &server_virtual_devices[slot];
   for (int i = 2; i >= 0; i--) {
      if (v->module[i] != UINT32_MAX) {
         if (!rr_audio_host_unload_virtual("pulse", v->module[i])) {
            Log(LOG_WARN, "audio.virtual", "Could not release rrserver-dsp%u Pulse module %u", slot, v->module[i]);
            return false;
         }
         v->module[i] = UINT32_MAX;
      }
   }
   v->active = false;
   return true;
}
static bool server_virtual_device_start(unsigned slot) {
   if (slot >= RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES)
      return false;
   server_virtual_devices_init();
   rr_server_virtual_device_t *v = &server_virtual_devices[slot];
   if (v->active)
      return true;
   /* A previous partial startup may have left module IDs pending cleanup.
    * Never overwrite them, even if the Pulse unload initially failed. */
   for (unsigned i = 0; i < 3; i++)
      if (v->module[i] != UINT32_MAX) {
         if (!server_virtual_device_stop(slot)) return false;
         break;
      }
   if (!rr_audio_host_available("pulse")) {
      Log(LOG_WARN, "audio.virtual", "rrserver-dsp%u requires the server's Pulse/PipeWire backend; ALSA physical cards remain independent", slot);
      return false;
   }
   char tx[64], rx[64], public_rx[64], args[512];
   g_snprintf(tx, sizeof(tx), "rrserver-dsp%u-tx", slot);
   g_snprintf(rx, sizeof(rx), "rrserver-dsp%u-rx-internal", slot);
   g_snprintf(public_rx, sizeof(public_rx), "rrserver-dsp%u-rx", slot);
   for (unsigned i = 0; i < 3; i++) {
      const char *module = i == 2 ? "module-remap-source" : "module-null-sink";
      if (i == 2)
         g_snprintf(args, sizeof(args), "master=%s.monitor source_name=%s source_properties=device.description=%s", rx, public_rx, public_rx);
      else
         g_snprintf(args, sizeof(args),
                    "sink_name=%s rate=48000 channels=2 channel_map=front-left,front-right sink_properties=device.description=%s",
                    i ? rx : tx, i ? rx : tx);
      if (!rr_audio_host_load_virtual("pulse", module, args, &v->module[i])) {
         Log(LOG_WARN, "audio.virtual", "rrserver-dsp%u: could not create %s; rolling back partial export", slot, module);
         /* Preserve failed unload IDs so the next reconciliation/shutdown
          * can retry; never discard ownership of a live Pulse module. */
         (void)server_virtual_device_stop(slot);
         return false;
      }
   }
   v->active = true;
   Log(LOG_INFO, "audio.virtual", "Exported rrserver-dsp%u: application playback=%s, recording=%s", slot, tx, public_rx);
   return true;
}
static bool server_virtual_devices_sync(void) {
   rr_audio_route_document_t *doc = g_new0(rr_audio_route_document_t, 1);
   if (!doc || !rrserver_audio_routing_sink_snapshot(doc)) {
      g_free(doc);
      return false;
   }
   bool needed[RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES] = {false}, ok = true;
   for (unsigned i = 0; i < doc->capture_count; i++)
      if (doc->captures[i].virtual_slot > 0 && doc->captures[i].virtual_slot <= RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES)
         needed[doc->captures[i].virtual_slot - 1u] = true;
   g_free(doc);
   /* Start desired exports first. Removing a block only unloads that
    * process-owned module; never unload arbitrary user-installed modules. */
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES; i++)
      if (needed[i] && !server_virtual_device_start(i))
         ok = false;
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES; i++)
      if (!needed[i] && !server_virtual_device_stop(i))
         ok = false;
   return ok;
}
static void server_virtual_devices_shutdown(void) {
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_VIRTUAL_DEVICES; i++)
      (void)server_virtual_device_stop(i);
}
static void graph_sinks_stop(void) {
   g_mutex_lock(&graph_sinks_lock);
   GPtrArray *old = graph_sinks;
   graph_sinks = NULL;
   g_mutex_unlock(&graph_sinks_lock);
   if (!old) {
      return;
   }
   for (guint i = 0; i < old->len; i++) {
      graph_sink_stop(g_ptr_array_index(old, i));
   }
   g_ptr_array_unref(old);
}

/* Report actual worker-open state to the remote SrvRouting rig inspector.
 * A graph edge is configured but NOT ready until the native backend opens.
 * Keep physical endpoint ownership on this side of the media boundary. */
bool rrserver_media_audio_rig_device_ready(const char *uuid, bool capture, bool *ready, bool *failed) {
   if (!uuid || !*uuid || !ready || !failed) return false;
   bool found = false, all_ready = true, any_failed = false;
   if (capture) {
      for (guint i = 0; graph_captures && i < graph_captures->len; i++) {
         const rr_graph_capture_t *card = g_ptr_array_index(graph_captures, i);
         for (guint n = 0; n < card->lanes->len; n++) {
            const rr_graph_capture_lane_t *edge = g_ptr_array_index(card->lanes, n);
            if (!g_ascii_strcasecmp(edge->rig_uuid, uuid)) {
               found = true;
               /* Synthetic graph sources are ready without a host
                * soundcard; their execution is governed by the saved
                * capture cable and the graph's 20 ms PCM scheduler. */
               if (!card->software_generator) {
                  all_ready = all_ready && rr_audio_host_endpoint_ready(card->native);
                  any_failed |= rr_audio_host_endpoint_failed(card->native);
               }
               break;
            }
         }
      }
   } else {
      g_mutex_lock(&graph_sinks_lock);
      for (guint i = 0; graph_sinks && i < graph_sinks->len; i++) {
         const rr_graph_sink_t *sink = g_ptr_array_index(graph_sinks, i);
         for (unsigned n = 0; n < sink->lane_count; n++) {
            if (!g_ascii_strcasecmp(sink->lanes[n].rig_uuid, uuid)) {
               found = true;
               all_ready = all_ready && rr_audio_host_endpoint_ready(sink->native);
               any_failed |= rr_audio_host_endpoint_failed(sink->native);
               break;
            }
         }
      }
      g_mutex_unlock(&graph_sinks_lock);
   }
   *ready = found && all_ready;
   *failed = found && any_failed;
   return found;
}

static bool graph_sinks_start(void) {
   rr_audio_route_document_t *document = g_new0(rr_audio_route_document_t, 1);
   if (!rrserver_audio_routing_sink_snapshot(document)) {
      g_free(document);
      return false;
   }
   GPtrArray *fresh = g_ptr_array_new();
   bool ok = true;
   for (unsigned i = 0; i < document->sink_count && ok; i++) {
      const rr_audio_route_sink_node_t *node = &document->sinks[i];
      unsigned count = 0;
      for (unsigned e = 0; e < document->sink_edge_count; e++) {
         if (document->sink_edges[e].sink_index == i) {
            count++;
         }
      }
      if (!count) {
         continue;
      } /* Selecting a card does not open it. */
      for (unsigned e = 0; e < document->sink_edge_count; e++) {
         const rr_audio_route_sink_edge_t *edge = &document->sink_edges[e];
         if (edge->sink_index != i) {
            continue;
         }
         rr_server_rig_t *radio = rr_rig_registry_find_uuid(rig.rigs, edge->rig_uuid);
         if (!radio || server_audio_rate(radio) != node->sample_rate_hz) {
            Log(LOG_WARN, "routing",
                "Graph sound card %s: missing rig or source clock mismatch "
                "for %s; native speaker edges require matching HQ rates",
                node->name, edge->rig_uuid);
            ok = false;
            break;
         }
      }
      if (!ok) {
         break;
      }
      rr_graph_sink_t *sink = g_new0(rr_graph_sink_t, 1);
      g_strlcpy(sink->device, node->name, sizeof(sink->device));
      rr_audio_graph_pcm_device_key(sink->device, sink->pcm_key);
      sink->rate = node->sample_rate_hz;
      sink->channels = node->channels;
      sink->frames = sink->rate / 50u;
      sink->lane_count = count;
      g_mutex_init(&sink->lock);
      sink->lanes = g_new0(rr_graph_sink_lane_t, count);
      unsigned edge_index = 0;
      for (unsigned e = 0; e < document->sink_edge_count; e++) {
         const rr_audio_route_sink_edge_t *connection = &document->sink_edges[e];
         if (connection->sink_index != i) {
            continue;
         }
         rr_graph_sink_lane_t *lane = &sink->lanes[edge_index++];
         g_strlcpy(lane->rig_uuid, connection->rig_uuid, sizeof(lane->rig_uuid));
         lane->source_channel = connection->source_channel;
         lane->sink_channel = connection->sink_channel;
         lane->gain_percent = connection->gain_percent;
         lane->samples = g_new0(int16_t, sink->frames);
      }
      char *digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, node->name, -1);
      g_snprintf(sink->worker, sizeof(sink->worker), "sink.graph.%.16s", digest ? digest : "unknown");
      g_free(digest);
      const char *device = NULL;
      const bool alsa = !strcmp(rr_audio_device_uri_backend(node->name, &device), "alsa");
      if (!device || !*device || !strcmp(device, "default")) {
         device = NULL;
      }
      const rr_audio_host_pcm_format_t format = {.sample_rate = sink->rate, .channels = sink->channels};
      char dsp_name[32];
      g_snprintf(dsp_name, sizeof(dsp_name), "rrserver-card%u", i);
      const char *provider = alsa ? "alsa" : "pulse";
      sink->native = rr_audio_host_endpoint_new_named(provider, device, RR_AUDIO_HOST_PLAYBACK, &format, dsp_name);
      if (!sink->native) {
         Log(LOG_WARN, "audio.device",
             "Graph playback %s: failed opening %s device '%s' at %u Hz / %u channels",
             node->name, provider, device ? device : "default", sink->rate, sink->channels);
         graph_sink_stop(sink);
         ok = false;
         break;
      }
      Log(LOG_INFO, "audio.device", "Graph playback %s: %s worker created for '%s' at %u Hz / %u channels; physical open pending",
          node->name, provider, device ? device : "default", sink->rate, sink->channels);
      sink->thread = g_thread_new("rr-physical-pcm", graph_sink_clock, sink);
      g_ptr_array_add(fresh, sink);
   }
   g_free(document);
   if (ok) {
      g_mutex_lock(&graph_sinks_lock);
      graph_sinks = fresh;
      g_mutex_unlock(&graph_sinks_lock);
   } else {
      for (guint i = 0; i < fresh->len; i++) {
         graph_sink_stop(g_ptr_array_index(fresh, i));
      }
      g_ptr_array_unref(fresh);
   }
   return ok;
}

/* Revisions and rig detach cannot free a worker while a callback submits. */
static void graph_sinks_submit(const char *uuid, unsigned rate, const int16_t *stereo, size_t frames) {
   if (!uuid || !stereo || !frames) {
      return;
   }
   g_mutex_lock(&graph_sinks_lock);
   for (guint i = 0; graph_sinks && i < graph_sinks->len; i++) {
      rr_graph_sink_t *sink = g_ptr_array_index(graph_sinks, i);
      if (sink->rate != rate || sink->frames != frames) {
         continue;
      }
      g_mutex_lock(&sink->lock);
      for (unsigned n = 0; n < sink->lane_count; n++) {
         rr_graph_sink_lane_t *lane = &sink->lanes[n];
         if (g_ascii_strcasecmp(lane->rig_uuid, uuid)) {
            continue;
         }
         for (size_t f = 0; f < frames; f++) {
            lane->samples[f] = stereo[2 * f + lane->source_channel];
         }
         lane->ready = true;
      }
      g_mutex_unlock(&sink->lock);
   }
   g_mutex_unlock(&graph_sinks_lock);
}

/* Only a saved graph capture cable can open and feed a physical capture card. */
static bool graph_capture_connected(const char *uuid) {
   if (!uuid || !*uuid) {
      return false;
   }
   rr_audio_route_document_t *doc = g_new0(rr_audio_route_document_t, 1);
   bool linked = false;
   if (rrserver_audio_routing_sink_snapshot(doc)) {
      for (unsigned i = 0; i < doc->capture_edge_count; i++) {
         if (!g_ascii_strcasecmp(doc->capture_edges[i].rig_uuid, uuid)) {
            linked = true;
            break;
         }
      }
   }
   g_free(doc);
   return linked;
}
/* Physical playback exists only through saved graph sink edges. */
static bool graph_playback_connected(const char *uuid) {
   if (!uuid || !*uuid) {
      return false;
   }
   rr_audio_route_document_t *doc = g_new0(rr_audio_route_document_t, 1);
   bool connected = false;
   if (rrserver_audio_routing_sink_snapshot(doc)) {
      for (unsigned i = 0; i < doc->sink_edge_count; i++) {
         if (!g_ascii_strcasecmp(doc->sink_edges[i].rig_uuid, uuid)) {
            connected = true;
            break;
         }
      }
   }
   g_free(doc);
   return connected;
}
/* Tombstones prevent callbacks from recreating a host after rig removal. */
static unsigned server_audio_default_rate = 48000;
static unsigned server_audio_rate(rr_server_rig_t *radio) {
   const char *alias = radio ? rr_rig_registry_alias(rig.rigs, radio) : NULL;
   int rate = alias ? rr_rig_config_get_int(alias, "audio.rate", (int)server_audio_default_rate) : (int)server_audio_default_rate;
   if (rate != 44100 && rate != 48000) {
      Log(LOG_WARN, "routing", "Invalid rig audio.rate=%d; using %u", rate, server_audio_default_rate);
      return server_audio_default_rate;
   }
   return (unsigned)rate;
}

/* The native RX host can publish full-bandwidth Opus without passing
 * through the narrowband audio/serial mixers. Capture is still owned by
 * the one physical sound-card worker; there is no second device opener. */
static void server_audio_feed_hq_codec(rr_server_audio_host_t *host,
                                      const int16_t *stereo, size_t frames) {
   if (!host || !host->radio || !stereo || !host->execution_bound ||
       (host->hq_rate != 44100 && host->hq_rate != 48000) ||
       frames != host->hq_rate / 50u ||
       !host->execution_route.capture_to_rx ||
       !rr_audio_route_matrix_connected(
          &host->execution_matrix, RR_AUDIO_ROUTE_SOURCE_CAPTURE,
          RR_AUDIO_ROUTE_SINK_TRANSPORT)) {
      return;
   }
   const unsigned mask =
      (unsigned)g_atomic_int_get(&host->graph_capture_mask);
   if (!(mask & RR_AG_CHANNEL_STEREO)) {
      return;
   }
   /* Native 44.1/48 kHz PCM is an ordinary source on the one RX
    * transport. No hardcoded clock, hidden conversion or second stream. */
   if (mask == RR_AG_CHANNEL_STEREO) {
      server_rx_channel_pcm(host->radio, stereo,
         frames * 2 * sizeof(int16_t), host->hq_rate, 2, false);
   }
   int16_t mono[960];
   const unsigned lane = mask == RR_AG_CHANNEL_RIGHT ?
      RR_AG_CHANNEL_RIGHT : RR_AG_CHANNEL_LEFT;
   if (rr_pcm_pack_transport_s16(mono, stereo, frames, lane)) {
      server_rx_channel_pcm(host->radio, mono,
         frames * sizeof(int16_t), host->hq_rate, 1, false);
   }
}
/* Network encoders consume one explicitly selected mono lane. The
 * mixer uses interleaved L/R storage internally; codec transport must not
 * infer that the two lanes are one signal or average them. */
static void server_audio_transport_output_epoch(const int16_t *stereo, size_t frames, void *userdata) {
   rr_server_audio_host_t *host = userdata;
   if (!host || !host->radio || !stereo || frames != 320) {
      return;
   }
   int16_t mono[320];
   if (!rr_pcm_pack_transport_s16(mono, stereo, frames, RR_AG_CHANNEL_LEFT))
      return;
   server_pcm_account_rig(rr_server_rig_id(host->radio), "gain.codec", true, frames);
   /* This is the existing fwdsp subscriber-aware encoder entry point.
    * A source mixed here never keys TX or owns PTT. */
   rrserver_audio_routing_tone_feed_bus(rr_server_rig_id(host->radio), RR_AUDIO_TONE_NETWORK_16,
      16000, mono, frames, 1, g_get_monotonic_time());
   server_rx_channel_pcm(host->radio, mono, sizeof(mono), 16000, 1, false);
}
/* A worker observes exactly one routing revision per output buffer. */
static void server_audio_transport_output(const int16_t *stereo, size_t frames, void *userdata) {
   if (!server_pcm_output_begin()) return;
   server_audio_transport_output_epoch(stereo, frames, userdata);
   server_pcm_output_end();
}

static void server_audio_aux_output_epoch(const int16_t *stereo, size_t frames, void *userdata) {
   rr_server_audio_host_t *host = userdata;
   if (!host || !host->radio || !stereo || frames != 320) {
      return;
   }
   /* The modem is a normal PCM consumer: its final input cable is
    * independently editable, even when the upstream RX/talker mixer runs. */
   if (!host->execution_bound || !host->execution_route.modem_input_enabled) {
      return;
   }
   int16_t mono[320];
   if (!rr_pcm_pack_transport_s16(mono, stereo, frames, RR_AG_CHANNEL_LEFT))
      return;
   rrserver_audio_routing_tone_feed_bus(rr_server_rig_id(host->radio), RR_AUDIO_TONE_AUX_16,
      16000, mono, frames, 1, g_get_monotonic_time());
   server_pcm_account_rig(rr_server_rig_id(host->radio), "gain.modem", true, frames);
   server_pcm_account_rig(rr_server_rig_id(host->radio), "modem.audio", false, frames);
   rrserver_serial_rx_pcm(host->radio, mono, sizeof(mono));
}
/* A worker observes exactly one routing revision per output buffer. */
static void server_audio_aux_output(const int16_t *stereo, size_t frames, void *userdata) {
   if (!server_pcm_output_begin()) return;
   server_audio_aux_output_epoch(stereo, frames, userdata);
   server_pcm_output_end();
}

/* Run one detector tap at the shared 16 kHz RX clock before per-branch
 * listening/network gains. Never run once per subscriber or codec. */
static void server_audio_tone_tap_epoch(const int16_t *stereo, size_t frames, void *userdata) {
   rr_server_audio_host_t *host = userdata;
   if (!host || !host->radio || !stereo || frames != 320) {
      return;
   }
   const char *uuid = rr_server_rig_id(host->radio);
   if (!rrserver_audio_routing_tone_demand(uuid)) {
      return;
   }
   if (!host->execution_bound || !host->execution_route.capture_to_rx) {
      return;
   }
   rrserver_audio_routing_tone_feed(uuid, stereo, frames, 2, g_get_monotonic_time());
}
/* A worker observes exactly one routing revision per output buffer. */
static void server_audio_tone_tap(const int16_t *stereo, size_t frames, void *userdata) {
   if (!server_pcm_output_begin()) return;
   server_audio_tone_tap_epoch(stereo, frames, userdata);
   server_pcm_output_end();
}

static void server_audio_render_epoch(const int16_t *stereo, size_t frames, void *userdata) {
   rr_server_audio_host_t *host = userdata;
   /* The shared mixer has a fixed 20 ms block at 16 kHz. */
   if (!host || !host->radio || !stereo || frames != 320) {
      return;
   }
   if (!host->execution_bound) return;
   const rr_audio_route_matrix_t *plan = &host->execution_matrix;
   const bool to_transport = rr_audio_route_matrix_connected(plan, RR_AUDIO_ROUTE_SOURCE_CAPTURE, RR_AUDIO_ROUTE_SINK_TRANSPORT);
   const bool to_serial = rr_audio_route_matrix_connected(plan, RR_AUDIO_ROUTE_SOURCE_CAPTURE, RR_AUDIO_ROUTE_SINK_AUX_PCM);
   /* The RX mixer has its own public output socket. Feed only those IC
    * inputs with an explicitly committed cable; scheduling to the manager
    * context avoids blocking the 20 ms mixer callback on fwdsp IPC. */
   if(host->execution_route.capture_to_rx) {
      int16_t ic_mono[320];
      for(size_t i=0;i<frames;i++) ic_mono[i]=stereo[i*2];
      server_ic_rx_pcm(rr_server_rig_id(host->radio),ic_mono,frames,16000);
   }
   if (!to_transport && !to_serial) {
      return;
   }
   int16_t remote[320], serial[320];
   for (size_t i = 0; i < frames; i++) {
      remote[i] = stereo[i * 2];
      serial[i] = stereo[i * 2 + 1];
   }
   /* Capture is mixed at 16k once, with independent L/R gains. Codec
    * fan-out stays in fwdsp's existing lazy subscriber-aware workers.
    * The auxiliary PCM consumer has a proper mix input; the virtual
    * modem worker is just one backend adapter for that typed endpoint. */
   if (to_transport && host->transport_mix) {
      if (rr_audio_engine_push(host->transport_mix, "capture.16", remote, frames)) {
         server_pcm_account_rig(rr_server_rig_id(host->radio), "gain.codec", false, frames);
      }
   }
   if (to_serial && host->aux_mix) {
      if (rr_audio_engine_push(host->aux_mix, "capture.16", serial, frames)) {
         server_pcm_account_rig(rr_server_rig_id(host->radio), "gain.modem", false, frames);
      }
   }
}
/* A worker observes exactly one routing revision per output buffer. */
static void server_audio_render(const int16_t *stereo, size_t frames, void *userdata) {
   if (!server_pcm_output_begin()) return;
   server_audio_render_epoch(stereo, frames, userdata);
   server_pcm_output_end();
}

/* Native RX capture runs through the HQ mixer, then enters the narrowband
 * bus once via rr_audio_engine's producer-side FIR. No 16 -> HQ -> 16 loop. */
static void server_audio_rx_hq_output_epoch(const int16_t *stereo, size_t frames, void *userdata) {
   rr_server_audio_host_t *host = userdata;
   if (!host || !host->engine || !stereo || frames != host->hq_rate / 50u) {
      return;
   }
   if (!host->execution_bound || !host->execution_route.capture_to_rx) return;

   /* Narrowband codec and serial RX are mono consumers. Select one
    * explicitly routed physical lane at native clock before the single
    * 16 kHz SRC. Never fold down stereo by averaging independent signals.
    * With both patched, the existing mono RX codec chooses L until the
    * media channel negotiates a true stereo format. */
   int16_t mono[960];
   if (frames > G_N_ELEMENTS(mono)) {
      return;
   }
   /* Combine only declared HQ source lanes. An R-only TCI cable must
    * reach the narrowband RX codec instead of selecting silent L. */
   const gint graph_mask = g_atomic_int_get(&host->graph_capture_mask) |
                            (gint)host->execution_tci_rx_mask;
   /* Native 48k Opus feeds the same per-rig encoder catalog, bypassing
    * only the 16k converter. Stereo is published only when L/R are wired. */
   server_audio_feed_hq_codec(host, stereo, frames);
   if (!rr_pcm_pack_transport_s16(mono, stereo, frames,
                                  graph_mask == RR_AG_CHANNEL_RIGHT ?
                                  RR_AG_CHANNEL_RIGHT : RR_AG_CHANNEL_LEFT))
      return;
   if (host->execution_route.capture_to_rx) {
      rrserver_audio_routing_tone_feed_bus(rr_server_rig_id(host->radio), RR_AUDIO_TONE_RX_HQ,
         host->hq_rate, mono, frames, 1, g_get_monotonic_time());
   }
   server_ic_rx_pcm(rr_server_rig_id(host->radio),mono,frames,host->hq_rate);
   if (rr_audio_engine_push_pcm(host->engine, "rig.rx.hq", mono, frames)) {
      server_pcm_account_rig(rr_server_rig_id(host->radio), "resample.rx.lq", false, frames);
   }
   /* High-rate modem inputs (APRS9600 or multimon-ng) consume genuine
    * hardware-rate samples before the 16k decimator, never invented HQ. */
   const rrserver_audio_route_t modem_route = host->execution_route;
   if (modem_route.capture_to_rx && modem_route.modem_input_enabled) {
      rrserver_serial_rx_pcm_hq(host->radio, mono, frames * sizeof(mono[0]), host->hq_rate);
   }
   /* Native monitor stays entirely on the HQ device clock. Routing it
    * through the 16k bus and back would violate the single-SRC rule. */
   rrserver_audio_route_t route = host->execution_route;
   if (route.capture_to_rx && route.capture_monitor && host->tx_hq) {
      rr_audio_engine_push_pcm(host->tx_hq, "monitor.rx.hq", stereo, frames);
   }
}
/* A worker observes exactly one routing revision per output buffer. */
static void server_audio_rx_hq_output(const int16_t *stereo, size_t frames, void *userdata) {
   if (!server_pcm_output_begin()) return;
   server_audio_rx_hq_output_epoch(stereo, frames, userdata);
   server_pcm_output_end();
}

/* The graph-owned sink lanes are the ONLY path to physical playback.
 * A rig's HQ mixer cannot open or write a direct/legacy device. */
static void server_audio_tx_hq_output_epoch(const int16_t *stereo, size_t frames, void *userdata) {
   rr_server_audio_host_t *host = userdata;
   if (!host || !host->radio || !stereo || frames != host->hq_rate / 50u)
      return;
   rrserver_audio_routing_tone_feed_bus(rr_server_rig_id(host->radio), RR_AUDIO_TONE_TX_HQ,
      host->hq_rate, stereo, frames, 2, g_get_monotonic_time());
   if (!host->execution_bound)return;
   /* Independent sink: a physical speaker cable does not enable TCI TX.
    * The backend's per-rig CAT worker alone checks its authorized, echoed
    * PTT state before writing queued WebSocket TX_AUDIO frames. */
   if(host->execution_tci_tx_mask)
      (void)rr_backend_tci_tx_submit(rr_server_rig_id(host->radio),
              stereo,frames,host->hq_rate,host->execution_tci_tx_mask);
   if (!host->execution_route.playback_to_device)
      return;

   graph_sinks_submit(rr_server_rig_id(host->radio), host->hq_rate, stereo, frames);
}
/* A worker observes exactly one routing revision per output buffer. */
static void server_audio_tx_hq_output(const int16_t *stereo, size_t frames, void *userdata) {
   if (!server_pcm_output_begin()) return;
   server_audio_tx_hq_output_epoch(stereo, frames, userdata);
   server_pcm_output_end();
}

static void server_audio_host_free(rr_server_audio_host_t *host) {
   if (!host) {
      return;
   }
   /* Stop producers before downstream sinks: RX HQ -> RX 16k ->
    * serial mixer and TX HQ. Each engine joins its callbacks on free. */
   if (host->rx_hq) {
      rr_audio_engine_free(host->rx_hq);
   }
   if (host->engine) {
      rr_audio_engine_free(host->engine);
   }
   if (host->transport_mix) {
      rr_audio_engine_free(host->transport_mix);
   }
   if (host->aux_mix) {
      rr_audio_engine_free(host->aux_mix);
   }
   if (host->tx_hq) {
      rr_audio_engine_free(host->tx_hq);
   }
   rr_audio_graph_rate_transition_free(host->execution_graph);
   g_free(host);
}
/* Caller owns server_audio_lock through submission. Detach waits for that
 * lock, then joins the mixer output thread before the rig is freed. */
static rr_server_audio_host_t *server_audio_host_get_locked(rr_server_rig_t *radio) {
   if (!radio || g_atomic_int_get(&server_audio_stopping) ||
       (server_audio_detached && g_hash_table_contains(server_audio_detached, radio))) {
      return NULL;
   }
   if (!server_audio_hosts) {
      server_audio_hosts = g_hash_table_new(g_direct_hash, g_direct_equal);
   }
   rr_server_audio_host_t *host = g_hash_table_lookup(server_audio_hosts, radio);
   if (!host) {
      host = g_new0(rr_server_audio_host_t, 1);
      host->radio = radio;
      host->hq_rate = server_audio_rate(radio);

      host->engine = rr_audio_engine_new(server_audio_render, host);
      rr_audio_engine_set_pre_gain_tap(host->engine, server_audio_tone_tap, host);
      host->transport_mix = rr_audio_engine_new(server_audio_transport_output, host);
      host->aux_mix = rr_audio_engine_new(server_audio_aux_output, host);
      host->rx_hq = rr_audio_engine_new_rate(host->hq_rate, server_audio_rx_hq_output, host);
      host->tx_hq = rr_audio_engine_new_rate(host->hq_rate, server_audio_tx_hq_output, host);
      const rr_pcm_stream_format_t capture = {.sample_rate_hz = host->hq_rate, .channels = 2, .format = RR_PCM_S16LE};
      const rr_pcm_stream_format_t downmix = {.sample_rate_hz = host->hq_rate, .channels = 1, .format = RR_PCM_S16LE};
      const rr_pcm_stream_format_t narrow = {.sample_rate_hz = 16000, .channels = 1, .format = RR_PCM_S16LE};
      const rr_pcm_stream_format_t narrow_stereo = {.sample_rate_hz = 16000, .channels = 2, .format = RR_PCM_S16LE};
      const rr_pcm_stream_format_t native_mono = {.sample_rate_hz = host->hq_rate, .channels = 1, .format = RR_PCM_S16LE};
      const rr_pcm_stream_format_t native_stereo = {.sample_rate_hz = host->hq_rate, .channels = 2, .format = RR_PCM_S16LE};
      if (!host->engine || !host->transport_mix || !host->aux_mix || !host->rx_hq || !host->tx_hq ||
          !rr_audio_engine_add_stream(host->transport_mix, "capture.16") || !rr_audio_engine_add_stream(host->engine, "rig.rx") ||
          !rr_audio_engine_add_stream_format(host->engine, "rig.rx.hq", &downmix) || !rr_audio_engine_add_stream(host->aux_mix, "capture.16") ||
          !rr_audio_engine_add_stream(host->aux_mix, "transport.16") || !rr_audio_engine_add_stream_format(host->tx_hq, "rig.tx.16", &narrow) ||
          /* Mono talker PCM is duplicated at the physical stereo mixer
           * boundary, matching the engine's historical default 'S' route.
           * Only the explicit transport -> playback graph cable permits
           * decoded PCM to be submitted to this input. */
          !rr_audio_engine_route(host->tx_hq, "rig.tx.16", 'S') ||
          !rr_audio_engine_add_stream_format(host->tx_hq, "rig.tx.16.stereo", &narrow_stereo) ||
          !rr_audio_engine_route(host->tx_hq, "rig.tx.16.stereo", 'S') ||
          !rr_audio_engine_add_stream_format(host->tx_hq, "rig.tx.hq.mono", &native_mono) ||
          !rr_audio_engine_add_stream_format(host->tx_hq, "rig.tx.hq.stereo", &native_stereo) ||
          !rr_audio_engine_route(host->tx_hq, "rig.tx.hq.mono", 'S') ||
          !rr_audio_engine_route(host->tx_hq, "rig.tx.hq.stereo", 'S') ||
          !rr_audio_engine_add_stream_format(host->tx_hq, "monitor.rx.16", &narrow) ||
          !rr_audio_engine_add_stream_format(host->tx_hq, "monitor.rx.hq", &capture) || !rr_audio_engine_start(host->aux_mix) ||
          !rr_audio_engine_start(host->transport_mix) || !rr_audio_engine_start(host->tx_hq) || !rr_audio_engine_start(host->engine) ||
          !rr_audio_engine_start(host->rx_hq)) {
         server_audio_host_free(host);
         host = NULL;
      } else {
         server_audio_bind_host_locked(host, g_atomic_int_get(&server_audio_route_epoch));
         g_hash_table_insert(server_audio_hosts, radio, host);
      }
   }
   return host;
}
/* Worker fd5 is an ordinary graph PCM producer. It may feed the
 * subscribed network transport only when an administrator connected that
 * audio edge. It NEVER goes to the rig's TX soundcard or activates PTT.
 * Modem streams enter their own source slots in the same 16k mixer as
 * capture, rather than interleaving independent writes to fwdsp. */
static void server_audio_modem_source(const char *name, const char *rig_alias, const void *pcm, size_t bytes, void *userdata) {
   (void)userdata;
   if (!name || !*name || !rig_alias || !*rig_alias || !pcm || !bytes || (bytes & 1u) || !rig.rigs || g_atomic_int_get(&server_audio_stopping)) {
      return;
   }
   rr_server_rig_t *radio = rr_rig_registry_find_alias(rig.rigs, rig_alias);
   if (!radio) {
      return;
   }
   rr_audio_route_matrix_t plan;
   if (!rrserver_audio_routing_plan_modem(rr_server_rig_id(radio), name, &plan)) {
      return;
   }
   const bool to_network = rr_audio_route_matrix_connected(&plan, RR_AUDIO_ROUTE_SOURCE_AUX_PCM, RR_AUDIO_ROUTE_SINK_TRANSPORT);
   const bool to_playback = rr_audio_route_matrix_connected(&plan, RR_AUDIO_ROUTE_SOURCE_AUX_PCM, RR_AUDIO_ROUTE_SINK_PLAYBACK);
   if (!to_network && !to_playback) {
      return;
   }
   /* A talker's active rig must never be fed back through an auxiliary
    * decoder. This routing does not assert or acquire physical PTT. */
   if (whos_talking() && rig.ptt_rig == radio) {
      return;
   }
   bool native_sink = false;
   g_mutex_lock(&server_audio_lock);
   rr_server_audio_host_t *host = server_audio_host_get_locked(radio);
   if (host && host->execution_bound) {
      char source[96];
      g_snprintf(source, sizeof(source), "modem.%s", name);
      if (to_network && host->transport_mix && rr_audio_engine_add_stream(host->transport_mix, source)) {
         rr_audio_engine_push(host->transport_mix, source, pcm, bytes / sizeof(int16_t));
      }
      native_sink = to_playback && host->execution_route.playback_to_device;
       /* Normal 16k PCM producer -> HQ playback engine. Its existing
       * per-producer FIR converts once and its HQ device is the only sink.
       * Never write unconverted 16k samples to a native-rate fwdsp input. */
      if (native_sink && host->tx_hq &&
          rr_audio_engine_add_stream_format(host->tx_hq, source, &(rr_pcm_stream_format_t){.sample_rate_hz = 16000, .channels = 1, .format = RR_PCM_S16LE})) {
         rr_audio_engine_push(host->tx_hq, source, pcm, bytes / sizeof(int16_t));
      }
   }
   g_mutex_unlock(&server_audio_lock);
 }
/* RX-only worker adapters use the same source graph as modem PCM.
 * This neither owns a transmitter nor attempts a CAT/PTT operation. */
void rrserver_media_audio_source_16k(const char *name, const char *rig_alias, const void *pcm, size_t bytes) {
   server_audio_modem_source(name, rig_alias, pcm, bytes, NULL);
}
/* Same-bus producer clock changes should never drop a script's PCM
 * indefinitely. The shared engine stages new FIR coefficients and swaps
 * source format under its PCM lock, preserving route and input gains. */
static bool server_audio_stream_format_ready(rr_audio_engine_t *engine,
                                               const char *id,
                                               const rr_pcm_stream_format_t *format) {
   if (!engine || !id || !format) return false;
   rr_pcm_stream_format_t previous = {0};
   if (!rr_audio_engine_stream_format(engine, id, &previous))
      return rr_audio_engine_add_stream_format(engine, id, format);
   if (previous.sample_rate_hz == format->sample_rate_hz &&
       previous.channels == format->channels &&
       previous.format == format->format)
      return true;
   return rr_audio_engine_replace_stream_format(engine, id, format);
}
/* Native-rate script producer. No script can invent a route: it must have
 * an explicit per-rig, non-inherited, administrator-saved cable. Each actual
 * mixer owns its producer-side SRC, so high-rate files are not first forced
 * through 16 kHz if the selected destination is HQ playback. */
/* IC native TX playback adapter. This is an ordinary graph-owned HQ
 * PCM consumer; no modem/codec/PTT authority is inferred from the IC.
 * The second physical playback cable is independently required. */
static void server_ic_tx_hq_pcm(const char *uuid,const char *source,
                               const void *pcm,size_t bytes,unsigned rate) {
   if(!uuid || !source || !pcm || (bytes&1) || !bytes ||
      (rate!=44100 && rate!=48000) || !rig.rigs ||
      g_atomic_int_get(&server_audio_stopping)) return;
   rr_server_rig_t *radio=rr_rig_registry_find_uuid(rig.rigs,uuid);
   if(!radio) return;
   const rr_pcm_stream_format_t format={rate,1,RR_PCM_S16LE};
   const size_t frames=bytes/sizeof(int16_t);
   size_t queued=0;
   const char *reason="no host PCM mixer";
   unsigned device_rate=0;
   g_mutex_lock(&server_audio_lock);
   rr_server_audio_host_t *host=server_audio_host_get_locked(radio);
   if(host) {
      device_rate=host->hq_rate;
      reason=!host->execution_bound?"graph generation not bound":
             !host->execution_route.playback_to_device?"playback device cable disconnected":
             !host->tx_hq?"playback mixer not running":
             host->hq_rate!=rate?"IC rate differs from physical playback clock":
             "IC PCM stream format not accepted";
      if(host->execution_bound && host->execution_route.playback_to_device &&
         host->tx_hq && host->hq_rate==rate &&
         server_audio_stream_format_ready(host->tx_hq,source,&format)) {
         rr_audio_stream_status_t state={0};
         if(rr_audio_engine_stream_status(host->tx_hq,source,&state) &&
            (state.route=='S' || rr_audio_engine_route(host->tx_hq,source,'S'))) {
            reason="mixer input rejected PCM buffer";
            const int16_t *samples=pcm;
            for(size_t offset=0;offset<frames;) {
               const size_t chunk=MIN((size_t)960,frames-offset);
               if(!rr_audio_engine_push_pcm(host->tx_hq,source,samples+offset,chunk))
                  break;
               offset+=chunk;
               queued+=chunk;
            }
         } else reason="IC source route not active in playback mixer";
      }
   }
   g_mutex_unlock(&server_audio_lock);
   if(queued<frames) {
      static gint64 last_warn_us;
      const gint64 at=g_get_monotonic_time();
      if(!last_warn_us || at-last_warn_us>=5*G_USEC_PER_SEC) {
         last_warn_us=at;
         Log(LOG_WARN,"audio.ic",
             "IC-to-TX playback incomplete: rig-uuid=%s source=%s "
             "rate=%u Hz device-rate=%u Hz frames=%zu queued=%zu "
             "reason=%s; check explicit IC/mixer/device cables and clock agreement.",
             uuid,source,rate,device_rate,frames,queued,reason);
      }
   }
}
void rrserver_media_audio_script_source(const char *id, const char *rig_alias, const int16_t *pcm, size_t frames, unsigned rate) {
   if (!id || !g_str_has_prefix(id, "rrs.") || !rig_alias || !*rig_alias || !pcm || !frames || frames > 960 ||
       (rate != 16000 && rate != 44100 && rate != 48000) || frames != rate / 50 || !rig.rigs || g_atomic_int_get(&server_audio_stopping)) {
      return;
   }
   rr_server_rig_t *radio = rr_rig_registry_find_alias(rig.rigs, rig_alias);
   if (!radio) {
      return;
   }
   bool network = false, playback = false;
   rrserver_audio_routing_script_status(rr_server_rig_id(radio), id, &network, &playback);
   if (!network && !playback) {
      return;
   }
   /* Do not loop script audio back into a rig currently hosting a talker.
    * PTT authorization is independent of every PCM cable. */
   if (whos_talking() && rig.ptt_rig == radio) {
      return;
   }
   rr_audio_graph_pcm_account(id, TRUE, frames);
   const rr_pcm_stream_format_t format = {rate, 1, RR_PCM_S16LE};
   g_mutex_lock(&server_audio_lock);
   rr_server_audio_host_t *host = server_audio_host_get_locked(radio);
   if (host && host->execution_bound) {
      if (network && host->transport_mix && server_audio_stream_format_ready(host->transport_mix, id, &format)) {
         rr_audio_engine_push_pcm(host->transport_mix, id, pcm, frames);
      }
      if (playback && host->tx_hq && host->execution_route.playback_to_device && server_audio_stream_format_ready(host->tx_hq, id, &format)) {
         rr_audio_engine_push_pcm(host->tx_hq, id, pcm, frames);
      }
    }
   g_mutex_unlock(&server_audio_lock);
 }
/* Keep the branch gains coherent for both native HQ capture and the
 * legacy 16 kHz RX callback. Both sources converge on the 16 kHz mixer. */
static void server_audio_sync_rx_gains(rr_server_audio_host_t *host) {
   if (!host || !host->engine) {
      return;
   }
   const rrserver_audio_route_t route = rrserver_audio_routing_current_rig(rr_server_rig_id(host->radio));
   rr_audio_engine_gains(host->engine, route.remote_gain_percent, route.serial_gain_percent);
}
/* A native-rate stereo callback from the same Pulse/PipeWire device
 * recipe used by rrclient; 16 kHz codec/bridge RX bypasses this HQ leg. */
/* Native TCI audio ingress. This is not a fallback network path: its
 * dedicated producer is only admitted when the administrator has wired
 * backend capture -> RX in the current server graph. The normal 16 kHz
 * engine performs one FIR conversion for 8/12/24/48 kHz TCI streams. */
/* A TCI RX frame is a source, never a shortcut around the remote graph.
 * Each native L/R output is patched independently to the existing HQ RX
 * mixer. Its FIR handles the source-rate conversion on the mixer clock;
 * no network callback writes directly to modem/codec/device consumers.
 * TX/PTT permissions are deliberately unaffected. */
void rrserver_media_rx_pcm_tci(rr_server_rig_t *radio,
                               const void *samples,size_t len,
                               unsigned rate,unsigned sample_format,
                               unsigned channels) {
   if(!radio || !samples || !len ||
      g_atomic_int_get(&server_audio_stopping) ||
      (channels!=1u && channels!=2u) ||
      (rate!=8000u && rate!=12000u && rate!=16000u &&
       rate!=24000u && rate!=48000u))return;
   const unsigned width=rr_tci_sample_bytes(sample_format);
   if(!width || len%(width*channels) || len>RR_TCI_MAX_SAMPLES*width)
      return;
   const size_t scalars=len/width;
   const size_t frames=scalars/channels;
   if(!frames)return;
   rr_tci_stream_t input={
      .type=RR_TCI_RX_AUDIO_STREAM,.sample_rate=rate,
      .format=sample_format,.channels=channels,.codec=0,
      .payload=samples,.payload_size=len,
      .payload_samples=(unsigned)scalars,.length=(unsigned)scalars
   };
   float *normalized=g_new(float,scalars);
   float *mono=channels==2u?g_new(float,frames):NULL;
   if(rr_tci_samples_to_float(&input,normalized,scalars)!=scalars) {
      g_free(mono);g_free(normalized);return;
   }
   const char *uuid=rr_server_rig_id(radio);
   char id[80],lane_id[80];
   if(!uuid || g_snprintf(id,sizeof(id),"tci.%s.rx",uuid)>=
                (int)sizeof(id)) {
      g_free(mono);g_free(normalized);return;
   }
   const rr_pcm_stream_format_t format={
      .sample_rate_hz=rate,.channels=1,.format=RR_PCM_F32LE
   };
   g_mutex_lock(&server_audio_lock);
   if(g_atomic_int_get(&server_audio_stopping) ||
      (server_audio_detached &&
       g_hash_table_contains(server_audio_detached,radio))) {
      g_mutex_unlock(&server_audio_lock);
      g_free(mono);g_free(normalized);return;
   }
   const bool wired[2]={
      rrserver_audio_routing_tci_rx_channel(uuid,0),
      channels==2u && rrserver_audio_routing_tci_rx_channel(uuid,1)
   };
   if(!wired[0] && !wired[1]) {
      g_mutex_unlock(&server_audio_lock);
      g_free(mono);g_free(normalized);return;
   }
   rr_server_audio_host_t *host=server_audio_host_get_locked(radio);
   bool accepted=false;
   if(host && host->rx_hq && host->execution_bound &&
      host->execution_route.capture_to_rx) {
      for(unsigned lane=0;lane<channels;lane++) {
         if(!wired[lane])continue;
         g_snprintf(lane_id,sizeof(lane_id),"%s.%c",id,lane?'R':'L');
         rr_pcm_stream_format_t previous={0};
         const bool exists=rr_audio_engine_stream_format(host->rx_hq,
                                                           lane_id,&previous);
         const bool ready=exists?
            ((previous.sample_rate_hz==format.sample_rate_hz &&
              previous.channels==1u &&
              previous.format==RR_PCM_F32LE) ||
             rr_audio_engine_replace_stream_format(host->rx_hq,
                                                    lane_id,&format)):
            rr_audio_engine_add_stream_format(host->rx_hq,lane_id,&format);
         if(!ready ||
            !rr_audio_engine_route(host->rx_hq,lane_id,lane?'R':'L'))
            continue;
         const float *lane_samples=normalized;
         if(channels==2u) {
            for(size_t n=0;n<frames;n++)
               mono[n]=normalized[n*2u+lane];
            lane_samples=mono;
         }
         if(rr_audio_engine_push_pcm(host->rx_hq,lane_id,
                                      lane_samples,frames))
            accepted=true;
      }
      if(accepted)rr_audio_graph_pcm_account(id,TRUE,frames);
   }
   g_mutex_unlock(&server_audio_lock);
   g_free(mono);g_free(normalized);
}
void rrserver_media_rx_pcm(rr_server_rig_t *radio, const void *samples, size_t len) {
   if (!radio || !samples || !len || g_atomic_int_get(&server_audio_stopping)) {
      return;
   }
   /* The upstream fwdsp contract is 16 kHz mono S16. Reject incomplete
    * sample frames rather than leaking a truncated buffer into the engine. */
   if (len & 1u) {
      return;
   }
   g_mutex_lock(&server_audio_lock);
   if (g_atomic_int_get(&server_audio_stopping) || (server_audio_detached && g_hash_table_contains(server_audio_detached, radio))) {
      g_mutex_unlock(&server_audio_lock);
      return;
   }
   rrserver_audio_route_t route = rrserver_audio_routing_current_rig(rr_server_rig_id(radio));
   /* Physical capture edges never license a second, invisible bridge or
    * legacy fwdsp input. Only this backend's saved PCM cable may feed RX. */
   if (!route.capture_to_rx ||
       !rrserver_audio_routing_backend_rx_connected(rr_server_rig_id(radio))) {
      g_mutex_unlock(&server_audio_lock);
      return;
   }
   rr_server_audio_host_t *host = server_audio_host_get_locked(radio);
   if (host) {
      /* Legacy/bridge 16k PCM enters the same graph as native capture.
       * It may feed an independent HQ playback monitor with one SRC. */
      server_audio_sync_rx_gains(host);
      if (route.capture_monitor && host->tx_hq) {
         rr_audio_engine_push(host->tx_hq, "monitor.rx.16", samples, len / sizeof(int16_t));
      }
   }
   bool mixer_present = host != NULL;
   bool queued = mixer_present && rr_audio_engine_push(host->engine, "rig.rx", samples, len / 2);
   g_mutex_unlock(&server_audio_lock);
   if (mixer_present) {
      /* Once a rig has a mixer, do not bypass its buffer and gain stages
       * merely because a single producer push failed. Keep one PCM path
       * and preserve the existing ordered 20 ms output clock. */
      (void)queued;
      return;
   }
   /* No non-graph RX fallback: device/graph failure must not silently
    * dispatch PCM directly into network codecs or serial modem inputs.
    * Host recovery owns restarting the executable buses. */
}
void rrserver_media_audio_attach_rig(rr_server_rig_t *radio) {
   if (!radio) {
      return;
   }
   g_mutex_lock(&server_audio_lock);
   if (server_audio_detached) {
      g_hash_table_remove(server_audio_detached, radio);
   }
   g_mutex_unlock(&server_audio_lock);
}
void rrserver_media_audio_detach_rig(rr_server_rig_t *radio) {
   if (!radio) {
      return;
   }
   g_mutex_lock(&server_audio_lock);
   if (!g_atomic_int_get(&server_audio_stopping)) {
      if (!server_audio_detached) {
         server_audio_detached = g_hash_table_new(g_direct_hash, g_direct_equal);
      }
      g_hash_table_add(server_audio_detached, radio);
   }
   rr_server_audio_host_t *host = server_audio_hosts ? g_hash_table_lookup(server_audio_hosts, radio) : NULL;
   if (host) {
      g_hash_table_steal(server_audio_hosts, radio);
   }
   g_mutex_unlock(&server_audio_lock);
   if (host) {
      /* Joins the worker thread, so no output callback can touch the
       * radio after this function returns. Never join under global lock. */
      server_audio_host_free(host);
   }
   rrserver_audio_routing_tone_reset(rr_server_rig_id(radio));
   char tci_base[80];
   const char *uuid=rr_server_rig_id(radio);
   if(uuid && g_snprintf(tci_base,sizeof(tci_base),"tci.%s",uuid)<
                (int)sizeof(tci_base))
      rrserver_media_sdr_waterfall_remove(tci_base);
}
void rrserver_media_audio_shutdown(void) {
   g_atomic_int_set(&server_audio_stopping, 1);
   if (graph_audio_thread) {
      g_mutex_lock(&graph_audio_wait_lock);
      g_cond_signal(&graph_audio_wait);
      g_mutex_unlock(&graph_audio_wait_lock);
      g_thread_join(graph_audio_thread);
      graph_audio_thread = NULL;
   }
   graph_io_runtime_initialized=false;
   if (graph_io_reconcile_source) {
      g_source_remove(graph_io_reconcile_source);
      graph_io_reconcile_source=0;
   }
   server_ic_shutdown();
   if (server_script_sources) {
      g_hash_table_remove_all(server_script_sources);
   }
   rrserver_serial_modem_pcm_set_output(NULL, NULL);
   graph_capture_stop();
   /* Every generator lease is retired before collecting/unmapping modules.
    * Stop the reactor watcher so shutdown cannot schedule a new handoff. */
   if(graph_generator_reload_source) {
      g_source_remove(graph_generator_reload_source);
      graph_generator_reload_source=0;
   }
   if(graph_generator_watch) {
      rrpb_watch_free(graph_generator_watch);
      graph_generator_watch=NULL;
   }
   if(graph_generator_registry) {
      rrpb_registry_free(graph_generator_registry);
      graph_generator_registry=NULL;
   }
   graph_sinks_stop();
   server_virtual_devices_shutdown();
   g_atomic_int_set(&server_audio_stopping, 1);
   g_mutex_lock(&server_audio_lock);
   GHashTable *hosts = server_audio_hosts;
   GHashTable *detached = server_audio_detached;
   server_audio_hosts = NULL;
   server_audio_detached = NULL;
   g_mutex_unlock(&server_audio_lock);
   if (hosts) {
      GHashTableIter iter;
      gpointer value;
      g_hash_table_iter_init(&iter, hosts);
      while (g_hash_table_iter_next(&iter, NULL, &value)) {
         rr_server_audio_host_t *host = value;
         server_audio_host_free(host);
      }
      g_hash_table_destroy(hosts);
   }
   if (detached) {
      g_hash_table_destroy(detached);
   }
   rrserver_audio_routing_tone_reset(NULL);
}

/* Report unexpected decoded TX failures without spamming the 20 ms audio
 * callback. Expected silence while PTT is idle is never a warning. */
static void server_talker_graph_drop(const rr_server_rig_t *radio,
                                    const struct rr_mediachan *channel,
                                    const char *reason) {
   static gint64 last_log_us;
   static guint suppressed;
   const gint64 now_us=g_get_monotonic_time();
   suppressed++;
   if(last_log_us && now_us-last_log_us<5*G_USEC_PER_SEC) return;
   Log(LOG_WARN,"media.talker",
       "Decoded TX could not enter rig graph: rig=%s channel=%s codec=%s reason=%s "
       "suppressed=%u; check Remote Routing transport pin, rate and playback cables",
       radio && rig.rigs ? rr_rig_registry_alias(rig.rigs,(rr_server_rig_t *)radio) : "(unknown)",
       channel ? channel->uuid : "(unknown)",
       channel && channel->codec[0] ? channel->codec : "(none)",
       reason,suppressed-1);
   last_log_us=now_us;
   suppressed=0;
}
/* Decoder PCM enters the graph transport only after PTT/talker arbitration.
 * Playback is permitted solely through a committed graph sink edge. */
static void server_codec_rx_pcm(rr_server_rig_t *radio, struct rr_mediachan *channel, const void *samples, size_t len) {
   if (!radio || !channel || !samples || !len)
      return; /* Decoder EOS / key-up can produce an empty callback. */
   if (!media_rx_has_talker(radio, channel))
      return; /* No PTT/talker grant: expected, not an audio graph error. */
   if (len & 1u) {
      server_talker_graph_drop(radio,channel,
                              "decoded PCM has an incomplete 16-bit sample");
      return;
   }
   char id[128];
   rr_audio_route_port_descriptor_t port;
   rr_audio_codec_format_t decoded_contract = {0};
   if (!rr_audio_codec_format(channel->codec, &decoded_contract)) {
      server_talker_graph_drop(radio,channel,"unrecognized codec PCM contract");
      return; /* Never reinterpret an unknown codec as hidden 16k PCM. */
   }
   if (!rr_audio_route_transport_id(rr_server_rig_id(radio), id, sizeof(id)) ||
       !rr_audio_route_transport_port_format_at(
          id, true, decoded_contract.pcm_rate_hz,
          decoded_contract.pcm_channels, 0, &port) || !port.output ||
       port.rate_hz != decoded_contract.pcm_rate_hz) {
      server_talker_graph_drop(radio,channel,"no matching typed transport output pin");
      return;
   }
   /* Talker eligibility was verified before entering the transport
    * decoder's PCM output. The graph decides destinations, not PTT rights.
    * Codec processes are still started lazily by media_feed_rx. */
   rr_audio_route_matrix_t plan;
   if (!rrserver_audio_routing_plan_rig(rr_server_rig_id(radio), &plan)) {
      server_talker_graph_drop(radio,channel,"rig routing matrix unavailable");
      return;
   }
   const bool play = rr_audio_route_matrix_connected(&plan, RR_AUDIO_ROUTE_SOURCE_TRANSPORT, RR_AUDIO_ROUTE_SINK_PLAYBACK);
   const bool serial = rr_audio_route_matrix_connected(&plan, RR_AUDIO_ROUTE_SOURCE_TRANSPORT, RR_AUDIO_ROUTE_SINK_AUX_PCM);
   const bool codec = rr_audio_route_matrix_connected(&plan, RR_AUDIO_ROUTE_SOURCE_TRANSPORT, RR_AUDIO_ROUTE_SINK_TRANSPORT);
   const rr_audio_codec_format_t pcm_format = decoded_contract;
   const bool hq_codec = rr_audio_codec_is_hq(channel->codec);
   if ((pcm_format.pcm_channels != 1 && pcm_format.pcm_channels != 2) ||
       !pcm_format.pcm_rate_hz ||
       (len % (sizeof(int16_t) * pcm_format.pcm_channels)) != 0) {
      server_talker_graph_drop(radio,channel,"decoded PCM length or channel count does not match codec");
      return;
   }
   const size_t pcm_frames = len / (sizeof(int16_t) * pcm_format.pcm_channels);
   server_pcm_account_rig(rr_server_rig_id(radio), "transport.tx", true, pcm_frames);
   size_t slot = channel - media_channels;
   const time_t now = time(NULL);
   if (strcmp(rig_tx_report_uuid[slot], channel->uuid)) {
      g_strlcpy(rig_tx_report_uuid[slot], channel->uuid, sizeof(rig_tx_report_uuid[slot]));
      rig_tx_graph_issue[slot] = NULL;
      rig_tx_pcm_seen[slot] = 0;
      rig_tx_pcm_buffers[slot] = 0;
      rig_tx_pcm_nonzero_buffers[slot] = 0;
      rig_tx_pcm_mixer_buffers[slot] = 0;
   }
   /* Aggregate the entire diagnostic interval, not one arbitrary codec
    * packet. A single zero frame is not evidence of a silent microphone. */
   bool nonzero = false;
   const int16_t *pcm = samples;
   for (size_t i = 0; i < len / sizeof(*pcm); i++)
      if (pcm[i]) {
         nonzero = true;
         break;
      }
   rig_tx_pcm_buffers[slot]++;
   if (nonzero) rig_tx_pcm_nonzero_buffers[slot]++;
   const bool first_pcm = !rig_tx_pcm_seen[slot];
   if(first_pcm) {
      rig_tx_pcm_seen[slot]=now;
      Log(LOG_DEBUG,"media.talker",
          "First decoded room TX PCM: rig=%s channel=%s codec=%s "
          "rate=%u Hz channels=%u bytes=%zu; waiting for graph mixer "
          "and physical playback acceptance counters",
          rr_rig_registry_alias(rig.rigs,radio),channel->uuid,
          channel->codec,pcm_format.pcm_rate_hz,pcm_format.pcm_channels,len);
   }
   /* Do not call the very first buffer a complete 10-second sample. */
   const bool report = now < rig_tx_pcm_seen[slot] ||
                       now - rig_tx_pcm_seen[slot] >= 10;
   bool sent = false;
   const char *sink_state = play ? "no-host" : "unwired";
   if (play) {
      g_mutex_lock(&server_audio_lock);
      rr_server_audio_host_t *host = server_audio_host_get_locked(radio);
      if (host && host->execution_bound &&
           host->execution_route.playback_to_device && host->tx_hq) {
         sink_state = "ready";
         if (!hq_codec && pcm_format.pcm_rate_hz == 16000) {
            /* Use actual PCM frames so stereo interleaving cannot double
             * the duration or masquerade as a mono sample stream. */
            const char *source = pcm_format.pcm_channels == 2 ?
               "rig.tx.16.stereo" : "rig.tx.16";
            sent = rr_audio_engine_push_pcm(host->tx_hq, source, samples,
                 len / (sizeof(int16_t) * pcm_format.pcm_channels));
         } else if (hq_codec && host->hq_rate == pcm_format.pcm_rate_hz &&
                    (pcm_format.pcm_rate_hz == 44100 ||
                     pcm_format.pcm_rate_hz == 48000)) {
            /* The physical HQ playback engine already owns the selected
             * clock. Only accept matching 44.1/48 kHz, never silently
             * convert HQ audio or bypass the explicit graph. */
            const char *source = pcm_format.pcm_channels == 2 ?
               "rig.tx.hq.stereo" : "rig.tx.hq.mono";
            sent = rr_audio_engine_push_pcm(host->tx_hq, source, samples,
                                             len / (sizeof(int16_t) * pcm_format.pcm_channels));
         } else {
            sink_state = "codec-rate-mismatch";
         }
         if (!sent && !strcmp(sink_state, "ready"))
            sink_state = "mixer-rejected";
      } else if (host && !host->execution_bound) {
         sink_state = "graph-not-bound";
      } else if (host && !host->execution_route.playback_to_device) {
         sink_state = "playback-not-patched";
      } else if (host && !host->tx_hq) {
         sink_state = "playback-mixer-missing";
      }
      g_mutex_unlock(&server_audio_lock);
   }
   if (sent) {
      rig_tx_pcm_mixer_buffers[slot]++;
      if (!hq_codec) {
         server_pcm_account_rig(rr_server_rig_id(radio), "resample.tx.hq", false, pcm_frames);
      }
   }
   if (report) {
      rig_tx_pcm_seen[slot] = now;
      const guint64 active = rig_tx_pcm_nonzero_buffers[slot];
      const guint64 total = rig_tx_pcm_buffers[slot];
      const guint64 mixed = rig_tx_pcm_mixer_buffers[slot];
      bool speaker_ready = false, speaker_failed = false;
      const bool physical_sink = play &&
         rrserver_media_audio_rig_device_ready(rr_server_rig_id(radio), false,
                                                &speaker_ready, &speaker_failed);
      const char *physical = !play ? "not-patched" :
                             !physical_sink ? "NO_OUTPUT_DEVICE" :
                             speaker_failed ? "DEVICE_FAILED" :
                             speaker_ready ? "ready" : "opening";
      const bool any_destination=play || serial || codec;
      Log(LOG_DEBUG,"media.talker",
          "TX decoder 10s sample: rig=%s channel=%s codec=%s "
          "decoded-buffers=%llu nonzero-buffers=%llu "
          "playback-mixer-queued=%llu latest-mixer=%s (%s) "
          "graph playback=%s physical-sink=%s serial=%s network=%s "
          "PCM=%u Hz/%u channel(s); status=%s",
          rr_rig_registry_alias(rig.rigs, radio),
          channel->uuid,channel->codec[0]?channel->codec:"-",
          (unsigned long long)total, (unsigned long long)active,
          (unsigned long long)mixed,
          sent ? "queued" : "not-queued", sink_state,
          play ? "wired" : "disconnected", physical,
          serial ? "wired" : "disconnected",
          codec ? "wired" : "disconnected",
          pcm_format.pcm_rate_hz, pcm_format.pcm_channels,
          !any_destination?"NO_GRAPH_SINK":
          !active?"DECODED_PCM_SILENT":
          play && !mixed?"PLAYBACK_MIXER_NOT_QUEUED":
          play && !speaker_ready?"OUTPUT_DEVICE_NOT_READY":"OK");
      rig_tx_pcm_buffers[slot] = 0;
      rig_tx_pcm_nonzero_buffers[slot] = 0;
      rig_tx_pcm_mixer_buffers[slot] = 0;
   }
   const char *issue = !play && !serial && !codec ? "no-graph-sink" :
                       play && !sent ? sink_state : NULL;
   if (g_strcmp0(rig_tx_graph_issue[slot], issue)) {
      rig_tx_graph_issue[slot] = issue;
      if (issue)
         Log(LOG_WARN, "media.talker",
             "Decoded TX %s: rig=%s channel=%s codec=%s reason=%s. %s",
             play ? "could not reach playback" : "has no graph destination",
             rr_rig_registry_alias(rig.rigs, radio), channel->uuid, channel->codec, issue,
             !play ? "Connect the transport output to the intended sink in Remote Routing." :
             !strcmp(issue, "codec-rate-mismatch") ? "Match the codec PCM rate to the playback mixer or add an explicit resampler." :
             "Check the committed playback cable and the server's audio device status.");
   }
   if (serial && !hq_codec) {
      const void *source = rrserver_audio_routing_process(samples, len, plan.gain[RR_AUDIO_ROUTE_SINK_AUX_PCM]);
      bool mixed = false;
      if (source) {
         g_mutex_lock(&server_audio_lock);
         rr_server_audio_host_t *host = server_audio_host_get_locked(radio);
         if (host && host->aux_mix) {
            mixed = rr_audio_engine_push(host->aux_mix, "transport.16", source, len / sizeof(int16_t));
         }
         g_mutex_unlock(&server_audio_lock);
      }
      /* No direct serial dispatch fallback: only the committed auxiliary
       * mixer may deliver the transport's PCM to serial/modem consumers. */
      (void)mixed;
   }
   /* Feed the existing RX channel from decoded TX while keyed, including
    * configured HQ formats. No second talkback stream or subscription:
    * only a rate/channel-compatible RX codec can accept these samples.
    * Other explicit PCM sinks (modem, recorder, waterfall) remain wired. */
   if (codec) {
      server_rx_channel_pcm(radio, samples, len,
                            pcm_format.pcm_rate_hz,
                            pcm_format.pcm_channels, true);
   }
}

static void rrserver_talker_pcm(const char *channel_uuid, const void *samples, size_t len, void *user_data) {
   (void)user_data;
   struct rr_mediachan *channel = media_chan_find_uuid(channel_uuid);
   rr_server_rig_t *radio = channel ? rr_rig_registry_find_uuid(rig.rigs, channel->rig_uuid) : NULL;
   /* Preserve an actionable boundary diagnostic when the codec callback
    * races channel removal or supplies no decoded PCM. Never fabricate a
    * fallback graph destination, and never key PTT from decoded audio. */
   if (!samples || !len)
      return; /* Normal decoder drain or EOF is not a TX error. */
   if (!channel || !radio) {
      static gint64 last_missing_log_us;
      const gint64 now=g_get_monotonic_time();
      if (!last_missing_log_us || now-last_missing_log_us>=5*G_USEC_PER_SEC) {
         last_missing_log_us=now;
         Log(LOG_WARN,"media.talker",
             "Decoded TX dropped at channel->rig boundary: channel=%s present=%d rig=%d pcm-bytes=%zu",
             channel_uuid?channel_uuid:"(null)",channel!=NULL,radio!=NULL,len);
      }
      return;
   }
   server_codec_rx_pcm(radio, channel, samples, len);
}

static bool start_rig_audio(rr_server_rig_t *radio, void *user) {
   (void)user;
   if (!radio || !rig.rigs || !rr_server_rig_backend(radio) ||
       !strcmp(rr_server_rig_backend(radio)->type->name, "bridge"))
      return false;
   const char *alias = rr_rig_registry_alias(rig.rigs, radio);
   if (alias && !rr_rig_config_get_bool(alias, "enabled", true)) {
      rrserver_media_audio_detach_rig(radio);
      return false;
   }
   const char *uuid = rr_server_rig_id(radio);
   const bool capture_wired = graph_capture_connected(uuid);
   const bool playback_wired = graph_playback_connected(uuid);
   bool ready = true;
   g_mutex_lock(&server_audio_lock);
   rr_server_audio_host_t *host = server_audio_hosts ?
      g_hash_table_lookup(server_audio_hosts, radio) : NULL;
   if (capture_wired || playback_wired)
      host = server_audio_host_get_locked(radio);
   if ((capture_wired || playback_wired) && !host)
      ready = false;
   if (host && host->tx_hq)
      rr_audio_engine_set_idle_output(host->tx_hq, !playback_wired);
   g_mutex_unlock(&server_audio_lock);
   Log(ready ? LOG_INFO : LOG_WARN, "audio.device",
       "Rig %s PCM: RX=%s, TX=%s (physical endpoints require graph cables)",
       alias ? alias : "(unknown)", capture_wired ? "graph-wired" : "unwired",
       playback_wired ? "graph-wired" : "unwired");
   return !ready;
}

/* Hot-added rigs need the same PCM initialization as startup.
 * Unlike a global device reload, this never interrupts other rigs. */
bool rrserver_media_audio_start_rig(rr_server_rig_t *radio) {
   if (!radio || !rig.rigs || g_atomic_int_get(&server_audio_stopping) || whos_talking())
      return false;
   rrserver_media_audio_attach_rig(radio);
   bool ok = !start_rig_audio(radio, NULL);
   /* Shared cards retain lane definitions while a rig is disabled. */
   if (ok && rr_server_rig_backend(radio)) {
      g_mutex_lock(&server_audio_lock);
      for (guint i=0; graph_captures && i<graph_captures->len; i++) {
         rr_graph_capture_t *card=g_ptr_array_index(graph_captures,i);
         for (guint j=0; j<card->lanes->len; j++) {
            rr_graph_capture_lane_t *edge=g_ptr_array_index(card->lanes,j);
            if (g_ascii_strcasecmp(edge->rig_uuid,rr_server_rig_id(radio))) continue;
            rr_server_audio_host_t *host=server_audio_host_get_locked(radio);
            const rr_pcm_stream_format_t fmt={.sample_rate_hz=card->rate,.channels=1,.format=RR_PCM_S16LE};
            if (!host || !host->rx_hq || !server_audio_stream_format_ready(host->rx_hq,edge->stream_id,&fmt) ||
                !rr_audio_engine_route(host->rx_hq,edge->stream_id,edge->target_channel?'R':'L')) {
                   ok=false;
                   continue;
                }
            g_atomic_int_or(&host->graph_capture_mask,(gint)(1u<<edge->target_channel));
         }
      }
      g_mutex_unlock(&server_audio_lock);
   }
   Log(ok ? LOG_INFO : LOG_WARN, "audio.device",
       "Hot-added rig %s PCM startup %s", rr_rig_registry_alias(rig.rigs, radio),
       ok ? "completed" : "failed");
   return ok;
}

/* Apply graph edits on the next GLib control iteration, after the
 * routing epoch has dropped both the output gate and host lock. Do not
 * reopen physical devices for canvas movement or gains. A hot graph
 * capture edge must become an executable worker without a server restart. */
static gboolean graph_io_reconcile(gpointer unused) {
   (void)unused;
   if (g_atomic_int_get(&server_audio_stopping)) {
      graph_io_reconcile_source=0;
      return G_SOURCE_REMOVE;
   }
   if (whos_talking()) return G_SOURCE_CONTINUE;
   graph_io_reconcile_source=0;
   Log(LOG_INFO, "audio.device",
       "Routing physical connections changed; reconciling capture and playback workers");
   if (!rrserver_media_audio_reload_devices())
      Log(LOG_WARN, "audio.device",
          "Graph device reconciliation incomplete; inspect graph_mics/graph_speakers and capture readiness");
   return G_SOURCE_REMOVE;
}
void rrserver_media_audio_schedule_graph_io_refresh(void) {
   if (!graph_io_runtime_initialized ||
       g_atomic_int_get(&server_audio_stopping) ||
       graph_io_reconcile_source) return;
   /* Coalesce edits, including both L/R cable operations, to one refresh.
    * Retry while a station owns PTT rather than interrupting transmission. */
   graph_io_reconcile_source=g_timeout_add(300,graph_io_reconcile,NULL);
}
/* Device workers are graph-owned. Rebind mixer eligibility, then reopen
 * the graph's physical capture and playback cards. */
static bool reload_rig_audio(rr_server_rig_t *radio, void *user) {
   return start_rig_audio(radio, user);
}
bool rrserver_media_audio_reload_devices(void) {
   if (!rig.rigs || whos_talking() || g_atomic_int_get(&server_audio_stopping)) {
      return false;
   }
   Log(LOG_INFO, "audio.device", "Server audio device reload requested; closing existing capture/playback endpoints");
   graph_capture_stop();
   graph_sinks_stop(); /* release endpoints before removing Pulse modules */
   Log(LOG_INFO, "audio.device", "Server audio endpoints closed; reopening configured PCM devices");
   const bool virtual_ok = server_virtual_devices_sync();
   const bool rigs_ok = !rr_rig_registry_foreach(rig.rigs, reload_rig_audio, NULL);
   const bool graph_caps_ok = graph_capture_start();
   const bool sinks_ok = graph_sinks_start();
   Log((virtual_ok && rigs_ok && graph_caps_ok && sinks_ok) ? LOG_INFO : LOG_WARN,
       "audio.device", "Server audio device reload: virtual=%s rig_pcm=%s graph_mics=%s graph_speakers=%s",
       virtual_ok ? "ready" : "failed", rigs_ok ? "ready" : "failed",
       graph_caps_ok ? "ready" : "failed", sinks_ok ? "ready" : "failed");
   return virtual_ok && rigs_ok && graph_caps_ok && sinks_ok;
}
/* Legacy config-to-graph import has been retired. New physical devices
 * are created explicitly in SrvRouting; saved graph documents are retained. */
void rrserver_media_audio_routing_init(void) {
   /* Beta graph-only routing: there is no supported direct-to-device
    * compatibility executor. All producers and sinks use published topology. */
   rrserver_serial_modem_pcm_set_output(server_audio_modem_source, NULL);
   int selected = cfg_get_int("audio.device-rate", 48000);
   server_audio_default_rate = (selected == 44100 || selected == 48000) ? (unsigned)selected : 48000u;
   if (selected != 44100 && selected != 48000) {
      Log(LOG_WARN, "routing", "Invalid audio.device-rate=%d; using 48000", selected);
   }
   rrserver_audio_load_result_t result = rrserver_audio_routing_load();
   if (result == RR_SRV_AUDIO_ROUTE_INVALID || result == RR_SRV_AUDIO_ROUTE_DB_ERROR) {
      Log(LOG_WARN, "routing",
          "Server audio graph could not be restored (%s); "
          "using disconnected defaults; saved graph has not been overwritten",
          result == RR_SRV_AUDIO_ROUTE_INVALID ? "invalid snapshot" : "database error");
   } else {
      Log(LOG_INFO, "routing", "Server audio graph: %s",
          result == RR_SRV_AUDIO_ROUTE_SAVED ? "restored from SQLite"
                                               : "disconnected until configured in SrvRouting");
   }
}

bool rrserver_media_audio_init(void) {
   if (!rig.rigs) {
      return false;
   }
   /* Host-local card profiles are restored before fwdsp devices exist.
    * Discovery alone never opens or shares capture streams. */
   Log(LOG_INFO, "audio.device", "Initializing server PCM audio: alsa=%s pulse=%s",
       rr_audio_host_available("alsa") ? "loaded" : "unavailable",
       rr_audio_host_available("pulse") ? "loaded" : "unavailable");
   unsigned changed = 0, failed = 0;
   rr_audio_pulse_restore_profiles(rrserver_audio_card_profile_setting, &changed, &failed);
   if (changed || failed) {
      Log(failed ? LOG_WARN : LOG_INFO, "audio.device", "Server Pulse card profiles: %u restored, %u failed", changed, failed);
   }
   const bool virtual_ok = server_virtual_devices_sync();
   const bool rigs_ok = !rr_rig_registry_foreach(rig.rigs, start_rig_audio, NULL);
   const bool graph_caps_ok = graph_capture_start();
   const bool sinks_ok = graph_sinks_start();
   /* The audio graph owns its own 50 Hz scheduler. Never make audio wait
    * for the server's configurable CAT/housekeeping tick (usually 100 ms). */
   if (!graph_audio_thread) {
      graph_audio_last_tick_us = graph_audio_stats_start_us = 0;
      graph_audio_tick_count = graph_audio_late_ticks = graph_audio_skipped_ticks = 0;
      graph_audio_clock_degraded = FALSE;
      graph_audio_max_gap_ms = 0;
      graph_audio_work_total_us = graph_audio_slow_work = 0;
      graph_audio_max_work_us = 0;
      GError *error = NULL;
      graph_audio_thread = g_thread_try_new("rr-audio-capture", graph_audio_worker, NULL, &error);
      if (!graph_audio_thread) {
         Log(LOG_WARN, "audio.graph", "Cannot start dedicated PCM capture executor: %s; capture/generators unavailable",
             error ? error->message : "unknown thread error");
         g_clear_error(&error);
      }
   }
   Log(graph_audio_thread ? LOG_INFO : LOG_WARN, "audio.graph",
       "Graph PCM clock: %s at 20 ms; dedicated capture/generator executor",
       graph_audio_thread ? "active" : "unavailable");
   graph_io_runtime_initialized=true;
   if(!server_ic_retry_source)
      server_ic_retry_source=g_timeout_add_seconds(2,server_ic_retry,NULL);
   server_ic_schedule();
   Log((virtual_ok && rigs_ok && graph_caps_ok && sinks_ok) ? LOG_INFO : LOG_WARN,
       "audio.device", "Server audio startup: virtual=%s rig_pcm=%s graph_mics=%s graph_speakers=%s",
       virtual_ok ? "ready" : "failed", rigs_ok ? "ready" : "failed",
       graph_caps_ok ? "ready" : "failed", sinks_ok ? "ready" : "failed");
   return virtual_ok && rigs_ok && graph_caps_ok && sinks_ok && graph_audio_thread != NULL;
}

static bool media_record_log_transition(const char *uuid, bool active) {
   if (!uuid || !*uuid) {
      return true;
   }
   struct media_record_log_state *slot = NULL;

   for (int i = 0; i < MAX_MEDIA_CHANNELS; i++) {
      if (!media_record_logs[i].uuid[0] && !slot) {
         slot = &media_record_logs[i];
      }

      if (media_record_logs[i].uuid[0] && !strcmp(media_record_logs[i].uuid, uuid)) {
         slot = &media_record_logs[i];
         break;
      }
   }

   if (!slot) {
      return true;
   }

   if (!slot->uuid[0]) {
      snprintf(slot->uuid, sizeof(slot->uuid), "%s", uuid);
   }

   if (slot->active == active) {
      return false;
   }
   slot->active = active;

   return true;
}

// Recording direction describes the radio, not the encoder/decoder process.
static bool media_recording_enabled(const struct rr_mediachan *channel, bool tx) {
   if (!channel) {
      return false;
   }
   rr_server_rig_t *radio = rr_rig_registry_find_uuid(rig.rigs, channel->rig_uuid);
   if (!radio && channel->rig_uuid[0]) {
      return false; /* Never record a stale channel with another rig's policy. */
   }
   if (!radio && rig.rigs) {
      radio = rr_rig_registry_default(rig.rigs);
   }
   return rrserver_recording_enabled_for_rig(rr_rig_registry_alias(rig.rigs, radio), tx);
}

static void media_record_channel(struct rr_mediachan *channel, rrconn_t *talker, bool start, const char *recording_id) {
   bool tx = channel->direction == RR_BINFRAME_DIR_TX;

   if (!channel->codec[0]) {
      if (start) {
         char description[512];
         Log(LOG_DEBUG, "record", "No %s codec selected for channel %s; recording not armed", tx ? "TX" : "RX",
             media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
      }

      return;
   }

   if (!fwdsp_find_channel_instance(channel->codec, !tx, channel->uuid)) {
      if (start) {
         char description[512];
         Log(LOG_DEBUG, "record", "No fwdsp pipeline for %s channel %s; recording not armed", tx ? "TX" : "RX",
             media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
      }

      return;
   }

   if (start && !media_recording_enabled(channel, tx)) {
      return;
   }

   if (start && !tx) {
      if (!media_always_record(channel) && http_count_clients() == 0) {
         return;
      }
   }

   if (start && tx && (!talker || !talker->chatname[0])) {
      return;
   }
   const char *record_file =
      tx ? rr_ptt_recording_file(channel->vfo == RR_BINFRAME_VFO_NA && talker ? (rr_vfo_t)(talker->ptt_vfo - 'A') : (rr_vfo_t)channel->vfo) : NULL;
   bool failed = start ? fwdsp_cmd_start_record_named_file(channel->codec, !tx, channel->uuid, tx ? talker->chatname : "radio", tx, recording_id, record_file)
                       : fwdsp_cmd_stop_record_channel(channel->codec, !tx, channel->uuid);

   if (failed) {
      char description[512];
      Log(LOG_WARN, "record", "Unable to %s recording for channel %s", start ? "start" : "stop",
          media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
   } else {
      if (media_record_log_transition(channel->uuid, start)) {
         char description[512];
         Log(LOG_INFO, "record", "%s %s recording for channel %s (%s)%s", start ? "Armed" : "Stopped", (tx ? "TX" : "RX"),
             media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)), channel->codec,
             (start ? "; file is created when samples arrive" : ""));
      }
   }
}

// Keep RX recording tied to actual client demand. Codec processes can linger
// after a client disconnects, so the periodic server tick also stops an RX
// recorder that no longer has a listener and starts one when a client returns.
void rrserver_media_recording_tick(void) {
   bool clients = http_count_clients() > 0;

   for (int i = 0; i < MAX_MEDIA_CHANNELS; i++) {
      struct rr_mediachan *channel = &media_channels[i];

      if (!channel->uuid[0] || channel->subsystem != RR_BINFRAME_SUBSYS_AUDIO || channel->direction != RR_BINFRAME_DIR_RX || !channel->codec[0] ||
          !fwdsp_find_channel_instance(channel->codec, true, channel->uuid)) {
         continue;
      }

      bool always = media_always_record(channel);
      bool recording = media_recording_enabled(channel, false);

      if (!recording || (!always && !clients)) {
         fwdsp_cmd_stop_record_channel(channel->codec, true, channel->uuid);
      } else {
         media_record_channel(channel, NULL, true, NULL);
      }
   }
}

void rrserver_media_record_ptt(rr_vfo_t vfo, bool ptt, rrconn_t *talker, const char *recording_id) {
   if (vfo < VFO_A || vfo >= MAX_VFOS) {
      return;
   }
   struct rr_mediachan *channel =
      media_chan_find(RR_BINFRAME_SUBSYS_AUDIO, RR_BINFRAME_DIR_TX, (uint8_t)vfo, rig.ptt_rig ? rr_rig_registry_media_index(rig.rigs, rig.ptt_rig) : 0);

   if (!channel) {
      channel = media_chan_find(RR_BINFRAME_SUBSYS_AUDIO, RR_BINFRAME_DIR_TX, RR_BINFRAME_VFO_NA,
                                rig.ptt_rig ? rr_rig_registry_media_index(rig.rigs, rig.ptt_rig) : 0);
   }

   if (channel) {
      media_record_channel(channel, talker, ptt, recording_id);
   }
}

// TX decoders are normally prewarmed when the client subscribes so the first
// PTT frame does not pay GStreamer startup latency. Keep this fallback for a
// decoder that exited or a channel that was activated without a subscription.
bool rrserver_media_activate_ptt(rr_vfo_t vfo, rrconn_t *talker) {
   if (vfo < VFO_A || vfo >= MAX_VFOS) {
      return false;
   }
   struct rr_mediachan *channel =
      media_chan_find(RR_BINFRAME_SUBSYS_AUDIO, RR_BINFRAME_DIR_TX, (uint8_t)vfo, rig.ptt_rig ? rr_rig_registry_media_index(rig.rigs, rig.ptt_rig) : 0);

   if (!channel) {
      channel = media_chan_find(RR_BINFRAME_SUBSYS_AUDIO, RR_BINFRAME_DIR_TX, RR_BINFRAME_VFO_NA,
                                rig.ptt_rig ? rr_rig_registry_media_index(rig.rigs, rig.ptt_rig) : 0);
   }

   if (!channel || !channel->codec[0]) {
      Log(LOG_WARN, "ws.media", "PTT on VFO %s has no negotiated TX codec", vfo_name(vfo));

      return false;
   }

   if (!fwdsp_find_channel_instance(channel->codec, false, channel->uuid)) {
      int chan_id = fwdsp_codec_switch(NULL, channel->codec, false, channel->uuid);

      if (chan_id < 0) {
         char description[512];
         Log(LOG_CRIT, "ws.media", "Failed to activate TX decoder %s.rx for %s", channel->codec,
             media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));

         return false;
      }
      Log(LOG_INFO, "ws.media", "Activated fallback TX decoder %s.rx (chan %d) for %s", channel->codec, chan_id, (talker ? talker->chatname : "unknown"));
   }

   if (!fwdsp_codec_set_pcm_callback(channel->codec, channel->uuid, rrserver_talker_pcm, NULL)) {
      char description[512];
      Log(LOG_CRIT, "ws.media", "Unable to connect decoded TX PCM from %s to graph transport",
          media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));

      return false;
   }

   return true;
}

struct media_setup_context {
   rr_server_rig_t *radio;
   int made;
   bool rx_per_vfo, tx_per_vfo;
};

/* UUIDv8-style deterministic ID for persistent media resources. Scope is the stored node or rig UUID; role identifies its stable logical stream. */
bool rrserver_media_uuid_assign(struct rr_mediachan *channel, const char *scope_uuid, const char *role) {
   if (!channel || !scope_uuid || !*scope_uuid || !role || !*role) {
      return false;
   }
   char *key = g_strdup_printf("rustyrig.media/%s/%s", scope_uuid, role);

   if (!key) {
      return false;
   }
   char *digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
   g_free(key);

   if (!digest) {
      return false;
   }
   g_snprintf(channel->uuid, sizeof(channel->uuid), "%.8s-%.4s-8%.3s-8%.3s-%.12s", digest, digest + 8, digest + 13, digest + 17, digest + 20);
   g_free(digest);

   return true;
}

bool rrserver_media_uuid_assign_node(struct rr_mediachan *channel, const char *role) {
   const char *node = rig.rigs ? rr_rig_registry_node(rig.rigs) : NULL;

   return rrserver_media_uuid_assign(channel, node, role);
}

/* A locally hosted SDR slice is a first-class RX media endpoint.
 * Its mixer and encoder are never shared with rig/bridge/other SDR hosts.
 * Only physical I/Q acquisition may be shared across slices. */
#define RR_SERVER_SDR_MEDIA_MAX 8u
typedef struct {
   char name[64];
   char uuid[64];
   rr_audio_engine_t *mix;
} rr_server_sdr_media_t;
static rr_server_sdr_media_t sdr_media[RR_SERVER_SDR_MEDIA_MAX];
extern uint64_t rrserver_ws_media_audio_deliveries_channel(const char *channel_uuid);
char *rrserver_media_audio_sdr_network_frames_batch(void) {
   GString *out = g_string_sized_new(192);
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      const rr_server_sdr_media_t *sdr = &sdr_media[i];
      /* This compact format is confined to internal, registered source IDs.
       * Reject separators rather than produce an ambiguous wire record. */
      if (!sdr->uuid[0] || !sdr->name[0] || strpbrk(sdr->name, "=;,"))
         continue;
      const uint64_t frames = rrserver_ws_media_audio_deliveries_channel(sdr->uuid);
      g_string_append_printf(out, "%s=%" G_GUINT64_FORMAT ";", sdr->name, (guint64)frames);
   }
   return g_string_free(out, FALSE);
}

/* A hardware IQ capture has exactly one waterfall endpoint, independently
 * of however many virtual audio/DDC slices it exposes. */
typedef struct {
   char base[32], uuid[64];
} rr_server_sdr_rf_t;
static rr_server_sdr_rf_t sdr_rf[RR_SERVER_SDR_MEDIA_MAX];

static rr_server_sdr_rf_t *sdr_rf_find(const char *base) {
   if (!base || !*base) {
      return NULL;
   }
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      if (!strcmp(sdr_rf[i].base, base)) {
         return &sdr_rf[i];
      }
   }
   return NULL;
}
/* Network callbacks only copy bounded IQ payloads into the manager
 * context. FFT, subscriber inspection and media dispatch must never run
 * on the per-rig CAT worker or under its PTT/watchdog state. */
typedef struct {
   char uuid[64];
   uint64_t center_hz;
   size_t length;
   uint8_t data[];
} rr_tci_iq_job_t;
static gint tci_iq_pending;
static gint tci_spectrum_sequence;
static gboolean tci_iq_on_manager(gpointer data) {
   rr_tci_iq_job_t *job=data;
   char base[80];
   if(g_snprintf(base,sizeof(base),"tci.%s",job->uuid)<
                   (int)sizeof(base) &&
      rrserver_audio_routing_tci_waterfall(job->uuid) &&
      rrserver_media_sdr_waterfall_requested(base) &&
      !g_atomic_int_get(&server_audio_stopping)) {
      rr_tci_stream_t stream={0};
      if(rr_tci_stream_parse(job->data,job->length,&stream) &&
         stream.type==RR_TCI_IQ_STREAM &&
         stream.channels==2u && stream.payload_samples>=2048u) {
         const unsigned width=rr_tci_sample_bytes(stream.format);
         rr_tci_stream_t window=stream;
         window.payload_samples=2048u;window.length=2048u;
         window.payload_size=2048u*width;
         float samples[2048];
         rr_iq_buffer_t iq={0};
         if(rr_tci_iq_to_graph(&window,job->center_hz,0,
                   samples,1024u,&iq)==1024u) {
            rr_bridge_spectrum_row row={0};
            if(rr_tci_spectrum_from_iq(&iq,
                   (uint32_t)g_atomic_int_add(&tci_spectrum_sequence,1),
                   &row))
               (void)rrserver_media_sdr_waterfall_push(base,&row);
         }
      }
   }
   g_atomic_int_add(&tci_iq_pending,-1);
   return G_SOURCE_REMOVE;
}
void rrserver_media_tci_iq_frame(const char *uuid,uint64_t center_hz,
                                 const uint8_t *packet,size_t length) {
   if(!uuid || !*uuid || strlen(uuid)>=64u ||
      !center_hz || !packet || length<RR_TCI_HEADER_SIZE ||
      length>RR_TCI_HEADER_SIZE+32768u ||
      g_atomic_int_get(&server_audio_stopping))return;
   gint pending;
   do {
      pending=g_atomic_int_get(&tci_iq_pending);
      if(pending>=2)return;
   } while(!g_atomic_int_compare_and_exchange(&tci_iq_pending,
                                               pending,pending+1));
   rr_tci_iq_job_t *job=g_malloc(sizeof(*job)+length);
   if(!job) {
      g_atomic_int_add(&tci_iq_pending,-1);
      return;
   }
   g_strlcpy(job->uuid,uuid,sizeof(job->uuid));
   job->center_hz=center_hz;job->length=length;
   memcpy(job->data,packet,length);
   g_main_context_invoke_full(g_main_context_default(),G_PRIORITY_LOW,
             tci_iq_on_manager,job,g_free);
}
bool rrserver_media_sdr_waterfall_register(const char *base, const char *room) {
   if (!base || !*base || strlen(base) >= sizeof(sdr_rf[0].base) || !room || !*room) {
      return false;
   }
   if (sdr_rf_find(base)) {
      return true;
   }
   unsigned slot = 0;
   while (slot < RR_SERVER_SDR_MEDIA_MAX && sdr_rf[slot].base[0]) {
      slot++;
   }
   if (slot == RR_SERVER_SDR_MEDIA_MAX) {
      return false;
   }
   struct rr_mediachan *channel =
      media_chan_add(RR_BINFRAME_SUBSYS_WATERFALL, RR_BINFRAME_DIR_RX, (uint8_t)slot, RR_BINFRAME_RIG_NA, RR_RF_WIRE_CODEC, "Full physical SDR RF passband");
   if (!channel) {
      return false;
   }
   char role[80];
   g_snprintf(role, sizeof(role), "sdr.%s.waterfall", base);
   if (!rrserver_media_uuid_assign_node(channel, role)) {
      media_chan_remove(channel->uuid);
      return false;
   }
   g_snprintf(channel->name, sizeof(channel->name), "%s.waterfall", base);
   g_strlcpy(channel->room, room, sizeof(channel->room));
   g_strlcpy(sdr_rf[slot].uuid, channel->uuid, sizeof(sdr_rf[slot].uuid));
   g_strlcpy(sdr_rf[slot].base, base, sizeof(sdr_rf[slot].base));
   media_send_available_all(NULL);
   return true;
}
void rrserver_media_sdr_waterfall_remove(const char *base) {
   rr_server_sdr_rf_t *rf = sdr_rf_find(base);
   if (!rf) {
      return;
   }
   struct rr_mediachan *channel = media_chan_find_uuid(rf->uuid);
   if (channel) {
      media_send_chan_removed_all(channel);
      media_chan_remove(rf->uuid);
   }
   memset(rf, 0, sizeof(*rf));
}
bool rrserver_media_sdr_waterfall_requested(const char *base) {
   rr_server_sdr_rf_t *rf = sdr_rf_find(base);
   struct rr_mediachan *channel = rf ? media_chan_find_uuid(rf->uuid) : NULL;
   return channel && ws_media_channel_has_subscribers(channel);
}
bool rrserver_media_sdr_waterfall_push(const char *base, const rr_bridge_spectrum_row *row) {
   rr_server_sdr_rf_t *rf = sdr_rf_find(base);
   struct rr_mediachan *channel = rf ? media_chan_find_uuid(rf->uuid) : NULL;
   uint8_t packet[RR_RF_WIRE_LEN];
   if (!channel || !rr_bridge_spectrum_valid(row) || !ws_media_channel_has_subscribers(channel) || !rr_rf_wire_pack(packet, row)) {
      return false;
   }
   return ws_media_broadcast_subscribed(channel, packet, sizeof(packet), RR_RF_WIRE_CODEC);
}

static void sdr_media_output(const int16_t *stereo, size_t frames, void *userdata) {
   rr_server_sdr_media_t *slot = userdata;
   if (!slot || !slot->name[0] || !stereo || frames != 320 || !rrserver_audio_routing_sdr_edge(slot->name, 1) ||
       !rrserver_audio_routing_sdr_edge(slot->name, 2)) {
      return;
   }
   server_pcm_account_named(slot->name, ".mix.rx.lq", true, frames);
   struct rr_mediachan *channel = media_chan_find_uuid(slot->uuid);
   if (!channel || channel->subsystem != RR_BINFRAME_SUBSYS_AUDIO || channel->direction != RR_BINFRAME_DIR_RX || !channel->codec[0] ||
       !ws_media_channel_has_subscribers(channel)) {
      return;
   }
   if (channel->codec[3] == 'T' || channel->codec[3] == 'P') {
      return;
   }
   int16_t mono[320];
   for (size_t i = 0; i < frames; i++) {
      mono[i] = (int16_t)(((int32_t)stereo[2 * i] + stereo[2 * i + 1]) / 2);
   }
   if (!fwdsp_find_channel_instance(channel->codec, true, channel->uuid) && fwdsp_codec_start(channel->codec, true, channel->uuid) < 0) {
      return;
   }
   if (!fwdsp_write_channel_samples(channel->codec, true, channel->uuid, mono, sizeof(mono))) {
      /* The receiver remains independently buffered; a failed encoder
       * cannot feed another slice's PCM transport or rig mixer. */
      return;
   }
   server_pcm_account_named(slot->name, ".codec.rx.lq", false, frames);
}
bool rrserver_media_sdr_room(const char *slice_name, char *room, size_t capacity) {
   if (!slice_name || !*slice_name || !room || capacity < 14) {
      return false;
   }
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      if (strcmp(sdr_media[i].name, slice_name)) {
         continue;
      }
      g_snprintf(room, capacity, "#sdr-%08x", g_str_hash(slice_name));
      return true;
   }
   return false;
}
bool rrserver_media_sdr_room_active(const char *room) {
   if (!room || strlen(room) != 13 || g_ascii_strncasecmp(room, "#sdr-", 5)) {
      return false;
   }
   char candidate[32];
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      if (!sdr_media[i].name[0]) {
         continue;
      }
      g_snprintf(candidate, sizeof(candidate), "#sdr-%08x", g_str_hash(sdr_media[i].name));
      if (!g_ascii_strcasecmp(room, candidate)) {
         return true;
      }
   }
   return false;
}
bool rrserver_media_sdr_register(const char *slice_name) {
   if (!slice_name || !*slice_name || strlen(slice_name) >= 64) {
      return false;
   }
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      if (!strcmp(sdr_media[i].name, slice_name)) {
         return true;
      }
   }
   unsigned free_slot = RR_SERVER_SDR_MEDIA_MAX;
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      if (!sdr_media[i].name[0]) {
         free_slot = i;
         break;
      }
   }
   if (free_slot == RR_SERVER_SDR_MEDIA_MAX) {
      return false;
   }
   rr_server_sdr_media_t *slot = &sdr_media[free_slot];
   /* Use RIG_NA and a private VFO discriminator: media routing must never
    * collide with a physical rig's channel or inherit its PTT privileges. */
   struct rr_mediachan *channel = media_chan_add(RR_BINFRAME_SUBSYS_AUDIO, RR_BINFRAME_DIR_RX, (uint8_t)free_slot, RR_BINFRAME_RIG_NA, NULL, slice_name);
   if (!channel) {
      return false;
   }
   char role[96];
   g_snprintf(role, sizeof(role), "sdr.%s.rx", slice_name);
   if (!rrserver_media_uuid_assign_node(channel, role)) {
      return false;
   }
   g_snprintf(channel->name, sizeof(channel->name), "%s.transport.rx", slice_name);
   /* Normal SDR room namespace. A listener explicitly joins its room,
    * then subscribes to this UUID; no rig room membership is borrowed. */
   g_snprintf(channel->room, sizeof(channel->room), "#sdr-%08x", g_str_hash(slice_name));
   g_strlcpy(slot->uuid, channel->uuid, sizeof(slot->uuid));
   g_strlcpy(slot->name, slice_name, sizeof(slot->name));
   slot->mix = rr_audio_engine_new(sdr_media_output, slot);
   if (!slot->mix || !rr_audio_engine_add_stream(slot->mix, "rx.pcm") || !rr_audio_engine_start(slot->mix)) {
      rr_audio_engine_free(slot->mix);
      slot->mix = NULL;
      media_chan_remove(slot->uuid);
      memset(slot, 0, sizeof(*slot));
      return false;
   }
   for (rrconn_t *client = http_client_list; client; client = client->next) {
      if (rrserver_client_is_connected(client) && !client->is_server) {
         media_send_available(client, channel);
      }
   }
   Log(LOG_INFO, "sdr.media", "Independent RX media %s channel=%s room=%s", slice_name, slot->uuid, channel->room);
   return true;
}
void rrserver_media_sdr_remove(const char *slice_name) {
   if (!slice_name) {
      return;
   }
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      rr_server_sdr_media_t *slot = &sdr_media[i];
      if (strcmp(slot->name, slice_name)) {
         continue;
      }
      /* Stop and join the 16 kHz mixer before retiring its channel. */
      if (slot->mix) {
         rr_audio_engine_free(slot->mix);
         slot->mix = NULL;
      }
      struct rr_mediachan *channel = media_chan_find_uuid(slot->uuid);
      if (channel) {
         media_send_chan_removed_all(channel);
         media_chan_remove(slot->uuid);
      }
      memset(slot, 0, sizeof(*slot));
      return;
   }
}
bool rrserver_media_sdr_push(const char *slice_name, const void *pcm, size_t bytes) {
   if (!slice_name || !pcm || !bytes || (bytes & 1u)) {
      return false;
   }
   for (unsigned i = 0; i < RR_SERVER_SDR_MEDIA_MAX; i++) {
      rr_server_sdr_media_t *slot = &sdr_media[i];
      if (!strcmp(slot->name, slice_name) && slot->mix) {
         if (!rrserver_audio_routing_sdr_edge(slice_name, 0)) {
            return true;
         }
         const size_t frames = bytes / sizeof(int16_t);
         rr_audio_graph_pcm_account(slice_name, TRUE, frames);
         const bool accepted = rr_audio_engine_push(slot->mix, "rx.pcm", pcm, frames);
         if (accepted) {
            server_pcm_account_named(slice_name, ".mix.rx.lq", false, frames);
         }
         return accepted;
      }
   }
   return false;
}

static bool media_assign_stable_uuid(struct rr_mediachan *channel, const char *rig_uuid, const char *vfo_uuid, bool tx) {
   char *role = g_strdup_printf("audio.%s.%s", tx ? "tx" : "rx", vfo_uuid ? vfo_uuid : "shared");

   if (!role) {
      return false;
   }
   bool ok = rrserver_media_uuid_assign(channel, rig_uuid, role);
   g_free(role);

   return ok;
}

static bool media_setup_vfo(rr_server_vfo_t *vfo, void *user) {
   struct media_setup_context *ctx = user;

   if (!ctx->rx_per_vfo && !ctx->tx_per_vfo && ctx->made) {
      return false;
   }
   rr_vfo_t index;

   const rr_backend_t *instance = rr_server_rig_backend(ctx->radio);
   if (!rr_server_vfo_native_index(vfo, &index) || (instance && !rr_backend_vfo_supported(ctx->radio, vfo))) {
      return false;
   }
   const char *alias = rr_rig_registry_public_alias(rig.rigs, ctx->radio);
   const char *room = rr_rig_registry_room(rig.rigs, ctx->radio);

   if (!room) {
      return true;
   }
   uint8_t rig_index = rr_rig_registry_media_index(rig.rigs, ctx->radio);

   for (int tx = 0; tx < 2; tx++) {
      const char *backend_name = instance && instance->type ? instance->type->name : rr_rig_config_get(alias, "backend");
      if (tx && backend_name && !strcmp(backend_name, "bridge")) {
         continue;
      }
      bool per_vfo = tx ? ctx->tx_per_vfo : ctx->rx_per_vfo;

      if (ctx->made && !per_vfo) {
         continue;
      }
      char descr[128];

      if (per_vfo) {
         snprintf(descr, sizeof(descr), "%s audio %s (VFO %s route)", tx ? "TX" : "RX", alias, rr_server_vfo_alias(vfo));
      } else {
         snprintf(descr, sizeof(descr), "%s audio %s (shared rig audio)", tx ? "TX" : "RX", alias);
      }
      struct rr_mediachan *cp =
         media_chan_add(RR_BINFRAME_SUBSYS_AUDIO, tx ? RR_BINFRAME_DIR_TX : RR_BINFRAME_DIR_RX, per_vfo ? index : RR_BINFRAME_VFO_NA, rig_index, NULL, descr);

      if (!cp || !media_assign_stable_uuid(cp, rr_server_rig_id(ctx->radio), per_vfo ? rr_server_vfo_id(vfo) : NULL, tx != 0)) {
         return true;
      }
      snprintf(cp->room, sizeof(cp->room), "%s", room);
      snprintf(cp->rig_uuid, sizeof(cp->rig_uuid), "%s", rr_server_rig_id(ctx->radio));

      if (per_vfo) {
         snprintf(cp->vfo_uuid, sizeof(cp->vfo_uuid), "%s", rr_server_vfo_id(vfo));
         snprintf(cp->name, sizeof(cp->name), "%s.vfo_%s.%s", alias, rr_server_vfo_alias(vfo), tx ? "tx" : "rx");
      } else {
         snprintf(cp->name, sizeof(cp->name), "%s.%s", alias, tx ? "tx" : "rx");
      }
   }

   ctx->made++;

   return false;
}

static bool media_setup_rig(rr_server_rig_t *radio, void *user) {
   int *made = user;
   const char *alias = rr_rig_registry_alias(rig.rigs, radio);
   bool per_vfo = rr_rig_config_get_bool(alias, "audio.per-vfo", false);
   struct media_setup_context ctx = {.radio = radio,
                                     .rx_per_vfo = rr_rig_config_get_bool(alias, "audio.rx.per-vfo", per_vfo),
                                     .tx_per_vfo = rr_rig_config_get_bool(alias, "audio.tx.per-vfo", per_vfo)};
   bool failed = rr_server_vfo_foreach(radio, media_setup_vfo, &ctx);
   *made += ctx.made;
   /* A TCI RF spectrum is just the existing versioned waterfall media
    * service, bound to this rig's room and stable identity. Register on
    * the server control context, never from the socket/CAT worker. */
   if(!failed && alias && !g_strcmp0(rr_rig_config_get(alias,"backend"),"tci")) {
      const char *uuid=rr_server_rig_id(radio);
      const char *room=rr_rig_registry_room(rig.rigs,radio);
      char base[80];
      if(uuid && room &&
         g_snprintf(base,sizeof(base),"tci.%s",uuid)<(int)sizeof(base) &&
         !rrserver_media_sdr_waterfall_register(base,room))
         failed=true;
   }
   return failed;
}

bool rrserver_media_add_rig(rr_server_rig_t *radio) {
   int made = 0;

   return media_setup_rig(radio, &made);
}

bool rrserver_media_init(void) {
   int made = 0;

   if (rr_rig_registry_foreach(rig.rigs, media_setup_rig, &made)) {
      Log(LOG_CRIT, "ws.media", "Unable to provision all rig media channels");

      return true;
   }
   Log(LOG_INFO, "ws.media", "Provisioned audio routes for %d rig VFO(s)", made);

   return false;
}

// Push media.available for every channel to one client. Fired from the
// auth sequence via the send-media-channels event.
static void rrserver_handle_send_media_channels(const char *event, const char *data, rrconn_t *cptr, void *user) {
   if (!cptr) {
      return;
   }
   media_send_available_all(cptr);
}

// Remove a media channel by uuid and tell every connected client it went
// away. Fired from the remove-media-channel event; data is the channel uuid.
static void rrserver_handle_remove_media_channel(const char *event, const char *data, rrconn_t *cptr, void *user) {
   const char *uuid = (data ? (const char *)data : "");
   struct rr_mediachan *cp = media_chan_find_uuid(uuid);

   if (!cp) {
      Log(LOG_WARN, "ws.media", "remove-media-channel: unknown uuid |%s|", uuid);

      return;
   }
   // Tell every client before the channel (and its uuid) goes away
   media_send_chan_removed_all(cp);
   media_chan_remove(uuid);
}

// A client selected a codec for one direction (fired by ws.mediachan.c from
// media.cmd: codec). Spawn (or ref up) the fwdsp pipeline for that codec.
// data is a dict: media.codec, media.dir, optional media.chan-uuid.
static void rrserver_handle_codec_select(const char *event, const char *data, rrconn_t *cptr, void *user) {
   if (!data) {
      return;
   }
   // event_emit_dict() JSON-encodes the payload, so parse it back here
   dict *d = json2dict(data);

   if (!d) {
      Log(LOG_WARN, "ws.media", "codec-select with unparseable payload");

      return;
   }
   const char *codec = dict_get(d, "media.codec", NULL);
   const char *old_codec = dict_get(d, "media.old-codec", NULL);
   const char *channel_uuid = dict_get(d, "media.chan-uuid", NULL);
   struct rr_mediachan *channel = channel_uuid ? media_chan_find_uuid(channel_uuid) : NULL;

   if (!codec || strlen(codec) != 4 || !channel) {
      Log(LOG_WARN, "ws.media", "codec-select without a valid codec/channel");
      dict_free(d);

      return;
   }

   if (channel->subsystem != RR_BINFRAME_SUBSYS_AUDIO) {
      dict_free(d);

      return;
   }

   /* All listeners of this UUID share its encoder. Reasserting the active format must not restart that encoder or interrupt other listeners. */
   if (old_codec && !strncmp(old_codec, codec, 4)) {
      dict_free(d);

      return;
   }
   // Media direction is from the client's point of view. Server RX-channel
   // delivery therefore needs an encoder (fwdsp tx mode), while client TX
   // media needs a decoder (fwdsp rx mode).
   bool fwdsp_tx = (channel->direction == RR_BINFRAME_DIR_RX);
   rrconn_t *talker = whos_talking();
   // A codec switch changes the stream format and therefore starts a new
   // recording segment. Stop the old recorder explicitly before replacing the
   // fwdsp process; warm encoders otherwise keep a paused recorder alive
   // during fwdsp.hangtime. Keep the PTT ID for the replacement segment so
   // one PTT row still finds every file belonging to that transmission.
   bool codec_changed = old_codec && strlen(old_codec) == 4 && strncmp(old_codec, codec, 4) != 0;

   if (codec_changed) {
      fwdsp_cmd_stop_record_channel(old_codec, fwdsp_tx, channel->uuid);
   }
   int chan_id = fwdsp_codec_switch(old_codec, codec, fwdsp_tx, channel->uuid);

   if (chan_id < 0) {
      char description[512];
      Log(LOG_CRIT, "ws.media", "Failed to switch fwdsp pipeline to %s.%s for %s", codec, (fwdsp_tx ? "tx" : "rx"),
          media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
      dict_free(d);

      return;
   }

   if (channel->direction == RR_BINFRAME_DIR_TX && !fwdsp_codec_set_pcm_callback(codec, channel->uuid, rrserver_talker_pcm, NULL)) {
      char description[512];
      Log(LOG_CRIT, "ws.media", "Unable to connect prewarmed TX decoder for %s",
          media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
      dict_free(d);

      return;
   }

   const char *recording_id =
      channel->direction == RR_BINFRAME_DIR_TX
         ? rr_ptt_recording_id(channel->vfo == RR_BINFRAME_VFO_NA && talker ? (rr_vfo_t)(talker->ptt_vfo - 'A') : (rr_vfo_t)channel->vfo)
         : NULL;

   if (channel->direction == RR_BINFRAME_DIR_RX ||
       (talker && !strcasecmp(talker->ptt_room, channel->room) && (channel->vfo == RR_BINFRAME_VFO_NA || talker->ptt_vfo == 'A' + channel->vfo))) {
      media_record_channel(channel, talker, true, recording_id);
   }

   char description[512];
   Log(LOG_DEBUG, "ws.media", "Active fwdsp pipeline %s.%s (chan %d) for %s channel %s", codec, (fwdsp_tx ? "tx" : "rx"), chan_id, (cptr ? cptr->chatname : "?"),
       media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
   dict_free(d);
}

// Late subscribers need container/codec headers before the next media packet.
/* Transport metrics use real encoded frames, not 16k PCM samples.
 * Decoder ingress and fanout can be called by different workers, so
 * collect under a small lock; status queries never touch media buffers. */
extern uint64_t rrserver_ws_media_audio_deliveries(const char *rig_uuid);
G_LOCK_DEFINE_STATIC(server_audio_frame_stats);
static GHashTable *server_tx_received_frames;
void rrserver_media_audio_network_frame_stats(const char *rig_uuid,
                                               uint64_t *rx_deliveries,
                                               uint64_t *tx_received) {
   if (rx_deliveries) *rx_deliveries = rrserver_ws_media_audio_deliveries(rig_uuid);
   if (tx_received) {
      *tx_received = 0;
      G_LOCK(server_audio_frame_stats);
      const guint64 *value = server_tx_received_frames && rig_uuid ?
         g_hash_table_lookup(server_tx_received_frames, rig_uuid) : NULL;
      if (value) *tx_received = *value;
      G_UNLOCK(server_audio_frame_stats);
   }
}
static void server_audio_tx_received_count(const char *rig_uuid) {
   if (!rig_uuid || !*rig_uuid) return;
   G_LOCK(server_audio_frame_stats);
   if (!server_tx_received_frames)
      server_tx_received_frames = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
   guint64 *value = g_hash_table_lookup(server_tx_received_frames, rig_uuid);
   if (!value) {
      value = g_new0(guint64, 1);
      g_hash_table_insert(server_tx_received_frames, g_strdup(rig_uuid), value);
   }
   ++*value;
   G_UNLOCK(server_audio_frame_stats);
}
static void rrserver_media_talker_frame(const char *event, const void *payload, size_t len, rrconn_t *cptr, void *user) {
   (void)event;
   (void)user;
   struct rr_binframe frame;

   if (!cptr || rr_binframe_parse(payload, len, &frame) < 0) {
      return;
   }
   struct rr_mediachan *channel = media_chan_find(frame.hdr.subsystem, frame.hdr.direction, frame.hdr.vfo, frame.hdr.rig);

   if (!channel || !channel->codec[0] || !media_client_in_channel_room(cptr, channel)) {
      return;
   }
   /* The packet header is not authority to change a subscribed decoder.
    * A stale packet from a previous codec generation must never be fed
    * to the channel's current GStreamer decoder. */
   if(memcmp(frame.hdr.codec,channel->codec,4)) {
      static gint64 last_codec_mismatch_us;
      static unsigned mismatches;
      mismatches++;
      const gint64 at=g_get_monotonic_time();
      if(!last_codec_mismatch_us ||
         at-last_codec_mismatch_us>=5*G_USEC_PER_SEC) {
         char got[5]={0};
         memcpy(got,frame.hdr.codec,4);
         for(unsigned i=0;i<4;i++)
            if(!g_ascii_isalnum(got[i])) got[i]='?';
         Log(LOG_WARN,"media.decoder",
             "Incoming TX packet codec mismatch: user=%s channel=%s "
             "expected=%s received=%s stream=%u seq=%u dropped=%u "
             "(all channels since last report); refresh room codec "
             "subscription; packet not decoded",
             cptr->chatname,channel->uuid,channel->codec,got,
             frame.hdr.stream,frame.hdr.seq,mismatches);
         mismatches=0;
         last_codec_mismatch_us=at;
      }
      return;
   }

   if (rig.ptt_rig && strcmp(channel->rig_uuid, rr_server_rig_id(rig.ptt_rig))) {
      return;
   }

   bool discontinuity;
   dict *feedback = NULL;

   if (!rr_media_observe(cptr, &frame.hdr, mono_us(), &discontinuity, &feedback)) {
      return;
   }

   if (feedback) {
      ws_send_dict(NULL, cptr, feedback, WEBSOCKET_OP_TEXT);
      dict_free(feedback);
   }

   if (!fwdsp_write_audio_samples(channel->codec, channel->uuid, frame.data, frame.len, discontinuity)) {
      static gint64 last_decoder_failure_us;
      static unsigned rejected_packets;
      rejected_packets++;
      const gint64 at=g_get_monotonic_time();
      if(!last_decoder_failure_us ||
         at-last_decoder_failure_us>=5*G_USEC_PER_SEC) {
         char description[512];
         Log(LOG_WARN,"media.decoder",
             "TX decoder input failed: user=%s codec=%s stream=%u "
             "seq=%u encoded-bytes=%zu discontinuity=%d "
             "failed-packets=%u (all channels since last report) "
             "channel=%s; check decoder worker, codec headers and "
             "media subscription. No decoded PCM confirmed.",
             cptr->chatname,channel->codec,frame.hdr.stream,
             frame.hdr.seq,frame.len,discontinuity,
             rejected_packets,
             media_chan_description(channel,cfg_get("station.name"),
                                    description,sizeof(description)));
         rejected_packets=0;
         last_decoder_failure_us=at;
      }
   } else if (channel->subsystem == RR_BINFRAME_SUBSYS_AUDIO &&
              channel->direction == RR_BINFRAME_DIR_TX) {
      server_audio_tx_received_count(channel->rig_uuid);
   }
}

static void rrserver_media_subscribed(const char *event, const char *data, rrconn_t *cptr, void *user) {
   dict *d = data ? json2dict(data) : NULL;
   const char *uuid = d ? dict_get(d, "media.chan-uuid", NULL) : NULL;
   struct rr_mediachan *channel = uuid ? media_chan_find_uuid(uuid) : NULL;

   /* Prewarm both audio directions as soon as subscription and codec are confirmed. The subscriber sweep keeps these processes referenced while the client
    * remains attached, so first audio and first PTT do not pay GStreamer startup latency. */
   if (channel && channel->subsystem == RR_BINFRAME_SUBSYS_AUDIO && channel->codec[0]) {
      bool fwdsp_tx = channel->direction == RR_BINFRAME_DIR_RX;
      struct fwdsp_subproc *sp = fwdsp_find_channel_instance(channel->codec, fwdsp_tx, channel->uuid);
      int chan_id = sp ? sp->chan_id : fwdsp_codec_start(channel->codec, fwdsp_tx, channel->uuid);

      if (chan_id < 0) {
         char description[512];
         Log(LOG_CRIT, "ws.media", "Failed to prewarm subscribed %s %s.%s for %s", channel->direction == RR_BINFRAME_DIR_RX ? "RX encoder" : "TX decoder",
             channel->codec, fwdsp_tx ? "tx" : "rx", media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
      } else {
         if (channel->direction == RR_BINFRAME_DIR_TX && !fwdsp_codec_set_pcm_callback(channel->codec, channel->uuid, rrserver_talker_pcm, NULL)) {
            char description[512];
            Log(LOG_CRIT, "ws.media", "Unable to connect prewarmed TX decoder for %s",
                media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
         }

         if (channel->direction == RR_BINFRAME_DIR_RX) {
            media_record_channel(channel, NULL, true, NULL);
         }

         if (!sp) {
            char description[512];
            Log(LOG_DEBUG, "ws.media", "Prewarmed subscribed %s %s.%s (chan %d) for %s", channel->direction == RR_BINFRAME_DIR_RX ? "RX encoder" : "TX decoder",
                channel->codec, fwdsp_tx ? "tx" : "rx", chan_id, media_chan_description(channel, cfg_get("station.name"), description, sizeof(description)));
         }
      }
   }

   if (channel && cptr) {
      fwdsp_send_stream_headers(channel->uuid, cptr);
   }

   if (d) {
      dict_free(d);
   }
}

static void rrserver_media_quality_hint(const char *event, const char *data, rrconn_t *cptr, void *user) {
   (void)event;
   (void)cptr;
   (void)user;
   dict *hint = data ? json2dict(data) : NULL;

   if (!hint) {
      return;
   }
   struct rr_mediachan *channel = media_chan_find(dict_get_uint(hint, "media.subsys", 0), dict_get_uint(hint, "media.direction", 0),
                                                  dict_get_uint(hint, "media.vfo", 255), dict_get_uint(hint, "media.rig", 255));

   if (channel && channel->subsystem == RR_BINFRAME_SUBSYS_AUDIO) {
      unsigned quality = 100;
      u_int32_t id = (u_int32_t)(channel - media_channels) + 1;

      for (rrconn_t *peer = http_client_list; peer; peer = peer->next) {
         u_int32_t *channels = channel->direction == RR_BINFRAME_DIR_TX ? peer->tx_channels : peer->rx_channels;
         int count = channel->direction == RR_BINFRAME_DIR_TX ? MAX_TX_CHANNELS : MAX_RX_CHANNELS;

         if (rrserver_client_can_send_binary(peer) && chan_id_in_array(channels, count, id) && media_client_in_channel_room(peer, channel) &&
             peer->media_quality) {
            unsigned hint = rr_media_flow_quality(peer, id, channel->direction, channel->codec, mono_us());

            if (hint < quality) {
               quality = hint;
            }
         }
      }

      fwdsp_set_quality_hint(fwdsp_find_channel_instance(channel->codec, true, channel->uuid), quality);
   }
   dict_free(hint);
}

/* Only server-admin-defined graph cables can expose script PCM to rigs.
 * A script declaration or audio frame is never itself an authorization. */
typedef struct {
   const rrscript_audio_pcm_message_t *packet;
} server_script_pcm_delivery_t;
static void server_script_pcm_to_rig(const char *rig_uuid, void *userdata) {
   const server_script_pcm_delivery_t *delivery = userdata;
   const rrscript_audio_pcm_message_t *p = delivery->packet;
   if (!rig.rigs || !rig_uuid) {
      return;
   }
   rr_server_rig_t *radio = rr_rig_registry_find_uuid(rig.rigs, rig_uuid);
   if (!radio) {
      return;
   }
   const char *alias = rr_rig_registry_alias(rig.rigs, radio);
   if (!alias || !*alias) {
      return;
   }
   /* Uses the existing generic auxiliary PCM path, not a new transmitter
    * writer. That adapter checks policy, talker state and configured sinks,
    * and never asserts PTT. */
   rrserver_media_audio_script_source(p->id, alias, p->samples, p->frames, p->rate);
}
static void server_script_pcm_port(const rr_event_message_t *message, void *user) {
   (void)user;
   if (!message || !message->payload || message->length != sizeof(rrscript_audio_port_message_t)) {
      return;
   }
   const rrscript_audio_port_message_t *p = message->payload;
   if (!memchr(p->id, 0, sizeof(p->id)) || !g_str_has_prefix(p->id, "rrs.")) {
      return;
   }
   if (!server_script_sources) {
      server_script_sources = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
   }
   if (p->action == 'D') {
      /* Retire the actual per-rig mixer sources as well as the catalog
       * handle. Pending buffers cannot leak after script unload/reload. */
      g_mutex_lock(&server_audio_lock);
      if (server_audio_hosts) {
         GHashTableIter it;
         gpointer key, value;
         g_hash_table_iter_init(&it, server_audio_hosts);
         while (g_hash_table_iter_next(&it, &key, &value)) {
            rr_server_audio_host_t *host = value;
            if (host->transport_mix) {
               rr_audio_engine_remove_stream(host->transport_mix, p->id);
            }
            if (host->tx_hq) {
               rr_audio_engine_remove_stream(host->tx_hq, p->id);
            }
         }
      }
      g_mutex_unlock(&server_audio_lock);
      g_hash_table_remove(server_script_sources, p->id);
   } else if (p->action == 'A' && p->direction == 'O' && (p->rate == 16000 || p->rate == 44100 || p->rate == 48000)) {
      g_hash_table_add(server_script_sources, g_strdup(p->id));
   }
}
static void server_script_pcm_restore(const rrscript_audio_port_message_t *p, void *user) {
   (void)user;
   rr_event_message_t message = {.payload = p, .length = sizeof(*p)};
   server_script_pcm_port(&message, NULL);
}
static void server_script_pcm_message(const rr_event_message_t *message, void *user) {
   (void)user;
   if (!message || !message->payload || message->length != sizeof(rrscript_audio_pcm_message_t) || g_atomic_int_get(&server_audio_stopping)) {
      return;
   }
   const rrscript_audio_pcm_message_t *p = message->payload;
   if (!memchr(p->id, 0, sizeof(p->id)) || (p->rate != 16000 && p->rate != 44100 && p->rate != 48000) || p->frames != p->rate / 50 || !server_script_sources ||
       !g_hash_table_contains(server_script_sources, p->id)) {
      return;
   }
   server_script_pcm_delivery_t delivery = {.packet = p};
   rrserver_audio_routing_script_routes(p->id, server_script_pcm_to_rig, &delivery);
}
void rrserver_media_register_events(void) {
   event_on_message_domain_token(RR_SCRIPT_AUDIO_PORT_EVENT, server_script_pcm_port, NULL, "core");
   event_on_message_domain_token(RR_SCRIPT_AUDIO_PCM_EVENT, server_script_pcm_message, NULL, "core");
   rrscript_audio_foreach(server_script_pcm_restore, NULL);
   event_on_binary("media.frame.tx.channel", rrserver_media_talker_frame, NULL);
   event_on("media.subscribed", rrserver_media_subscribed, NULL);
   event_on("media.quality-hint", rrserver_media_quality_hint, NULL);
   event_on("send-media-channels", rrserver_handle_send_media_channels, NULL);
   event_on("remove-media-channel", rrserver_handle_remove_media_channel, NULL);
   event_on("media.codec-select", rrserver_handle_codec_select, NULL);
}
