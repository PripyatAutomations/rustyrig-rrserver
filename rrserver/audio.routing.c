// SPDX-License-Identifier: GPL-2.0-only
/* Server-owned, headless per-rig PCM routing policy and snapshot.
 * No GUI pointers or PTT authority are reachable through this graph. */
/* Normal server builds generate build_config.h with USE_SQLITE.
 * The standalone, SQLite-free routing unit test intentionally does not. */
#if !defined(RR_AUDIO_ROUTING_STANDALONE_TEST) && __has_include("build_config.h")
#include "build_config.h"
#endif
#include "audio.routing.h"
#include <rrpb/loader.h>
#include <rrpb/slew.graph.h>
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
#include <rrpb/watch.h>
#endif
#include <librustyrig/tci.graph.h>
#include <librustyrig/message.route.h>
#include <librustyrig/compound.graph.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
#include <rrserver/rig.registry.h>
#include <rrserver/rig.properties.h>
#include <rrserver/globalstate.h>
#include <rrserver/ptt.h>
extern struct GlobalState rig;
#endif
#ifdef USE_SQLITE
#include <sqlite3.h>
#include <rrserver/database.h>
#include <rrserver/cfg.rig.h>
#endif

#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
/* Ingress workers take server_audio_lock before inspecting routing state.
 * Acquire that same lock BEFORE route_lock when publishing a new document,
 * so no producer can observe a half-committed host/routing generation.
 * Mixer output callbacks remain independently active and must use their
 * existing routing snapshot/host lifetime guards. */
extern void rrserver_media_audio_route_epoch_begin(void);
extern void rrserver_media_audio_route_epoch_end(bool committed);
extern void rrserver_media_audio_schedule_graph_io_refresh(void);
#endif

/* The admin thread swaps a validated document under one lock. PCM threads
 * borrow only a small value snapshot, never a pointer into the document.
 * No graph allocations, SQL or GTK in a PCM callback. */
static GMutex route_lock;
static rr_audio_route_document_t *route_doc;
static uint64_t key_graph_generation;
/* Prepared but NOT activated IC runtime manifest. Published with the same
 * graph epoch as the PCM plan; never expose borrowed plan pointers across
 * the routing lock. A worker supervisor can subsequently reconcile distinct
 * instance-qualified hosts from this read-only inventory. */
static rr_compound_plan_t *active_ic_plan;
/* Prepared, rate-checked PCM topology accompanies the currently published
 * routing document. Readers still copy routes under route_lock; no worker
 * receives mutable pointers or allocates anything from PCM callbacks. */
static rr_ag_rate_transition_t *active_rate_transition;
static bool server_rate_publish_check(const rr_audio_graph_snapshot_t *compiled,
                                      const rr_ag_rate_transition_t *transition,
                                      gpointer unused) {
   (void)unused;
   /* The server mixer already performs its fixed 16/HQ conversion. Never
    * publish a newly inferred SRC unless its DSP is actually connected. */
   const rr_audio_graph_snapshot_t *prepared =
      rr_audio_graph_rate_transition_graph(transition);
   return compiled && prepared == compiled &&
          compiled->node_count <= RR_AUDIO_GRAPH_MAX_NODES;
}
static rr_ag_rate_transition_t *server_rate_prepare(const rr_audio_route_document_t *doc) {
   rr_audio_graph_t *graph = rr_audio_route_document_pcm_graph(doc, 48000);
   if (!graph) return NULL;
   rr_audio_graph_snapshot_t *snapshot = g_new0(rr_audio_graph_snapshot_t, 1);
   const bool observed = rr_audio_graph_snapshot(graph, snapshot);
   rr_audio_graph_free(graph);
   rr_ag_rate_transition_t *next = NULL;
   if (observed) {
      const guint8 supported[RR_AUDIO_GRAPH_MAX_NODES] = {0};
      next = rr_audio_graph_rate_transition_prepare(snapshot, supported, NULL, NULL, NULL);
      const rr_audio_graph_snapshot_t *compiled =
          rr_audio_graph_rate_transition_graph(next);
      /* Do not advertise or silently run inferred SRC until the server
       * executable PCM scheduler has an explicit input/output binding. */
      if (!compiled || compiled->node_count != snapshot->node_count ||
          compiled->link_count != snapshot->link_count) {
         rr_audio_graph_rate_transition_free(next);
         next = NULL;
      }
   }
   g_free(snapshot);
   return next;
}

/* An executor must retain its own prepared DSP generation reference.
 * Server publication can retire the control-side reference immediately
 * after mixer output callbacks have left the older read-side epoch. */
rr_ag_rate_transition_t *rrserver_audio_routing_active_rate_transition_ref(void) {
   g_mutex_lock(&route_lock);
   rr_ag_rate_transition_t *ref =
      rr_audio_graph_rate_transition_ref(active_rate_transition);
   g_mutex_unlock(&route_lock);
   return ref;
}

/* Detector DSP state has its own lock; an analysis window must never hold
 * the routing document lock. Instances are allocated/configured only when
 * an administrator applies the graph. Unchanged rows retain their state. */
typedef struct {
   rr_audio_route_tone_t config;
   rrpb_lease *leases[3];
   void *instances[3];
   unsigned rate; /* Current clock; all three engines staged off PCM. */
   bool valid, detected;
   gint64 last_us, sample_end_us;
   rr_cw_edge_history_t edges;
} tone_runtime_t;
static GMutex tone_lock;
static tone_runtime_t *tones[RR_AUDIO_ROUTE_MAX_TONES];
static uint64_t tone_epoch;
/* All module execution is headless. The tone lock pins each leased
 * generation throughout processing, status reads and graph publication.
 * KEY history and TX authority deliberately remain in rrserver. */
#ifndef RRPB_MODULE_DIR
#error "Server tone execution requires the packaged patchbay module directory"
#endif
static rrpb_registry *tone_registry;
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
static rrpb_watch *tone_watch;
static guint tone_reload_source;
static gboolean tone_reload_tick(gpointer unused);
static gboolean server_slew_tick(gpointer unused);
/* Declared before native_modules_start() uses the scheduler state. */
static rrpb_slew_graph *server_slew;
static GHashTable *server_cv_values;
static guint server_slew_tick_id;
static void tone_modules_changed(unsigned added,unsigned rejected,void *user) {
   (void)user;
   if(rejected)Log(LOG_WARN,"audio.plugins",
      "Rejected %u new server tone module generation(s)",rejected);
   if(added && !tone_reload_source)
      tone_reload_source=g_timeout_add_seconds(1,tone_reload_tick,NULL);
}
#endif
static const char *tone_type="rr-core:dsp/tone-detector";
static bool tone_registry_ready(void) {
   if(!tone_registry)tone_registry=rrpb_registry_new(NULL);
   if(!tone_registry)return false;
   unsigned rejected=0;
   (void)rrpb_registry_scan(tone_registry,RRPB_MODULE_DIR,&rejected);
   if(rejected)Log(LOG_WARN,"audio.plugins",
                    "Rejected %u incompatible native tone module files",rejected);
   return true;
}
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
/* Only invoke from rrserver's GLib reactor/main thread. Applying a graph
 * may occur on an admin thread whose thread-default context never runs.
 * A watcher created there would silently miss all future package writes. */
void rrserver_audio_routing_native_modules_start(void) {
   if(!tone_registry_ready() || tone_watch)return;
   GError *error=NULL;
   if(!server_slew_tick_id)
      server_slew_tick_id=g_timeout_add(25,server_slew_tick,NULL);
   tone_watch=rrpb_watch_new(tone_registry,RRPB_MODULE_DIR,
                            tone_modules_changed,NULL,&error);
   if(error) {
      Log(LOG_WARN,"audio.plugins",
          "Server native module watch unavailable: %s",error->message);
      g_error_free(error);
   }
}
#endif
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
/* Real server control executor for revisioned CV add-ons. The only
 * backend callbacks are validated graph CV fanout to ordinary consumers;
 * there is deliberately no PTT or direct hardware write. route_lock
 * serializes graph edits, script CV arrivals and each 25 ms scheduler tick. */
typedef struct { double volts; bool valid; } server_cv_sample_t;
static unsigned server_selector_cv_apply(const char *source,
   unsigned pin,double volts,bool internal);
static bool server_cv_source_present(const rr_audio_route_document_t *doc,
                                     const char *source,const char *type) {
   for(unsigned i=0;doc && i<doc->addon_count;i++)
      if(!strcmp(doc->addons[i].id,source) &&
         !strcmp(doc->addons[i].plugin_id,type))return true;
   return false;
}
static bool server_slew_read(const char *source,double *volts,void *unused) {
   (void)unused;
   server_cv_sample_t *sample=server_cv_values?
      g_hash_table_lookup(server_cv_values,source):NULL;
   if(!sample || !sample->valid)return false;
   *volts=sample->volts;
   return true;
}
static void server_slew_publish(const char *id,bool valid,
                                double volts,bool ramping,void *unused) {
   (void)ramping;(void)unused;
   if(!server_cv_values)return;
   server_cv_sample_t *sample=g_hash_table_lookup(server_cv_values,id);
   if(!sample) {
      sample=g_new0(server_cv_sample_t,1);
      g_hash_table_replace(server_cv_values,g_strdup(id),sample);
   }
   sample->valid=valid;
   sample->volts=valid?volts:0.;
}
static gboolean server_slew_tick(gpointer unused) {
   (void)unused;
   struct {char id[96];double value;} outputs[RR_AUDIO_ROUTE_MAX_ADDONS];
   unsigned count=0;
   uint64_t generation;
   g_mutex_lock(&route_lock);
   generation=key_graph_generation;
   if(server_slew) {
      rrpb_slew_graph_tick(server_slew,g_get_monotonic_time()/1000,
          server_slew_read,server_slew_publish,NULL);
      for(unsigned i=0;route_doc && i<route_doc->addon_count;i++) {
         const rr_audio_route_addon_t *a=&route_doc->addons[i];
         if(strcmp(a->plugin_id,RR_AUDIO_ROUTE_SLEW_PLUGIN))continue;
         rrpb_slew_view v={0};
         if(rrpb_slew_graph_get(server_slew,a->id,&v) && v.valid &&
            count<G_N_ELEMENTS(outputs)) {
            g_strlcpy(outputs[count].id,a->id,sizeof(outputs[count].id));
            outputs[count++].value=v.output;
         }
      }
   }
   g_mutex_unlock(&route_lock);
   /* No locking recursion: the final selector CV path takes route_lock.
    * Stale outputs from a superseded document must not be published. */
   for(unsigned i=0;i<count;i++) {
      g_mutex_lock(&route_lock);
      bool same=key_graph_generation==generation;
      g_mutex_unlock(&route_lock);
      if(same)server_selector_cv_apply(outputs[i].id,0,outputs[i].value,true);
   }
   return G_SOURCE_CONTINUE;
}
static rrpb_slew_graph *server_slew_prepare(const rr_audio_route_document_t *doc) {
   if(!tone_registry_ready())return NULL;
   rrpb_slew_graph *g=rrpb_slew_graph_new(tone_registry);
   if(!g)return NULL;
   for(unsigned i=0;doc && i<doc->addon_count;i++) {
      const rr_audio_route_addon_t *a=&doc->addons[i];
      if(strcmp(a->plugin_id,RR_AUDIO_ROUTE_SLEW_PLUGIN))continue;
      double rise=0.,fall=0.;
      if(!rr_audio_route_slew_config(a,&rise,&fall))goto bad;
      rrpb_slew_config_v1 c={.size=sizeof(c),.rise_ms=rise,
          .fall_ms=fall,.minimum=0.,.maximum=10.,.safe_value=0.};
      if(!rrpb_slew_graph_add(g,a->id,&c))goto bad;
   }
   for(unsigned i=0;doc && i<doc->ic_link_count;i++) {
      const rr_audio_route_ic_link_t *edge=&doc->ic_links[i];
      if(strcmp(edge->target_pin,"CV IN") ||
         !server_cv_source_present(doc,edge->target,
                                    RR_AUDIO_ROUTE_SLEW_PLUGIN))continue;
      if(!rrpb_slew_graph_connect(g,edge->target,edge->source))goto bad;
   }
   return g;
bad:
   rrpb_slew_graph_free(g);
   return NULL;
}
#endif
static unsigned tone_rate_index(unsigned rate) {
   return rate==16000 ? 0u : rate==44100 ? 1u :
          rate==48000 ? 2u : 3u;
}
static const rr_block_plugin_api_v1_t *tone_api_at(
      const tone_runtime_t *t,unsigned index) {
   return t && index<3 ? rrpb_lease_runtime(t->leases[index]) : NULL;
}
static void tone_dispose(tone_runtime_t *t) {
   if(!t)return;
   for(unsigned i=0;i<3;i++) {
      const rr_block_plugin_api_v1_t *api=tone_api_at(t,i);
      if(api && t->instances[i])api->destroy(t->instances[i]);
      rrpb_lease_release(t->leases[i]);
   }
   g_free(t);
}
/* The graph owner stages all supported detector clocks up front. Ingress
 * never scans directories, constructs DSP state or allocates a module. */
