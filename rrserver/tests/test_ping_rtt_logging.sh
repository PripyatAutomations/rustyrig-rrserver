#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
# The meter must continue receiving RTT samples regardless of log verbosity.
grep -Fq 'cptr->latency_ms = rtt > INT_MAX ? INT_MAX : (int)rtt;' rrserver/srv.http.c
grep -Fq 'cptr->ping_rtt_ms = rtt;' rrserver/srv.http.c
grep -Fq 'rr_media_rtt_sample(cptr, rtt_us);' rrserver/srv.http.c
grep -Fq 'Log(LOG_DEBUG, "ping", "RTT to user' rrserver/srv.http.c
if grep -Fq 'Log(LOG_INFO, "ping", "RTT to user' rrserver/srv.http.c; then
  echo 'Routine RTT must not log at INFO' >&2
  exit 1
fi
echo 'PASS: RTT state retained; routine ping logged only at DEBUG'
