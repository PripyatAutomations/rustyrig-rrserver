# End-to-end encrypted mesh messages (proposed RSE1)

Status: **crypto primitive implemented; not yet an enabled transport**.
No caller may claim confidentiality merely because the outer transport is
TLS or the node-event envelope is signed. `secure=true` must never downgrade
to plaintext. Current RPC, MESSAGE and event transport is **signed but
visible to intermediate mesh servers**.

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
- `mesh.encryption.key-id=<stable fingerprint of encryption public key>`
- `mesh.encryption.capabilities=rpc,message,event`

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

The primitive is deliberately NOT auto-linked to message ingress until
persistent keys, signed advertisement, verified key lookup, canonical AAD,
envelope version negotiation and receive-side gating are implemented.
The public `rrserver_relay_node_message_ex(..., secure)` entry point
explicitly rejects `secure=true` for now. Its legacy wrapper sends
only ordinary signed plaintext events, preserving existing behavior.
A returned success from the legacy API must never be labeled encrypted.

## API / UX

- Remote RPC Client and Remote Trunk Properties: **Secure messages**
  checkbox (default off for compatibility). Disable it with explanatory text
  if the selected receiver has no verified RSE1 capability.
- RustyScript message/RPC API: `secure=true` overrides block default.
  Per-message false is allowed only if the block/site policy permits it.
- Site policy may require encryption for a class of messages; a required
  secure send that cannot obtain a verified recipient key MUST FAIL with a
  correlated error and MUST NOT SEND plaintext.
- Secure replies inherit the request confidentiality requirement; a secure
  RPC must never produce a plaintext reply or plaintext error body.
- Encryption is independent of authorization: the destination still checks
  per-method privileges, remote-admin grants, graph wiring and PTT safety.
- The UI should distinguish `Signed`, `Signed + Encrypted`, and
  `Unsupported / Key unavailable`. Neither queue success nor signature
  verification alone proves remote execution.
- No implicit encryption of PCM/waterfall streams. Those need separately
  negotiated AEAD stream keys and careful key rotation/replay handling, not
  per-frame signing/ephemeral ECDH.

## Tests and rollout gates

Opt-in primitive regression: `make test-rrserver-mesh-seal` (no automatic CI).
End-to-end tests are required before enabling the checkbox: wrong recipient,
key substitution, signed catalog mutation, malformed base64/key IDs, expired
keys, missing catalog, altered AAD fields, bad tag/nonce, replay, retry after
reconnect, multi-hop forwarding with encrypted payload unchanged, double
encryption and oversized payloads. Validate signed/replayed RPC replies and
the absence of plaintext in intermediate-server logs.

Encryption interoperability must be explicitly version/capability negotiated
and should reject unknown versions rather than falling back to `RRPC1`
plaintext. The node-event handler currently rejects unsupported packets
bearing `node.encryption`, preserving a fail-closed migration boundary.
