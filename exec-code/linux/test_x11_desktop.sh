#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# The library under test; the Docker build leaves it in the default location.
library="${1:-${script_dir}/build/command-vnc-linux.native64_so}"
library_path="$(cd "$(dirname "$library")" && pwd)/$(basename "$library")"
check_dir="$(mktemp -d)"
x_display=91
# Lower than the open server, so socket discovery meets the protected one first.
cookie_display=90
x_pid=""
cookie_pid=""

stop_server() {
    if [ -n "$1" ]; then
        kill "$1" 2>/dev/null || true
        wait "$1" 2>/dev/null || true
    fi
}

cleanup() {
    stop_server "$x_pid"
    stop_server "$cookie_pid"
    rm -rf "$check_dir"
}
trap cleanup EXIT

wait_for_display() {
    for _ in $(seq 1 100); do
        if [ -S "/tmp/.X11-unix/X$1" ]; then
            return 0
        fi
        sleep 0.05
    done
    return 1
}

g++ -std=c++11 -O2 -Wall -Wextra -Werror \
    "${script_dir}/tests/X11DesktopCheck.cpp" \
    "${script_dir}/command-vnc/X11Wire.cpp" \
    -o "${check_dir}/x11-desktop-check"

g++ -std=c++11 -O2 -Wall -Wextra -Werror \
    "${script_dir}/tests/HostStopCheck.cpp" \
    -o "${check_dir}/host-stop-check" -ldl -pthread

g++ -std=c++11 -O2 -Wall -Wextra -Werror \
    "${script_dir}/tests/DisplayDiscoveryCheck.cpp" \
    -o "${check_dir}/display-discovery-check" -ldl -pthread

test -s "$library"
if [ -e "/tmp/.X11-unix/X${cookie_display}" ]; then
    printf 'Display :%s is already in use.\n' "${cookie_display}" >&2
    exit 1
fi
# -noreset keeps the server from resetting between the fixtures' clients.
Xvfb ":${x_display}" -screen 0 3200x1080x24 -ac -nolisten tcp -noreset \
    >"${check_dir}/xvfb.log" 2>&1 &
x_pid=$!
wait_for_display "${x_display}"
DISPLAY=":${x_display}" "${check_dir}/x11-desktop-check"

# HostStopCheck loads the library the way an agent does (dlopen, run/main) and
# drives Tuoni's stop request from the agent side of the FIFOs, so it needs the
# built file and a writable directory for its FIFOs.
mkdir -p "${check_dir}/fifo"
DISPLAY=":${x_display}" "${check_dir}/host-stop-check" \
    "${library_path}" "${check_dir}/fifo"

# Session discovery needs a display whose cookie is not inherited and lives
# only where a display manager keeps it. The fixture writes that cookie record
# itself; the server is protected by it and smaller than the open one, so the
# ServerInit size tells which display a viewer reached.
mkdir -p "${check_dir}/runtime/gdm" "${check_dir}/runtime-empty" \
    "${check_dir}/home" "${check_dir}/fifo-discovery"
"${check_dir}/display-discovery-check" write-authority \
    "${check_dir}/runtime/gdm/Xauthority" "${cookie_display}"
Xvfb ":${cookie_display}" -screen 0 1024x576x24 \
    -auth "${check_dir}/runtime/gdm/Xauthority" -nolisten tcp -noreset \
    >"${check_dir}/xvfb-cookie.log" 2>&1 &
cookie_pid=$!
wait_for_display "${cookie_display}"

discovery="${check_dir}/display-discovery-check"
# A beacon environment: no XAUTHORITY, an empty home, one runtime directory.
# Each scenario sets the runtime directory and, when it inherits one, a DISPLAY.
discovery_runtime=""
discovery_display=""
discovery_attach() {
    local expectation="$1"
    local protected="$2"
    shift 2
    local environment=(env -i PATH="$PATH" HOME="${check_dir}/home"
        XDG_RUNTIME_DIR="${discovery_runtime}")
    if [ -n "${discovery_display}" ]; then
        environment+=(DISPLAY="${discovery_display}")
    fi
    "${environment[@]}" "${discovery}" attach "${library_path}" \
        "${check_dir}/fifo-discovery" 1024 576 "${expectation}" "${protected}" "$@"
}

# DISPLAY inherited without its cookie: the runtime directory's file is found.
discovery_runtime="${check_dir}/runtime" discovery_display=":${cookie_display}" \
    discovery_attach exact "${cookie_display}"
# No DISPLAY: the local socket is found, and its cookie with it.
discovery_runtime="${check_dir}/runtime" discovery_display="" \
    discovery_attach lowest "${cookie_display}"
# Control: without that cookie the protected display is refused for another one.
discovery_runtime="${check_dir}/runtime-empty" discovery_display=":${cookie_display}" \
    discovery_attach other "${cookie_display}"
# No DISPLAY and no display-manager file: a same-user session process names both.
discovery_runtime="${check_dir}/runtime-empty" discovery_display="" \
    discovery_attach lowest "${cookie_display}" \
        "${check_dir}/runtime/gdm/Xauthority" ":${cookie_display}"
