/* SPDX-License-Identifier: GPL-2.0-only */
#include "../../rrserver/rpc.pending.h"
#include <librustyrig/rpc.message.h>
#include <assert.h>
#include <string.h>
static unsigned timed_out;
static void expired(const char *id,const char *peer,void *user) {
   (void)user;
   assert(id && peer);timed_out++;
}
int main(void) {
   const char *peer="12345678-1234-4234-9234-123456789abc";
   const char *other="aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
   const char *id="bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
   rr_rpc_message_t m={.reply=true,.expires_utc_ms=2000,
      .correlation="bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
      .method="ok",.body="done"};
   char wire[RR_RPC_MAX_WIRE+1];
   assert(rr_rpc_message_encode(&m,wire));
   assert(rrserver_rpc_pending_add(id,peer,2000));
   assert(!rrserver_rpc_pending_add(id,peer,2000));
   assert(!rrserver_rpc_pending_accept(other,wire,strlen(wire),1000));
   assert(!rrserver_rpc_pending_accept(peer,wire,strlen(wire),2000));
   assert(rrserver_rpc_pending_count()==1);
   assert(rrserver_rpc_pending_accept(peer,wire,strlen(wire),1000));
   assert(!rrserver_rpc_pending_accept(peer,wire,strlen(wire),1000));
   assert(!rrserver_rpc_pending_count());
   assert(rrserver_rpc_pending_add_for_client(id,peer,"rpc.client.one",2000));
   assert(!rrserver_rpc_pending_accept(peer,wire,strlen(wire),1000));
   assert(!rrserver_rpc_pending_accept_for_client(peer,"rpc.client.two",
      wire,strlen(wire),1000));
   assert(!rrserver_rpc_pending_accept_for_client(other,"rpc.client.one",
      wire,strlen(wire),1000));
   assert(rrserver_rpc_pending_count()==1);
   assert(rrserver_rpc_pending_accept_for_client(peer,"rpc.client.one",
      wire,strlen(wire),1000));
   assert(!rrserver_rpc_pending_count());
   assert(rrserver_rpc_pending_add(id,peer,2000));
   assert(rrserver_rpc_pending_expire(1999,expired,NULL)==0);
   assert(rrserver_rpc_pending_expire(2000,expired,NULL)==1);
   assert(timed_out==1 && !rrserver_rpc_pending_count());
   assert(!rrserver_rpc_pending_remove(id));
   /* A graph enqueue failure is distinct from cancellation and timeout. */
   rrserver_rpc_stats_t before={0},after={0};
   rrserver_rpc_stats_snapshot(&before);
   assert(rrserver_rpc_pending_add_for_client(id,peer,"rpc.client.one",3000));
   assert(rrserver_rpc_pending_mark_send_failed(id));
   assert(!rrserver_rpc_pending_mark_send_failed(id));
   assert(rrserver_rpc_pending_count()==0);
   rrserver_rpc_stats_snapshot(&after);
   assert(after.outbound_send_failed==before.outbound_send_failed+1);
   assert(after.outbound_expired==before.outbound_expired);
   assert(after.pending==0);
   assert(rrserver_rpc_pending_add(id,peer,3000));
   assert(rrserver_rpc_pending_remove(id));
   rrserver_rpc_stats_snapshot(&before);
   assert(before.outbound_send_failed==after.outbound_send_failed);
   assert(rrserver_rpc_request_admit(peer,id,2000,1000));
   assert(!rrserver_rpc_request_admit(peer,id,2000,1000));
   assert(rrserver_rpc_request_admit(other,id,2000,1000));
   assert(!rrserver_rpc_request_admit(peer,id,62001,1000));
   assert(rrserver_rpc_request_admit(peer,id,3000,2000));
   rrserver_rpc_pending_clear();
   assert(rrserver_rpc_request_admit(peer,id,2000,1000));
   rrserver_rpc_pending_clear();
   return 0;
}
