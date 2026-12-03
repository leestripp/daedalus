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

base=$((100 + ($$ % 400)))
display=""
for ((offset = 0; offset < 100; ++offset)); do
    candidate=$((base + offset))
    if [[ ! -e "/tmp/.X${candidate}-lock" && ! -S "/tmp/.X11-unix/X${candidate}" ]]; then
        display=$candidate
        break
    fi
done
if [[ -z "$display" ]]; then
    echo "run_with_xvfb: no free X display found" >&2
    exit 1
fi

log="${TMPDIR:-/tmp}/monkeybyte-xvfb-${display}.$$.log"
Xvfb ":$display" -screen 0 1024x768x24 -ac -nolisten tcp >"$log" 2>&1 &
xvfb_pid=$!
cleanup() {
    kill "$xvfb_pid" 2>/dev/null || true
    wait "$xvfb_pid" 2>/dev/null || true
    rm -f "$log"
}
trap cleanup EXIT

# Give Xvfb a moment to create its socket; fail early if it died.
sleep 0.5
if ! kill -0 "$xvfb_pid" 2>/dev/null; then
    cat "$log" >&2 || true
    exit 1
fi

DISPLAY=":$display" GDK_BACKEND=x11 "$@"
