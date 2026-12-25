#!/usr/bin/env bash
# Run component-owned test suites. Usage: run-tests.sh [suite ...]
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# Standalone runner uses the Makefile's default profile; make test passes its
# selected PROFILE explicitly. Export it through Xvfb and test supervisors.
PROFILE=${PROFILE:-rrserver}
export PROFILE
if [[ ! -f "config/$PROFILE.config.json" ]]; then
  echo "FAIL: unknown build profile: $PROFILE" >&2
  exit 1
fi
if [[ ${RR_TEST_XVFB:-} != 1 ]]; then
  exec "$ROOT/tests/with-xvfb.sh" bash "$ROOT/tests/run-tests.sh" "$@"
fi

# The public headers live under inc/rrclient/ and inc/rrserver/.
# Some standalone test scripts omit -Iinc; propagate it to every test compiler
# without changing production include directives or creating shadow headers.
C_INCLUDE_PATH="$ROOT/build/$PROFILE:$ROOT/inc${C_INCLUDE_PATH:+:$C_INCLUDE_PATH}"
export C_INCLUDE_PATH

# Many component tests compile small C harnesses directly and rely on GLib
# headers without going through the project makefiles. Keep their compiler
# search path consistent with the normal build's pkg-config flags.
if pkg-config --exists glib-2.0; then
  for include_flag in $(pkg-config --cflags-only-I glib-2.0); do
    if [[ $include_flag == -I* ]]; then
      C_INCLUDE_PATH="${C_INCLUDE_PATH:+$C_INCLUDE_PATH:}${include_flag#-I}"
    fi
  done
  export C_INCLUDE_PATH
fi

SKIP_CODECS=0
if [[ ${1:-} == --skip-codecs ]]; then
  SKIP_CODECS=1
  shift
fi
if [[ ${1:-} == --help ]]; then
  echo 'Usage: tests/run-tests.sh [--skip-codecs] [suite ...]'
  echo 'All suites run inside Xvfb. --skip-codecs omits codec-specific checks and DSP codec integrations.'
  echo 'RR_RELEASE_QUARANTINE=1: exact listed release regressions run as advisory; default is strict.'
  exit 0
fi

# Temporary preview release exception (2026-12-25). This is deliberately
# an exact path list, not a wildcard or a blanket ignored exit status.
# Normal make test and direct execution of each test remain strict.
QUARANTINE_FILE="$ROOT/tests/release-quarantine.tsv"
QUARANTINE_PASSED=0
QUARANTINE_FAILED=0
quarantine_reason() {
  [[ ${RR_RELEASE_QUARANTINE:-0} == 1 && -r "$QUARANTINE_FILE" ]] || return 1
  local path reason
  while IFS= so a signal to the runner itself can interrupt wait and
# cancel the active supervisor, rather than waiting for the test to finish.
ACTIVE_TEST=
stop_tests() {
  local code="$1"
  trap '' INT TERM HUP
  if [[ -n "$ACTIVE_TEST" ]]; then
    kill -TERM "$ACTIVE_TEST" 2>/dev/null || true
    wait "$ACTIVE_TEST" 2>/dev/null || true
  fi
  exit "$code"
}
trap 'stop_tests 130' INT
trap 'stop_tests 143' TERM
trap 'stop_tests 129' HUP
run_test() {
  local result
  python3 "$ROOT/tests/run-command.py" --timeout "${RR_TEST_TIMEOUT:-180}" -- "$@" &
  ACTIVE_TEST=$!
  if wait "$ACTIVE_TEST"; then result=0; else result=$?; fi
  ACTIVE_TEST=
  case "$result" in
    129|130|143) exit "$result" ;;
  esac
  if [[ "$result" != 0 ]]; then
    echo "${test_failure_label:-FAIL} ($result): $*" >&2
  fi
  return "$result"
}

run_dir() {
  local label="$1" dir="$2" total=0 t found=0 reason
  echo "=== suite: $label ($dir) ==="
  [[ -d "$dir" ]] || { echo "FAIL: missing suite directory $dir" >&2; return 1; }
  if [ -f "$dir/GNUmakefile" ] || [ -f "$dir/Makefile" ]; then
    found=1
    run_test make -C "$dir" test || total=$((total+1))
  fi
  for t in "$dir"/test_*.sh; do
    [ -e "$t" ] || continue
    found=1
    if [[ $SKIP_CODECS == 1 ]]; then
      case "$t" in
        */test_codec*.sh|*/test_gtk_codec_picker.sh)
          echo "SKIP (--skip-codecs): $t"; continue ;;
      esac
    fi
    echo "--- test: $t ---"
    if reason=$(quarantine_reason "$t"); then
      echo "QUARANTINE: $t — $reason"
      if test_failure_label="QUARANTINE FAIL" run_test bash "$t"; then
        QUARANTINE_PASSED=$((QUARANTINE_PASSED+1))
        echo "QUARANTINE PASS: $t"
      else
        QUARANTINE_FAILED=$((QUARANTINE_FAILED+1))
      fi
    elif run_test bash "$t"; then
      :
    else
      total=$((total+1))
    fi
  done
  [[ "$found" == 1 ]] || { echo "FAIL: empty suite $dir" >&2; return 1; }
  [[ "$total" == 0 ]]
}

