# RustyRig server tests

The native rrserver repository owns its application and packaging tests.
Shared protocol, DSP and UI implementations are tested in their owning
repositories, not recompiled from copies here.

```sh
make test                                  # build and run local suites
TEST_SUITES="rrserver" make test              # one application suite
./tests/run-tests.sh rrserver                # test an existing build
./tests/run-tests.sh selftest packaging     # test runner and packaging
```

Tests are discovered under `rrserver/tests/`, `tests/selftest/` and
`packaging/tests/`. The runner supervises each test with a configurable
`RR_TEST_TIMEOUT` (default 180 seconds) and provides Xvfb for GUI tests.

## Shared components

Run the tests from the matching sibling checkout in rrpk:

| Component | Command |
| --- | --- |
| Protocol and wire codecs | `make -C ../librrprotocol test` |
| Shared graph, scripting and PCM runtime | `make -C ../librustyrig test` |
| Extended codec/worker integration | `make -C ../librustyrig test-worker` |
| RustyAxe and RustyUI | See the librustyaxe repository's test targets |
| Receiver bridges | See the rustyrig-rrbridge repository's test targets |

Application regression fixtures link the installed SDK. Never copy an
implementation from another repository to satisfy a missing symbol.
Rebuild and install the corresponding development and runtime packages.

Mesh tests use the authoritative wire schema in the sibling librrprotocol
checkout or `/usr/share/librrprotocol/wire-schema.json`; override with
`RR_WIRE_SCHEMA` if necessary.

## Adding tests

Add `test_*.sh` under the appropriate local suite and use
`tests/common.sh` for reusable assertion helpers. Hardware-free regression
tests should run without a configured rig or active network connection.

Hamlib-specific fixtures in `tests/rrserver/` are used by the server's dedicated Hamlib Makefile test targets.
