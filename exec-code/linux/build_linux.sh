#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
output_dir="${1:-${script_dir}/build}"
mkdir -p "$output_dir"

"${CXX:-g++}" -std=c++11 -fPIC -shared -fvisibility=hidden -Os -pthread \
    -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,-z,defs \
    -Wl,--strip-all \
    -I"${script_dir}/common" \
    "${script_dir}/common/TLV.cpp" \
    "${script_dir}/common/CommunicationNamedPipes.cpp" \
    "${script_dir}/command-vnc/X11Wire.cpp" \
    "${script_dir}/command-vnc/DesktopRuntime.cpp" \
    "${script_dir}/command-vnc/Main.cpp" \
    -o "${output_dir}/command-vnc-linux.native64_so"

if readelf -d "${output_dir}/command-vnc-linux.native64_so" \
    | grep -Eq 'NEEDED.*(libstdc\+\+|libgcc|libxcb|libX11|libXtst|libdl)'; then
    printf '%s\n' 'Linux exec-unit retained a forbidden runtime dependency.' >&2
    exit 1
fi

# The native-lib loader calls run(). An agent that advertises no exec-unit
# capability receives this library through the legacy shellcode form instead
# and calls main() with the two FIFO paths; without either symbol the command
# silently does nothing on that agent.
for symbol in run main; do
    if ! readelf --dyn-syms -W "${output_dir}/command-vnc-linux.native64_so" \
        | awk -v wanted="${symbol}" '$4 == "FUNC" && $5 == "GLOBAL" && $6 == "DEFAULT" \
            && $8 == wanted { found = 1 } END { exit found ? 0 : 1 }'; then
        printf 'Linux exec-unit does not export %s.\n' "${symbol}" >&2
        exit 1
    fi
done