static bool tone_stage_instances(tone_runtime_t *t) {
   if(!t || !tone_registry_ready())return false;
   const unsigned rates[]={16000,44100,48000};
   for(unsigned i=0;i<3;i++) {
      rrpb_lease *lease=rrpb_registry_acquire(tone_registry,tone_type);
      const rr_block_plugin_api_v1_t *api=rrpb_lease_runtime(lease);
      rr_block_plugin_instance_v1_t cfg={t->config.id,rates[i],1};
      void *inst=api && api->create ? api->create(tone_type,&cfg) : NULL;
      if(!inst || !api->set_number ||
         !api->set_number(inst,"frequency_hz",t->config.frequency_hz) ||
         !api->set_number(inst,"tolerance_hz",t->config.tolerance_hz) ||
         !api->set_number(inst,"minimum_dbfs",t->config.threshold_dbfs) ||
         !api->set_number(inst,"minimum_purity",t->config.purity)) {
         if(api && inst)api->destroy(inst);
         rrpb_lease_release(lease);
         /* Never publish only one clock from a partially staged provider. */
         for(unsigned j=0;j<i;j++) {
            const rr_block_plugin_api_v1_t *old_api=tone_api_at(t,j);
            if(old_api && t->instances[j])
               old_api->destroy(t->instances[j]);
            rrpb_lease_release(t->leases[j]);
            t->leases[j]=NULL;
            t->instances[j]=NULL;
         }
         return false;
      }
      t->leases[i]=lease;
      t->instances[i]=inst;
   }
   t->rate=16000;
   return true;
}
static bool tone_prepare_instance(tone_runtime_t *t,unsigned rate) {
   unsigned i=tone_rate_index(rate);
   if(!t || i>=3 || !t->instances[i])return false;
   t->rate=rate;
   t->valid=t->detected=false;
   return true;
}
static void tone_processor_reset(tone_runtime_t *t) {
   unsigned i=tone_rate_index(t->rate);
   const rr_block_plugin_api_v1_t *api=tone_api_at(t,i);
   if(i<3 && api && t->instances[i] && api->set_number)
      (void)api->set_number(t->instances[i],"reset",1.);
   t->valid=t->detected=false;
}
static bool tone_processor_feed(tone_runtime_t *t,const float *pcm,size_t count) {
   unsigned i=tone_rate_index(t->rate);
   const rr_block_plugin_api_v1_t *api=tone_api_at(t,i);
   float passthrough[320];
   double valid=0.,detected=0.;
   if(i>=3 || !api || !api->get_number ||
      count>G_N_ELEMENTS(passthrough) ||
      !rrpb_pcm_process(t->leases[i],t->instances[i],pcm,passthrough,
                       count,0.f,NULL,0) ||
      !api->get_number(t->instances[i],"valid",&valid) ||
      !api->get_number(t->instances[i],"detected",&detected) ||
      !isfinite(valid) || !isfinite(detected)) {
      t->valid=t->detected=false;
      return false;
   }
   t->valid=valid!=0.;
   t->detected=t->valid && detected!=0.;
   return true;
}
/* A detector can finish several windows in one incoming PCM packet.
 * Bound each host callback to the provider's next analysis boundary to
 * preserve short CW KEY transitions and accurate monotonic timestamps. */
static unsigned tone_samples_until_analysis(const tone_runtime_t *t) {
   unsigned index=tone_rate_index(t->rate);
   const rr_block_plugin_api_v1_t *api=tone_api_at(t,index);
   double count=0.;
   if(index>=3 || !api || !api->get_number || !t->instances[index] ||
      !api->get_number(t->instances[index],
                        "samples_until_analysis",&count) ||
      !isfinite(count) || count<1. || count>48000.)
      return 1u; /* Fail closed: do not skip boundaries. */
   return (unsigned)count;
}
static bool tone_processor_valid(const tone_runtime_t *t) {
   return t->valid;
}
static bool tone_processor_detected(const tone_runtime_t *t) {
   return t->detected;
}

static void tone_edges_reset(tone_runtime_t *t) {
   rr_cw_edge_history_reset(&t->edges, ++tone_epoch);
   t->sample_end_us = 0;
}
static bool tone_same(const rr_audio_route_tone_t *a, const rr_audio_route_tone_t *b) {
   return !strcmp(a->id, b->id) && !g_ascii_strcasecmp(a->source_rig, b->source_rig) &&
          a->source_bus == b->source_bus && a->frequency_hz == b->frequency_hz && a->threshold_dbfs == b->threshold_dbfs &&
          a->tolerance_hz == b->tolerance_hz && a->purity == b->purity;
}
static bool tone_stage(const rr_audio_route_document_t *doc, tone_runtime_t **next) {
   for (unsigned i = 0; i < doc->tone_count; i++) {
      next[i] = g_new0(tone_runtime_t, 1);
      next[i]->config = doc->tones[i];
      if (!tone_stage_instances(next[i])) {
         /* Keep the node and saved KEY wire as MISSING, never substitute
          * a legacy detector or reject an otherwise valid routing graph. */
         Log(LOG_WARN,"audio.plugins",
             "Tone %s has no compatible native detector; KEY remains invalid LOW",
             next[i]->config.id);
      }
   }
   return true;
}
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
/* Preserve live spectral history when a compatible generation is installed.
 * This runs under the graph publication epoch and tone_lock. A failure in
 * any clock's state loader retains the entire old detector generation. */
static bool tone_migrate_generation(const tone_runtime_t *old,
                                    tone_runtime_t *fresh) {
   if(!old || !fresh)return false;
   uint8_t *bytes=g_malloc(RR_BLOCK_PLUGIN_MAX_STATE_BYTES);
   bool ok=bytes!=NULL;
   for(unsigned i=0;ok && i<3;i++) {
      const rr_block_plugin_api_v1_t *previous=tone_api_at(old,i);
      const rr_block_plugin_api_v1_t *replacement=tone_api_at(fresh,i);
      rr_block_plugin_state_v1_t state={
         .capacity=RR_BLOCK_PLUGIN_MAX_STATE_BYTES,.bytes=bytes
      };
      ok=previous && replacement && old->instances[i] &&
         fresh->instances[i] && previous->save_state &&
         replacement->load_state &&
         previous->save_state(old->instances[i],&state) &&
         replacement->load_state(fresh->instances[i],&state);
   }
   g_free(bytes);
   return ok;
}
#endif
static void tone_commit(tone_runtime_t **next) {
   g_mutex_lock(&tone_lock);
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   /* Preflight every unchanged node before publishing any new generation.
    * A single incompatible DSP snapshot rejects the whole hot upgrade,
    * while normal graph edits may still apply without replacing old code. */
   bool upgrade_ok=!rr_ptt_any_active();
   bool imported[RR_AUDIO_ROUTE_MAX_TONES]={0};
   if(upgrade_ok) {
      for(unsigned i=0;i<RR_AUDIO_ROUTE_MAX_TONES && next[i];i++) {
         for(unsigned j=0;j<RR_AUDIO_ROUTE_MAX_TONES;j++) {
            if(!tones[j] || !tone_same(&tones[j]->config,&next[i]->config))
               continue;
            const bool old_ready=tones[j]->instances[0] &&
                                 tones[j]->instances[1] &&
                                 tones[j]->instances[2];
            const bool new_ready=next[i]->instances[0] &&
                                 next[i]->instances[1] &&
                                 next[i]->instances[2];
            const uint64_t old_gen=old_ready ?
               rrpb_lease_module(tones[j]->leases[0])->generation : 0;
            const uint64_t new_gen=new_ready ?
               rrpb_lease_module(next[i]->leases[0])->generation : 0;
            if(new_gen>old_gen && old_ready) {
               if(!tone_migrate_generation(tones[j],next[i])) {
                  upgrade_ok=false;
                  Log(LOG_WARN,"audio.plugins",
                      "Tone generation handoff aborted: state of %s incompatible",
                      next[i]->config.id);
               } else imported[i]=true;
            }
            break;
         }
         if(!upgrade_ok)break;
      }
   }
#endif
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES && next[i]; i++) {
      for (unsigned j = 0; j < RR_AUDIO_ROUTE_MAX_TONES; j++) {
         if (tones[j] && tone_same(&tones[j]->config, &next[i]->config)) {
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
            /* Missing providers can activate here. Older providers must
             * never be discarded unless every clock migrates successfully. */
            const bool old_ready=tones[j]->instances[0] &&
                                 tones[j]->instances[1] &&
                                 tones[j]->instances[2];
            const bool new_ready=next[i]->instances[0] &&
                                 next[i]->instances[1] &&
                                 next[i]->instances[2];
            const uint64_t old_gen=old_ready ?
               rrpb_lease_module(tones[j]->leases[0])->generation : 0;
            const uint64_t new_gen=new_ready ?
               rrpb_lease_module(next[i]->leases[0])->generation : 0;
            if(upgrade_ok && new_gen>old_gen &&
               (!old_ready || imported[i])) {
               /* Fresh module is ready. Preserve server KEY/clock status;
                * the DSP state has been imported by its provider. */
               next[i]->last_us=tones[j]->last_us;
               next[i]->sample_end_us=tones[j]->sample_end_us;
               next[i]->edges=tones[j]->edges;
               next[i]->rate=tones[j]->rate ? tones[j]->rate : 16000;
               next[i]->valid=tones[j]->valid;
               next[i]->detected=tones[j]->detected;
               break;
            }
#endif
            tone_dispose(next[i]);
            next[i] = tones[j];
            tones[j] = NULL;
            break;
         }
      }
   }
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES; i++) {
      tone_dispose(tones[i]);
      tones[i] = next[i];
      if (tones[i] && !tones[i]->edges.epoch) {
         tone_edges_reset(tones[i]);
      }
   }
   g_mutex_unlock(&tone_lock);
}
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
/* Monitor callbacks only enqueue this core-context transaction. Never run
 * a module loader on the PCM callback, and never swap while PTT or a KEY
 * detector is asserted. Keep retrying until both become inactive. */
static gboolean tone_reload_tick(gpointer unused) {
   (void)unused;
   if(rr_ptt_any_active())return G_SOURCE_CONTINUE;
   rrserver_media_audio_route_epoch_begin();
   g_mutex_lock(&route_lock);
   bool keying=rr_ptt_any_active();
   g_mutex_lock(&tone_lock);
   for(unsigned i=0;i<RR_AUDIO_ROUTE_MAX_TONES && !keying;i++)
      keying=tones[i] && tone_processor_valid(tones[i]) &&
             tone_processor_detected(tones[i]) &&
             tones[i]->last_us>0 &&
             g_get_monotonic_time()-tones[i]->last_us<=100000;
   g_mutex_unlock(&tone_lock);
   if(keying) {
      g_mutex_unlock(&route_lock);
      rrserver_media_audio_route_epoch_end(false);
      return G_SOURCE_CONTINUE;
   }
   tone_runtime_t *prepared[RR_AUDIO_ROUTE_MAX_TONES]={0};
   bool ready=route_doc && tone_stage(route_doc,prepared);
   if(ready)tone_commit(prepared);
   g_mutex_unlock(&route_lock);
   rrserver_media_audio_route_epoch_end(false);
   if(!ready) {
      for(unsigned i=0;i<RR_AUDIO_ROUTE_MAX_TONES;i++)
         tone_dispose(prepared[i]);
      Log(LOG_WARN,"audio.plugins",
          "Server tone module update failed staging; old generation retained");
   } else if(tone_registry) {
      /* All PCM and KEY readers have exited the prior module generation. */
      (void)rrpb_registry_collect(tone_registry);
   }
   tone_reload_source=0;
   return G_SOURCE_REMOVE;
}
#endif
bool rrserver_audio_routing_tone_demand(const char *uuid) {
   if (!uuid || !*uuid) {
      return false;
   }
   bool demand = false;
   g_mutex_lock(&tone_lock);
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES && !demand; i++) {
      demand = tones[i] && tones[i]->config.source_bus != RR_AUDIO_TONE_TX_HQ &&
         !g_ascii_strcasecmp(tones[i]->config.source_rig, uuid);
   }
   g_mutex_unlock(&tone_lock);
   return demand;
}
void rrserver_audio_routing_tone_reset(const char *uuid) {
   g_mutex_lock(&tone_lock);
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES; i++) {
      tone_runtime_t *t = tones[i];
      if (t && (!uuid || !g_ascii_strcasecmp(t->config.source_rig, uuid))) {
         tone_processor_reset(t);
         tone_edges_reset(t);
         t->last_us = 0;
      }
   }
   g_mutex_unlock(&tone_lock);
}
void rrserver_audio_routing_tone_feed_bus(const char *uuid, rr_audio_tone_bus_t bus,
   unsigned rate, const int16_t *pcm, size_t frames, unsigned channels, gint64 now_us) {
   if (!rr_audio_tone_bus_name(bus) ||
       ((bus == RR_AUDIO_TONE_RX_HQ || bus == RR_AUDIO_TONE_TX_HQ) ?
        (rate != 44100 && rate != 48000) : rate != 16000)) {
      return;
   }
   if (!uuid || !*uuid || !pcm || !frames || (channels != 1 && channels != 2) ||
       frames > SIZE_MAX / channels || frames > rate || now_us <= 0) {
      return;
   }
   g_mutex_lock(&tone_lock);
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES; i++) {
      tone_runtime_t *t = tones[i];
      if (!t || t->config.source_bus != bus || g_ascii_strcasecmp(t->config.source_rig, uuid)) {
         continue;
      }
      if (t->rate != rate) {
         t->last_us = 0;
         tone_edges_reset(t);
         if (!tone_prepare_instance(t,rate)) {
            continue;
         }
      }
      const gint64 duration = (gint64)frames * 1000000 / rate;
      gint64 end_us = t->sample_end_us ? t->sample_end_us + duration : now_us;
      /* Sample-clock timestamps tolerate normal callback jitter, not
       * missing blocks or a substantial clock discontinuity. */
      if (t->last_us && (now_us < t->last_us || now_us - t->last_us > 100000 ||
          end_us - now_us > 40000 || now_us - end_us > 40000)) {
         tone_processor_reset(t);
         tone_edges_reset(t);
         end_us = now_us;
      }
      for (size_t offset = 0; offset < frames;) {
         float mono[320];
         size_t n = MIN(frames - offset, G_N_ELEMENTS(mono));
         n = MIN(n, tone_samples_until_analysis(t));
         for (size_t k = 0; k < n; k++) {
            size_t at = (offset + k) * channels;
            mono[k] = channels == 1 ? pcm[at] / 32768.f : ((int32_t)pcm[at] + pcm[at + 1]) / 65536.f;
         }
         (void)tone_processor_feed(t,mono,n);
         offset += n;
         if (tone_processor_valid(t)) {
            gint64 at_us = end_us - (gint64)(frames - offset) * 1000000 / rate;
            rr_cw_edge_history_observe(&t->edges, at_us, tone_processor_detected(t));
         }
      }
      t->sample_end_us = end_us;
      t->last_us = now_us;
   }
   g_mutex_unlock(&tone_lock);
}
void rrserver_audio_routing_tone_feed(const char *uuid, const int16_t *pcm, size_t frames,
                                      unsigned channels, gint64 now_us) {
   rrserver_audio_routing_tone_feed_bus(uuid, RR_AUDIO_TONE_RX_16, 16000, pcm, frames, channels, now_us);
}
size_t rrserver_audio_routing_tone_status_all(gint64 now_us, rrserver_tone_status_t *out, size_t capacity) {
   if (!out || !capacity || now_us <= 0) {
      return 0;
   }
   size_t count = 0;
   g_mutex_lock(&tone_lock);
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES && count < capacity; i++) {
      const tone_runtime_t *t = tones[i];
      if (!t) {
         continue;
      }
      rrserver_tone_status_t *row = &out[count++];
      g_strlcpy(row->id, t->config.id, sizeof(row->id));
      row->valid = tone_processor_valid(t) && t->last_us > 0 && now_us >= t->last_us &&
         now_us - t->last_us <= 100000;
      row->detected = row->valid && tone_processor_detected(t);
   }
   g_mutex_unlock(&tone_lock);
   return count;
}
bool rrserver_audio_routing_tone_status(const char *id, gint64 now_us, bool *valid, bool *detected) {
   if (!valid || !detected) {
      return false;
   }
   *valid = *detected = false;
   if (!id || !*id || now_us <= 0) {
      return false;
   }
   bool found = false;
   g_mutex_lock(&tone_lock);
   for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES; i++) {
      const tone_runtime_t *t = tones[i];
      if (t && !strcmp(t->config.id, id)) {
         found = true;
         *valid = tone_processor_valid(t) && t->last_us > 0 && now_us >= t->last_us && now_us - t->last_us <= 100000;
         *detected = *valid && tone_processor_detected(t);
         break;
      }
   }
   g_mutex_unlock(&tone_lock);
   return found;
}

