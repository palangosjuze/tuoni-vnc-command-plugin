# Windows native DLLs and shellcode

The command supports Windows x86 and x64 `NATIVE_LIB` DLLs and `SHELLCODE_NATIVE`
alongside its explicitly managed formats. Java selects `command-vnc.native32_dll` /
`command-vnc.native64_dll`, or the corresponding `command-vnc.native32_shellcode` /
`command-vnc.native64_shellcode`, using the target process architecture. Native DLL
exec-units set `ExecUnit.entrypoint` to `start`; shellcode invokes that export through Donut.
ARM and unknown architectures remain unsupported. Linux continues to use its
separate `run(readPipe, writePipe)` ABI.

The Windows export is:

```cpp
extern "C" __declspec(dllexport) void __cdecl start(const char* pipeName);
```

The DLL loader supplies the unprefixed local named-pipe name directly. For shellcode,
Donut stores the same argument as ASCII and Java replaces its exact nine-byte
`QQQWWWEEE` marker before execution. It converts a non-packaged full-code DLL whose
sole `shellcode_start(void*)` WINAPI export calls the same invocation owner; this
matches Donut's x86 parameter ABI. Native DLL bytes are not patched, and the packaged
DLL retains only the undecorated cdecl `start` export.
The native implementation is [Main.cpp](../exec-code/win-native/command-vnc/Main.cpp);
extend it alongside the C# and Linux implementation when adding behavior.

[The utility sources](../exec-code/win-native/exec-unit-utils/README.md) are copied
unchanged from `commands_default/common/CommonCppExecUnit`: `CommunicationNamedPipes`,
`CommunicationNamedPipesCommand`, and `TLV`. Their provenance manifest records the
reference file hashes. A MinGW include shim preserves the upstream header spelling.
The build force-includes [Win32Compatibility.h](../exec-code/win-native/compat/mingw/Win32Compatibility.h)
to supply `ERROR_UNHANDLED_EXCEPTION` only when the installed headers omit it.

[Main.cpp](../exec-code/win-native/command-vnc/Main.cpp) directly owns the pipe and
the terminal outcome. It selects bounded structured-command options, calls
`TryConnect`, and distinguishes an empty configuration from connection failure.
It installs update/stop callbacks before connection. The utility reader copies
bounded relay records into the invocation queue; its destructor cancels I/O and
joins that reader before the DLL returns.

The runtime validates the VNC startup payload, serves sequential RFB viewers, and
returns success only for application SHUTDOWN. DETACH returns to readiness; host
stop, malformed input, transport, capture or injection failure returns failure.
Every send is checked, and a failed write ends reporting on that pipe.
Defensive catches contain unexpected library/runtime exceptions while the scoped
pipe still permits a failure completion attempt.

Build from this plugin root with `make build`. The standalone
`make build-windows-native` target cross-compiles both DLLs in Docker using MinGW,
then converts non-packaged full-code input DLLs separately with
`-a 1/-a 2 -z 1 -e 2 -b 3 -m shellcode_start -p QQQWWWEEE`. It writes packaged
DLL/shellcode pairs to `exec-code/win-native/build/` for Gradle, plus `build/`.
The full build embeds both pairs in the JAR and exports them with the other formats.
The standalone native build does not build Java or the managed formats.

The [native build script](../exec-code/win-native/build_windows.sh) statically links
compiler runtimes. The [PE verifier](../scripts/verify_windows_native.py) rejects
wrong architectures, managed images, missing/decorated/extra exports, forwarded
exports and dependencies outside the allowed Windows system DLLs. The Java
`execUnitFormatsCheck` also checks native PE roles and architecture-specific resource
selection across both generation methods. `verify_native_shellcode.py` rejects empty
conversion output, an absent/ambiguous ASCII argument marker, or the old managed
UTF-16 marker. These checks do not execute DLLs or shellcode.

After building, run the [runtime check](../scripts/check_windows_native_runtime.py)
on Windows with Python matching the DLL architecture:

```powershell
python scripts/check_windows_native_runtime.py build/command-vnc.native64_dll --mode command
```

Use a 32-bit Python interpreter for `command-vnc.native32_dll`. The check uses isolated
child processes and real local named pipes to exercise normal behavior, invalid
configuration, startup/reporting disconnects, repeated invocations and immediate
unload. It checks command completion/output or idle listener lifetime, and observes
handle growth. The harness is a local peer simulation; a real agent's final status
and deployed loader behavior still require integration verification. A watchdog
fails a hung/crashed child. Do not report any of these runtime checks as passed
unless they actually ran against fresh DLLs.
