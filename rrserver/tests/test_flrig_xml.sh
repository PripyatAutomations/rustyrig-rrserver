#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Compile/run XML parser and shared request-writer tests without a radio.
set -eu
cd "$(dirname "$0")/../.."
cc="${CC:-cc}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
glib_cflags="$(pkg-config --cflags glib-2.0)"
glib_libs="$(pkg-config --libs glib-2.0)"
$cc -std=c11 -Wall -Wextra -Werror -Irrserver $glib_cflags \
   rrserver/tests/flrig_xml.c rrserver/flrig.xml.glib.c \
   $glib_libs -lm -o "$tmp/flrig-glib"
"$tmp/flrig-glib"
if pkg-config --exists libxml-2.0; then
   xml_cflags="$(pkg-config --cflags libxml-2.0)"
   xml_libs="$(pkg-config --libs libxml-2.0)"
   $cc -std=c11 -Wall -Wextra -Werror -DRR_FLRIG_XML_LIBXML2=1 \
      -Irrserver $glib_cflags $xml_cflags \
      rrserver/tests/flrig_xml.c rrserver/flrig.xml.glib.c \
      rrserver/flrig.xml.libxml2.c $glib_libs $xml_libs -lm \
      -o "$tmp/flrig-libxml2"
   "$tmp/flrig-libxml2"
fi
