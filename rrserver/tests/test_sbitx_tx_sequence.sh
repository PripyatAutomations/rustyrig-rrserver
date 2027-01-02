#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -Iinc \
   rrserver/sbitx.tx-sequence.c rrserver/tests/sbitx_tx_sequence.c \
   -lm -o "$work/sbitx-tx-sequence"
"$work/sbitx-tx-sequence"
