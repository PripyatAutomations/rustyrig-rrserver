# End-to-end encrypted mesh messages (RSE1)

Status: **end-to-end encrypted node-event, MESSAGE and RPC transport
implemented on v1.2.1-pre; multi-server testing pending**.
`secure=true` uses X25519/HKDF/AES-GCM in addition to signed mesh
node-events. A missing or untrusted destination key rejects the send.
Ordinary nonsecure messages remain signed but visible to intermediate
servers. Remote `server-config-*` admin requests now also use sealed
`relay-request` packets, and the owning server encrypts their catalog
rows and error responses on the return `relay-reply` path. No unsigned or
plaintext fallback is allowed for requests that require sealing.

## Goals

Allow a sender to opt into confidentiality for an addressed MESSAGE, RPC
request/reply or event. A block property **Secure messages** defines the
default; an individual send can override with `secure=true`. The receiver
must authenticate the original signing node, check recipient and purpose,
then decrypt locally. Every transit relay sees only signed routing metadata
and an opaque ciphertext, not the message body.

Metadata such as origin/destination node, routing TTL, length, delivery
timing and (where needed) topic remain visible. Encryption does not provide
traffic-analysis resistance or hide a privileged operation's existence.

## Identity and catalog binding

Each server has a persistent, independently generated X25519 keypair for
encryption. Never reuse the Ed25519 signing private/public key directly as
the X25519 key; the algorithms and key usages differ.

Publish a **public** encryption descriptor in the server-owned node catalog,
for example:

- `mesh.encryption.scheme=x25519-hkdf-sha256-aes256gcm-rse1`
- `mesh.encryption.public-key=<base64 raw 32-byte X25519 key>`
- `object.capabilities` contains `relay.sealed-rse1` on the signed node
  descriptor.

These fields are signed by the existing Ed25519 node owner exactly like
other catalog attributes, including version/revision and pinned signing
identity. The receiver must read this descriptor from its locally validated
catalog, never from an unverified request or an intermediate hop. Reject
missing, stale, unknown-scheme, unpinned or revoked destination identities.
Store the private X25519 key under the server's protected identity directory
with restrictive permissions, outside configuration, user profiles, logs,
backups exported by default, and signed catalog entries. Preserve it across
upgrades and restarts; rotate deliberately and keep old private keys only for
an explicitly bounded in-flight migration window.

## Cryptographic envelope

`rrserver/mesh.seal.c` currently implements a bounded, binary **RSE1**
primitive using OpenSSL EVP:

- Fresh ephemeral X25519 keypair for each encrypted message.
- HKDF-SHA256 deriving a 256-bit AES key from the shared secret, per-message
  32-byte random salt and a fixed domain-separated protocol label.
- AES-256-GCM with a fresh 12-byte nonce and 128-bit authentication tag.
- Binary format: `RSE1 | ephemeral_pub[32] | salt[32] | nonce[12] |
  tag[16] | ciphertext`; overhead 96 bytes, maximum 4096 bytes plaintext.
- Mandatory associated authenticated data (AAD) supplied by the caller.
  AAD **must** canonically bind protocol version, origin signing-node UUID,
  destination UUID, message family/topic, correlation ID (if applicable),
  request/reply direction, public-key identifier and expiry/deadline.
  Avoid ambiguous string concatenations. The outer Ed25519 signature covers
  the entire encrypted envelope and routing identity context.

Decrypt **only** at the addressed destination, after original-origin
signature, enrolled signing-key, routing and replay admission. Verify
AES-GCM authentication before exposing even one plaintext byte to scripts.
Never log decrypted secrets or put them in resource-catalog snapshots.

At startup the server loads or creates `server-x25519.key` under the
existing protected identity directory; absent or insecure key storage is a
startup error. Node descriptors publish the X25519 public key under the
already signed Ed25519 catalog entry. The sender looks it up only from its
locally admitted node descriptor. The recipient verifies the signed sender
and nonce before decrypting; malformed, unknown-version, mistargeted or
wrong-key ciphertext is discarded before dispatch.

The public `rrserver_relay_node_message_ex(..., secure)` entry point
encrypts when `secure=true`; its legacy wrapper still sends signed plaintext.
`rrserver_message_routes_rpc_request_ex` and
`rrserver_message_routes_emit_ex` provide graph-bound secure sends.
The boolean `secure` is never a claim that plaintext content is confidential.

## API / UX

- Remote RPC Client Properties has a **Secure messages** checkbox.
  Saved RPC Client state is `secure`; an explicit per-send `secure=true`
  can also enforce confidentiality.
- Remote Trunk Properties do not yet have the checkbox; script send flags
  provide opt-in confidentiality for MESSAGE trunks.
- RustyScript APIs take an optional trailing boolean: `cluster.node.send`,
  `cluster.rpc.request`, `routing.server.message.emit`, and
  `routing.server.rpc.request`. On an RPC Client block with Secure messages
  enabled, the saved property forces encryption even when omitted.
- A required secure send with no verified recipient key fails and
  never sends plaintext. Automatic site-wide mandatory-encryption policies
  are not yet implemented.
- Secure replies inherit the request confidentiality requirement; a secure
  RPC must never produce a plaintext reply or plaintext error body.
- Encryption is independent of authorization: the destination still checks
  per-method privileges, remote-admin grants, graph wiring and PTT safety.
- Neither queue success nor signature verification alone proves remote
  execution. A future UI refinement can display the verified peer's current
  encryption capability and provide a detailed failure reason.
- No implicit encryption of PCM/waterfall streams. Those need separately
  negotiated AEAD stream keys and careful key rotation/replay handling, not
  per-frame signing/ephemeral ECDH.

## Tests and rollout gates

Opt-in primitive regression: `make test-rrserver-mesh-seal` (no automatic CI).
The checkbox is enabled on the prerelease branch for coordinated tester
builds; do not promote until actual multi-server verification.
End-to-end tests still needed: wrong recipient,
key substitution, signed catalog mutation, malformed base64/key IDs, expired
keys, missing catalog, altered AAD fields, bad tag/nonce, replay, retry after
reconnect, multi-hop forwarding with encrypted payload unchanged, double
encryption and oversized payloads. Validate signed/replayed RPC replies and
the absence of plaintext in intermediate-server logs.

Encryption uses the signed catalog's `relay.sealed-rse1` capability and
`mesh.encryption.scheme` plus the exact public key. Unknown versions are
rejected rather than falling back to plaintext; the receiver authenticates
the sender and opens `node.encryption=rse1` only at the destination. The
current 4096-character wire-body limit restricts encrypted application
payloads to roughly 3 KiB once base64 and the 96-byte envelope are included.

**Remote configuration:** when a client routes a `server-config-*`
admin action across the mesh, the originating rrserver encrypts the entire
original JSON request to the destination's validated X25519 public key.
The signed relay envelope retains only the routing fields and deadline.
After validating the original Ed25519 signature and anti-replay nonce,
the destination decrypts and applies its normal remote-admin privilege
and CAS checks. The virtual remote session records the secure request,
and server-config-catalog replies and errors are encrypted to the origin.
The origin refuses a plaintext catalog reply on a session that required
encryption. Direct client-to-server administration still uses its existing
authenticated TLS session, without introducing unnecessary mesh wrapping.

This is NOT a generic private tunnel for all admin traffic. Other remote
admin commands remain on their existing signed protocol unless separately
marked for secure transport, and ordinary media streams are unchanged.
Intermediate mesh servers still see origin/destination, session, timestamps,
packet length and delivery timing.