/* Read the graph's logical KEY input, not physical key state. Use the
 * same route -> tone lock order as graph apply, so an old binding cannot
 * observe a newly swapped detector instance with the same name. */
bool rrserver_audio_routing_key_status(const char *uuid, gint64 now_us, bool *valid, bool *high) {
   if (!valid || !high) {
      return false;
   }
   *valid = *high = false;
   if (!uuid || !*uuid || now_us <= 0) {
      return false;
   }
   bool found = false;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->rig_count; i++) {
      const rr_audio_route_rig_t *r = &route_doc->rigs[i];
      if (g_ascii_strcasecmp(r->uuid, uuid)) {
         continue;
      }
      found = true;
      if (g_str_has_prefix(r->key_source, "tone.")) {
         rrserver_audio_routing_tone_status(r->key_source + 5, now_us, valid, high);
      }
      break;
   }
   g_mutex_unlock(&route_lock);
   return found;
}

/* Consume a bounded history independently for each rig KEY sink. */
bool rrserver_audio_routing_key_edges(const char *uuid, gint64 now_us,
   rr_cw_edge_cursor_t *cursor, rr_cw_edge_batch_t *batch) {
   if (!cursor || !batch) {
      return false;
   }
   *batch = (rr_cw_edge_batch_t){0};
   if (!uuid || !*uuid || now_us <= 0) {
      *cursor = (rr_cw_edge_cursor_t){0};
      return false;
   }
   bool found = false;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->rig_count; ++i) {
      const rr_audio_route_rig_t *r = &route_doc->rigs[i];
      if (g_ascii_strcasecmp(r->uuid, uuid)) {
         continue;
      }
      found = true;
      if (g_str_has_prefix(r->key_source, "tone.")) {
         g_mutex_lock(&tone_lock);
         for (unsigned j = 0; j < RR_AUDIO_ROUTE_MAX_TONES; ++j) {
            const tone_runtime_t *t = tones[j];
            if (t && !strcmp(t->config.id, r->key_source + 5) && tone_processor_valid(t) &&
                t->last_us > 0 && now_us >= t->last_us && now_us - t->last_us <= 100000) {
               rr_cw_edge_history_read(&t->edges, key_graph_generation, t->last_us, cursor, batch);
               break;
            }
         }
         g_mutex_unlock(&tone_lock);
      }
      break;
   }
   g_mutex_unlock(&route_lock);
   if (!batch->valid) {
      *cursor = (rr_cw_edge_cursor_t){0};
   }
   return found;
}

