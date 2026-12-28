#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/../.."
if ! pkg-config --exists glib-2.0; then
   echo "SKIP: glib-2.0 development files not installed"
   exit 0
fi
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# Validate the installed shared graph API rather than compiling another copy.
pkg-config --exists librustyrig
pkg-config --atleast-version=0.1.1 librustyrig-patchbay
# The standalone routing test uses the installed detector DSO, not a
# built-in substitute. Permit a staged module directory for local tests.
module_dir="${RRPB_TEST_MODULE_DIR:-$(pkg-config --variable=moduledir librustyrig-patchbay)}"
if ! compgen -G "$module_dir/rrpb-detectors-*.so" >/dev/null; then
   echo "FAIL: no loadable tone detector in $module_dir" >&2
   exit 1
fi
! grep -Eq 'rr_audio_tone_detector_|api->process\(' rrserver/audio.routing.c
grep -Fq 'rrpb_pcm_process(t->leases[i],t->instances[i]' rrserver/audio.routing.c
printf '%s\n' '#include <librustyrig/audio.route.model.h>' | \
   ${CC:-cc} -std=gnu2x $(pkg-config --cflags librustyrig) -M -x c - > "$work/model.d"
if grep -E '(/gtk[/-]|/gdk[/-]|/cairo[/-]|/pango[/-])' "$work/model.d"; then
   echo "FAIL: shared routing backend pulled in UI headers" >&2
   exit 1
fi
lib="$(pkg-config --variable=libdir librustyrig)/librustyrig.so"
if nm -D --undefined-only "$lib" | grep -E '(gtk_|gdk_|cairo_|pango_)'; then
   echo "FAIL: shared routing library depends on GUI symbols" >&2
   exit 1
fi
${CC:-cc} -std=gnu2x -Wall -Wextra -Werror -I. -Iinc \
   $(pkg-config --cflags librustyrig librustyrig-patchbay) \
   -DRR_AUDIO_ROUTING_STANDALONE_TEST "-DRRPB_MODULE_DIR=\"$module_dir\"" -Ideps -Ideps/librustyaxe \
   rrserver/audio.routing.c rrserver/tests/audio_routing.c \
   $(pkg-config --libs librustyrig librustyrig-patchbay) -lm -o "$work/audio_routing"
# Exercise the identical runtime mixer binary used by rrclient, headlessly.
bash rrserver/tests/test_audio_engine_host.sh
"$work/audio_routing"
