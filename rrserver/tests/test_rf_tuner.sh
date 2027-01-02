#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -Iinc \
    rrserver/rf.tuner.c rrserver/tests/rf_tuner.c \
    -o "$work/rf-tuner"
"$work/rf-tuner"