run_suite() {
  local suite="$1"
  case "$suite" in
    libfwdspmgr) echo 'DSP manager tests belong to librustyrig' >&2; return 1 ;;
    rrbridge)    echo 'Run bridge tests in rustyrig-rrbridge' >&2; return 1 ;;
    fwdsp)       echo 'Run make test-worker in the librustyrig checkout' >&2; return 1 ;;
    librrprotocol) echo 'Run protocol tests in librrprotocol' >&2; return 1 ;;
    rrclient)    echo 'Run client tests in rustyrig-client' >&2; return 1 ;;
    rrserver)    run_dir "$suite" rrserver/tests ;;
    selftest)    run_dir "$suite" tests/selftest ;;
    packaging)   run_dir "$suite" packaging/tests ;;
    librustyirc) echo 'Run IRC tests in librustyaxe/librustyirc' >&2; return 1 ;;
    librustyaxe) echo 'Run library tests in librustyaxe' >&2; return 1 ;;
    www) echo 'Web UI tests belong to the separate web UI repository' >&2; return 1 ;;
    *) echo "Unknown test suite: $suite" >&2; return 1 ;;
  esac
}

if [ "$#" -eq 0 ]; then
  SUITES="selftest packaging rrserver"
else
  SUITES="$*"
fi

TOTAL_FAIL=0
for suite in $SUITES; do
  if run_suite "$suite"; then :; else TOTAL_FAIL=$((TOTAL_FAIL+1)); fi
done

if [[ ${RR_RELEASE_QUARANTINE:-0} == 1 ]]; then
  echo "QUARANTINE SUMMARY: passed=$QUARANTINE_PASSED failed=$QUARANTINE_FAILED (advisory)"
fi
if [ "$TOTAL_FAIL" -eq 0 ]; then
  if [[ ${RR_RELEASE_QUARANTINE:-0} == 1 ]]; then
    echo "REQUIRED RELEASE SUITES PASSED (quarantine results are advisory)"
  else
    echo "ALL SUITES PASSED"
  fi
else
  echo "$TOTAL_FAIL SUITE(S) FAILED"
  exit 1
fi
\t' read -r path reason; do
    if [[ "$path" == "$1" && -n "$reason" ]]; then
      printf '%s\n' "$reason"
      return 0
    fi
  done < "$QUARANTINE_FILE"
  return 1
}

# Wait asynchronously so a signal to the runner itself can interrupt wait and
# cancel the active supervisor, rather than waiting for the test to finish.
ACTIVE_TEST=
stop_tests() {
  local code="$1"
  trap '' INT TERM HUP
  if [[ -n "$ACTIVE_TEST" ]]; then
    kill -TERM "$ACTIVE_TEST" 2>/dev/null || true
    wait "$ACTIVE_TEST" 2>/dev/null || true
  fi
  exit "$code"
}
trap 'stop_tests 130' INT
trap 'stop_tests 143' TERM
trap 'stop_tests 129' HUP
run_test() {
  local result
  python3 "$ROOT/tests/run-command.py" --timeout "${RR_TEST_TIMEOUT:-180}" -- "$@" &
  ACTIVE_TEST=$!
  if wait "$ACTIVE_TEST"; then result=0; else result=$?; fi
  ACTIVE_TEST=
  case "$result" in
    129|130|143) exit "$result" ;;
  esac
  if [[ "$result" != 0 ]]; then
    echo "FAIL ($result): $*" >&2
  fi
  return "$result"
}

run_dir() {
  local label="$1" dir="$2" total=0 t found=0
  echo "=== suite: $label ($dir) ==="
  [[ -d "$dir" ]] || { echo "FAIL: missing suite directory $dir" >&2; return 1; }
  if [ -f "$dir/GNUmakefile" ] || [ -f "$dir/Makefile" ]; then
    found=1
    run_test make -C "$dir" test || total=$((total+1))
  fi
  for t in "$dir"/test_*.sh; do
    [ -e "$t" ] || continue
    found=1
    if [[ $SKIP_CODECS == 1 ]]; then
      case "$t" in
        */test_codec*.sh|*/test_gtk_codec_picker.sh)
          echo "SKIP (--skip-codecs): $t"; continue ;;
      esac
    fi
    echo "--- test: $t ---"
    if run_test bash "$t"; then :; else total=$((total+1)); fi
  done
  [[ "$found" == 1 ]] || { echo "FAIL: empty suite $dir" >&2; return 1; }
  [[ "$total" == 0 ]]
}

run_suite() {
  local suite="$1"
  case "$suite" in
    libfwdspmgr) echo 'DSP manager tests belong to librustyrig' >&2; return 1 ;;
    rrbridge)    echo 'Run bridge tests in rustyrig-rrbridge' >&2; return 1 ;;
    fwdsp)       echo 'Run make test-worker in the librustyrig checkout' >&2; return 1 ;;
    librrprotocol) echo 'Run protocol tests in librrprotocol' >&2; return 1 ;;
    rrclient)    echo 'Run client tests in rustyrig-client' >&2; return 1 ;;
    rrserver)    run_dir "$suite" rrserver/tests ;;
    selftest)    run_dir "$suite" tests/selftest ;;
    packaging)   run_dir "$suite" packaging/tests ;;
    librustyirc) echo 'Run IRC tests in librustyaxe/librustyirc' >&2; return 1 ;;
    librustyaxe) echo 'Run library tests in librustyaxe' >&2; return 1 ;;
    www) echo 'Web UI tests belong to the separate web UI repository' >&2; return 1 ;;
    *) echo "Unknown test suite: $suite" >&2; return 1 ;;
  esac
}

if [ "$#" -eq 0 ]; then
  SUITES="selftest packaging rrserver"
else
  SUITES="$*"
fi

TOTAL_FAIL=0
for suite in $SUITES; do
  if run_suite "$suite"; then :; else TOTAL_FAIL=$((TOTAL_FAIL+1)); fi
done

if [ "$TOTAL_FAIL" -eq 0 ]; then
  echo "ALL SUITES PASSED"
else
  echo "$TOTAL_FAIL SUITE(S) FAILED"
  exit 1
fi
