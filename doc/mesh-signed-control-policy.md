# Server config and signed mesh control-plane policy

## Configuration layering (supported permanently)

1. **Compiled defaults** (`rrserver/defconfig.c`) remain complete and the
   fallback for settings not explicitly configured anywhere.
2. **Static file** (`rrserver.cfg` and optional includes) remains a supported,
   documented bootstrap and site-policy override interface, including fully
   file-managed deployments. Never remove `--config`, `!include`, or
   `core.dynamic-config=false` support.
3. **Persistent server-owned settings** (SQLite, validated by the server) are
   the normal runtime management interface. An authenticated remote client
   requests an allowlisted settings catalog and stages updates via CAS.
4. **Signed mesh catalog** advertises the *capability* to retrieve settings;
   never publish plaintext configuration values, credentials, secrets or
   filesystem paths as signed discovery descriptors. Do not treat a signed
   catalog object as a bearer authorization token.

Bootstrap identity (domain, station name), initial account creation,
network ACL, private signing keys, and access to a working TLS listener must
not depend on the remote editor being available. Keep old deployments'
administrator-managed conffiles intact on upgrades. Settings that can
disconnect the server should require explicit review/restart; graph/PTT
safety remains in the server executor, not a config flag in the client.

## Mesh message integrity: existing implementation

`rr_relay_packet()` signs request, reply, subscribe, unsubscribe, state,
close, node-event, revocation-ack, and TTL-exceeded messages using the server
Ed25519 identity. The signed payload binds the origin node, domain, operation,
destination, session, user field, timestamp and nonce in addition to the
application data. The receiver validates the signature, known enrolled
signer, bound envelope fields and durable anti-replay nonce before execution.
An intermediary forwards the original signed payload unchanged. A mesh hop's
TLS session and route are **transport properties**, not authority to act as
another origin. Never replace these checks with "the previous hop is trusted."

The `user.rpc.request` and `user.rpc.reply` topics are already
`node-event` messages and therefore receive this end-to-end signature
verification. RPC additionally has per-origin correlation/deadline admission,
reply matching and a bounded service-result replay cache. A successfully
queued RPC is **not** proof of receipt, authorization, or execution.

## Next hardening changes (separate, reviewable patches)

- **Verify before responding:** the request deadline/error branch should not
  send a correlated response to a claimed origin *before* verifying the signed
  sender; keep failure reporting for genuinely authenticated expired requests.
- **Unify admission:** extract one shared, versioned verification routine for
  signed control packets, used by requests, replies and node-events. Require
  exact origin, destination, session, domain, purpose and authenticated user
  binding; reject unknown schemes/extra ambiguous identity claims.
- **Method-level authorization:** distinguish server identity from the
  user/service principal. A pinned server key authenticates the origin host,
  but does not grant permission to invoke PTT, rig control, GPIO, script
  execution or administrative RPC methods. Keep destination-side ACLs,
  per-method authorization and explicit remote-admin grants.
- **Replay semantics:** preserve unique signed transport nonces for retries,
  and separately use origin+correlation+canonical request digest for
  idempotency/replayed results. A retransmitted *identical* RPC should recover
  the cached result, not execute a side effect twice. Reject altered requests
  under an old correlation.
- **Freshness:** bound timestamps/expiries while allowing measured clock skew
  without silently widening the replay window. Separate ephemeral heartbeat
  streams from durable configuration operations.
- **Sign responses:** keep authentication binding to original request
  correlation, responding node, destination, status and body. Do not accept
  a matching correlation alone without a verified origin.
- **Tests:** multi-hop forward without re-signing; tamper application body,
  destination, username, operation, session, timestamp, nonce and public key;
  unauthorized/principal mismatch; replay with altered payload; delayed
  response; reconnect/retry; nonce-ledger failures and key rotation.

If a new envelope is needed, negotiate an explicit version/capability.
No unsigned fallback for commands or RPC and no silent downgrade from an
unknown signature scheme. Keep signing/verifying on the control thread; PCM
and waterfall streaming do not get a per-frame Ed25519 signing requirement
because their authenticated transport and performance profile differ.