typedef struct {
   bool selected;
   char profile[256];
} rr_server_card_selection_t;
static GHashTable *server_cards, *server_card_profiles;
static GPrivate server_profile_return = G_PRIVATE_INIT(g_free);
static bool server_card_name_valid(const char *value) {
   if (!value || !*value || strlen(value) > 255 || !g_utf8_validate(value, -1, NULL)) {
      return false;
   }
   for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
      if (*p < 32 || *p == 127) {
         return false;
      }
   }
   return true;
}
static bool server_profile_valid(const char *value) {
   if (!value || strlen(value) > 255 || !g_utf8_validate(value, -1, NULL)) {
      return false;
   }
   for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
      if (*p < 32 || *p == 127) {
         return false;
      }
   }
   return true;
}
#ifdef USE_SQLITE
static void server_card_cache_set(const char *card, bool enabled, const char *profile) {
   if (!server_cards) {
      server_cards = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
      server_card_profiles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
   }
   rr_server_card_selection_t *entry = g_new0(rr_server_card_selection_t, 1);
   entry->selected = enabled;
   g_strlcpy(entry->profile, profile, sizeof(entry->profile));
   g_hash_table_replace(server_cards, g_strdup(card), entry);
   char *key = rr_audio_route_card_profile_key(card);
   if (key) {
      if (enabled && *profile) {
         g_hash_table_replace(server_card_profiles, key, g_strdup(profile));
      } else {
         g_hash_table_remove(server_card_profiles, key);
         g_free(key);
      }
   }
}
#endif
bool rrserver_audio_card_get(const char *card, bool *selected, char *profile, size_t capacity) {
   if (selected) {
      *selected = false;
   }
   if (profile && capacity) {
      profile[0] = 0;
   }
   if (!server_card_name_valid(card)) {
      return false;
   }
   g_mutex_lock(&route_lock);
   const rr_server_card_selection_t *entry = server_cards ? g_hash_table_lookup(server_cards, card) : NULL;
   if (entry) {
      if (selected) {
         *selected = entry->selected;
      }
      if (profile && capacity) {
         g_strlcpy(profile, entry->profile, capacity);
      }
   }
   g_mutex_unlock(&route_lock);
   return entry != NULL;
}
typedef struct {
   char name[256], profile[256];
   bool selected;
} rr_server_card_copy_t;
void rrserver_audio_card_foreach(rrserver_audio_card_visit_fn visit, void *userdata) {
   if (!visit) {
      return;
   }
   GPtrArray *copy = g_ptr_array_new_with_free_func(g_free);
   g_mutex_lock(&route_lock);
   if (server_cards) {
      GHashTableIter iter;
      gpointer name, raw;
      g_hash_table_iter_init(&iter, server_cards);
      while (g_hash_table_iter_next(&iter, &name, &raw)) {
         const rr_server_card_selection_t *entry = raw;
         rr_server_card_copy_t *item = g_new0(rr_server_card_copy_t, 1);
         g_strlcpy(item->name, name, sizeof(item->name));
         g_strlcpy(item->profile, entry->profile, sizeof(item->profile));
         item->selected = entry->selected;
         g_ptr_array_add(copy, item);
      }
   }
   g_mutex_unlock(&route_lock);
   /* Catalog assembly may call other subsystems: never hold route_lock
    * across arbitrary callbacks or network descriptor creation. */
   for (guint i = 0; i < copy->len; i++) {
      const rr_server_card_copy_t *item = g_ptr_array_index(copy, i);
      visit(item->name, item->selected, item->profile, userdata);
   }
   g_ptr_array_unref(copy);
}
const char *rrserver_audio_card_profile_setting(const char *key) {
   if (!key) {
      return NULL;
   }
   g_mutex_lock(&route_lock);
   const char *stored = server_card_profiles ? g_hash_table_lookup(server_card_profiles, key) : NULL;
   /* The shared Pulse scan consumes this outside the mutex, so return a
    * per-thread copy rather than an entry that an admin could replace. */
   g_private_replace(&server_profile_return, stored ? g_strdup(stored) : NULL);
   const char *value = g_private_get(&server_profile_return);
   g_mutex_unlock(&route_lock);
   return value;
}
bool rrserver_audio_card_set(const char *card, bool enabled, const char *profile) {
   if (!server_card_name_valid(card) || !server_profile_valid(profile)) {
#ifdef USE_SQLITE
      Log(LOG_WARN, "audio.device", "Rejecting invalid physical card configuration (card length=%zu, profile length=%zu)", card ? strlen(card) : 0u,
          profile ? strlen(profile) : 0u);
#endif
      return false;
   }
#ifdef USE_SQLITE
   sqlite3 *configdb = rr_server_config_db();
   if (!configdb) {
      Log(LOG_WARN, "audio.device", "Cannot save physical soundcard configuration: configuration database unavailable");
      return false;
   }
   sqlite3_stmt *statement = NULL;
   if (sqlite3_prepare_v2(configdb,
                          "INSERT INTO server_audio_cards(card_name,selected,profile) "
                          "VALUES(?1,?2,?3) ON CONFLICT(card_name) "
                          "DO UPDATE SET selected=excluded.selected,"
                          "profile=excluded.profile",
                          -1, &statement, NULL) != SQLITE_OK) {
      Log(LOG_WARN, "audio.device", "Physical card SQLite prepare failed: %s", sqlite3_errmsg(configdb));
      sqlite3_finalize(statement);
      return false;
   }
   sqlite3_bind_text(statement, 1, card, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int(statement, 2, enabled ? 1 : 0);
   sqlite3_bind_text(statement, 3, profile, -1, SQLITE_TRANSIENT);
   bool saved = sqlite3_step(statement) == SQLITE_DONE;
   if (!saved) {
      Log(LOG_WARN, "audio.device", "Physical card SQLite write failed: %s", sqlite3_errmsg(configdb));
   }
   sqlite3_finalize(statement);
   if (saved) {
      g_mutex_lock(&route_lock);
      server_card_cache_set(card, enabled, profile);
      g_mutex_unlock(&route_lock);
   }
   return saved;
#else
   (void)enabled;
   return false;
#endif
}
static rr_audio_route_state_t route_default_state(void) {
   /* Before a routing document is published there are NO PCM cables.
    * The first-boot default is an ordinary document, not a hidden path. */
   return (rr_audio_route_state_t){.ptt_control_enabled = true,
                                   .remote_gain_percent = 100,
                                   .serial_gain_percent = 100};
}
unsigned rrserver_audio_routing_port_count(void) {
   return rr_audio_route_port_count();
}
bool rrserver_audio_routing_port_at(unsigned index, rrserver_audio_port_descriptor_t *out) {
   rrserver_audio_route_t state = rrserver_audio_routing_current();
   return rr_audio_route_port_at(index, &state, out);
}
const char *rrserver_audio_routing_default(void) {
   return rr_audio_route_default();
}
bool rrserver_audio_routing_parse(const char *text, rrserver_audio_route_t *out, char *error, size_t error_size) {
   rr_audio_route_document_t *doc = g_new0(rr_audio_route_document_t, 1);
   bool valid = rr_audio_route_document_parse(text, doc, error, error_size);
   if (valid && out) {
      *out = doc->defaults;
   }
   g_free(doc);
   return valid && out;
}
/* Prepare an instance-qualified, typed IC plan without ever launching
 * a worker. Each specialized IC contributes its own isolated *-host path,
 * even when several ICs reference the same published definition. This is
 * safe to run on the admin thread before PCM graph publication. */
static bool server_compound_plan_prepare(const rr_audio_route_document_t *doc,
   rr_compound_plan_t **out,char *error,size_t error_size) {
   if(out) *out=NULL;
   if(!doc) return false;
   unsigned count=0;
   for(unsigned i=0;i<doc->addon_count;i++)
      if(rr_audio_route_compound_instance_definition(&doc->addons[i])) count++;
   if(!count) return true;
   rr_compound_catalog_t *catalog=rr_compound_catalog_parse(
      doc->compound_catalog,error,error_size);
   rr_compound_graph_t *root=rr_compound_graph_new();
   bool ok=catalog && root;
   for(unsigned i=0;ok && i<doc->addon_count;i++) {
      const rr_audio_route_addon_t *node=&doc->addons[i];
      const char *definition=rr_audio_route_compound_instance_definition(node);
      if(definition && !rr_compound_graph_add_instance(root,node->id,definition))
         ok=false;
   }
   /* Reconstruct IC-to-IC boundary wires in the shared compound planner.
    * Native endpoint cables remain staged until an authorized graph host
    * resolves their exact live sockets. Never invent an adapter/fallback. */
   for(unsigned i=0;ok && i<doc->ic_link_count;i++) {
      const rr_audio_route_ic_link_t *edge=&doc->ic_links[i];
      gboolean from_ic=FALSE,to_ic=FALSE;
      for(unsigned j=0;j<doc->addon_count;j++) {
         const rr_audio_route_addon_t *node=&doc->addons[j];
         if(!rr_audio_route_compound_instance_definition(node)) continue;
         if(!strcmp(node->id,edge->source)) from_ic=TRUE;
         if(!strcmp(node->id,edge->target)) to_ic=TRUE;
      }
      if(from_ic && to_ic &&
         !rr_compound_graph_connect(root,catalog,edge->source,
                                    edge->source_pin,edge->target,
                                    edge->target_pin)) {
         if(error && error_size)
            g_snprintf(error,error_size,"IC boundary cable %s.%s -> %s.%s cannot compile",
              edge->source,edge->source_pin,edge->target,edge->target_pin);
         ok=FALSE;
      }
   }
   /* A direct worker cycle has no delay or bounded feedback contract:
    * reject it before a callback could endlessly circulate PCM frames.
    * Future DSP feedback must use an explicit latency/feedback block. */
   if(ok && doc->ic_link_count) {
      gboolean reach[RR_AUDIO_ROUTE_MAX_ADDONS][RR_AUDIO_ROUTE_MAX_ADDONS]={{0}};
      for(unsigned i=0;i<doc->ic_link_count;i++) {
         const rr_audio_route_ic_link_t *edge=&doc->ic_links[i];
         gint from=-1,to=-1;
         for(unsigned j=0;j<doc->addon_count;j++) {
            if(!rr_audio_route_compound_instance_definition(&doc->addons[j]))
               continue;
            if(!strcmp(edge->source,doc->addons[j].id)) from=(gint)j;
            if(!strcmp(edge->target,doc->addons[j].id)) to=(gint)j;
         }
         if(from>=0 && to>=0) reach[from][to]=TRUE;
      }
      for(unsigned k=0;k<doc->addon_count;k++)
         for(unsigned i=0;i<doc->addon_count;i++)
            for(unsigned j=0;j<doc->addon_count;j++)
               reach[i][j] |= reach[i][k] && reach[k][j];
      for(unsigned i=0;i<doc->addon_count;i++) if(reach[i][i]) {
         if(error && error_size)
            g_strlcpy(error,"IC-to-IC PCM feedback cycle requires an explicit delay block",error_size);
         ok=FALSE;
         break;
      }
   }
   rr_compound_plan_t *plan=ok?
      rr_compound_plan_build(catalog,root,error,error_size):NULL;
   ok=plan!=NULL;
   if(!ok && error && error_size && !*error)
      g_strlcpy(error,"IC graph cannot compile its typed subprocess plan",error_size);
   if(ok && out) *out=plan;
   else rr_compound_plan_free(plan);
   rr_compound_graph_free(root);
   rr_compound_catalog_free(catalog);
   return ok;
}
static bool server_compound_plan_validate(const rr_audio_route_document_t *doc,
   char *error,size_t error_size) {
   rr_compound_plan_t *prepared=NULL;
   bool ok=server_compound_plan_prepare(doc,&prepared,error,error_size);
   rr_compound_plan_free(prepared);
   return ok;
}
bool rrserver_audio_routing_document_validate(const char *text, char *error, size_t error_size) {
   rr_audio_route_document_t *doc = g_new0(rr_audio_route_document_t, 1);
   bool valid = rr_audio_route_document_parse(text, doc, error, error_size);
   if (valid) {
      /* A remote editor may never cause rrserver to instantiate a
       * rrclient-owned virtual namespace or arbitrary Pulse modules.
       * Validate the host scope before accepting the document. */
      for (unsigned i = 0; i < doc->capture_count; i++) {
         const rr_audio_route_capture_node_t *card = &doc->captures[i];
         if (card->virtual_slot &&
             !g_str_has_prefix(card->name, "pulse:rrserver-dsp")) {
            valid = false;
            if (error && error_size)
               g_strlcpy(error, "Virtual sound devices in SrvRouting must belong to rrserver", error_size);
            break;
         }
      }
   }
   if (valid) {
      /* Validate independently named compound execution plans, without
       * starting workers or granting any physical sink/PTT authority. */
      valid=server_compound_plan_validate(doc,error,error_size);
   }
   if (valid) {
      /* Never accept topology that cannot execute as one committed graph. */
      rr_audio_graph_t *combined = rr_audio_route_document_pcm_graph(doc, 48000);
      valid = combined != NULL;
      rr_audio_graph_free(combined);
      if (!valid && error && error_size)
         g_strlcpy(error, "PCM graph exceeds executable capacity or has invalid connections", error_size);
      for (unsigned i = 0; valid && i <= doc->rig_count; i++) {
         const rr_audio_route_state_t *state = i ? &doc->rigs[i - 1].state : &doc->defaults;
         rr_audio_graph_t *graph = rr_audio_route_fabric_create(state);
         rr_audio_route_matrix_t execute;
         if (!graph || !rr_audio_route_compile_matrix(state, &execute)) {
            valid = false;
         }
         if (graph) {
            rr_audio_graph_free(graph);
         }
         if (!valid) {
            break;
         }
      }
      for (unsigned i = 0; i < doc->modem_count && valid; i++) {
         const rr_audio_route_modem_t *modem = &doc->modems[i];
         rr_audio_route_state_t state = rr_audio_route_document_state(doc, modem->rig_uuid);
         rr_audio_route_document_modem_state(doc, modem->rig_uuid, modem->name, &state.aux_to_transport, &state.aux_to_playback);
         rr_audio_graph_t *graph = rr_audio_route_fabric_create(&state);
         /* Validate the per-worker source path as an executable graph. */
         rr_audio_route_matrix_t matrix;
         valid = graph && rr_audio_route_compile_matrix(&state, &matrix);
         if (graph) {
            rr_audio_graph_free(graph);
         }
      }
      if (!valid && error && error_size) {
         g_strlcpy(error, "Unsupported PCM direction, feedback or clock path", error_size);
      }
   }
   if(valid) {
      /* MESSAGE routes are independently executable, not a side effect of
       * the PCM graph. Reject an Apply atomically when a remote trunk
       * cannot be represented by the headless typed-wire engine. */
      rr_audio_graph_t *messages=rr_audio_route_document_message_graph(doc);
      valid=messages!=NULL;
      rr_audio_graph_free(messages);
      if(!valid && error && error_size)
         g_strlcpy(error,
           "MESSAGE Remote Trunk pins, capacity or wiring are invalid",
           error_size);
   }
   g_free(doc);
   return valid;
}
/* A layout-only edit must never interrupt a rig's sound card. Refresh
 * physical workers only when the authoritative card inventory, signal
 * channels or actual capture/playback edges changed. Ignore coordinates. */
static bool server_graph_io_changed(const rr_audio_route_document_t *a,
                                    const rr_audio_route_document_t *b) {
   if (!a || !b) return a != b;
   if (a->capture_count != b->capture_count ||
       a->sink_count != b->sink_count ||
       a->capture_edge_count != b->capture_edge_count ||
       a->sink_edge_count != b->sink_edge_count) return true;
   for (unsigned i=0;i<a->capture_count;i++) {
      const rr_audio_route_capture_node_t *x=&a->captures[i], *y=&b->captures[i];
      if (strcmp(x->name,y->name) ||
          x->sample_rate_hz!=y->sample_rate_hz ||
          x->channels!=y->channels ||
          x->sink_ref!=y->sink_ref ||
          x->virtual_slot!=y->virtual_slot ||
          x->generator_configured!=y->generator_configured ||
          (x->generator_configured &&
           memcmp(x->generator_params,y->generator_params,sizeof(x->generator_params)))) return true;
   }
   for (unsigned i=0;i<a->sink_count;i++) {
      const rr_audio_route_sink_node_t *x=&a->sinks[i], *y=&b->sinks[i];
      if (strcmp(x->name,y->name) ||
          x->sample_rate_hz!=y->sample_rate_hz ||
          x->channels!=y->channels) return true;
   }
   for (unsigned i=0;i<a->capture_edge_count;i++) {
      const rr_audio_route_capture_edge_t *x=&a->capture_edges[i], *y=&b->capture_edges[i];
      if (x->capture_index!=y->capture_index ||
          x->source_channel!=y->source_channel ||
          strcmp(x->rig_uuid,y->rig_uuid) ||
          x->target_channel!=y->target_channel ||
          x->gain_percent!=y->gain_percent) return true;
   }
   for (unsigned i=0;i<a->sink_edge_count;i++) {
      const rr_audio_route_sink_edge_t *x=&a->sink_edges[i], *y=&b->sink_edges[i];
      if (strcmp(x->rig_uuid,y->rig_uuid) ||
          x->source_channel!=y->source_channel ||
          x->sink_index!=y->sink_index ||
          x->sink_channel!=y->sink_channel ||
          x->gain_percent!=y->gain_percent) return true;
   }
   return false;
}
#ifdef RR_AUDIO_ROUTING_STANDALONE_TEST
bool rrserver_audio_routing_test_io_changed(const rr_audio_route_document_t *previous,
                                            const rr_audio_route_document_t *next) {
   return server_graph_io_changed(previous, next);
}
#endif
/* Selection-only revisions must not rebuild workers, rate plans or
 * even republish an unchanged executable graph. Mask only the scalar
 * selector choice; every wire, common socket, rate, control owner, profile
 * field and authorization bit must be byte-identical. */
static bool server_graph_selection_only(const rr_audio_route_document_t *old,
                                        const rr_audio_route_document_t *next) {
   if(!old || !next || old->trunk_count!=next->trunk_count)
      return false;
   rr_audio_route_document_t *comparison=g_memdup2(next,sizeof(*next));
   if(!comparison)return false;
   for(unsigned i=0;i<old->trunk_count;i++) {
      const rr_audio_route_trunk_t *prev=&old->trunks[i];
      rr_audio_route_trunk_t *now=&comparison->trunks[i];
      if(strcmp(prev->id,now->id) || prev->switch_mode!=now->switch_mode ||
         (prev->switch_cv_source[0] &&
          prev->switch_selected!=now->switch_selected)) {
         g_free(comparison);
         return false;
      }
      now->switch_selected=prev->switch_selected;
   }
   const bool only=memcmp(old,comparison,sizeof(*old))==0;
   g_free(comparison);
   return only;
}
bool rrserver_audio_routing_apply(const char *text) {
   if (!rrserver_audio_routing_document_validate(text, NULL, 0)) {
      return false;
   }
   rr_audio_route_document_t *next = g_new0(rr_audio_route_document_t, 1);
   if (!rr_audio_route_document_parse(text, next, NULL, 0)) {
      g_free(next);
      return false;
   }
   /* Live selector changes have no topology effect. Skip the entire
    * rate/IC/tone prepare-publish cycle, retaining worker generations.
    * PCM callbacks read the selected circuit under route_lock. */
   g_mutex_lock(&route_lock);
   /* A CV-owned SELECT is live execution state. A stale editor snapshot
    * may update topology but must not overwrite the current CV position. */
   for(unsigned i=0;route_doc && i<next->trunk_count;i++) {
      rr_audio_route_trunk_t *incoming=&next->trunks[i];
      for(unsigned j=0;j<route_doc->trunk_count;j++) {
         const rr_audio_route_trunk_t *live=&route_doc->trunks[j];
         if(strcmp(incoming->id,live->id))continue;
         if(incoming->switch_mode==live->switch_mode &&
            incoming->switch_cv_source[0] &&
            !strcmp(incoming->switch_cv_source,live->switch_cv_source) &&
            incoming->switch_cv_pin==live->switch_cv_pin &&
            incoming->switch_cv_face==live->switch_cv_face)
            incoming->switch_selected=
               MIN(live->switch_selected,incoming->circuits);
         break;
      }
   }
   if(server_graph_selection_only(route_doc,next)) {
      rr_audio_route_document_t *old=route_doc;
      route_doc=next;
      ++key_graph_generation;
      g_mutex_unlock(&route_lock);
      g_free(old);
      return true;
   }
   g_mutex_unlock(&route_lock);
   /* Allocate and validate IC hosts before touching the active graph.
    * The subprocesses themselves remain inert until explicit endpoints
    * and the worker supervisor are ready. */
   rr_compound_plan_t *next_ic=NULL;
   if(!server_compound_plan_prepare(next,&next_ic,NULL,0)) {
      g_free(next);
      return false;
   }
   /* No beta compatibility route: reject a graph we cannot prepare. */
   rr_ag_rate_transition_t *prepared = server_rate_prepare(next);
   if (!prepared) {
      Log(LOG_WARN, "audio.graph.rate",
          "Rejected server graph: PCM rate preparation failed; active graph preserved");
      rr_compound_plan_free(next_ic);
      g_free(next);
      return false;
   }
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   rrpb_slew_graph *next_slew=NULL;
   /* A graph containing a Slew Limiter cannot activate without its native
    * provider. Stage all instances and wiring before publishing anything. */
   next_slew=server_slew_prepare(next);
   if(!next_slew) {
      rr_audio_graph_rate_transition_free(prepared);
      rr_compound_plan_free(next_ic);
      g_free(next);
      return false;
   }
#endif
   tone_runtime_t *next_tones[RR_AUDIO_ROUTE_MAX_TONES] = {0};
   if (!tone_stage(next, next_tones)) {
      Log(LOG_WARN, "audio.graph", "Rejected PCM graph: tone detector state could not be prepared; active graph unchanged");
      rr_audio_graph_rate_transition_free(prepared);
      rr_compound_plan_free(next_ic);
      g_free(next);
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
      rrpb_slew_graph_free(next_slew);
#endif
      return false;
   }
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   rrserver_media_audio_route_epoch_begin();
#endif
   g_mutex_lock(&route_lock);
   if (!rr_audio_graph_rate_transition_publish(prepared,
                                      server_rate_publish_check, NULL)) {
      g_mutex_unlock(&route_lock);
      Log(LOG_WARN, "audio.graph.rate", "Rejected PCM graph: prepared rate transition could not be published; active graph unchanged");
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
      rrserver_media_audio_route_epoch_end(false);
#endif
      for (unsigned i = 0; i < RR_AUDIO_ROUTE_MAX_TONES; i++) tone_dispose(next_tones[i]);
      rr_audio_graph_rate_transition_free(prepared);
      rr_compound_plan_free(next_ic);
      g_free(next);
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
      rrpb_slew_graph_free(next_slew);
#endif
      return false;
   }
   rr_audio_route_document_t *old = route_doc;
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   const bool physical_changed = server_graph_io_changed(old, next);
#endif
   rr_ag_rate_transition_t *old_rate = active_rate_transition;
   rr_compound_plan_t *old_ic = active_ic_plan;
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   rrpb_slew_graph *old_slew=server_slew;
   server_slew=next_slew;
   if(!server_cv_values)
      server_cv_values=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
   else g_hash_table_remove_all(server_cv_values);
#endif
   route_doc = next;
   active_rate_transition = prepared;
   active_ic_plan = next_ic;
   ++key_graph_generation;
   tone_commit(next_tones);
   g_mutex_unlock(&route_lock);
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   rrserver_media_audio_route_epoch_end(true);
   if (physical_changed)
      rrserver_media_audio_schedule_graph_io_refresh();
#endif
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   rrpb_slew_graph_free(old_slew);
#endif
   g_free(old);
   rr_audio_graph_rate_transition_free(old_rate);
   rr_compound_plan_free(old_ic);
   return true;
}

/* A staged IC is a pinned resource inventory, NOT a second DSP executor.
 * Real-time callbacks must never acquire leases, scan modules, or touch
 * this structure. Activation is reserved for the existing graph/PTT barrier. */
typedef struct {
   rrserver_ic_module_status_info_t info;
   rrpb_lease *lease;
   void *instance; /* private until host/PTT-barrier activation */
} server_ic_staged_primitive_t;
struct rrserver_ic_native_stage {
   uint64_t generation;
   rr_compound_plan_t *plan; /* owned, same epoch as all module leases */
   size_t count, schedule_count;
   server_ic_staged_primitive_t *blocks;
   size_t *schedule; /* indices into blocks[], topologically sorted */
   bool topology_ok;
};
static bool server_ic_class_compatible(const rr_compound_plan_t *plan,
   const rr_compound_plan_node_t *node,
   const rr_block_plugin_api_v1_t *api,uint32_t *rate_hz,
   bool *pending_clock) {
   if(!plan || !node || !api || !api->classes || !api->create ||
      !api->process || !api->destroy)return false;
   const rr_block_plugin_class_v1_t *cls=NULL;
   for(uint32_t i=0;i<api->class_count;i++)
      if(api->classes[i].type_id &&
         !strcmp(api->classes[i].type_id,node->plugin_id)) {
         cls=&api->classes[i];break;
      }
   if(!cls || (cls->port_count && !cls->ports))return false;
   if(pending_clock)*pending_clock=false;
   unsigned declared=0, inputs=0, outputs=0;
   for(size_t i=0;i<rr_compound_plan_port_count(plan);i++) {
      const rr_compound_plan_port_t *p=rr_compound_plan_port(plan,i);
      if(!p || strcmp(p->path,node->path))continue;
      declared++;
      if(p->output)outputs++;else inputs++;
      /* The v1 single-input processor ABI is mono float PCM only.
       * Never guess control, MESSAGE, stereo or native IQ conversions. */
      if(p->signal_type!=3u || !p->pin[0])return false;
      bool found=false;
      for(uint32_t j=0;j<cls->port_count;j++) {
         const rr_block_plugin_port_v1_t *port=&cls->ports[j];
         if(port->id && !strcmp(port->id,p->pin) &&
            port->output==p->output &&
            port->signal==RR_BLOCK_PLUGIN_PCM_F32 &&
            port->channels==1) {found=true;break;}
      }
      if(!found)return false;
   }
   /* The v1 processor callback has only one PCM input/output. A
    * multiport class requires rrpb_multiport_process and cannot safely
    * masquerade as this callback shape. */
   if(declared!=2 || inputs!=1 || outputs!=1 ||
      cls->port_count!=2)return false;
   uint32_t fixed_rate=0;
   const rr_compound_clock_status_t clock=
      rr_compound_plan_pcm_clock(plan,node->path,&fixed_rate);
   if(clock==RR_COMPOUND_CLOCK_UNKNOWN) {
      if(pending_clock)*pending_clock=true;
      if(rate_hz)*rate_hz=0;
      return true;
   }
   if(clock!=RR_COMPOUND_CLOCK_RESOLVED ||
      fixed_rate<cls->rate_min || fixed_rate>cls->rate_max)
      return false;
   /* No hidden resampler; infer a clock only from explicit typed wires
    * and pins. The host must still quiesce before applying clock changes. */
   if(rate_hz)*rate_hz=fixed_rate;
   return true;
}
/* Build a deterministic schedule over the staged mono-PCM primitives.
 * A PCM wire must connect two recognized native blocks and cannot
 * cross a hidden provider boundary. Cycles are rejected, not recursively
 * processed on an audio callback. All arrays are control-thread owned. */
static bool server_ic_stage_schedule(rrserver_ic_native_stage_t *stage) {
   if(!stage || !stage->plan)return true;
   const size_t count=stage->count;
   if(rr_compound_plan_node_count(stage->plan)!=count)return false;
   size_t *degree=g_try_malloc0_n(count?count:1,sizeof(size_t));
   bool *selected=g_try_malloc0_n(count?count:1,sizeof(bool));
   stage->schedule=g_try_malloc0_n(count?count:1,sizeof(size_t));
   if(!degree || !selected || !stage->schedule) {
      g_free(degree);g_free(selected);return false;
   }
   const size_t wire_count=rr_compound_plan_wire_count(stage->plan);
   bool ok=true;
   for(size_t i=0;ok && i<wire_count;i++) {
      const rr_compound_plan_wire_t *w=
         rr_compound_plan_wire(stage->plan,i);
      size_t source=count,target=count;
      for(size_t j=0;j<count;j++) {
         if(!strcmp(w->source,stage->blocks[j].info.instance_path))
            source=j;
         if(!strcmp(w->target,stage->blocks[j].info.instance_path))
            target=j;
      }
      if(source==count || target==count || w->signal_type!=3u)
         ok=false;
      else degree[target]++;
   }
   for(size_t i=0;ok && i<count;i++) {
      size_t found=count;
      for(size_t n=0;n<count;n++)
         if(!selected[n] && !degree[n]) {found=n;break;}
      if(found==count) {ok=false;break;}
      selected[found]=true;
      stage->schedule[stage->schedule_count++]=found;
      for(size_t j=0;j<wire_count;j++) {
         const rr_compound_plan_wire_t *w=
            rr_compound_plan_wire(stage->plan,j);
         if(strcmp(w->source,stage->blocks[found].info.instance_path))
            continue;
         for(size_t k=0;k<count;k++)
            if(!strcmp(w->target,stage->blocks[k].info.instance_path)) {
               if(degree[k])degree[k]--;
               else ok=false;
               break;
            }
         if(!ok)break;
      }
   }
   g_free(degree);g_free(selected);
   if(!ok)stage->schedule_count=0;
   return ok;
}
rrserver_ic_native_stage_t *rrserver_audio_routing_ic_stage_modules(void) {
   uint64_t epoch=0;
   rr_compound_plan_t *plan=rrserver_audio_routing_ic_plan_snapshot(&epoch);
   rrserver_ic_native_stage_t *stage=g_new0(rrserver_ic_native_stage_t,1);
   if(!stage) {rr_compound_plan_free(plan);return NULL;}
   stage->generation=epoch;
   stage->plan=plan;
   if(!plan)return stage;
   const size_t count=rr_compound_plan_node_count(plan);
   for(size_t i=0;i<count;i++) {
      const rr_compound_plan_node_t *n=rr_compound_plan_node(plan,i);
      if(n && n->page_type==RR_COMPOUND_PAGE_GRAPH &&
         !strcmp(n->provider,"rr-core"))stage->count++;
   }
   if(stage->count)stage->blocks=g_try_malloc0_n(
      stage->count,sizeof(*stage->blocks));
   if(stage->count && !stage->blocks) {
      rr_compound_plan_free(stage->plan);
      g_free(stage);
      return NULL;
   }
   /* The existing module catalog is scanned ONCE per stage, never per
    * IC child. A failed scan leaves all identities inspectable as MISSING. */
   const bool registry_ready=stage->count && tone_registry_ready();
   size_t at=0;
   for(size_t i=0;i<count;i++) {
      const rr_compound_plan_node_t *n=rr_compound_plan_node(plan,i);
      if(!n || n->page_type!=RR_COMPOUND_PAGE_GRAPH ||
         strcmp(n->provider,"rr-core"))continue;
      server_ic_staged_primitive_t *b=&stage->blocks[at++];
      g_strlcpy(b->info.instance_path,n->path,
         sizeof(b->info.instance_path));
      g_strlcpy(b->info.plugin_id,n->plugin_id,
         sizeof(b->info.plugin_id));
      b->info.status=RR_SERVER_IC_MODULE_MISSING;
      /* Use the existing shared rrpb registry, never another dlopen
       * loader or a clone of a module implementation in rrserver. */
      if(!registry_ready)continue;
      b->lease=rrpb_registry_acquire(tone_registry,n->plugin_id);
      if(!b->lease)continue;
      b->info.status=RR_SERVER_IC_MODULE_INCOMPATIBLE;
      const rr_block_plugin_api_v1_t *api=rrpb_lease_runtime(b->lease);
      bool pending_clock=false;
      if(!server_ic_class_compatible(plan,n,api,
            &b->info.rate_hz,&pending_clock))
         continue;
      if(pending_clock) {
         b->info.status=RR_SERVER_IC_MODULE_WAITING_CLOCK;
         continue;
      }
      rr_block_plugin_instance_v1_t cfg={
         .instance_id=b->info.instance_path,
         .rate=b->info.rate_hz,.channels=1};
      /* No publication, wires, or processing here: the module's private
       * state is ready for the owning graph's quiesced commit. */
      b->instance=api->create(n->plugin_id,&cfg);
      if(b->instance)b->info.status=RR_SERVER_IC_MODULE_READY;
   }
   stage->topology_ok=server_ic_stage_schedule(stage);
   return stage;
}
const rr_compound_plan_t *rrserver_audio_routing_ic_stage_plan(
   const rrserver_ic_native_stage_t *stage) {
   return stage?stage->plan:NULL;
}
bool rrserver_audio_routing_ic_stage_complete(
   const rrserver_ic_native_stage_t *stage) {
   if(!stage || !stage->topology_ok ||
      stage->schedule_count!=stage->count)return false;
   for(size_t i=0;i<stage->count;i++)
      if(stage->blocks[i].info.status!=RR_SERVER_IC_MODULE_READY ||
         !stage->blocks[i].instance)return false;
   return true;
}
size_t rrserver_audio_routing_ic_stage_schedule_count(
   const rrserver_ic_native_stage_t *stage) {
   return stage && stage->topology_ok?stage->schedule_count:0;
}
bool rrserver_audio_routing_ic_stage_schedule_at(
   const rrserver_ic_native_stage_t *stage,size_t index,
   rrserver_ic_module_status_info_t *out) {
   if(!stage || !stage->topology_ok || !out ||
      index>=stage->schedule_count)return false;
   *out=stage->blocks[stage->schedule[index]].info;
   return true;
}
uint64_t rrserver_audio_routing_ic_stage_generation(
   const rrserver_ic_native_stage_t *stage) {
   return stage?stage->generation:0;
}
bool rrserver_audio_routing_ic_stage_current(
   const rrserver_ic_native_stage_t *stage) {
   if(!stage)return false;
   g_mutex_lock(&route_lock);
   bool current=stage->generation==key_graph_generation;
   g_mutex_unlock(&route_lock);
   return current;
}
size_t rrserver_audio_routing_ic_stage_count(
   const rrserver_ic_native_stage_t *stage) {
   return stage?stage->count:0;
}
bool rrserver_audio_routing_ic_stage_at(
   const rrserver_ic_native_stage_t *stage,size_t index,
   rrserver_ic_module_status_info_t *out) {
   if(!stage || !out || index>=stage->count)return false;
   *out=stage->blocks[index].info;
   return true;
}
bool rrserver_audio_routing_ic_stage_transfer_state(
   const rrserver_ic_native_stage_t *previous,
   rrserver_ic_native_stage_t *replacement,
   const rrpb_graph_barrier *barrier) {
   if(!previous || !replacement || previous==replacement ||
      !previous->topology_ok || !replacement->topology_ok ||
      !barrier || !barrier->suspend || !barrier->resume)
      return false;
   /* Never rely on staging-time generation alone: any intervening
    * Apply (including UI-only changes) invalidates the replacement. */
   if(!rrserver_audio_routing_ic_stage_current(replacement))return false;
   if(!barrier->suspend(barrier->user))return false;
   bool ok=true;
   uint8_t *bytes=NULL;
   /* All callbacks are drained while the host barrier is held. Save the
    * exact instance path, not a definition ID, so two placements never
    * exchange their filter memory. Only the state of a surviving block
    * is copied; removed and newly created instances are independent. */
   for(size_t i=0;ok && i<previous->count;i++) {
      const server_ic_staged_primitive_t *from=&previous->blocks[i];
      server_ic_staged_primitive_t *to=NULL;
      for(size_t j=0;j<replacement->count;j++)
         if(!strcmp(from->info.instance_path,
                    replacement->blocks[j].info.instance_path)) {
            to=&replacement->blocks[j];
            break;
         }
      if(!to)continue; /* removed placement */
      if(strcmp(from->info.plugin_id,to->info.plugin_id) ||
         from->info.rate_hz!=to->info.rate_hz ||
         from->info.status!=RR_SERVER_IC_MODULE_READY ||
         to->info.status!=RR_SERVER_IC_MODULE_READY ||
         !from->instance || !to->instance) {
         ok=false;break;
      }
      const rr_block_plugin_api_v1_t *oldapi=rrpb_lease_runtime(from->lease);
      const rr_block_plugin_api_v1_t *newapi=rrpb_lease_runtime(to->lease);
      if(!oldapi || !newapi || !oldapi->save_state ||
         !newapi->load_state) {ok=false;break;}
      if(!bytes)bytes=g_try_malloc(RR_BLOCK_PLUGIN_MAX_STATE_BYTES);
      if(!bytes) {ok=false;break;}
      rr_block_plugin_state_v1_t state={
         .capacity=RR_BLOCK_PLUGIN_MAX_STATE_BYTES,.bytes=bytes};
      if(!oldapi->save_state(from->instance,&state) ||
         state.bytes!=bytes || !state.format_version ||
         !state.length || state.length>RR_BLOCK_PLUGIN_MAX_STATE_BYTES ||
         state.capacity!=RR_BLOCK_PLUGIN_MAX_STATE_BYTES ||
         !newapi->load_state(to->instance,&state)) {
         ok=false;break;
      }
   }
   g_free(bytes);
   if(!rrserver_audio_routing_ic_stage_current(replacement))ok=false;
   barrier->resume(barrier->user);
   /* Any partially restored replacement must be discarded if false.
    * Previous instances have never been destroyed or swapped. */
   return ok;
}
void rrserver_audio_routing_ic_stage_free(
   rrserver_ic_native_stage_t *stage) {
   if(!stage)return;
   for(size_t i=0;i<stage->count;i++) {
      server_ic_staged_primitive_t *b=&stage->blocks[i];
      const rr_block_plugin_api_v1_t *api=rrpb_lease_runtime(b->lease);
      if(b->instance && api && api->destroy)api->destroy(b->instance);
      rrpb_lease_release(b->lease);
   }
   g_free(stage->schedule);
   g_free(stage->blocks);
   rr_compound_plan_free(stage->plan);
   g_free(stage);
}
rr_compound_plan_t *rrserver_audio_routing_ic_plan_snapshot(
   uint64_t *generation) {
   g_mutex_lock(&route_lock);
   rr_compound_plan_t *copy=rr_compound_plan_clone(active_ic_plan);
   if(generation)*generation=key_graph_generation;
   g_mutex_unlock(&route_lock);
   return copy;
}
size_t rrserver_audio_routing_ic_hosts(rrserver_ic_host_info_t *out,
                                        size_t capacity) {
   size_t total=0;
   g_mutex_lock(&route_lock);
   if(active_ic_plan) {
      const size_t nodes=rr_compound_plan_node_count(active_ic_plan);
      for(size_t i=0;i<nodes;i++) {
         const rr_compound_plan_node_t *node=rr_compound_plan_node(active_ic_plan,i);
         if(!node || node->page_type==RR_COMPOUND_PAGE_GRAPH ||
            (strcmp(node->provider,"gst-host") &&
             strcmp(node->provider,"gr-host") &&
             strcmp(node->provider,"lv2-host")))
            continue;
         if(out && total<capacity) {
            rrserver_ic_host_info_t *host=&out[total];
            *host=(rrserver_ic_host_info_t){0};
            g_strlcpy(host->instance_path,node->path,sizeof(host->instance_path));
            g_strlcpy(host->provider,node->provider,sizeof(host->provider));
            g_strlcpy(host->definition_id,node->plugin_id,sizeof(host->definition_id));
            host->definition_revision=node->definition_revision;
            host->page_type=node->page_type;
         }
         total++;
      }
   }
   g_mutex_unlock(&route_lock);
   return total;
}
size_t rrserver_audio_routing_ic_native_nodes(
   rrserver_ic_native_info_t *out,size_t capacity) {
   size_t total=0;
   g_mutex_lock(&route_lock);
   if(active_ic_plan) {
      size_t count=rr_compound_plan_node_count(active_ic_plan);
      for(size_t i=0;i<count;i++) {
         const rr_compound_plan_node_t *n=
            rr_compound_plan_node(active_ic_plan,i);
         /* Opaque Gst/GR/LV2 workers are represented by ic_hosts().
          * Graph-native nodes may be scheduled only after module ABI
          * validation, never because the catalog says rr-core. */
         if(!n || n->page_type!=RR_COMPOUND_PAGE_GRAPH ||
            strcmp(n->provider,"rr-core"))continue;
         if(out && total<capacity) {
            rrserver_ic_native_info_t *v=&out[total];
            *v=(rrserver_ic_native_info_t){0};
            g_strlcpy(v->instance_path,n->path,sizeof(v->instance_path));
            g_strlcpy(v->plugin_id,n->plugin_id,sizeof(v->plugin_id));
            g_strlcpy(v->provider,n->provider,sizeof(v->provider));
            v->island=n->island;
         }
         total++;
      }
   }
   g_mutex_unlock(&route_lock);
   return total;
}
size_t rrserver_audio_routing_ic_native_wires(
   rrserver_ic_native_wire_info_t *out,size_t capacity) {
   size_t total=0;
   g_mutex_lock(&route_lock);
   if(active_ic_plan) {
      /* Only expose wires whose BOTH sides are module-native. The host
       * will separately authorize any boundary to physical PCM/PTT. */
      const size_t nodes=rr_compound_plan_node_count(active_ic_plan);
      const size_t wires=rr_compound_plan_wire_count(active_ic_plan);
      for(size_t i=0;i<wires;i++) {
         const rr_compound_plan_wire_t *w=
            rr_compound_plan_wire(active_ic_plan,i);
         bool source=false,target=false;
         if(!w)continue;
         for(size_t n=0;n<nodes;n++) {
            const rr_compound_plan_node_t *v=
               rr_compound_plan_node(active_ic_plan,n);
            if(!v || v->page_type!=RR_COMPOUND_PAGE_GRAPH ||
               strcmp(v->provider,"rr-core"))continue;
            if(!strcmp(w->source,v->path))source=true;
            if(!strcmp(w->target,v->path))target=true;
         }
         if(!source || !target)continue;
         if(out && total<capacity) {
            rrserver_ic_native_wire_info_t *v=&out[total];
            *v=(rrserver_ic_native_wire_info_t){0};
            g_strlcpy(v->source,w->source,sizeof(v->source));
            g_strlcpy(v->output,w->output,sizeof(v->output));
            g_strlcpy(v->target,w->target,sizeof(v->target));
            g_strlcpy(v->input,w->input,sizeof(v->input));
            v->signal_type=w->signal_type;
            v->rate_hz=w->rate_hz;
         }
         total++;
      }
   }
   g_mutex_unlock(&route_lock);
   return total;
}
rrserver_audio_route_t rrserver_audio_routing_current_rig(const char *uuid) {
   g_mutex_lock(&route_lock);
   rrserver_audio_route_t current = route_doc ? rr_audio_route_document_state(route_doc, uuid) : route_default_state();
   /* Physical I/O is exclusively controlled by explicit sound-card
    * connections. Legacy rig-local flags must NEVER implicitly attach a
    * microphone or speaker when no corresponding patch cable exists. */
   /* A saved per-rig input edge is a real graph cable for backend PCM,
    * not a reason to open a sound card. Physical source ownership remains
    * exclusively in capture_edges. Unknown rigs have no inherited audio. */
   /* Legacy state bits cannot claim a physical RX capture or TX playback
    * path. Only committed card-to-rig and rig-to-card cables may do that. */
   current.capture_to_rx = false;
   current.playback_to_device = false;
   if (route_doc && uuid) {
      for (unsigned i = 0; i < route_doc->capture_edge_count; i++) {
         if (!g_ascii_strcasecmp(route_doc->capture_edges[i].rig_uuid, uuid)) {
            current.capture_to_rx = true;
         }
      }
      /* TCI backend audio uses exactly the same HQ receive fabric
       * but only a persisted TCI RX -> mixer cable enables that path. */
      if(rr_audio_route_document_tci_rx_channel(route_doc,uuid,0) ||
         rr_audio_route_document_tci_rx_channel(route_doc,uuid,1))
         current.capture_to_rx=true;
      for (unsigned i = 0; i < route_doc->sink_edge_count; i++) {
         if (!g_ascii_strcasecmp(route_doc->sink_edges[i].rig_uuid, uuid)) {
            current.playback_to_device = true;
         }
      }
   }
   g_mutex_unlock(&route_lock);
   return current;
}
bool rrserver_audio_routing_modem_hq_input(const char *rig_uuid, const char *worker_name) {
   if (!rig_uuid || !worker_name) {
      return false;
   }
   g_mutex_lock(&route_lock);
   bool enabled = rr_audio_route_document_modem_hq_input(route_doc, rig_uuid, worker_name);
   g_mutex_unlock(&route_lock);
   return enabled;
}
/* A graph cannot assert PTT. It may only inhibit a request which already
 * passed through the server's authorized talker, quota and interlock path. */
bool rrserver_audio_routing_ptt_allowed(const char *uuid) {
   return uuid && *uuid && rrserver_audio_routing_current_rig(uuid).ptt_control_enabled;
}
bool rrserver_audio_routing_ptt_changed(const char *snapshot) {
   if (!snapshot) {
      return false;
   }
   rr_audio_route_document_t *next = g_new0(rr_audio_route_document_t, 1);
   if (!rr_audio_route_document_parse(snapshot, next, NULL, 0)) {
      g_free(next);
      return false;
   }
   bool changed = false;
   g_mutex_lock(&route_lock);
   const bool old_default = route_doc ? route_doc->defaults.ptt_control_enabled : true;
   if (old_default != next->defaults.ptt_control_enabled) {
      changed = true;
   }
   if (!changed) {
      for (unsigned i = 0; i < next->rig_count && !changed; i++) {
         const rr_audio_route_rig_t *entry = &next->rigs[i];
         const bool old = route_doc ? rr_audio_route_document_state(route_doc, entry->uuid).ptt_control_enabled : true;
         if (old != entry->state.ptt_control_enabled) {
            changed = true;
         }
      }
      for (unsigned i = 0; route_doc && i < route_doc->rig_count && !changed; i++) {
         const rr_audio_route_rig_t *entry = &route_doc->rigs[i];
         const bool now = rr_audio_route_document_state(next, entry->uuid).ptt_control_enabled;
         if (now != entry->state.ptt_control_enabled) {
            changed = true;
         }
      }
   }
   g_mutex_unlock(&route_lock);
   g_free(next);
   return changed;
}

bool rrserver_audio_routing_plan_rig(const char *uuid, rr_audio_route_matrix_t *out) {
   if (!out) {
      return false;
   }
   rrserver_audio_route_t state = rrserver_audio_routing_current_rig(uuid);
   return rr_audio_route_compile_matrix(&state, out);
}
/* Modem PCM uses the same saved trunk terminal identities as Remote
 * Routing. The per-buffer modem planner checks the active selector before
 * passing PCM to a network or HQ playback mixer. */
static bool server_modem_selector_live_locked(const char *uuid,
                                              const char *name,
                                              bool network) {
   if(!route_doc || !uuid || !name) return false;
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   rr_server_rig_t *radio=rig.rigs?
      rr_rig_registry_find_uuid(rig.rigs,uuid):NULL;
   const char *alias=radio?rr_rig_registry_public_alias(rig.rigs,radio):NULL;
#else
   const char *alias=NULL;
#endif
   if(!alias || !*alias)return true;
   char source[192],destination[160];
   const bool script=g_str_has_prefix(name,"rrs.");
   if(script)
      g_strlcpy(source,name,sizeof(source));
   else
      g_snprintf(source,sizeof(source),"%s.modem.%s",alias,name);
   g_snprintf(destination,sizeof(destination),"%s.%s",alias,
              network?"gain.codec":"mix.tx.lq");
   return rr_audio_route_trunk_pcm_link_active(route_doc,source,
      script?0u:1u,destination,0u);
}
bool rrserver_audio_routing_plan_modem(const char *uuid, const char *name, rr_audio_route_matrix_t *out) {
   if (!out || !uuid || !name) {
      return false;
   }
   /* The modem matrix consumes the same explicitly wired physical I/O
    * state as the rig's PCM executor, never stale rig-local defaults. */
   rrserver_audio_route_t state = rrserver_audio_routing_current_rig(uuid);
   g_mutex_lock(&route_lock);
   if (route_doc) {
      rr_audio_route_document_modem_state(route_doc, uuid, name, &state.aux_to_transport, &state.aux_to_playback);
      state.aux_to_transport=state.aux_to_transport &&
         server_modem_selector_live_locked(uuid,name,true);
      state.aux_to_playback=state.aux_to_playback &&
         server_modem_selector_live_locked(uuid,name,false);
   }
   g_mutex_unlock(&route_lock);
   return rr_audio_route_compile_matrix(&state, out);
}
rrserver_audio_route_t rrserver_audio_routing_current(void) {
   return rrserver_audio_routing_current_rig(NULL);
}
size_t rrserver_audio_routing_control_links(rrserver_vfo_control_link_t *out, size_t capacity) {
   size_t count = 0;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->rig_count; i++) {
      const rr_audio_route_rig_t *rig = &route_doc->rigs[i];
      for (unsigned mode = 0; mode < 2; mode++) {
         const char *source = mode ? rig->mode_source_rig : rig->frequency_source_rig;
         if (!*source) {
            continue;
         }
         if (out && count < capacity) {
            rrserver_vfo_control_link_t *link = &out[count];
            memset(link, 0, sizeof(*link));
            g_strlcpy(link->source_rig, source, sizeof(link->source_rig));
            g_strlcpy(link->destination_rig, rig->uuid, sizeof(link->destination_rig));
            link->mode = mode != 0;
         }
         count++;
      }
   }
   g_mutex_unlock(&route_lock);
   return count;
}
bool rrserver_audio_routing_sdr_mode_source(const char *slice, char *uuid, size_t capacity) {
   if (uuid && capacity) {
      uuid[0] = 0;
   }
   if (!slice || !uuid || !capacity) {
      return false;
   }
   bool present = false;
   g_mutex_lock(&route_lock);
   if (route_doc) {
      for (unsigned i = 0; i < route_doc->sdr_count; i++) {
         const rr_audio_route_sdr_t *entry = &route_doc->sdrs[i];
         if (!strcmp(entry->name, slice) && entry->mode_source_rig[0]) {
            g_strlcpy(uuid, entry->mode_source_rig, capacity);
            present = true;
            break;
         }
      }
   }
   g_mutex_unlock(&route_lock);
   return present;
}
bool rrserver_audio_routing_sdr_frequency_source(const char *slice, char *uuid, size_t capacity) {
   if (uuid && capacity) {
      uuid[0] = 0;
   }
   if (!slice || !uuid || !capacity) {
      return false;
   }
   bool present = false;
   g_mutex_lock(&route_lock);
   if (route_doc) {
      for (unsigned i = 0; i < route_doc->sdr_count; i++) {
         const rr_audio_route_sdr_t *entry = &route_doc->sdrs[i];
         if (!strcmp(entry->name, slice) && entry->frequency_source_rig[0]) {
            g_strlcpy(uuid, entry->frequency_source_rig, capacity);
            present = true;
            break;
         }
      }
   }
   g_mutex_unlock(&route_lock);
   return present;
}
bool rrserver_audio_routing_sdr_edge(const char *slice, unsigned edge) {
   if (!slice || edge >= 3) {
      return false;
   }
   g_mutex_lock(&route_lock);
   bool enabled = rr_audio_route_document_sdr_edge(route_doc, slice, edge);
   g_mutex_unlock(&route_lock);
   return enabled;
}
void rrserver_audio_routing_script_status(const char *rig_uuid, const char *source, bool *network, bool *playback) {
   if (network) {
      *network = false;
   }
   if (playback) {
      *playback = false;
   }
   if (!rig_uuid || !source || !g_str_has_prefix(source, "rrs.")) {
      return;
   }
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->modem_count; i++) {
      const rr_audio_route_modem_t *m = &route_doc->modems[i];
      if (!g_ascii_strcasecmp(m->rig_uuid, rig_uuid) && !strcmp(m->name, source) && !m->inherit_routing) {
         if (network) {
            *network = m->network &&
               server_modem_selector_live_locked(rig_uuid,source,true);
         }
         if (playback) {
            *playback = m->playback &&
               server_modem_selector_live_locked(rig_uuid,source,false);
         }
         break;
      }
   }
   g_mutex_unlock(&route_lock);
}
void rrserver_audio_routing_script_routes(const char *source, rrserver_script_pcm_route_visit_fn visit, void *user) {
   if (!source || !g_str_has_prefix(source, "rrs.") || !visit || strlen(source) >= 96) {
      return;
   }
   /* Copy under the routing lock, then invoke the caller without it.
    * Only EXACT explicitly configured auxiliary source entries qualify.
    * Inherited/default modem routing must never activate a script. */
   char rigs[RR_AUDIO_ROUTE_MAX_MODEMS][64] = {{0}};
   unsigned count = 0;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->modem_count; i++) {
      const rr_audio_route_modem_t *m = &route_doc->modems[i];
      if (strcmp(m->name, source) || m->inherit_routing ||
          !( (m->network && server_modem_selector_live_locked(m->rig_uuid,source,true)) ||
             (m->playback && server_modem_selector_live_locked(m->rig_uuid,source,false)) )) {
         continue;
      }
      if (count < RR_AUDIO_ROUTE_MAX_MODEMS) {
         g_strlcpy(rigs[count++], m->rig_uuid, sizeof(rigs[0]));
      }
   }
   g_mutex_unlock(&route_lock);
   for (unsigned i = 0; i < count; i++) {
      visit(rigs[i], user);
   }
}
/* Live control-side selection: the PCM engine examines each active
 * physical edge before admitting the next buffer. No change to the DSP
 * worker generation or the graph's immutable cable identities. */
