# Minimal-host rrserver builds

The server should retain radio, audio/graph coordination, authentication,
room state, mesh routing and PTT safety on small installations. Hardware
providers and desktop integration are separately installable. Build-time
SDK availability is **not** a reason to silently omit an explicitly selected
feature.

## Current Debian boundaries

| Capability | Package / build selection | Core required? |
| --- | --- | --- |
| Native Yaesu CAT and rig control | `rustyrig-server` | yes |
| Shared DSP process | `rustyrig-fwdsp` | yes (1.x) |
| USB/audio hotplug notification | `rustyrig-server-udev`; `pkg.rustyrig.no-udev` | no; periodic reconciliation |
| libgpiod GPIO provider | `rustyrig-server-gpiod`; `pkg.rustyrig.no-gpio` | no |
| Hamlib backend/worker | `rustyrig-server-hamlib`; `pkg.rustyrig.no-hamlib` | no |
| GPSD provider | `rustyrig-server-gpsd`; `pkg.rustyrig.no-gpsd` | no |
| ALSA/Pulse backend | librustyaxe modules | no core device SDK dependency |
| SDR receiver bridge | `rustyrig-rrbridge` | separate subprocess |

The CI ELF audit checks the daemon and core package for direct dependencies
on the desktop and optional hardware libraries above. This is an audit of
**direct** dependencies; transitive shared-library dependencies require
separate inspection.

## Shared HTTP service and optional backends

All outbound HTTP calls use the backend-neutral `librustyaxe1` service.
Installing `librustyaxe-http-curl` provides the default optional transport.
The core library and server have **no direct libcurl dependency**, even
when the HTTP helpers are compiled. Other transports may implement the
same versioned HTTP ABI later; Mongoose remains an independent optional
build-time WebSocket/server choice, not a requirement for outbound HTTP.

The server has two separately installed helpers:

- `rustyrig-server-directory-http` calls the RustyAxe HTTP service for
  on-demand provider catalog updates. Schema parsing/normalization is
  shared in `librustyrig`. rrserver keeps cached snapshots, expiration,
  per-provider metadata, and client/mesh catalog protocol state.
- `rustyrig-server-mesh-enroll` makes one-shot outbound enrollment requests
  through **SPKI-pinned** RustyAxe HTTPS. A backend that cannot enforce
  the exact issuer SPKI fails closed; it must never fall back to ordinary
  unpinned HTTP or allow redirects during enrollment.

The controls are independent: `pkg.rustyrig.no-http-helpers` omits the
server's optional helper modules; `pkg.librustyaxe.no-http-curl` omits
the libcurl provider and its development SDK. In `./toolkit menuconfig`,
the corresponding switches are **SERVER_HTTP** and **HTTP_CURL**.
A server without either HTTP backend still serves last-good cached
catalogs and continues already-established authenticated mesh routing;
new network refreshes and outbound enrollment require an appropriate
installed provider.

This is a **loadable-module boundary, not subprocess fault isolation**.
A later unprivileged directory worker may use the same API without
changing server catalog parsing or the client-first distribution policy.
A standalone `rrmesh-enroll` executable remains a future option.

Do not mark `rustyrig-fwdsp` optional for 1.x; there is no safe fallback
audio executor yet.

## Validation target

Every extracted feature needs two checks: a restricted build with the
optional SDK absent (core builds and boots), and a full-host build with the
module installed (behavior and security tests unchanged). Run the coordinated
`rrpk` bundle at compatible source revisions, rather than judging a split by
an older mixed-revision integration snapshot.
