# Beacon-tunneled VNC command plugin

This command provides an interactive current-user desktop through an existing
Tuoni beacon. A normal RFB 3.8/VNC client connects to a port on the Tuoni server;
the target opens no port and installs no VNC service.

## Demo

[![Browser VNC viewer driving a Windows 10 desktop through a Tuoni beacon](docs/demo-poster.jpg)](docs/demo.mp4)

The 25-second recording (2x speed) shows a Tuoni server on Linux driving a
Windows 10 target: `vnc --port 8888` is started from the agent console, the
viewer at `http://<tuoni-server>:8888/` connects, text is typed and pasted into
Notepad on the target, and a Command Prompt is opened and used. See
[Reproduce the demo](#reproduce-the-demo).

## Use

Start the command from an agent console and choose an unused port on the Tuoni
server:

```text
vnc --port 5901
```

Equivalent JSON, including defaults, is:

```json
{
  "port": 5901,
  "bindAddress": "0.0.0.0",
  "maxFps": 8,
  "viewOnly": false,
  "clipboard": true
}
```

The default binds all Tuoni-server interfaces. Open the self-contained browser
client at the server address; no target-side port is opened:

```text
http://tuoni-server-ip:5901/
```

The same port accepts a normal raw VNC viewer:

```sh
vncviewer tuoni-server-ip:5901
```

To restrict the listener to the Tuoni host instead, explicitly use
`--bindAddress 127.0.0.1`, forward it from the operator workstation, and open:

```sh
ssh -N -L 5901:127.0.0.1:5901 user@tuoni-server
```

```text
http://127.0.0.1:5901/
```

You can also set `bindAddress` to one specific server interface. Direct TLS is not
terminated by the plugin; `https://`/`wss://` works when a TLS reverse proxy
forwards HTTP/1.1 Upgrade with the original Host and Origin to this Job port.
The VNC leg uses RFB SecurityType None because authentication is delegated to
the Tuoni/SSH/VPN boundary; do not expose that listener to an untrusted network.
`maxFps` accepts 1..30. `viewOnly=true` disables keyboard,
pointer, and clipboard input. A viewer may disconnect and reconnect while the
ongoing Job stays active. Stopping the Job or stopping the ongoing command are
both operator stops: the exec-unit releases pressed keys and buttons, reports a
clean completion, and the Job ends `FINISHED` instead of failed. Transport,
relay, capture and malformed-viewer errors remain failures.

The browser and raw viewers can type, click, move the pointer, scroll, and send
clipboard text using normal VNC ClientCutText support. The self-contained UI has
Fit and scrollable 100% modes, fullscreen, framebuffer/scale diagnostics, and a
responsive clipboard toolbar. Every display mode maps pointer events through the
canvas's live rendered bounds back to the original framebuffer pixel.

Windows captures every attached desktop monitor as one bounding virtual-desktop
rectangle. It reads each display's current mode in physical pixels (outside DPI
virtualization), temporarily enters a per-monitor capture context, and injects
absolute pointer coordinates across the entire virtual desktop with `SendInput`.
The inherited beacon thread context is restored on detach, so 125/150/200% and
mixed-DPI desktops do not mix logical capture bounds with physical input. The
legacy fallback, where per-thread DPI awareness is unavailable, deliberately
uses virtualized capture bounds and proportional virtual-desktop input together
rather than mixing them with physical mode bounds. The session does not switch
users, logon sessions, or integrity levels.

Desktop geometry is re-read before every frame, so monitor, resolution, scale
and RDP changes resize the framebuffer through the RFB DesktopSize
pseudo-encoding instead of leaving a stale capture rectangle and pointer extent.
Pointer events are normalised to pixel centres of the captured union, and the
move plus its button transitions travel in one `SendInput` batch, so a click
lands where the viewer drew it. Moves that queued up with an unchanged button
mask collapse to the newest position, and viewer input queued behind a frame is
applied between relay records rather than after the frame. A refused
`SendInput` (elevated or secure foreground window) drops only those events and
is reported once in the command output. The native Windows DLL and shellcode
also forward target clipboard text to the viewer (RFB ServerCutText); managed
Windows keeps the viewer-to-target direction only.