bool rrserver_audio_routing_selector_set(const char *trunk_id,
                                         unsigned selected) {
   if(!trunk_id || !*trunk_id) return false;
   bool ok=false;
   g_mutex_lock(&route_lock);
   for(unsigned i=0;route_doc && i<route_doc->trunk_count;i++) {
      rr_audio_route_trunk_t *t=&route_doc->trunks[i];
      if(strcmp(t->id,trunk_id)) continue;
      if(t->switch_mode && !t->switch_cv_source[0] &&
         selected<=t->circuits) {
         t->switch_selected=selected;
         ok=true;
      }
      break;
   }
   g_mutex_unlock(&route_lock);
   return ok;
}
bool rrserver_audio_routing_selector_get(const char *trunk_id,
                                         unsigned *selected) {
   if(!trunk_id || !*trunk_id || !selected) return false;
   bool ok=false;
   g_mutex_lock(&route_lock);
   for(unsigned i=0;route_doc && i<route_doc->trunk_count;i++) {
      const rr_audio_route_trunk_t *t=&route_doc->trunks[i];
      if(strcmp(t->id,trunk_id)) continue;
      if(t->switch_mode) {
         *selected=t->switch_selected;
         ok=true;
      }
      break;
   }
   g_mutex_unlock(&route_lock);
   return ok;
}
static unsigned server_selector_cv_apply(const char *source,
   unsigned source_pin,double volts,bool internal) {
   if(!source || !*source || !isfinite(volts) ||
      volts<0.0 || volts>10.0)return 0u;
   unsigned updated=0;
   g_mutex_lock(&route_lock);
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   /* Scripts cannot impersonate the output of a managed Slew Limiter
    * and bypass its configured ramp. Only the scheduler has that access. */
   if(!internal && server_cv_source_present(route_doc,source,
                                             RR_AUDIO_ROUTE_SLEW_PLUGIN)) {
      g_mutex_unlock(&route_lock);
      return 0;
   }
   if(source_pin==0 && server_cv_values &&
      (server_cv_source_present(route_doc,source,
                                RR_AUDIO_ROUTE_CV_SOURCE_PLUGIN) ||
       (internal && server_cv_source_present(route_doc,source,
                                             RR_AUDIO_ROUTE_SLEW_PLUGIN)))) {
      server_cv_sample_t *sample=g_hash_table_lookup(server_cv_values,source);
      if(!sample) {
         sample=g_new0(server_cv_sample_t,1);
         g_hash_table_replace(server_cv_values,g_strdup(source),sample);
      }
      sample->volts=volts;
      sample->valid=true;
   }
#else
   (void)internal;
#endif
   for(unsigned i=0;route_doc && i<route_doc->trunk_count;i++) {
      const rr_audio_route_trunk_t *t=&route_doc->trunks[i];
      if(!t->switch_mode || !t->switch_cv_source[0] ||
         strcmp(t->switch_cv_source,source) ||
         (t->switch_cv_pin!=source_pin &&
          !(internal && source_pin==0u && t->switch_cv_pin==1u &&
            server_cv_source_present(route_doc,source,
                                      RR_AUDIO_ROUTE_SLEW_PLUGIN))))continue;
      if(rr_audio_route_trunk_select_cv(route_doc,i,volts))
         updated++;
   }
   g_mutex_unlock(&route_lock);
   return updated;
}
bool rrserver_audio_routing_slew_set(const char *id,double rise_ms,
                                    double fall_ms) {
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   if(!id || !*id || !isfinite(rise_ms) || !isfinite(fall_ms) ||
      rise_ms<0. || fall_ms<0. ||
      rise_ms>86400000. || fall_ms>86400000.)return false;
   bool ok=false;
   g_mutex_lock(&route_lock);
   if(server_slew && route_doc)for(unsigned i=0;i<route_doc->addon_count;i++) {
      rr_audio_route_addon_t *node=&route_doc->addons[i];
      if(strcmp(node->id,id) ||
         strcmp(node->plugin_id,RR_AUDIO_ROUTE_SLEW_PLUGIN))continue;
      rrpb_slew_view prior={0};
      rr_audio_route_addon_t staged=*node;
      g_snprintf(staged.state,sizeof(staged.state),"%.17g|%.17g",
                 rise_ms,fall_ms);
      if(!rr_audio_route_slew_config(&staged,NULL,NULL) ||
         !rrpb_slew_graph_get(server_slew,id,&prior))break;
      ok=rrpb_slew_graph_property(server_slew,id,"rise_ms",rise_ms);
      if(ok && !rrpb_slew_graph_property(server_slew,id,"fall_ms",fall_ms)) {
         (void)rrpb_slew_graph_property(server_slew,id,"rise_ms",
                                        prior.config.rise_ms);
         ok=false;
      }
      if(ok) {
         *node=staged;
         ++key_graph_generation;
      }
      break;
   }
   g_mutex_unlock(&route_lock);
   return ok;
#else
   (void)id;(void)rise_ms;(void)fall_ms;
   return false;
#endif
}
unsigned rrserver_audio_routing_selector_cv_emit(const char *source,
                                                 unsigned source_pin,
                                                 double volts) {
   return server_selector_cv_apply(source,source_pin,volts,false);
}
bool rrserver_audio_routing_has_physical_cards(void) {
   g_mutex_lock(&route_lock);
   const bool present = route_doc && (route_doc->capture_count || route_doc->sink_count);
   g_mutex_unlock(&route_lock);
   return present;
}
/* Graph-owned transport policy: a rig can prohibit RTP for both its RX
 * encoder and TX decoder. Old documents and unconfigured rigs allow RTP. */
