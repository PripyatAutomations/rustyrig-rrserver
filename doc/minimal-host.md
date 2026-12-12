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

## HTTP helper split (first stage implemented)

Both helper modules are built by default on full hosts and installed separately:

- `rustyrig-server-directory-http` provides a **single shared libcurl
  implementation** for all provider-specific on-demand directory fetch threads.
  The daemon keeps the catalog protocol, caches, authorization, schema checks,
  and last-good snapshots even when this module is absent. A missing module
  defers network refreshes without deleting cached data.
- `rustyrig-server-mesh-enroll` exposes the existing pinned-HTTPS outbound
  enrollment implementation only when `rrserver --mesh-join` is invoked.
  The permanent mesh routing runtime and inbound ticket verification stay
  in the daemon.

For a build with no libcurl development dependency, use the Debian build
profile `pkg.rustyrig.no-http-helpers`, or pass
`USE_DIRECTORY_HTTP=false USE_MESH_ENROLL=false` to make.
The full-host package recommends the directory transport; minimal
installations can omit recommendations.

This stage is a **loadable-module boundary, not subprocess fault
isolation**. A future stage can run the shared fetch engine as a dedicated
unprivileged subprocess without changing the server's catalog protocol.
A standalone operator-oriented `rrmesh-enroll` executable is also still
planned; the current optional helper is a loadable module for the existing
`--mesh-join` command.

Do not mark `rustyrig-fwdsp` optional for 1.x; there is no safe fallback
audio executor yet.

## Validation target

Every extracted feature needs two checks: a restricted build with the
optional SDK absent (core builds and boots), and a full-host build with the
module installed (behavior and security tests unchanged). Run the coordinated
`rrpk` bundle at compatible source revisions, rather than judging a split by
an older mixed-revision integration snapshot.