Linux uses the selected X11 screen's root pixels for both capture and XTEST input.
A normal RandR/Xinerama multi-monitor desktop exposes all outputs through that one
root, so its complete combined framebuffer is captured and clicks remain in the
same coordinate space. Independently numbered X screens are not composed into one
synthetic framebuffer; native Wayland remains outside this X11 implementation.

## Build

Use a Linux shell (WSL on Windows), GNU Make, and Docker configured for Linux
containers. From this folder, run:

```sh
make build
```

The plugin JAR and supported Windows/Linux execution artifacts are written to
`build/`. Native Windows shellcode is exported as
`command-vnc.native32_shellcode` and `command-vnc.native64_shellcode`; the
explicitly managed alternatives are `command-vnc-execunit.dotnet_exe` and
`command-vnc-execunit.dotnet_dll`. See the [build guide](docs/building.md) for
platform requirements and focused build targets.

`make install` builds the plugin, copies its JAR into `PLUGIN_DIR` (default:
`/srv/tuoni/plugins/server`), and runs `tuoni server restart`. The copied standalone
[installer](scripts/install/install-plugin.sh) resolves Tuoni in the current
user's PATH and login shell, then root's login shell through sudo. It supports
root's standard `/srv/tuoni/tuoni` installation and checks for Tuoni before
copying. Use `PLUGIN_DIR=/path/to/plugins` or `TUONI=/path/to/tuoni` to override
the destination or executable. Generated plugins retain this target even when
OSs or exec-unit formats are restricted.

Skills build with Docker unless the user explicitly requests another route. If Docker
is missing or unusable, inform the user and report the blocked build; do not fall
back to local tools. The local build examples below apply only to an explicitly
requested non-Docker route.

Java output: `java-plugin/build/libs/command-plugin-vnc-0.0.1.jar`.

For a direct Linux build, run `bash exec-code/linux/build_linux.sh` on Linux with
`g++`. This writes `exec-code/linux/build/command-vnc-linux.native64_so`. To build it
inside Docker and extract it for Gradle, run `make build-linux`.

For an explicitly requested local build, additionally run:

```powershell
msbuild exec-code/win/command-vnc-execunit.csproj /p:Configuration=Release /p:ExecUnitFormat=dotnet-exe
msbuild exec-code/win/command-vnc-execunit.csproj /p:Configuration=Release /p:ExecUnitFormat=dotnet-dll
```

Managed artifacts appear in `bin/Release/dotnet-exe/` and
`bin/Release/dotnet-dll/` under `exec-code/win/`. The default managed format is
`dotnet-exe`; shellcode is built from the native Windows DLLs. Unsupported
`ExecUnitFormat` values fail the managed build.

Use `make build-windows-native` to build/export the Windows native DLLs and produce
matching-architecture native shellcode through the separate stdcall input wrappers.

## Tested with

- Tuoni server 0.17.4 (official Docker deployment) on Kali Linux x64. The plugin
  in the demo was built from this tree with `make build` (Docker) on 2026-12-20.
- Windows 10 22H2 x64 target, command delivered as native shellcode
  (`SHELLCODE`), viewed with Firefox on Linux through the bundled page (the demo).
- Linux x64: the Xvfb fixture suite `exec-code/linux/test_x11_desktop.sh`
  (full-root capture, XTEST input, clipboard, operator stop and session
  discovery). It has not been recorded on a physical multi-monitor desktop.
- Windows desktop geometry: the managed reflection fixture
  `exec-code/win/tests/Win32GeometryCheck.cs`; mixed-DPI physical hardware was
  not available.

## Reproduce the demo

