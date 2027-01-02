#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -Iinc \
    rrserver/rf.rotator.c rrserver/tests/rf_rotator.c \
    -lm -o "$work/rf-rotator"
"$work/rf-rotator"
