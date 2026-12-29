/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../mesh.seal.h"
#include <assert.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <glib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>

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
   char directory[]="/tmp/rrmesh-seal-XXXXXX";
   assert(mkdtemp(directory));
   assert(rr_mesh_seal_identity_init(directory));
   uint8_t stored[32],loaded[32];
   assert(rr_mesh_seal_identity_public(stored));
   const char *pub_b64=rr_mesh_seal_identity_public_base64();
   assert(pub_b64 && strlen(pub_b64)==44);
   assert(rr_mesh_seal_encrypt(stored,aad,sizeof(aad)-1,
                              payload,sizeof(payload)-1,
                              blob,sizeof(blob),&sealed));
   assert(rr_mesh_seal_identity_decrypt(aad,sizeof(aad)-1,blob,sealed,
                                        result,sizeof(result),&opened));
   assert(opened==sizeof(payload)-1 && !memcmp(result,payload,opened));
   rr_mesh_seal_identity_fini();
   assert(!rr_mesh_seal_identity_public(loaded));
   assert(rr_mesh_seal_identity_init(directory));
   assert(rr_mesh_seal_identity_public(loaded));
   assert(!memcmp(stored,loaded,32));
   rr_mesh_seal_identity_fini();
   gchar *path=g_build_filename(directory,"server-x25519.key",NULL);
   assert(path && chmod(path,0644)==0);
   assert(!rr_mesh_seal_identity_init(directory)); /* refuse exposed private key */
   assert(chmod(path,0600)==0);
   unlink(path);
   rmdir(directory);
   g_free(path);
   puts("mesh sealed control primitive: OK");
   return 0;
}