bool rrserver_audio_routing_rtp_enabled(const char *uuid) {
   if (!uuid || !*uuid) return true;
   bool enabled = true;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->rig_count; ++i) {
      if (!g_ascii_strcasecmp(route_doc->rigs[i].uuid, uuid)) {
         enabled = route_doc->rigs[i].rtp_enabled;
         break;
      }
   }
   g_mutex_unlock(&route_lock);
   return enabled;
}
bool rrserver_audio_routing_tci_iq_connected(const char *uuid) {
   if(!uuid || !*uuid)return false;
   g_mutex_lock(&route_lock);
   const bool connected=route_doc &&
       rr_audio_route_document_tci_iq_connected(route_doc,uuid);
   g_mutex_unlock(&route_lock);
   return connected;
}
bool rrserver_audio_routing_tci_waterfall(const char *uuid) {
   if(!uuid || !*uuid)return false;
   g_mutex_lock(&route_lock);
   const bool connected=route_doc &&
       rr_audio_route_document_tci_waterfall(route_doc,uuid);
   g_mutex_unlock(&route_lock);
   return connected;
}
bool rrserver_audio_routing_tci_rx_channel(const char *uuid,
                                            unsigned channel) {
   if(!uuid || !*uuid || channel>1u)return false;
   g_mutex_lock(&route_lock);
   bool wired=route_doc &&
       rr_audio_route_document_tci_rx_channel(route_doc,uuid,channel);
   g_mutex_unlock(&route_lock);
   return wired;
}
bool rrserver_audio_routing_tci_tx_channel(const char *uuid,
                                            unsigned channel) {
   if(!uuid || !*uuid || channel>1u)return false;
   g_mutex_lock(&route_lock);
   bool wired=route_doc &&
       rr_audio_route_document_tci_tx_channel(route_doc,uuid,channel);
   g_mutex_unlock(&route_lock);
   return wired;
}
bool rrserver_audio_routing_backend_rx_connected(const char *uuid) {
   if (!uuid || !*uuid)
      return false;
   bool connected = false;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->rig_count; i++) {
      const rr_audio_route_rig_t *rig = &route_doc->rigs[i];
      if (!g_ascii_strcasecmp(rig->uuid, uuid)) {
         /* Legacy generic backend PCM must retain its own saved gate.
          * A TCI-only cable never licenses unrelated backend audio. */
         connected = rig->state.capture_to_rx;
         break;
      }
   }
   g_mutex_unlock(&route_lock);
   return connected;
}
/* Resolve the SAME saved terminal names as Remote Routing, without
 * allocating or rebuilding the audio graph on a PCM callback. A/B selectors
 * filter existing physical edges; ordinary trunk pairs remain transparent.
 * The routing lock is held by each caller. */
