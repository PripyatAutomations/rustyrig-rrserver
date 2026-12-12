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

## Next isolation boundary (not implemented yet)

The directory cache and on-demand catalog protocol must remain reachable
from rrserver even when no upstream fetcher is installed. Move upstream HTTPS
fetching into a separately packaged worker/module with bounded IPC messages.
The core retains snapshot serving and last-good SQLite state. Ensure global
catalog fetches are shared, demand-driven, and never duplicated per client.

The outbound mesh **enrollment client** can then move into an operator-run
`rrmesh-enroll` tool. Keep incoming enrollment verification and all normal
authenticated mesh routing in the daemon. Preserve certificate/SPKI pinning,
ticket state and crash recovery before dropping the core libcurl link.

Do not mark `rustyrig-fwdsp` optional for 1.x; there is no safe fallback
audio executor yet.

## Validation target

Every extracted feature needs two checks: a restricted build with the
optional SDK absent (core builds and boots), and a full-host build with the
module installed (behavior and security tests unchanged). Run the coordinated
`rrpk` bundle at compatible source revisions, rather than judging a split by
an older mixed-revision integration snapshot.
