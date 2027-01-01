// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/resource.election.h>
#include <glib.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
int64_t rr_resource_candidate_rank(const rr_resource_candidate *c,bool allow_metered) {
   if(!c || !c->node_uuid || !*c->node_uuid || !c->authoritative ||
      (c->metered && !allow_metered) || c->priority>100)return -1;
   /* Unknown capacity is less desirable than known modest connectivity.
    * Prioritize cost first: a metered host is always a last resort. */
   uint32_t dl=MIN(c->download_kbps,1000000u);
   uint32_t ul=MIN(c->upload_kbps,1000000u);
   uint32_t bottleneck=MIN(dl,ul);
   return (c->metered?0LL:100000000000LL)
       + (int64_t)bottleneck*100000LL
       + (int64_t)ul*10
       + c->priority;
}
uint32_t rr_resource_fetch_jitter(const char *uuid,const char *resource,
                                   uint64_t round,uint32_t window) {
   if(!uuid || !*uuid || !resource || !*resource || !window)return 0;
   /* Use a stable checksum rather than random GLib state, so all mesh
    * participants can reproduce the same retry schedule. */
   gchar *key=g_strdup_printf("%s|%s|%" G_GUINT64_FORMAT,
                              uuid,resource,(guint64)round);
   gchar *sha=g_compute_checksum_for_string(G_CHECKSUM_SHA256,key,-1);
   g_free(key);
   guint64 hash=0;
   for(unsigned i=0;i<16 && sha && sha[i];i++) {
      char c=sha[i];
      unsigned v=(c>='0' && c<='9')?(unsigned)(c-'0'):
                 (c>='a' && c<='f')?(unsigned)(c-'a'+10):0;
      hash=(hash<<4)|v;
   }
   g_free(sha);
   return (uint32_t)(hash%((uint64_t)window+1u));
}
int rr_resource_choose(const rr_resource_candidate *nodes,size_t count,
                       bool allow_metered,const char *resource,
                       uint64_t round) {
   if(!nodes || !resource || !*resource)return -1;
   int winner=-1;
   int64_t best=-1;
   uint32_t jitter=UINT32_MAX;
   const char *id=NULL;
   for(size_t i=0;i<count && i<1024;i++) {
      const rr_resource_candidate *c=&nodes[i];
      int64_t rank=rr_resource_candidate_rank(c,allow_metered);
      if(rank<0)continue;
      uint32_t delay=rr_resource_fetch_jitter(c->node_uuid,resource,round,600);
      if(rank>best || (rank==best && (delay<jitter ||
          (delay==jitter && (!id || strcmp(c->node_uuid,id)<0))))) {
         best=rank;jitter=delay;id=c->node_uuid;winner=(int)i;
      }
   }
   return winner;
}