static bool server_trunk_pcm_live_locked(const char *uuid,
    const char *device, bool capture, unsigned source_channel,
    unsigned target_channel, unsigned capture_pin_base) {
   if (!route_doc) return false;
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   rr_server_rig_t *radio=rig.rigs?
      rr_rig_registry_find_uuid(rig.rigs,uuid):NULL;
   const char *alias=radio?rr_rig_registry_public_alias(rig.rigs,radio):NULL;
#else
   const char *alias=NULL;
#endif
   /* No guessed alias: do not block a legitimate route when the rig is
    * not registered yet. The executor validates hardware separately. */
   if (!alias || !*alias) return true;
   char card[320],rig_block[160];
   g_snprintf(card,sizeof(card),"soundcard:%s",device);
   g_snprintf(rig_block,sizeof(rig_block),"%s.%s",alias,
      capture?"mix.rx.hq":"mix.tx.hq");
   return capture ?
      rr_audio_route_trunk_pcm_link_active(route_doc,card,
           capture_pin_base+source_channel,rig_block,
           target_channel?2u:0u) :
      rr_audio_route_trunk_pcm_link_active(route_doc,rig_block,
           source_channel+1u,card,target_channel);
}
bool rrserver_audio_routing_capture_edge_live(const char *uuid, const char *device,
                                               unsigned rate_hz, unsigned channels, unsigned source_channel, unsigned target_channel,
                                               unsigned gain_percent) {
   if (!uuid || !*uuid || !device || !*device)
      return false;
   bool found = false;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->capture_edge_count; i++) {
      const rr_audio_route_capture_edge_t *edge = &route_doc->capture_edges[i];
      if (edge->capture_index >= route_doc->capture_count)
         continue;
      const rr_audio_route_capture_node_t *card = &route_doc->captures[edge->capture_index];
      if (!g_ascii_strcasecmp(edge->rig_uuid, uuid) &&
          !strcmp(card->name, device) && card->sample_rate_hz == rate_hz &&
          card->channels == channels && edge->source_channel == source_channel &&
          edge->target_channel == target_channel && edge->gain_percent == gain_percent) {
         unsigned base=0;
         if (card->sink_ref && card->sink_ref<=route_doc->sink_count)
            base=route_doc->sinks[card->sink_ref-1u].channels;
         found=server_trunk_pcm_live_locked(uuid,device,true,
                     source_channel,target_channel,base);
         break;
      }
   }
   g_mutex_unlock(&route_lock);
   return found;
}
bool rrserver_audio_routing_sink_edge_live(const char *uuid, const char *device,
                                            unsigned rate_hz, unsigned channels, unsigned source_channel, unsigned sink_channel,
                                            unsigned gain_percent) {
   if (!uuid || !*uuid || !device || !*device)
      return false;
   bool found = false;
   g_mutex_lock(&route_lock);
   for (unsigned i = 0; route_doc && i < route_doc->sink_edge_count; i++) {
      const rr_audio_route_sink_edge_t *edge = &route_doc->sink_edges[i];
      if (edge->sink_index >= route_doc->sink_count)
         continue;
      const rr_audio_route_sink_node_t *card = &route_doc->sinks[edge->sink_index];
      if (!g_ascii_strcasecmp(edge->rig_uuid, uuid) &&
          !strcmp(card->name, device) && card->sample_rate_hz == rate_hz &&
          card->channels == channels && edge->source_channel == source_channel &&
          edge->sink_channel == sink_channel && edge->gain_percent == gain_percent) {
         found=server_trunk_pcm_live_locked(uuid,device,false,
                     source_channel,sink_channel,0u);
         break;
      }
   }
   g_mutex_unlock(&route_lock);
   return found;
}

uint64_t rrserver_audio_routing_generation(void) {
   g_mutex_lock(&route_lock);
   uint64_t generation=key_graph_generation;
   g_mutex_unlock(&route_lock);
   return generation;
}
bool rrserver_audio_routing_sink_snapshot_versioned(
                     rr_audio_route_document_t *out,uint64_t *generation) {
   if(!out)return false;
   g_mutex_lock(&route_lock);
   if(route_doc)*out=*route_doc;
   else rr_audio_route_document_init(out);
   if(generation)*generation=key_graph_generation;
   g_mutex_unlock(&route_lock);
   return true;
}
bool rrserver_audio_routing_sink_snapshot(rr_audio_route_document_t *out) {
   return rrserver_audio_routing_sink_snapshot_versioned(out,NULL);
}
/* Construct the same headless, executable PCM fabric used by the server
 * validator. Make a routing-policy copy under the short route lock, then
 * build and walk the snapshot without holding the lock. No live DSP objects
 * or PTT state are exposed. The caller must validate a rig UUID first. */
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
/* Expose TCI graph pins for an existing radio endpoint only when its
 * admin configuration enables the outgoing backend or incoming listener.
 * This is a visible dormant inventory, never a second TX/PTT authority. */
static bool graph_snapshot_add_tci(rr_server_rig_t *radio,void *user) {
   rr_audio_graph_t *graph=user;
   const char *alias=rr_rig_registry_alias(rig.rigs,radio);
   const char *uuid=rr_server_rig_id(radio);
   if(!alias || !uuid)return false;
   const char *listener=rr_rig_config_get(alias,"tci.listen.url");
   const char *backend=rr_rig_config_get(alias,"backend");
   if((!listener || !*listener) &&
      (!backend || strcmp(backend,"tci")))return false;
   /* Connection status is not inferred from configuration. */
   (void)rr_tci_graph_add_blocks(graph,uuid,false,false,0,0);
   return false;
}
static bool graph_snapshot_add_rig(rr_server_rig_t *radio, void *user) {
   rr_audio_route_document_t *document = user;
   const char *uuid = rr_server_rig_id(radio);
   /* An unconfigured rig inherits the document defaults. A graph snapshot
    * does not register or modify a live backend or grant PTT permissions. */
   return !uuid || !rr_audio_route_document_ensure(document, uuid);
}
#endif
bool rrserver_audio_routing_graph_snapshot_all(rr_audio_graph_snapshot_t *out) {
   if (!out)
      return false;
   rr_audio_route_document_t *document = g_new0(rr_audio_route_document_t, 1);
   if (!document)
      return false;
   g_mutex_lock(&route_lock);
   if (route_doc)
      *document = *route_doc;
   else
      rr_audio_route_document_init(document);
   g_mutex_unlock(&route_lock);
   bool ok = true;
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   if (rig.rigs)
      ok = !rr_rig_registry_foreach(rig.rigs, graph_snapshot_add_rig, document);
#endif
   rr_audio_graph_t *graph = ok ? rr_audio_route_document_pcm_graph(document, 48000) : NULL;
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   if(graph && rig.rigs)
      rr_rig_registry_foreach(rig.rigs,graph_snapshot_add_tci,graph);
#endif
   ok = graph && rr_audio_graph_snapshot(graph, out);
   rr_audio_graph_free(graph);
   g_free(document);
   return ok;
}
bool rrserver_audio_routing_graph_snapshot_rig(const char *rig_uuid, rr_audio_graph_snapshot_t *out) {
   if (!rig_uuid || !*rig_uuid || strlen(rig_uuid) >= 64 || !out) {
      return false;
   }
   rr_audio_route_state_t state = rrserver_audio_routing_current_rig(rig_uuid);
   rr_audio_graph_t *graph = rr_audio_route_fabric_create(&state);
   if (!graph) {
      return false;
   }
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   if(rig.rigs) {
      rr_server_rig_t *radio=rr_rig_registry_find_uuid(rig.rigs,rig_uuid);
      if(radio)graph_snapshot_add_tci(radio,graph);
   }
#endif
   bool ok = rr_audio_graph_snapshot(graph, out);
   rr_audio_graph_free(graph);
   return ok;
}
bool rrserver_audio_routing_graph_origins_rig(const char *rig_uuid, const char *endpoint, unsigned channel_mask, rr_ag_origins_t *out) {
   if (!out || !endpoint || !*endpoint) {
      return false;
   }
   rr_audio_graph_snapshot_t *snap = g_new0(rr_audio_graph_snapshot_t, 1);
   if (!snap) {
      return false;
   }
   bool ok = rrserver_audio_routing_graph_snapshot_rig(rig_uuid, snap) && rr_audio_graph_snapshot_origins(snap, endpoint, channel_mask, out);
   g_free(snap);
   return ok;
}

