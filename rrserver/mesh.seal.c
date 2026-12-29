#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* SPDX-License-Identifier: GPL-2.0-only
 * Encryption is separate from the signed mesh transport. This primitive
 * cannot be enabled without signed key discovery and destination admission. */
#include "mesh.seal.h"
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <string.h>
#include <limits.h>

#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>

static uint8_t local_private[32],local_public[32];
static char *local_public_b64;
void rr_mesh_seal_identity_fini(void) {
   OPENSSL_cleanse(local_private,sizeof(local_private));
   memset(local_public,0,sizeof(local_public));
   g_clear_pointer(&local_public_b64,g_free);
}
const char *rr_mesh_seal_identity_public_base64(void) {
   return local_public_b64;
}
bool rr_mesh_seal_identity_public(uint8_t pub[32]) {
   if(!pub || !local_public_b64)return false;
   memcpy(pub,local_public,32);
   return true;
}
bool rr_mesh_seal_identity_decrypt(const void *aad,size_t aad_len,
                                  const uint8_t *sealed,size_t sealed_len,
                                  uint8_t *plain,size_t cap,size_t *written) {
   if(!local_public_b64)return false;
   return rr_mesh_seal_decrypt(local_private,aad,aad_len,sealed,sealed_len,
                               plain,cap,written);
}
static bool exact_io(int fd,uint8_t *data,size_t n,bool write_data) {
   size_t done=0;
   while(done<n) {
      ssize_t rc=write_data?write(fd,data+done,n-done):
                            read(fd,data+done,n-done);
      if(rc<0 && errno==EINTR)continue;
      if(rc<=0)return false;
      done+=(size_t)rc;
   }
   return true;
}
bool rr_mesh_seal_identity_init(const char *dir) {
   if(local_public_b64)return true;
   if(!dir || !*dir)return false;
   struct stat st;
   if(lstat(dir,&st) || !S_ISDIR(st.st_mode) ||
      st.st_uid!=geteuid() || (st.st_mode & 0077))return false;
   char *path=g_build_filename(dir,"server-x25519.key",NULL);
   if(!path)return false;
   bool exists=lstat(path,&st)==0;
   if((exists && (!S_ISREG(st.st_mode) || st.st_uid!=geteuid() ||
                  (st.st_mode & 0077) || st.st_size!=32)) ||
      (!exists && errno!=ENOENT)) {
      g_free(path);
      return false;
   }
   uint8_t priv[32]={0},pub[32]={0};
   bool ok=false;
   if(exists) {
      int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
      if(fd>=0) {
         struct stat opened;
         ok=!fstat(fd,&opened) && S_ISREG(opened.st_mode) &&
            opened.st_uid==geteuid() && !(opened.st_mode & 0077) &&
            opened.st_size==32 && exact_io(fd,priv,32,false);
         close(fd);
      }
      if(ok)ok=rr_mesh_seal_public_key(priv,pub);
   } else if(rr_mesh_seal_generate_keypair(priv,pub)) {
      char *tmp=g_strdup_printf("%s.tmp.%ld",path,(long)getpid());
      if(tmp) {
         int fd=open(tmp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
         if(fd>=0) {
            ok=exact_io(fd,priv,32,true) && fsync(fd)==0;
            if(close(fd))ok=false;
            if(ok)ok=link(tmp,path)==0;
            if(ok) {
               int dfd=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
               ok=dfd>=0 && fsync(dfd)==0;
               if(dfd>=0)close(dfd);
            }
         }
         unlink(tmp);
         g_free(tmp);
      }
   }
   if(ok) {
      char *encoded=g_base64_encode(pub,32);
      if(encoded) {
         memcpy(local_private,priv,32);
         memcpy(local_public,pub,32);
         local_public_b64=encoded;
      } else ok=false;
   }
   OPENSSL_cleanse(priv,sizeof(priv));
   memset(pub,0,sizeof(pub));
   g_free(path);
   return ok;
}

enum { PUB_OFF=4, SALT_OFF=36, NONCE_OFF=68, TAG_OFF=80, DATA_OFF=96 };
static const uint8_t protocol_info[]="RustyRig mesh sealed control v1";

static bool x25519_shared(EVP_PKEY *own,const uint8_t peer_pub[32],
                           uint8_t secret[32]) {
   EVP_PKEY *peer=EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519,NULL,
                                               peer_pub,32);
   EVP_PKEY_CTX *ctx=own && peer?EVP_PKEY_CTX_new(own,NULL):NULL;
   size_t n=32;
   bool ok=ctx && EVP_PKEY_derive_init(ctx)>0 &&
      EVP_PKEY_derive_set_peer(ctx,peer)>0 &&
      EVP_PKEY_derive(ctx,secret,&n)>0 && n==32;
   EVP_PKEY_CTX_free(ctx);
   EVP_PKEY_free(peer);
   if(!ok)OPENSSL_cleanse(secret,32);
   return ok;
}
static bool derive_key(const uint8_t shared[32],const uint8_t salt[32],
                       uint8_t key[32]) {
   EVP_PKEY_CTX *ctx=EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF,NULL);
   size_t size=32;
   bool ok=ctx && EVP_PKEY_derive_init(ctx)>0 &&
      EVP_PKEY_CTX_set_hkdf_md(ctx,EVP_sha256())>0 &&
      EVP_PKEY_CTX_set1_hkdf_salt(ctx,salt,32)>0 &&
      EVP_PKEY_CTX_set1_hkdf_key(ctx,shared,32)>0 &&
      EVP_PKEY_CTX_add1_hkdf_info(ctx,protocol_info,
                                 sizeof(protocol_info)-1)>0 &&
      EVP_PKEY_derive(ctx,key,&size)>0 && size==32;
   EVP_PKEY_CTX_free(ctx);
   if(!ok)OPENSSL_cleanse(key,32);
   return ok;
}
bool rr_mesh_seal_generate_keypair(uint8_t priv[32],uint8_t pub[32]) {
   if(!priv || !pub)return false;
   EVP_PKEY_CTX *ctx=EVP_PKEY_CTX_new_id(EVP_PKEY_X25519,NULL);
   EVP_PKEY *key=NULL;
   size_t npriv=32,npub=32;
   bool ok=ctx && EVP_PKEY_keygen_init(ctx)>0 &&
      EVP_PKEY_keygen(ctx,&key)>0 &&
      EVP_PKEY_get_raw_private_key(key,priv,&npriv)>0 && npriv==32 &&
      EVP_PKEY_get_raw_public_key(key,pub,&npub)>0 && npub==32;
   EVP_PKEY_free(key);
   EVP_PKEY_CTX_free(ctx);
   if(!ok){OPENSSL_cleanse(priv,32);memset(pub,0,32);}
   return ok;
}
bool rr_mesh_seal_public_key(const uint8_t priv[32],uint8_t pub[32]) {
   if(!priv || !pub)return false;
   EVP_PKEY *key=EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519,NULL,priv,32);
   size_t n=32;
   bool ok=key && EVP_PKEY_get_raw_public_key(key,pub,&n)>0 && n==32;
   EVP_PKEY_free(key);
   if(!ok)memset(pub,0,32);
   return ok;
}
bool rr_mesh_seal_encrypt(const uint8_t recipient_pub[32],
                          const void *aad,size_t aad_len,
                          const void *plaintext,size_t plain_len,
                          uint8_t *sealed,size_t capacity,size_t *out_len) {
   if(out_len)*out_len=0;
   if(!recipient_pub || !aad || !aad_len || aad_len>INT_MAX ||
      (!plaintext && plain_len) || plain_len>RR_MESH_SEAL_MAX_PLAIN ||
      !sealed || !out_len || capacity<DATA_OFF+plain_len)return false;
   uint8_t tmp[RR_MESH_SEAL_OVERHEAD+RR_MESH_SEAL_MAX_PLAIN]={0};
   uint8_t shared[32]={0},key[32]={0};
   EVP_PKEY_CTX *gen=EVP_PKEY_CTX_new_id(EVP_PKEY_X25519,NULL);
   EVP_PKEY *ephemeral=NULL;
   EVP_CIPHER_CTX *cipher=NULL;
   size_t n=32;
   int count=0,final=0;
   bool ok=gen && EVP_PKEY_keygen_init(gen)>0 &&
      EVP_PKEY_keygen(gen,&ephemeral)>0 &&
      EVP_PKEY_get_raw_public_key(ephemeral,tmp+PUB_OFF,&n)>0 && n==32 &&
      RAND_bytes(tmp+SALT_OFF,32)>0 && RAND_bytes(tmp+NONCE_OFF,12)>0 &&
      x25519_shared(ephemeral,recipient_pub,shared) &&
      derive_key(shared,tmp+SALT_OFF,key);
   if(ok) {
      cipher=EVP_CIPHER_CTX_new();
      ok=cipher && EVP_EncryptInit_ex(cipher,EVP_aes_256_gcm(),NULL,NULL,NULL)>0 &&
         EVP_CIPHER_CTX_ctrl(cipher,EVP_CTRL_GCM_SET_IVLEN,12,NULL)>0 &&
         EVP_EncryptInit_ex(cipher,NULL,NULL,key,tmp+NONCE_OFF)>0 &&
         EVP_EncryptUpdate(cipher,NULL,&count,aad,(int)aad_len)>0 &&
         EVP_EncryptUpdate(cipher,tmp+DATA_OFF,&count,
                           plaintext?plaintext:(const void *)"",
                           (int)plain_len)>0 &&
         count==(int)plain_len &&
         EVP_EncryptFinal_ex(cipher,tmp+DATA_OFF+count,&final)>0 &&
         final==0 &&
         EVP_CIPHER_CTX_ctrl(cipher,EVP_CTRL_GCM_GET_TAG,16,tmp+TAG_OFF)>0;
   }
   if(ok) {
      memcpy(tmp,"RSE1",4);
      memcpy(sealed,tmp,DATA_OFF+plain_len);
      *out_len=DATA_OFF+plain_len;
   }
   EVP_CIPHER_CTX_free(cipher);
   EVP_PKEY_free(ephemeral);
   EVP_PKEY_CTX_free(gen);
   OPENSSL_cleanse(shared,sizeof(shared));
   OPENSSL_cleanse(key,sizeof(key));
   OPENSSL_cleanse(tmp,sizeof(tmp));
   return ok;
}
bool rr_mesh_seal_decrypt(const uint8_t recipient_priv[32],
                          const void *aad,size_t aad_len,
                          const uint8_t *sealed,size_t length,
                          uint8_t *plaintext,size_t capacity,size_t *out_len) {
   if(out_len)*out_len=0;
   if(!recipient_priv || !aad || !aad_len || aad_len>INT_MAX ||
      !sealed || length<DATA_OFF || length>DATA_OFF+RR_MESH_SEAL_MAX_PLAIN ||
      memcmp(sealed,"RSE1",4) || !plaintext || !out_len ||
      capacity<length-DATA_OFF)return false;
   EVP_PKEY *own=EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519,NULL,
                                               recipient_priv,32);
   uint8_t shared[32]={0},key[32]={0};
   uint8_t tmp[RR_MESH_SEAL_MAX_PLAIN]={0};
   EVP_CIPHER_CTX *cipher=NULL;
   int count=0,final=0;
   bool ok=x25519_shared(own,sealed+PUB_OFF,shared) &&
           derive_key(shared,sealed+SALT_OFF,key);
   if(ok) {
      cipher=EVP_CIPHER_CTX_new();
      ok=cipher && EVP_DecryptInit_ex(cipher,EVP_aes_256_gcm(),NULL,NULL,NULL)>0 &&
         EVP_CIPHER_CTX_ctrl(cipher,EVP_CTRL_GCM_SET_IVLEN,12,NULL)>0 &&
         EVP_DecryptInit_ex(cipher,NULL,NULL,key,sealed+NONCE_OFF)>0 &&
         EVP_DecryptUpdate(cipher,NULL,&count,aad,(int)aad_len)>0 &&
         EVP_DecryptUpdate(cipher,tmp,&count,sealed+DATA_OFF,
                           (int)(length-DATA_OFF))>0 &&
         count==(int)(length-DATA_OFF) &&
         EVP_CIPHER_CTX_ctrl(cipher,EVP_CTRL_GCM_SET_TAG,16,
                             (void *)(sealed+TAG_OFF))>0 &&
         EVP_DecryptFinal_ex(cipher,tmp+count,&final)>0 &&
         final==0;
   }
   if(ok) {
      memcpy(plaintext,tmp,length-DATA_OFF);
      *out_len=length-DATA_OFF;
   }
   EVP_CIPHER_CTX_free(cipher);
   EVP_PKEY_free(own);
   OPENSSL_cleanse(shared,sizeof(shared));
   OPENSSL_cleanse(key,sizeof(key));
   OPENSSL_cleanse(tmp,sizeof(tmp));
   return ok;
}