1. Build and install the plugin as described under [Build](#build), then restart
   the Tuoni server.
2. Run a beacon inside the logged-on user's desktop session on the target (a
   Windows desktop, or a Linux X11/XWayland desktop; not a service or Session 0).
3. In the agent console run `vnc --port 8888`. The output prints
   `VNC listener: 0.0.0.0:8888` and `Web UI: http://<Tuoni-server-IP>:8888/`.
4. Open `http://<tuoni-server-ip>:8888/` in a browser and click the desktop to
   send input: type into the focused window, paste text with the **Paste**
   button, and open applications from the Start menu.
5. Stop the command or the Job. Pressed keys and buttons are released and the
   session ends as a clean stop.

## How it works

`VncBridgeJob` owns the only TCP listener, on the Tuoni server. `GET /` returns
the bundled page and a same-origin, per-Job WebSocket capability; these ordinary
HTTP requests never attach to the target. The WebSocket adapter unwraps browser
RFB bytes and frames target RFB bytes. A conforming raw client sends nothing
until it receives the server-first RFB banner, so a bounded initial read keeps
raw VNC available on the same port. After one viewer connects the Job sends
bounded ATTACH/DATA/DETACH records with the SDK FastTrack command
update path. The agent delivers them to the in-process exec-unit as `0x39`
messages. The exec-unit implements RFB 3.8, captures only on framebuffer-update
requests, and returns dirty raw rectangles as ongoing `0x30` result records.
`VncCommand.parseResult` reassembles split records and writes only their RFB bytes
to the viewer socket. No raw framebuffer is persisted as a Tuoni command result.

The target component remains in the beacon process, opens no target listener,
starts no child process or service, and writes no payload or framebuffer file.
The default Windows `SHELLCODE_NATIVE` resources are x86/x64 native C++ modules,
so they do not load the CLR. The explicitly managed `DOTNET_EXE` and `DOTNET_DLL`
alternatives use the same protocol and require a compatible .NET Framework/CLR.
Donut is used only at build time on non-packaged, full-code native DLLs whose
stdcall wrapper matches its x86 ABI; it is not a target-side package or runtime dependency.
Windows desktop/input APIs are name-masked and resolved from system modules at
runtime; native release artifacts strip static/debug symbols. The Linux library
speaks X11/XTEST itself and statically includes its C++ runtime. Frame delivery is
request-driven, dirty-tiled, bounded, and rate limited. These measures remove the
usual VNC service, port, process, file, and clear-text network indicators; screen
capture/input API use and sustained C2 traffic can still be detected by products
that monitor that behavior.

Windows uses the current interactive virtual desktop with GDI, SendInput, and
the user clipboard. Linux carries its own X11/XTEST wire client with no Xlib,
libXtst, libxcb, or helper dependency; it uses the inherited `DISPLAY` and the
current user's MIT-MAGIC-COOKIE-1 authority without creating files. A beacon
started outside the desktop (service, SSH, cron) inherits neither, so an
unusable inherited display makes it look for the same user's logged-in session
instead: the X displays that user's processes already use, then local X
sockets, each tried with that user's cookie files. A machine with no same-user
X server is still refused. Native X11 is the supported
Linux desktop path; XWayland capture remains compositor-dependent and native
Wayland is not implemented. Secure/locked desktops, Windows Session 0,
other logon sessions, and windows above the beacon's integrity level are not
made accessible by this user-context command. A beacon in Windows session 0
(service, SSH or scheduled-task context) or on a non-interactive window station
(native Windows only) is detected at startup: the command publishes the reason
and fails at once instead of waiting without a picture. There is no in-session
workaround, because this command never creates a process in another logon
session; run the agent inside the logged-on user's session.

The exact configuration payload, relay record layout, bounds, and RFB profile
are in [the protocol contract](docs/vnc-protocol.md).

## Credits and licence

This plugin is released under the [MIT License](LICENSE). It contains and builds
on:

