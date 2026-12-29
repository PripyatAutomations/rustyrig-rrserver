# RustyRig protocol profiles

## Full protocol baseline

The current release-collection protocol is the **oldest full RustyRig
protocol** we intend to support. A normal rrserver and GTK/TUI client use
the full baseline together. There is no matrix of per-feature opt-in
negotiations between modern rrservers.

A full server's signed node descriptor declares
`protocol.profile=rustyrig.full-v1`. The existing legacy
`object.capabilities` tokens remain for older consumers and descriptive
discovery, but they do not define what a normal full server is allowed to
understand. Features absent from a hardware inventory or a user's grants
are **resource/authorization availability**, not protocol incompatibility.

Baseline control traffic includes catalog signing and revision admission,
original-origin verification, enrolled Ed25519 identities, authenticated
replay protection, authenticated RPC and MESSAGE routing, and optional
end-to-end sealed payloads using the destination's signed X25519 key.
Whether a particular GPIO, SDR, radio or recording worker is installed is
published through resource inventory and module state rather than weakening
protocol admission.

Full peers must never silently switch to unsigned control, unencrypted
messages requested as secure, or an older wire format because a capability
token is absent. When a signed descriptor declares an unsupported
`protocol.profile`, refuse the incompatible operation and report why.

## Future LWP devices (ESP32-class)

LWP is a **distinct, deliberately smaller protocol profile**,
`rustyrig.lwp-v1`; it is not activated simply by an absent
`object.capabilities` list, an old node version, or a failed security
handshake. No LWP implementation exists yet, so don't advertise LWP in
normal server descriptors.

A future device advertises an explicit profile in its authenticated
handshake and describes the exact small subset it can provide. The
full server can translate between LWP-scoped *data or hardware services*
and full server-side resources; it must not grant LWP peer identities
permission to invoke full administrative or script control operations by
implication. If an ESP32 cannot afford a complete control signature, end
cryptographic trust at an explicitly enrolled gateway that authenticates
the device through an independent channel. Do not mislabel a gateway
signature as the device's own end-to-end signature.

Keep resource negotiation separate from protocol selection:
- **Protocol profile:** full RustyRig versus explicitly enrolled LWP.
- **Resource inventory:** hardware, codecs, modules and service readiness.
- **Authorization:** user- and service-specific permissions at destination.
- **Security requirement:** signed control mandatory for full peers;
  `secure=true` additionally requires verified destination encryption.
- **Link/media transport:** separately negotiated audio clocks, codecs and
  bandwidth without changing control-plane trust.

When LWP is implemented, require dedicated round-trip and negative
tests. Do not infer LWP from arbitrary old peers or silently downgrade.
