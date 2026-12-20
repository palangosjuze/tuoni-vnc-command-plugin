# Understanding the command exec-units

Read this orientation after the plugin's [project context](../AGENTS.md), before
the detailed skill workflow. It describes this generated plugin's three current
VNC implementations; source and runtime verification remain separate facts.

For a subset of OSs, architectures, or formats, read [support scope](support-scope.md).
The full inventory below describes the starting template; it does not override
the developer's explicit support limits.

## Terms and boundaries

| Term | Meaning in this template |
| --- | --- |
| Exec-unit | The component that runs inside the agent host. It is separate from the Java server plugin. |
| Source family | One implementation in one language/platform directory. There are three families below. |
| Entrypoint | The first function called in an exec-unit; it coordinates that invocation's lifetime. |
| Artifact / format | A generated representation of source code. Several formats can share one source family. |
| Helper | Shared support code used by an entrypoint, such as connection and resource management. Its presence does not mean every optional feature is active. |
| Java plugin | Server-side registration, validation, artifact selection, and result presentation. Its JAR is not another exec-unit. |
| Payload bytes | Data belonging to this command, such as configuration or result text. This use of "payload" does not mean a payload-program template. |

The Java plugin and exec-unit run in different processes. The local host
connection is a separate layer from the command's configuration and result data.
Do not infer Java behavior from a similarly named C# or C++ helper.

## All source families and formats

| Source family | Starting source | Advertised artifacts | Existing default |
| --- | --- | --- | --- |
| Managed Windows, C# | [Program.cs](../exec-code/win/Program.cs) | Windows x86/x64: `DOTNET_EXE`, `DOTNET_DLL` | RFB 3.8 over ongoing relay records, current desktop capture, input and clipboard. |
| Native Windows, C++ | [Main.cpp](../exec-code/win-native/command-vnc/Main.cpp) | Windows x86/x64: `SHELLCODE_NATIVE`, `NATIVE_LIB` DLLs | Independent RFB/current-desktop implementation with the same application protocol and no CLR dependency. |
| Linux, C++ | [Main.cpp](../exec-code/linux/command-vnc/Main.cpp) | Linux x64: `NATIVE_LIB` shared library | Current-user X11 RFB/current-desktop implementation. |

The two managed formats share the C# behavior and require a compatible CLR.
The native Windows runtime is also linked into non-packaged stdcall input DLLs and
converted into architecture-specific shellcode; both packaged formats are a separate
C++ implementation, not the managed DLL under another filename. Windows
and Linux both use the `NATIVE_LIB` label but have different source and artifacts.
A format label or architecture declaration is not evidence that an artifact was
built or exercised successfully.

The managed DLL method sidecar is metadata, not a fourth source implementation.
The Java JAR packages server classes and execution resources; it does not replace
the three source families. Build output directories contain generated files,
not the authoritative explanation of the source's behavior.

## Follow one ongoing VNC invocation

1. **Java accepts configuration.** The schema requires the server-side port and
   resolves listener, input/clipboard, and frame-rate defaults.
2. **The exec-unit initializes.** It establishes its local host connection and
   checks the versioned binary configuration, then advertises ongoing/block/stoppable
   delivery.
3. **A viewer attaches.** Java sends bounded RFB ATTACH/DATA records over FastTrack;
   native sends DATA/NOTICE records as ongoing results.
4. **Java relays output.** The command parser forwards only RFB DATA to the active
   socket and appends NOTICE text to `output`.
5. **The invocation finishes.** The source attempts one terminal outcome on a
   usable connection and releases its owned resources. A broken connection cannot
   establish successful delivery merely because a reporting function was called.

Viewer DETACH resets per-viewer desktop/input/protocol state without ending the
Job. Job Stop sends application SHUTDOWN. A host stop request (the operator
stopping the command) is also a clean end with the success terminal; a host or
transport error selects failure.

## What differs behind the same result

| Family | Where lifetime is described by the current source |
| --- | --- |
| Managed Windows | The entrypoint coordinates callbacks, VNC session state, outcome reporting, and joined pipe cleanup in a finalization block. |
| Native Windows | [Main.cpp](../exec-code/win-native/command-vnc/Main.cpp) owns a scoped pipe and the final report. The utility's reader is cancelled and joined when that pipe is destroyed. |
| Linux | The entrypoint owns a scoped connection, callback queue and per-viewer desktop object; it stops and joins the FIFO listener before return. |

The shared visible result does not imply identical worker or cleanup behavior.
Likewise, a Java status hook does not demonstrate that exec-unit work has ended.
The project context records known lifecycle limitations and unavailable checks.

## Reading and reporting accurately

- Use the [README](../README.md#use) for the public operator
  contract and [AGENTS.md](../AGENTS.md) for current project facts.
- Identify the source family before interpreting a file. A C# change says nothing
  by itself about either C++ implementation.
- Treat a source implementation, an illustrative example, and a TODO as different
  states. Never describe an example's fields or output as already implemented.
- Keep source review, compilation, packaging, and host runtime observations
  separate. Report a check as unverified when it was not run.
- For a documentation-only review, check the linked files, terminology, and skill
  mirrors. Documentation checks establish no new build or runtime evidence.

This guide is copied with the plugin. Its relative links should resolve within
that copy; [context maintenance](project-context.md) explains where to record
changed facts without carrying template verification into a new instance.
