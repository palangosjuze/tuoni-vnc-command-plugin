# Beacon-tunneled VNC contract

The command exposes a standard RFB 3.8 byte stream to one operator raw or browser
VNC client at a time. The only TCP listener is owned by the Java command job on
the Tuoni server. It also serves a dependency-free HTML/JavaScript viewer and
RFC 6455 adapter from the same port. The
exec-unit opens no target port: RFB bytes travel through the command's existing
beacon IPC channel.

## Operator configuration

```json
{
  "port": 5901,
  "bindAddress": "0.0.0.0",
  "maxFps": 8,
  "viewOnly": false,
  "clipboard": true
}
```

`port` is required and is the Tuoni-server-side VNC listener port. `bindAddress`
defaults to all IPv4 server interfaces (`0.0.0.0`); an explicit `127.0.0.1`
keeps it loopback-only. `maxFps` defaults to 8 and is limited to 1..30.
`viewOnly` defaults to false; when true, pointer, key, and clipboard input are
ignored. `clipboard` defaults to true and controls RFB ClientCutText support.
Only one viewer may be attached at a time; sequential reconnects are accepted
while the ongoing Job remains active. Closing a viewer detaches it without ending
the command. Stopping the Job and a Tuoni command stop are both operator stops on
every platform: the exec-unit releases pressed keys and buttons, sends the NOTICE
`Desktop session stopped by the operator.`, and completes with the success
terminal. A transport/session failure, including a failure to release that input,
ends the command as failed.

## Browser transport

`GET /` and `GET /vnc/<job-token>/` return the no-store browser client. The page
uses a random per-Job, same-origin `/vnc/<job-token>/ws` WebSocket. Only a
complete WebSocket upgrade marks a viewer attached; ordinary HTTP requests and
malformed/TLS probes are closed locally and produce no FastTrack record. Browser
frames are masked, bounded binary/continuation messages; target DATA is emitted
as unmasked binary frames. Ping/pong/close are handled locally. WebSocket message
boundaries do not change the RFB byte stream, and Java splits client messages at
the 65536-byte FastTrack DATA boundary.

Raw RFB is server-first while HTTP is client-first. The shared listener therefore
waits up to 400 milliseconds for an exact HTTP `GET ` prefix. No initial bytes
select raw RFB; any other initial data is closed without reaching the target.
This adds a bounded startup delay to raw viewers. The direct listener is plain
HTTP/WebSocket; HTTPS requires TLS termination that preserves Host, Origin, and
the HTTP/1.1 Upgrade.

The native startup payload contains all resolved configuration values so every
exec-unit validates the same contract, even though `port` and `bindAddress` are
used only by the Java-side listener:

| Offset | Width | Encoding |
| --- | ---: | --- |
| 0 | 1 | protocol version, exactly `1` |
| 1 | 1 | flags: bit 0 input enabled, bit 1 clipboard enabled; other bits zero |
| 2 | 1 | maximum frames/second, 1..30 |
| 3 | 1 | reserved, exactly zero |
| 4 | 2 | listener port, unsigned little-endian, 1..65535 |
| 6 | 2 | bind-address UTF-8 byte length, unsigned little-endian, 1..255 |
| 8 | variable | strict UTF-8 bind address, no BOM or terminator |

Trailing bytes, malformed UTF-8, reserved bits, and invalid bounds are rejected.

## Relay records

Each command update and result payload is one or more application records. A
record is `type:u8 | payloadLength:u32_le | payload`. The maximum record payload
is 262144 bytes. Types are:

| Type | Direction | Meaning |
| ---: | --- | --- |
| 1 | Java to exec-unit | `ATTACH`, empty; a viewer has connected |
| 2 | Both | `DATA`, opaque RFB stream bytes |
| 3 | Java to exec-unit | `DETACH`, empty; the viewer closed cleanly |
| 4 | Exec-unit to Java | `NOTICE`, strict UTF-8 session information |
| 5 | Java to exec-unit | `SHUTDOWN`, empty; gracefully stop the ongoing Job/command |

An empty `DATA` record is a no-op. `SHUTDOWN` is sent alone and makes the
exec-unit stop accepting relay input; it releases the current viewer state and
completes successfully. A malformed relay record, an application record in the
wrong direction, or input after the bounded queue is closed fails the command.

