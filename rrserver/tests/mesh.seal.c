/* SPDX-License-Identifier: GPL-2.0-only */
#include "../mesh.seal.h"
#include <assert.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
   uint8_t alice_private[32],alice_public[32],bob_private[32],bob_public[32];
   uint8_t derived[32],blob[RR_MESH_SEAL_OVERHEAD+RR_MESH_SEAL_MAX_PLAIN];
   uint8_t result[RR_MESH_SEAL_MAX_PLAIN],tampered[sizeof(blob)];
   size_t sealed=0,opened=0;
   const char aad[]="rpc|origin=alice|dest=bob|topic=user.rpc.request|id=123";
   const char wrong_aad[]="rpc|origin=alice|dest=eve|topic=user.rpc.request|id=123";
   const char payload[]="secret configuration value";
   assert(rr_mesh_seal_generate_keypair(alice_private,alice_public));
   assert(rr_mesh_seal_generate_keypair(bob_private,bob_public));
   assert(rr_mesh_seal_public_key(bob_private,derived));
   assert(!memcmp(bob_public,derived,32));
   assert(rr_mesh_seal_encrypt(bob_public,aad,sizeof(aad)-1,
                              payload,sizeof(payload)-1,
                              blob,sizeof(blob),&sealed));
   assert(sealed==RR_MESH_SEAL_OVERHEAD+sizeof(payload)-1);
   assert(rr_mesh_seal_decrypt(bob_private,aad,sizeof(aad)-1,
                              blob,sealed,result,sizeof(result),&opened));
   assert(opened==sizeof(payload)-1);
   assert(!memcmp(result,payload,opened));
   /* The source signing identity and context MUST remain bound by caller AAD. */
   assert(!rr_mesh_seal_decrypt(alice_private,aad,sizeof(aad)-1,
                               blob,sealed,result,sizeof(result),&opened));
   assert(!rr_mesh_seal_decrypt(bob_private,wrong_aad,sizeof(wrong_aad)-1,
                               blob,sealed,result,sizeof(result),&opened));
   assert(!rr_mesh_seal_encrypt(bob_public,NULL,0,
                                payload,sizeof(payload)-1,
                                blob,sizeof(blob),&opened));
   assert(!rr_mesh_seal_encrypt(bob_public,aad,sizeof(aad)-1,
                                payload,RR_MESH_SEAL_MAX_PLAIN+1,
                                blob,sizeof(blob),&opened));
   assert(!rr_mesh_seal_decrypt(bob_private,aad,sizeof(aad)-1,
                                blob,RR_MESH_SEAL_OVERHEAD-1,
                                result,sizeof(result),&opened));
   assert(!rr_mesh_seal_decrypt(bob_private,aad,sizeof(aad)-1,
                                blob,sealed,result,3,&opened));
   assert(!rr_mesh_seal_decrypt(bob_private,aad,sizeof(aad)-1,
                                blob,sealed,result,sizeof(result),&opened));
   /* A failed open must not report a plaintext length. */
   assert(opened==0);
   /* Regenerate a valid envelope; mutate every authenticated component. */
   assert(rr_mesh_seal_encrypt(bob_public,aad,sizeof(aad)-1,
                              payload,sizeof(payload)-1,
                              blob,sizeof(blob),&sealed));
   const unsigned indexes[]={0,4,35,36,67,68,79,80,95,96};
   for(size_t i=0;i<sizeof(indexes)/sizeof(indexes[0]);i++) {
      memcpy(tampered,blob,sealed);
      tampered[indexes[i]]^=0x01;
      assert(!rr_mesh_seal_decrypt(bob_private,aad,sizeof(aad)-1,
                                   tampered,sealed,result,sizeof(result),
                                   &opened));
      assert(opened==0);
   }
   assert(rr_mesh_seal_encrypt(bob_public,aad,sizeof(aad)-1,NULL,0,
                              blob,sizeof(blob),&sealed));
   assert(sealed==RR_MESH_SEAL_OVERHEAD);
   assert(rr_mesh_seal_decrypt(bob_private,aad,sizeof(aad)-1,
                              blob,sealed,result,sizeof(result),&opened));
   assert(opened==0);
   puts("mesh sealed control primitive: OK");
   return 0;
}
