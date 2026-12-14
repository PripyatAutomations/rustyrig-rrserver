#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
source=rrserver/main.c
grep -Fq 'fwdsp_set_worker_failure_callback(rrserver_fwdsp_worker_failed, NULL)' "$source"
grep -Fq 'fwdsp_tx_failure_pending = true;' "$source"
grep -Fq 'strlen(identity) == 7 && identity[4]' "$source"
grep -Fq 'rr_ptt_set_blocked(true);' "$source"
grep -Fq 'rr_ptt_set_all_off_reason("fwdsp-tx-worker-failure")' "$source"
grep -Fq 'rrserver_fwdsp_tx_fail_closed();' "$source"
echo 'PASS: TX worker failure deferred to independent rig PTT safety handler'
