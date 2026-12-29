/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RRSERVER_MESH_SEAL_H
#define RRSERVER_MESH_SEAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* End-to-end sealed control payload primitive, version 1.
 * NOT A WIRE PROTOCOL: callers must obtain the recipient's encryption key
 * from a VERIFIED signed catalog descriptor and bind origin, destination,
 * topic, correlation and purpose into the authenticated context (AAD).
 * Transport must separately authenticate the originating signing identity.
 * Never fall back to plaintext when a requested seal cannot be produced.
 *
 * Wire (binary): "RSE1" | ephemeral X25519 public (32) | HKDF salt (32) |
 * AES-GCM nonce (12) | GCM tag (16) | ciphertext (N).
 * All lengths are fixed except the ciphertext. AAD is mandatory.
 */
enum { RR_MESH_SEAL_KEY_BYTES=32, RR_MESH_SEAL_OVERHEAD=96,
       RR_MESH_SEAL_MAX_PLAIN=4096 };
/* Protected local identity, loaded from server identity directory.
 * Failure disables encrypted sends but must not disable normal Ed25519
 * authentication or the ordinary signed mesh transport. */
bool rr_mesh_seal_identity_init(const char *directory);
void rr_mesh_seal_identity_fini(void);
const char *rr_mesh_seal_identity_public_base64(void);
bool rr_mesh_seal_identity_public(uint8_t public_key[32]);
bool rr_mesh_seal_identity_decrypt(const void *aad,size_t aad_len,
                                   const uint8_t *sealed,size_t sealed_len,
                                   uint8_t *plaintext,size_t plain_cap,
                                   size_t *plain_len);

bool rr_mesh_seal_generate_keypair(uint8_t private_key[32],
                                    uint8_t public_key[32]);
bool rr_mesh_seal_public_key(const uint8_t private_key[32],
                             uint8_t public_key[32]);
bool rr_mesh_seal_encrypt(const uint8_t recipient_pub[32],
                          const void *aad,size_t aad_len,
                          const void *plaintext,size_t plain_len,
                          uint8_t *sealed,size_t sealed_cap,
                          size_t *sealed_len);
bool rr_mesh_seal_decrypt(const uint8_t recipient_priv[32],
                          const void *aad,size_t aad_len,
                          const uint8_t *sealed,size_t sealed_len,
                          uint8_t *plaintext,size_t plain_cap,
                          size_t *plain_len);
#endif