- The Tuoni example plugin template
  ([shell-dot/tuoni-example-plugins](https://github.com/shell-dot/tuoni-example-plugins),
  MIT): plugin layout, `scripts/`, the build and install scripts, the
  `exec-unit-utils/` and `exec-code/linux/common/` IPC helpers, the agent
  skills under `.agents/` and `.claude/`, and the guides under `docs/`. The
  native Windows helpers originate from `commands_default/common/CommonCppExecUnit`
  in [shell-dot/tuoni](https://github.com/shell-dot/tuoni); their import is
  recorded in `exec-code/win-native/exec-unit-utils/UPSTREAM.json`.
- The [Tuoni](https://github.com/shell-dot/tuoni) plugin SDK
  (`com.shelldot:tuoni-plugin-sdk`), referenced at compile time only.
- [Jackson](https://github.com/FasterXML/jackson) 3.2.4 (Apache-2.0), shaded
  into the plugin JAR.
- [Donut](https://github.com/TheWover/donut) (BSD-3-Clause),
  `exec-code/win/donut.exe`, used at build time only to convert the native
  Windows DLLs into shellcode.

## Developer notes

| File under `java-plugin/src/main/java/com/example/tuoni/command/vnc/` | Purpose |
| --- | --- |
| `VncCommandPlugin.java` | Plugin initialization and command template registration |
| `VncCommandTemplate.java` | Name, description, schema, compatibility, validation, and factory |
| `VncCommand.java` | Exec-unit generation, native configuration, result relay, and cleanup |
| `VncBridgeJob.java` | Tuoni-side VNC listener and FastTrack byte bridge |
| `VncCommandConfigurationSchema.java` | VNC listener/session configuration schema |

To implement the entire command from a prompt, use `$command-implement` in Codex
or `/command-implement` in Claude Code. The [implementation skill](.agents/skills/command-implement/SKILL.md)
coordinates configuration, logic, and output through builds, verification, and
project-context updates. It is included in this folder and in generated plugins.

To add configuration fields across Java and the Windows/Linux exec-units, use
`$command-conf` in Codex or `/command-conf` in Claude Code. The skill is included
in this folder and in plugins created from this template.

To implement command behavior with minimal result output, use `$command-logic`
in Codex or `/command-logic` in Claude Code.

To change what users see or receive from a command, use `$command-output` in
Codex or `/command-output` in Claude Code.

The plugin-root [AGENTS.md](AGENTS.md) stores the current implementation context; [CLAUDE.md](CLAUDE.md) directs Claude to that shared context. Each template skill reads and updates it so later tasks retain the plugin's decisions, contracts, checks, and remaining work.

The following guides are copied into generated plugins:

| Task | Guide |
| --- | --- |
| Understand every exec-unit family, format, and current default | [Exec-unit overview](docs/execunit-overview.md) |
| Limit requested support to selected OSs, architectures, or formats | [Support scope and coverage](docs/support-scope.md) |
| Implement a complete command with only the needed features | [Implementation recipe and worked trace](docs/implementation-recipes.md) |
| Adapt an existing Java/native command pair | [Existing plugin patterns](docs/existing-plugins.md) |
| Maintain context for later commands and skills | [Context maintenance](docs/project-context.md) |
| Add configuration and validate its payload encoding | [Configuration walkthrough](docs/configuration.md) |
| Extend native behavior and preserve IPC ownership | [Native runtime](docs/native-runtime.md) |
| Keep one checked terminal success/failure report | [Command completion](docs/command-completion.md) |
| Check message IDs, framing, updates, and stop handling | [IPC reference](docs/execunit-ipc.md) |
| Parse and format complete or streaming results | [Output examples](docs/output.md) |
| Add dependencies, build, and verify the JAR | [Build guide](docs/building.md) |
| Check the exported JAR and isolated Java initialization | [Java verification](docs/java-verification.md) |
| Compare real encoders, decoders, and IPC framing | [Payload verification](docs/payload-verification.md) |
