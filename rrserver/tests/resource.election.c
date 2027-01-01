// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/resource.election.h>
#include <assert.h>
#include <stdio.h>
int main(void) {
   rr_resource_candidate nodes[]={
      {"11111111-1111-4111-8111-111111111111",true,false,50000,10000,50},
      {"22222222-2222-4222-8222-222222222222",true,true,200000,50000,50},
      {"33333333-3333-4333-8333-333333333333",false,false,200000,200000,100},
      {"44444444-4444-4444-8444-444444444444",true,false,10000,4000,70}
   };
   assert(rr_resource_choose(nodes,4,false,"ionosonde",123)==0);
   assert(rr_resource_choose(nodes,4,true,"ionosonde",123)==0);
   nodes[0].authoritative=false;
   nodes[3].authoritative=false;
   assert(rr_resource_choose(nodes,4,false,"ionosonde",123)==-1);
   assert(rr_resource_choose(nodes,4,true,"ionosonde",123)==1);
   unsigned a=rr_resource_fetch_jitter(nodes[0].node_uuid,"ionosonde",123,300);
   assert(a<=300);
   assert(a==rr_resource_fetch_jitter(nodes[0].node_uuid,"ionosonde",123,300));
   assert(rr_resource_fetch_jitter(nodes[0].node_uuid,"ionosonde",123,0)==0);
   puts("resource-election: PASS");
   return 0;
}
