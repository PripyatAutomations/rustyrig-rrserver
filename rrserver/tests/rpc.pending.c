/* SPDX-License-Identifier: GPL-2.0-only */
#include "../rpc.pending.h"
#include <librustyrig/rpc.message.h>
#include <assert.h>
#include <string.h>

static unsigned timed_out;
static void expired(const char *correlation,const char *peer,
                    const char *client,void *unused) {
   (void)unused;
   assert(!strcmp(peer,"12345678-1234-4234-9234-123456789abc"));
   if(!strcmp(correlation,"cccccccc-cccc-4ccc-8ccc-cccccccccccc")) {
      assert(!strcmp(client,"rpc.client"));
      /* A script callback may immediately enqueue the next operation.
       * Expiry must have detached the completed slot before this happens. */
      assert(rrserver_rpc_pending_count()==1);
      assert(rrserver_rpc_pending_add_for_client(
         "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee",peer,"rpc.client",9000));
   } else {
      assert(!strcmp(correlation,"dddddddd-dddd-4ddd-8ddd-dddddddddddd"));
      assert(!*client);
   }
   timed_out++;
}
static unsigned same_deadline_calls;
static void same_deadline(const char *id,const char *peer,
                          const char *client,void *unused) {
   (void)client;(void)unused;
   assert(!strcmp(peer,"12345678-1234-4234-9234-123456789abc"));
   assert(!strcmp(id,"11111111-1111-4111-8111-111111111111"));
   same_deadline_calls++;
   /* Deliberately enqueue an already-expired request from a callback:
    * this sweep must not invoke the callback for the new entry. */
   assert(rrserver_rpc_pending_add(
      "22222222-2222-4222-8222-222222222222",peer,5000));
}
int main(void) {
   const char *peer="12345678-1234-4234-9234-123456789abc";
   const char *another="aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
   const char *id="bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
   rrserver_rpc_pending_clear();

   bool retry=true;
   assert(rrserver_rpc_request_admit_ex(peer,id,2000,1000,&retry));
   assert(!retry);
   rrserver_rpc_stats_t stats={0};
   rrserver_rpc_stats_snapshot(&stats);
   assert(stats.inbound_accepted==1 && stats.inbound_rejected==0);

   /* Authenticated retry of the same operation reaches the service's
    * request/reply cache; it cannot consume another admission slot. */
   assert(rrserver_rpc_request_admit_ex(peer,id,2000,1001,&retry));
   assert(retry);
   /* Case changes in authenticated origin cannot evade deduplication. */
   assert(rrserver_rpc_request_admit_ex(
      "12345678-1234-4234-9234-123456789ABC",id,2000,1001,&retry));
   assert(retry);
   rrserver_rpc_stats_snapshot(&stats);
   assert(stats.inbound_accepted==1 && stats.inbound_rejected==0);

   /* Expiry changes with a reused correlation ID are not a retry. */
   assert(!rrserver_rpc_request_admit_ex(peer,id,2100,1001,&retry));
   assert(!retry);
   rrserver_rpc_stats_snapshot(&stats);
   assert(stats.inbound_rejected==1);

   /* The authenticated origin participates in the key. */
   assert(rrserver_rpc_request_admit_ex(another,id,2000,1001,&retry));
   assert(!retry);
   rrserver_rpc_stats_snapshot(&stats);
   assert(stats.inbound_accepted==2);

   assert(!rrserver_rpc_request_admit(peer,id,2000,2000));
   assert(!rrserver_rpc_request_admit(peer,id,62002,1000));
   assert(rrserver_rpc_request_admit(peer,id,5000,2001));
   rrserver_rpc_stats_snapshot(&stats);
   assert(stats.inbound_accepted==3);
   rrserver_rpc_pending_clear();
   assert(rrserver_rpc_pending_add_for_client(
      "cccccccc-cccc-4ccc-8ccc-cccccccccccc",peer,"rpc.client",3000));
   assert(rrserver_rpc_pending_add(
      "dddddddd-dddd-4ddd-8ddd-dddddddddddd",peer,4000));
   assert(!rrserver_rpc_pending_expire_clients(2999,expired,NULL));
   assert(rrserver_rpc_pending_expire_clients(3000,expired,NULL)==1);
   assert(timed_out==1 && rrserver_rpc_pending_count()==1);
   assert(rrserver_rpc_pending_expire_clients(4000,expired,NULL)==1);
   assert(timed_out==2 && rrserver_rpc_pending_count()==1);
   assert(!rrserver_rpc_pending_expire_clients(4001,expired,NULL));
   assert(rrserver_rpc_pending_remove("eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee"));
   assert(!rrserver_rpc_pending_count());
   rrserver_rpc_stats_snapshot(&stats);
   assert(stats.outbound_expired==2);
   rrserver_rpc_pending_clear();
   assert(rrserver_rpc_pending_add(
      "11111111-1111-4111-8111-111111111111",peer,5000));
   assert(rrserver_rpc_pending_expire_clients(5000,same_deadline,NULL)==1);
   assert(same_deadline_calls==1 && rrserver_rpc_pending_count()==1);
   /* The newly submitted entry is handled by the next sweep, not the
    * current callback. No unbounded loop or duplicate notification. */
   assert(rrserver_rpc_pending_expire_clients(5000,NULL,NULL)==1);
   assert(!rrserver_rpc_pending_count());
   /* A failed outbound enqueue is removed immediately; it must never
    * generate a timeout or accept a late response. */
   assert(rrserver_rpc_pending_add_for_client(
      "33333333-3333-4333-8333-333333333333",peer,"rpc.client",7000));
   assert(rrserver_rpc_pending_remove("33333333-3333-4333-8333-333333333333"));
   assert(!rrserver_rpc_pending_remove("33333333-3333-4333-8333-333333333333"));
   assert(rrserver_rpc_pending_expire_clients(7000,NULL,NULL)==0);
   rrserver_rpc_pending_clear();
   /* Signed but plaintext responses cannot complete confidential RPCs. */
   const char *secure_id="44444444-4444-4444-8444-444444444444";
   rr_rpc_message_t response={.reply=true,.expires_utc_ms=12000};
   strcpy(response.correlation,secure_id);
   strcpy(response.method,"ok");
   strcpy(response.body,"test");
   char wire[RR_RPC_MAX_WIRE+1]={0};
   assert(rr_rpc_message_encode(&response,wire));
   assert(rrserver_rpc_pending_add_for_client_ex(
      secure_id,peer,"rpc.client",12000,true));
   assert(!rrserver_rpc_pending_accept_for_client_ex(
      peer,"rpc.client",wire,strlen(wire),10000,false));
   assert(rrserver_rpc_pending_count()==1);
   assert(rrserver_rpc_pending_accept_for_client_ex(
      peer,"rpc.client",wire,strlen(wire),10000,true));
   assert(!rrserver_rpc_pending_count());
   assert(rrserver_rpc_request_admit(peer,secure_id,12000,10000));
   assert(rrserver_rpc_request_mark_secure(peer,secure_id,true));
   assert(rrserver_rpc_request_is_secure(peer,secure_id));
   bool must_encrypt=false;
   assert(rrserver_rpc_request_security(peer,secure_id,10001,&must_encrypt));
   assert(must_encrypt);
   assert(!rrserver_rpc_request_security(peer,secure_id,12000,&must_encrypt));
   assert(!must_encrypt);
   assert(!rrserver_rpc_request_security(peer,
      "55555555-5555-4555-8555-555555555555",10001,&must_encrypt));
   assert(!must_encrypt);
   assert(!rrserver_rpc_request_mark_secure(peer,secure_id,false));
   assert(rrserver_rpc_request_admit(peer,secure_id,12000,10001));
   assert(rrserver_rpc_request_mark_secure(peer,secure_id,true));
   const char *plain_id="66666666-6666-4666-8666-666666666666";
   assert(rrserver_rpc_request_admit(peer,plain_id,13000,10000));
   assert(!rrserver_rpc_request_security(peer,plain_id,10001,&must_encrypt));
   assert(rrserver_rpc_request_mark_secure(peer,plain_id,false));
   assert(rrserver_rpc_request_security(peer,plain_id,10001,&must_encrypt));
   assert(!must_encrypt);
   rrserver_rpc_pending_clear();
   return 0;
}