char *rrserver_audio_routing_snapshot(void) {
   rr_audio_route_document_t *copy = g_new0(rr_audio_route_document_t, 1);
   g_mutex_lock(&route_lock);
   if (route_doc) {
      *copy = *route_doc;
   } else {
      rr_audio_route_document_init(copy);
   }
   g_mutex_unlock(&route_lock);
   char *text = rr_audio_route_document_format(copy);
   g_free(copy);
   return text;
}

bool rrserver_audio_routing_devices_changed(const char *snapshot) {
   if (!snapshot) {
      return false;
   }
   rr_audio_route_document_t *next = g_new0(rr_audio_route_document_t, 1);
   bool valid = rr_audio_route_document_parse(snapshot, next, NULL, 0);
   bool changed = false;
   if (valid) {
      g_mutex_lock(&route_lock);
      /* A graph-owned sink is a physical endpoint. Detect additions,
       * deletions and layout/rate changes as device reconfiguration;
       * dragging a node is only a visual edit. */
      const unsigned old_count = route_doc ? route_doc->sink_count : 0;
      if (old_count != next->sink_count) {
         changed = true;
      } else {
         for (unsigned i = 0; i < next->sink_count; i++) {
            const rr_audio_route_sink_node_t *before = &route_doc->sinks[i];
            const rr_audio_route_sink_node_t *after = &next->sinks[i];
            if (strcmp(before->name, after->name) || before->sample_rate_hz != after->sample_rate_hz || before->channels != after->channels) {
               changed = true;
               break;
            }
         }
      }
      const unsigned previous_edges = route_doc ? route_doc->sink_edge_count : 0;
      if (!changed && previous_edges != next->sink_edge_count) {
         changed = true;
      }
      for (unsigned i = 0; !changed && i < next->sink_edge_count; i++) {
         const rr_audio_route_sink_edge_t *before = &route_doc->sink_edges[i];
         const rr_audio_route_sink_edge_t *after = &next->sink_edges[i];
         if (g_ascii_strcasecmp(before->rig_uuid, after->rig_uuid) || before->source_channel != after->source_channel ||
             before->sink_index != after->sink_index || before->sink_channel != after->sink_channel || before->gain_percent != after->gain_percent) {
            changed = true;
         }
      }
      /* Independent capture cards share the same native endpoint reload
       * lifetime as graph-owned playback. Position edits are purely visual. */
      const unsigned previous_caps = route_doc ? route_doc->capture_count : 0;
      const unsigned previous_cap_edges = route_doc ? route_doc->capture_edge_count : 0;
      if (previous_caps != next->capture_count || previous_cap_edges != next->capture_edge_count) {
         changed = true;
      }
      for (unsigned i = 0; !changed && i < next->capture_count; i++) {
         const rr_audio_route_capture_node_t *a = &route_doc->captures[i];
         const rr_audio_route_capture_node_t *b = &next->captures[i];
         if (strcmp(a->name, b->name) || a->sample_rate_hz != b->sample_rate_hz ||
             a->channels != b->channels || a->generator_configured != b->generator_configured ||
             (a->generator_configured &&
              memcmp(a->generator_params,b->generator_params,sizeof(a->generator_params)))) {
            changed = true;
         }
      }
      for (unsigned i = 0; !changed && i < next->capture_edge_count; i++) {
         const rr_audio_route_capture_edge_t *a = &route_doc->capture_edges[i];
         const rr_audio_route_capture_edge_t *b = &next->capture_edges[i];
         if (a->capture_index != b->capture_index || a->source_channel != b->source_channel || g_ascii_strcasecmp(a->rig_uuid, b->rig_uuid) ||
             a->target_channel != b->target_channel || a->gain_percent != b->gain_percent) {
            changed = true;
         }
      }
      g_mutex_unlock(&route_lock);
   }
   g_free(next);
   return valid && changed;
}
const void *rrserver_audio_routing_process(const void *pcm, size_t bytes, unsigned gain_percent) {
   return rr_audio_route_pcm_gain(pcm, bytes, gain_percent);
}
bool rrserver_audio_routing_import_save(const char *snapshot) {
#ifdef USE_SQLITE
   char validation_error[256]={0};
   if (!snapshot || !*snapshot ||
       !rrserver_audio_routing_document_validate(snapshot,validation_error,sizeof(validation_error))) {
      Log(LOG_WARN,"routing",
          "SrvRouting import rejected: %s; the active graph was not changed. "
          "Check the saved graph format and pin/cable compatibility.",
          !snapshot || !*snapshot ? "snapshot is empty" :
          validation_error[0] ? validation_error : "graph validation failed");
      return false;
   }
   sqlite3 *db=rr_server_config_db();
   if (!db || sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) {
      Log(LOG_WARN,"routing",
          "SrvRouting import not saved: %s%s%s; existing graph is unchanged. "
          "Check database availability, locks and filesystem permissions.",
          db ? "SQLite transaction refused" : "configuration database unavailable",
          db ? ": " : "",db ? sqlite3_errmsg(db) : "");
      return false;
   }
   sqlite3_stmt *st=NULL;
   bool ok=sqlite3_prepare_v2(db,
      "INSERT OR IGNORE INTO server_routing_graphs(name,revision,snapshot,updated_by,updated_at)"
      " VALUES('audio',1,?1,'config-import',strftime('%s','now'))",-1,&st,NULL)==SQLITE_OK;
   if (ok) {
      sqlite3_bind_text(st,1,snapshot,-1,SQLITE_TRANSIENT);
      ok=sqlite3_step(st)==SQLITE_DONE && sqlite3_changes(db)==1;
   }
   sqlite3_finalize(st);
   if (ok) ok=sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK;
   if (!ok) {
      Log(LOG_WARN,"routing",
          "SrvRouting import rolled back: %s; saved graph was not replaced.",
          sqlite3_errmsg(db));
      sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
   } else Log(LOG_INFO,"routing","Imported initial SrvRouting snapshot into configuration database");
   return ok;
#else
   (void)snapshot;
   return false;
#endif
}
rrserver_audio_load_result_t rrserver_audio_routing_load(void) {
   /* First boot is silent. Only an explicitly saved graph contains audio
    * cables; no config switch may generate microphone, TX or codec routes. */
   const char *defaults = rr_audio_route_default();
   rr_audio_route_document_t *initial = g_new0(rr_audio_route_document_t, 1);
   if (!rr_audio_route_document_parse(defaults, initial, NULL, 0)) {
      Log(LOG_CRIT,"routing","Builtin default SrvRouting graph failed to parse; audio routing unavailable");
      g_free(initial);
      return RR_SRV_AUDIO_ROUTE_INVALID;
   }
   char *snapshot = rr_audio_route_document_format(initial);
   g_free(initial);
   if (!snapshot) {
      Log(LOG_CRIT,"routing","Cannot serialize default SrvRouting graph; audio routing unavailable");
      return RR_SRV_AUDIO_ROUTE_INVALID;
   }
   bool applied = rrserver_audio_routing_apply(snapshot);
   g_free(snapshot);
   if (!applied) {
      Log(LOG_CRIT,"routing","Cannot apply default SrvRouting graph; audio routing unavailable");
      return RR_SRV_AUDIO_ROUTE_INVALID;
   }
   /* File snapshots are evaluated before any optional SQLite revision.
    * In file-only mode they are authoritative; with dynamic config a saved
    * admin graph may override them. No write-back into the source file. */
#ifndef RR_AUDIO_ROUTING_STANDALONE_TEST
   const char *file_path = cfg_get("audio.routing.file");
   if (file_path && *file_path) {
      gchar *contents = NULL;
      gsize size = 0;
      GError *file_error=NULL;
      const bool read_ok = g_file_get_contents(file_path, &contents, &size, &file_error);
      bool valid = read_ok && size > 0 && rrserver_audio_routing_apply(contents);
      if (!valid) Log(LOG_WARN,"routing","SrvRouting file '%s' rejected: %s",
                      file_path,file_error ? file_error->message :
                      !read_ok ? "read failed" : !size ? "file is empty" : "invalid or inapplicable graph");
      g_clear_error(&file_error);
      g_free(contents);
      if (!valid) {
         return RR_SRV_AUDIO_ROUTE_INVALID;
      }
   }
#endif
#ifdef USE_SQLITE
   /* The selected configuration SQLite handle is persistent in UI-first
    * mode and in-memory when core.dynamic-config=false. Either way the
    * file graph has already initialized the effective runtime state. */
   sqlite3 *configdb = rr_server_config_db();
   if (!configdb) {
      Log(LOG_WARN,"routing",
          "SrvRouting SQLite configuration database unavailable; using disconnected/default graph. "
          "Check configuration database path and filesystem permissions.");
      return RR_SRV_AUDIO_ROUTE_DB_ERROR;
   }
   if (sqlite3_exec(configdb,
                    "CREATE TABLE IF NOT EXISTS server_routing_graphs("
                    "name TEXT PRIMARY KEY, revision INTEGER NOT NULL,"
                    "snapshot TEXT NOT NULL, updated_by TEXT NOT NULL,"
                    "updated_at INTEGER NOT NULL)",
                    NULL, NULL, NULL) != SQLITE_OK) {
      Log(LOG_WARN,"routing",
          "Cannot initialize server_routing_graphs SQLite table: %s; existing runtime graph retained.",
          sqlite3_errmsg(configdb));
      return RR_SRV_AUDIO_ROUTE_DB_ERROR;
   }
   if (sqlite3_exec(configdb,
                    "CREATE TABLE IF NOT EXISTS server_audio_cards("
                    "card_name TEXT PRIMARY KEY, selected INTEGER NOT NULL,"
                    "profile TEXT NOT NULL)",
                    NULL, NULL, NULL) != SQLITE_OK) {
      Log(LOG_WARN,"routing",
          "Cannot initialize server_audio_cards SQLite table: %s; physical card selections not loaded.",
          sqlite3_errmsg(configdb));
      return RR_SRV_AUDIO_ROUTE_DB_ERROR;
   }
   sqlite3_stmt *card_query = NULL;
   if (sqlite3_prepare_v2(configdb, "SELECT card_name,selected,profile FROM server_audio_cards", -1, &card_query, NULL) != SQLITE_OK) {
      Log(LOG_WARN,"routing","Cannot query saved physical cards: %s",sqlite3_errmsg(configdb));
      sqlite3_finalize(card_query);
      return RR_SRV_AUDIO_ROUTE_DB_ERROR;
   }
   int card_step;
   while ((card_step = sqlite3_step(card_query)) == SQLITE_ROW) {
      const char *name = (const char *)sqlite3_column_text(card_query, 0);
      bool enabled = sqlite3_column_int(card_query, 1) != 0;
      const char *profile = (const char *)sqlite3_column_text(card_query, 2);
      if (server_card_name_valid(name) && server_profile_valid(profile)) {
         g_mutex_lock(&route_lock);
         server_card_cache_set(name, enabled, profile);
         g_mutex_unlock(&route_lock);
      }
   }
   sqlite3_finalize(card_query);
   if (card_step != SQLITE_DONE) {
      Log(LOG_WARN,"routing","Failed reading saved physical cards: %s",sqlite3_errmsg(configdb));
      return RR_SRV_AUDIO_ROUTE_DB_ERROR;
   }
   sqlite3_stmt *statement = NULL;
   if (sqlite3_prepare_v2(configdb, "SELECT snapshot FROM server_routing_graphs WHERE name='audio'", -1, &statement, NULL) != SQLITE_OK) {
      Log(LOG_WARN,"routing","Cannot query saved SrvRouting snapshot: %s",sqlite3_errmsg(configdb));
      sqlite3_finalize(statement);
      return RR_SRV_AUDIO_ROUTE_DB_ERROR;
   }
   int step = sqlite3_step(statement);
   rrserver_audio_load_result_t result = RR_SRV_AUDIO_ROUTE_DEFAULT;
   if (step == SQLITE_ROW) {
      Log(LOG_INFO,"routing","Loading saved SrvRouting graph from configuration database");
      char *value = g_strdup((const char *)sqlite3_column_text(statement, 0));
      sqlite3_finalize(statement);
      statement = NULL; /* Release the SELECT before any schema-reset UPDATE. */
      result = value && rrserver_audio_routing_apply(value) ? RR_SRV_AUDIO_ROUTE_SAVED : RR_SRV_AUDIO_ROUTE_INVALID;
      if (result == RR_SRV_AUDIO_ROUTE_INVALID && !value)
         Log(LOG_WARN,"routing",
             "Saved SrvRouting snapshot is NULL or could not be copied; disconnected/default graph retained.");
      if (result == RR_SRV_AUDIO_ROUTE_INVALID && value) {
         rr_audio_route_document_t *diagnostic=g_new0(rr_audio_route_document_t,1);
         char reason[256]={0};
         (void)rr_audio_route_document_parse(value,diagnostic,reason,sizeof(reason));
         Log(LOG_WARN,"routing","Saved SrvRouting graph rejected on startup: %s; runtime is using defaults; original saved document retained",
             reason[0]?reason:"runtime audio route validation failed");
         g_free(diagnostic);
      }
      g_free(value);
   } else if (step != SQLITE_DONE) {
      Log(LOG_WARN,"routing","Cannot read saved SrvRouting graph: %s",sqlite3_errmsg(configdb));
      result = RR_SRV_AUDIO_ROUTE_DB_ERROR;
   }
   sqlite3_finalize(statement);
   if (result == RR_SRV_AUDIO_ROUTE_DEFAULT)
      Log(LOG_INFO,"routing","SrvRouting initialized with disconnected default graph (no auto-plumbing)");
   else if (result == RR_SRV_AUDIO_ROUTE_SAVED)
      Log(LOG_INFO,"routing","SrvRouting saved graph applied successfully");
   return result;
#else
   return RR_SRV_AUDIO_ROUTE_DEFAULT;
#endif
}
