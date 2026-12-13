#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
output=$(mktemp)
trap 'rm -f "$output"' EXIT HUP INT TERM
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -I"$root/inc" "$root/rrserver/tests/password_policy.c" -o "$output"
"$output"
