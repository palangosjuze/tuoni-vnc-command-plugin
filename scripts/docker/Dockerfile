ARG BUILDER_IMAGE=ghcr.io/shell-dot/tuoni-java-builder:0.15.0

# Build the explicitly managed .NET alternatives.
FROM mono:6 AS csharp-build
WORKDIR /build/exec-code/win
COPY exec-code/win/ .
RUN set -eu; \
    for format in dotnet-exe dotnet-dll; do \
        msbuild command-vnc-execunit.csproj /p:Configuration=Release /p:PostBuildEvent= /p:ExecUnitFormat="$format"; \
    done; \
    mcs -out:/tmp/win32-geometry-check.exe tests/Win32GeometryCheck.cs; \
    mono /tmp/win32-geometry-check.exe \
        bin/Release/dotnet-exe/command-vnc-execunit.dotnet_exe

# Build the Linux x64 native execunit with the same ABI as the examples.
FROM --platform=linux/amd64 ubuntu:18.04 AS linux-build
ENV DEBIAN_FRONTEND=noninteractive
RUN if ! apt-get update; then \
        sed -i \
            -e 's|http://archive.ubuntu.com/ubuntu|http://old-releases.ubuntu.com/ubuntu|g' \
            -e 's|http://security.ubuntu.com/ubuntu|http://old-releases.ubuntu.com/ubuntu|g' \
            /etc/apt/sources.list; \
        apt-get update; \
    fi \
    && apt-get install -y --no-install-recommends g++ xvfb \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /build/exec-code/linux
COPY exec-code/linux/ .
RUN bash ./build_linux.sh
RUN bash ./test_x11_desktop.sh

FROM scratch AS linux-artifacts
COPY --from=linux-build /build/exec-code/linux/build/command-vnc-linux.native64_so \
     /command-vnc-linux.native64_so

# Cross-compile Windows x86/x64 native DLLs and verify their loader contract.
FROM debian:bookworm-slim AS windows-native-build
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        g++-mingw-w64-i686-posix g++-mingw-w64-x86-64-posix python3 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /build
COPY exec-code/win-native/ exec-code/win-native/
COPY scripts/verify_windows_native.py scripts/verify_windows_native.py
RUN bash exec-code/win-native/build_windows.sh

# Convert non-packaged full-code DLLs with Donut-compatible entry wrappers to
# matching-architecture shellcode. The module remains patchable at runtime.
FROM debian:bookworm-slim AS shellcode-build
RUN apt-get update \
    && apt-get install -y --no-install-recommends wine python3 \
    && rm -rf /var/lib/apt/lists/*
ENV WINEDEBUG=-all \
    WINEDLLOVERRIDES=mscoree,mshtml= \
    WINEARCH=win64
WORKDIR /build
COPY exec-code/win/donut.exe exec-code/win/donut.exe
COPY --from=windows-native-build \
     /build/exec-code/win-native/build/command-vnc.native32_shellcode_input_dll \
     /build/exec-code/win-native/build/shellcode-input-x86.dll
COPY --from=windows-native-build \
     /build/exec-code/win-native/build/command-vnc.native64_shellcode_input_dll \
     /build/exec-code/win-native/build/shellcode-input-x64.dll
COPY scripts/verify_native_shellcode.py scripts/verify_native_shellcode.py
RUN wine exec-code/win/donut.exe -a 1 -z 1 -e 2 -b 3 \
        -m shellcode_start -p QQQWWWEEE \
        -o exec-code/win-native/build/command-vnc.native32_shellcode \
        -i exec-code/win-native/build/shellcode-input-x86.dll \
    && test -s exec-code/win-native/build/command-vnc.native32_shellcode \
    && wine exec-code/win/donut.exe -a 2 -z 1 -e 2 -b 3 \
        -m shellcode_start -p QQQWWWEEE \
        -o exec-code/win-native/build/command-vnc.native64_shellcode \
        -i exec-code/win-native/build/shellcode-input-x64.dll \
    && test -s exec-code/win-native/build/command-vnc.native64_shellcode \
    && python3 scripts/verify_native_shellcode.py \
        exec-code/win-native/build/command-vnc.native32_shellcode \
        exec-code/win-native/build/command-vnc.native64_shellcode

FROM scratch AS windows-native-artifacts
COPY --from=windows-native-build /build/exec-code/win-native/build/command-vnc.native32_dll \
     /command-vnc.native32_dll
COPY --from=windows-native-build /build/exec-code/win-native/build/command-vnc.native64_dll \
     /command-vnc.native64_dll
COPY --from=shellcode-build /build/exec-code/win-native/build/command-vnc.native32_shellcode \
     /command-vnc.native32_shellcode
COPY --from=shellcode-build /build/exec-code/win-native/build/command-vnc.native64_shellcode \
     /command-vnc.native64_shellcode

# Package all rebuilt execunit formats into the Java plugin.
FROM ${BUILDER_IMAGE} AS gradle-seed

FROM gradle-seed AS java-build
ENV GRADLE_USER_HOME=/opt/gradle-home
WORKDIR /build
COPY --from=windows-native-build /build/exec-code/win-native/build/command-vnc.native32_dll \
     /build/exec-code/win-native/build/command-vnc.native32_dll
COPY --from=windows-native-build /build/exec-code/win-native/build/command-vnc.native64_dll \
     /build/exec-code/win-native/build/command-vnc.native64_dll
COPY --from=shellcode-build /build/exec-code/win-native/build/command-vnc.native32_shellcode \
     /build/exec-code/win-native/build/command-vnc.native32_shellcode
COPY --from=shellcode-build /build/exec-code/win-native/build/command-vnc.native64_shellcode \
     /build/exec-code/win-native/build/command-vnc.native64_shellcode
COPY java-plugin/ java-plugin/
COPY --from=csharp-build /build/exec-code/win/ /build/exec-code/win/
COPY --from=linux-build /build/exec-code/linux/build/command-vnc-linux.native64_so \
     /build/exec-code/linux/build/command-vnc-linux.native64_so
WORKDIR /build/java-plugin
ARG GRADLE_CACHE_ID
RUN --mount=type=cache,id=${GRADLE_CACHE_ID},target=/opt/gradle-home,from=gradle-seed,source=/opt/gradle-home,sharing=locked \
    sh ./gradlew build --no-daemon --build-cache

# Export managed alternatives without native-shellcode conversion.
FROM scratch AS dotnet-artifacts
COPY --from=csharp-build /build/exec-code/win/bin/Release/dotnet-exe/command-vnc-execunit.dotnet_exe \
     /command-vnc-execunit.dotnet_exe
COPY --from=csharp-build /build/exec-code/win/bin/Release/dotnet-dll/command-vnc-execunit.dotnet_dll \
     /command-vnc-execunit.dotnet_dll
COPY --from=csharp-build /build/exec-code/win/bin/Release/dotnet-dll/command-vnc-execunit.dotnet_dll_method \
     /command-vnc-execunit.dotnet_dll_method

# Export the full set of artifacts by default.
FROM scratch AS artifacts
COPY --from=windows-native-artifacts / /
COPY --from=dotnet-artifacts / /
COPY --from=linux-build /build/exec-code/linux/build/command-vnc-linux.native64_so \
     /command-vnc-linux.native64_so
COPY --from=java-build /build/java-plugin/build/libs/command-plugin-vnc-0.0.1.jar \
     /command-plugin-vnc-0.0.1.jar
