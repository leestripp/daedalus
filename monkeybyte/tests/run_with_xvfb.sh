#!/usr/bin/env bash
# Run one GTK test against a private Xvfb server. xvfb-run leaves its
# shell/X server process tree attached in some CI/containers, which can keep
# CTest's output pipe open after the test exits; owning the server lifetime
# here keeps CTest deterministic.
set -euo pipefail

if (($# == 0)); then
    echo "usage: run_with_xvfb.sh <command> [args...]" >&2
    exit 2
fi

# Let Xvfb reserve the display atomically. Scanning lock files races other
# GTK test workers when CTest runs several display servers in parallel.
tmp=$(mktemp -d "${TMPDIR:-/tmp}/monkeybyte-xvfb.XXXXXX")
Xvfb -displayfd 3 -screen 0 1024x768x24 -ac -nolisten tcp \
    3>"$tmp/display" >"$tmp/log" 2>&1 &
xvfb_pid=$!
cleanup() {
    kill "$xvfb_pid" 2>/dev/null || true
    wait "$xvfb_pid" 2>/dev/null || true
    rm -f "$tmp/display" "$tmp/log"
    rmdir "$tmp"
}
trap cleanup EXIT

for ((attempt = 0; attempt < 100; ++attempt)); do
    if [[ -s "$tmp/display" ]] && read -r display <"$tmp/display" && [[ "$display" =~ ^[0-9]+$ ]]; then
        DISPLAY=":$display" GDK_BACKEND=x11 "$@"
        exit $?
    fi
    kill -0 "$xvfb_pid" 2>/dev/null || break
    sleep 0.05
done
cat "$tmp/log" >&2
exit 1
