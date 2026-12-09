# Source ownership after the runtime split

The server builds rrserver, rig/hardware backends and its optional GPIO provider. FWDSP and IQ helpers and their regression tests belong to librustyrig; receiver bridges and modem workers are separate rrpk inputs. gmatrix and the time-setting helper belong to rustyrig-client. Legacy librrsdrmgr was not compiled and is retained in Git history rather than installed as an unusable SDK header.

Run worker integration tests with `make test-worker` in librustyrig. Server builds consume installed SDKs; do not copy old shared-library sources into this repository.
