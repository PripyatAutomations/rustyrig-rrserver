#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Packaging startup interlock: no server process before a completed bootstrap.
set -eu

config=/etc/rustyrig/rrserver.site-local.cfg
database=/var/lib/rustyrig/db/master.db
marker=/var/lib/rustyrig/db/.bootstrap-complete
run_mode=/etc/rustyrig/rrserver.run-mode

fail() {
    echo "rrserver: refusing startup: $* (run sudo dpkg --configure rustyrig-server)" >&2
    exit 1
}
identity() {
    [ -r "$config" ] || fail "missing station configuration $config"
    awk '
        /^[[:space:]]*\[/ {
            general=($0 ~ /^[[:space:]]*\[general\][[:space:]]*([;#].*)?$/)
            next
        }
        general && /^[[:space:]]*(domain|station[.]name)[[:space:]]*=/ {
            pos=index($0,"=")
            key=substr($0,1,pos-1)
            value=substr($0,pos+1)
            gsub(/^[[:space:]]+|[[:space:]]+$/, "", key)
            sub(/[[:space:]]*[;#].*$/, "", value)
            gsub(/^[[:space:]]+|[[:space:]]+$/, "", value)
            if (key=="domain") domain=value
            if (key=="station.name") name=value
        }
        END { printf "%s\n%s\n",domain,name }
    ' "$config"
}
valid_label() {
    case "$1" in
        ''|*[!a-zA-Z0-9.-]*|.*|*.|*..*) return 1 ;;
    esac
    [ "${#1}" -le 253 ] || return 1
    printf '%s\n' "$1" | tr '.' '\n' | while IFS= read -r label; do
        [ "${#label}" -le 63 ] || exit 1
        printf '%s\n' "$label" | grep -Eq '^[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?$' || exit 1
    done
}
validate() {
    [ ! -L "$database" ] || fail "database is a symlink"
    [ -s "$database" ] || fail "server database has not been initialized"
    values=$(identity)
    domain=$(printf '%s\n' "$values" | sed -n '1p')
    name=$(printf '%s\n' "$values" | sed -n '2p')
    case "$domain" in ''|camp.local) fail "mesh domain is not configured" ;; esac
    case "$name" in ''|dsmiia00) fail "unique node name is not configured" ;; esac
    valid_label "$domain" || fail "invalid mesh domain"
    valid_label "$name" || fail "invalid station name"
    case "$name" in *.*) fail "station name must be a single DNS label" ;; esac
    current=$(printf '%s\n%s\n' "$domain" "$name")
    if [ -e "$marker" ]; then
        [ ! -L "$marker" ] || fail "bootstrap marker is a symlink"
        saved=$(cat "$marker")
        [ "$saved" = "$current" ] || fail "station identity changed after bootstrap; preserve identity or perform an explicit factory reset"
    fi
}
case "${1:-check}" in
    mark)
        # Only the successful maintainer script creates the marker. Never
        # replace a different previously completed station identity.
        validate
        if [ ! -e "$marker" ]; then
            umask 022
            temp=$(mktemp "$marker.tmp.XXXXXX")
            trap 'rm -f -- "$temp"' EXIT HUP INT TERM
            printf '%s\n%s\n' "$domain" "$name" > "$temp"
            chmod 0644 "$temp"
            mv -n -- "$temp" "$marker"
            trap - EXIT HUP INT TERM
            [ ! -e "$temp" ] || rm -f -- "$temp"
        fi
        ;;
    check)
        validate
        [ -r "$marker" ] || fail "server package setup has not completed"
        [ -r "$run_mode" ] || fail "server run mode has not been configured"
        read -r mode user < "$run_mode" || fail "invalid server run mode"
        case "$mode" in system|desktop) ;; *) fail "unknown server run mode" ;; esac
        if [ "${2:-}" = system ] && [ "$mode" != system ]; then
            fail "server is configured for a desktop session, not system service"
        fi
        if [ "${2:-}" = desktop ] && [ "$mode" != desktop ]; then
            fail "server is configured for the system service, not desktop session"
        fi
        ;;
    *) echo "Usage: $0 check [system|desktop] | mark" >&2; exit 2 ;;
esac
 || exit 1
    done
}
validate() {
    [ ! -L "$database" ] || fail "database is a symlink"
    [ -s "$database" ] || fail "server database has not been initialized"
    values=$(identity)
    domain=$(printf '%s\n' "$values" | sed -n '1p')
    name=$(printf '%s\n' "$values" | sed -n '2p')
    case "$domain" in ''|camp.local) fail "mesh domain is not configured" ;; esac
    case "$name" in ''|dsmiia00) fail "unique node name is not configured" ;; esac
    valid_label "$domain" || fail "invalid mesh domain"
    valid_label "$name" || fail "invalid station name"
    case "$name" in *.*) fail "station name must be a single DNS label" ;; esac
    current=$(printf '%s\n%s\n' "$domain" "$name")
    if [ -e "$marker" ]; then
        [ ! -L "$marker" ] || fail "bootstrap marker is a symlink"
        saved=$(cat "$marker")
        [ "$saved" = "$current" ] || fail "station identity changed after bootstrap; preserve identity or perform an explicit factory reset"
    fi
}
case "${1:-check}" in
    mark)
        # Only the successful maintainer script creates the marker. Never
        # replace a different previously completed station identity.
        validate
        if [ ! -e "$marker" ]; then
            umask 022
            temp=$(mktemp "$marker.tmp.XXXXXX")
            trap 'rm -f -- "$temp"' EXIT HUP INT TERM
            printf '%s\n%s\n' "$domain" "$name" > "$temp"
            chmod 0644 "$temp"
            mv -n -- "$temp" "$marker"
            trap - EXIT HUP INT TERM
            [ ! -e "$temp" ] || rm -f -- "$temp"
        fi
        ;;
    check)
        validate
        [ -r "$marker" ] || fail "server package setup has not completed"
        [ -r "$run_mode" ] || fail "server run mode has not been configured"
        read -r mode user < "$run_mode" || fail "invalid server run mode"
        case "$mode" in system|desktop) ;; *) fail "unknown server run mode" ;; esac
        if [ "${2:-}" = system ] && [ "$mode" != system ]; then
            fail "server is configured for a desktop session, not system service"
        fi
        if [ "${2:-}" = desktop ] && [ "$mode" != desktop ]; then
            fail "server is configured for the system service, not desktop session"
        fi
        ;;
    *) echo "Usage: $0 check [system|desktop] | mark" >&2; exit 2 ;;
esac