Java sends `ATTACH` only after accepting the VNC socket, so the RFB server does
not emit its server-first banner before a viewer exists. Native callbacks copy
validated records into a bounded per-invocation queue; the entrypoint thread is
the sole RFB state owner. Result delivery may split or combine records, so Java
retains at most one bounded partial record between `parseResult` calls.

## RFB profile

The target implements RFB 3.8 with the `None` security type inside the already
authenticated command tunnel. Set the Java listener to explicit loopback and
use SSH forwarding when it should not be reachable directly.
Supported client messages are SetPixelFormat, SetEncodings (at most 1024 entries),
FramebufferUpdateRequest, KeyEvent, PointerEvent, and ClientCutText (UTF-8 with
the RFB legacy Latin-1 fallback). The default
pixel format is 32-bit little-endian true color; 8-, 16-, and 32-bit true-color
formats with valid component maxima/shifts are accepted. Raw is the initial
encoding; if the viewer sends SetEncodings, encoding 0 must be present. Raw rectangles are
sent in bounded chunks. Incremental requests use 64x64 dirty-tile comparison;
nonincremental requests send the requested region. The framebuffer is limited
to 32767 pixels per dimension and 33554432 total pixels. The total-pixel bound
still admits a horizontal four-monitor 4K desktop while bounding every capture,
dirty-frame comparison, and browser decode allocation.

Windows unions the current physical-pixel modes of every display attached to the
desktop, captures that bounding virtual rectangle under a per-monitor-aware thread
context, and restores the inherited beacon DPI context on detach. RFB pointer
pixels are normalized to `0..65535` and injected with absolute `SendInput` plus
`MOUSEEVENTF_VIRTUALDESK`, keeping 100%, scaled, and mixed-DPI monitor layouts in
the same space without a per-monitor scale guess. If Windows cannot scope DPI
awareness per thread, both capture and proportional absolute input remain in the
same legacy virtualized virtual-desktop space instead of mixing logical and
physical bounds. Linux implements X11 11.0 and
XTEST directly over bounded POSIX sockets. Capture and pointer injection both use
the selected X screen's root; ordinary RandR/Xinerama monitors therefore share one
combined framebuffer and coordinate space. It reads the current
MIT-MAGIC-COOKIE-1 authority without writing files and carries no Xlib, libXtst or
libxcb dependency. Independently numbered X screens are not composed, XWayland
capture remains compositor-dependent, and native Wayland is not implemented.
The operation does not switch users or sessions.

The Linux client accepts local display names (`:N`, `unix:N`, and
`host/unix:N`), the current hostname, and explicit `tcp/` localhost or numeric
IPv4/IPv6 display endpoints. Arbitrary DNS display names are rejected so a
resolver cannot outlive the invocation's bounded cleanup.

Display selection keeps the inherited `DISPLAY` first with its inherited
authority (`XAUTHORITY`, else `~/.Xauthority`). When that is missing or
unusable, the exec-unit searches for the same user's graphical session: the
local displays that user's other processes already name in their environment
(most referenced first, each tried with the authority file named beside it),
then the remaining `/tmp/.X11-unix/X<N>` sockets in numeric order. Every
display then tries the user's other cookie files: the inherited authority,
`$XDG_RUNTIME_DIR/gdm/Xauthority`, `$XDG_RUNTIME_DIR/.mutter-Xwaylandauth*`,
and LightDM's `/var/run/lightdm/<user>/xauthority` and
`/run/lightdm/<user>/xauthority`. Displays are tried in that order and each
exhausts its files before the next display, so an unprotected server does not
win merely because a protected display's cookie is not in its first file; the
inherited display may use at most half of the attempts. The search tries at
most 8 displays and 16
display/file pairs within 8 seconds, reads at most 256 same-user process
environments and 128 KiB of each, skips other users' processes without reading
them, writes nothing, and never switches users. Its failure texts are
unchanged: no candidate at all reports `No valid current-user DISPLAY is
available`, a server that accepts no connection reports `The current-user X
display is not reachable`, and a reachable server that no file authenticates
reports `The current-user X display could not be authenticated`.
