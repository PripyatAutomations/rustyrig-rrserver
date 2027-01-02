#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -Iinc \
    rrserver/sbitx.board.c rrserver/sbitx.tx-filter.c \
    rrserver/tests/sbitx_tx_filter.c -o "$work/sbitx-tx-filter"
"$work/sbitx-tx-filter"
