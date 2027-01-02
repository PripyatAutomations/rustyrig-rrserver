#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -Iinc \
    rrserver/rf.blocks.c rrserver/rf.document.c \
    rrserver/tests/rf_document.c -lsqlite3 -lm -o "$work/rf-document"
"$work/rf-document"
