#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
mkdir -p "build/${PROFILE:-rrserver}"
cc ${CFLAGS:-} -std=gnu11 -Wall -Wextra -Werror \
   $(pkg-config --cflags glib-2.0 librustyrig) \
   -Iinc -Irrserver \
   rrserver/tests/rpc_pending.c rrserver/rpc.pending.c \
   $(pkg-config --libs glib-2.0 librustyrig) \
   -o build/${PROFILE:-rrserver}/test-rpc-pending
./build/${PROFILE:-rrserver}/test-rpc-pending
