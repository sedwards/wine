# Native RDP virtual desktops in Wine

## Status and scope

This branch implements an experimental headless RDP graphics backend,
including cross-process DIB composition, Explorer background capture,
fixed display metadata, an opt-in loopback-only FreeRDP peer worker,
NLA credential configuration, uncompressed bitmap tiles, remote input,
reconnect, winecfg selection and termsv.exe control.

**Milestone: interactive RDP proof of concept (December 19, 2026).**
The developer reported a successful Linux x86-64 session with FreeRDP
3.33.1: NLA authentication, activation, remote Notepad rendering,
window dragging and text entry all worked after b07929e and b5aae45.
This is an integration smoke test, not a production security or
compatibility qualification. Redraw lag remains; no measured FPS or
latency baseline has yet been collected. Wrong-password and wrong-user
rejection, reconnect, sustained load and other platforms remain to be
validated. Without explicit transport configuration only local
composition is enabled. The next phase implements low-latency graphics and experimental
accelerated application presentation. The changes below are source
implementations awaiting build and runtime validation.

The objective is to run a Wine Explorer virtual desktop without an X server,
Wayland compositor, macOS WindowServer/Quartz graphics driver, Xvfb or xrdp.
FreeRDP supplies the server-side RDP protocol; Wine remains responsible for
Windows application execution, desktop and window state, GDI rendering and
session policy. Initial scope is one desktop and one active remote peer.

## Architectural roadmap: TermService and standalone RDP deployment

This roadmap is incremental. Preserve the functioning one-peer Explorer
backend until the service-owned replacement passes regression tests.

### Phase 1 — consolidate TermService (source implementation)

The separate termsrv.exe desktop-control executable is retired. Its commands
are now explicit arguments to Wine's existing termsv.exe. Running termsv.exe
without arguments retains the Windows SCM TermService dispatcher; the SCM
service does not yet own the RDP listener. Provisioning and diagnostic
helpers now live in programs/termsv.

    ./wine termsv.exe /host

The transitional foreground /host mode launches and supervises Explorer
with a 1024x768 fallback RDP desktop and a null child command. The
supervisor explicitly starts Explorer on WinSta0\\Default rather than
inheriting its own desktop; Explorer still creates and attaches to
shell itself. This addresses a suspected startup-context regression
when the direct Explorer command works but /host fails at desktop
owner creation. Runtime validation is required. It requires
the certificate, key, SAM and account environment settings. Explorer still
owns the transport and authenticates the peer. The existing connection-time
resize transaction applies the requested client size. This is not yet the
listener-first session manager.

If /host fails at desktop owner creation, compare with the direct
Explorer command in the same dedicated prefix and with identical
environment variables. Shut down that prefix's wineserver before
each test (all its applications will terminate). Enable
WINEDEBUG=+rdpdrv,+explorer,+win,+winstation to log the owner rejection,
actual window station and desktop, and the supervised child exit
status. Do not call GetDesktopWindow to probe an uninitialized
desktop; it can start Explorer itself.

From within the RDP desktop, termsv.exe /start, /status, /disconnect and
/stop replace the previous owner-control commands. Stopping the listener
preserves applications; stopping the host ends the dedicated Wine instance.
Do not use bare termsv.exe as the Explorer child (it is the SCM dispatcher).

### Phase 2 — Linux systemd deployment (transitional implementation)

Use an ordinary dedicated Linux user and an exclusive Wine prefix. The
supplied user unit supervises /host, not the Windows SCM dispatcher.
Install Wine from this branch first, or override both ExecStart and
ExecStop with matching absolute paths to wine and wineserver in the
build tree. Do not mix system Wine and the RDP build.

    umask 077
    mkdir -p "$HOME/.config/systemd/user" "$HOME/.config/wine-rdp"
    mkdir -p "$HOME/.local/share/wine-rdp"
    install -m 644 programs/termsv/wine-rdp.service "$HOME/.config/systemd/user/"
    install -m 600 programs/termsv/server.env.example "$HOME/.config/wine-rdp/server.env"

Edit server.env and substitute absolute credential paths. Systemd
EnvironmentFile does not expand shell variables or tilde. Create the
key, certificate and SAM as described in section 6. Initialize the
dedicated prefix with the same Wine build:

    env -u DISPLAY -u WAYLAND_DISPLAY WINE_RDP_ONLY=1 \
        WINEPREFIX="$HOME/.local/share/wine-rdp/prefix" wineboot --init
    systemctl --user daemon-reload
    systemctl --user enable --now wine-rdp.service
    systemctl --user status wine-rdp.service
    journalctl --user -u wine-rdp.service -f

An administrator may enable boot-time operation without a login via
loginctl enable-linger USER. Type=simple does not imply listener readiness;
check the journal and loopback port. The existing listener binds 127.0.0.1;
use an SSH tunnel for remote access. Do not expose this experimental
server directly to the Internet. Stopping the unit terminates the entire
dedicated prefix's wineserver; never share the prefix with unrelated
applications. Test shutdown, restart, invalid credentials, bind conflicts
and restart after failure.

### Phase 3 — listener-first session manager (planned)

Move FreeRDP listener and peer lifetime into a TermService-owned native
transport worker, isolated from GUI threads and WinPR/Wine ABI mixing.
Integrate SCM stop and foreground service mode with a common supervisor.
Listen before starting Explorer; authenticate with NLA and validate
account, dimensions, color depth, fast-path and resource limits before
allocating a session. A TCP connection alone must not launch a desktop.

Introduce a session state machine (listening, authenticating, creating,
active, disconnected, terminating) and per-session private, bounded,
versioned IPC for framebuffer/damage, input, cursor, audio and display
transactions. Keep the peer in the transport process; do not reconnect
the client or hand off a partially negotiated TLS socket. Create an
interactive window station and named desktop in an appropriate Wine
security context; start Explorer with explicit STARTUPINFO desktop
selection and the negotiated mode. Reuse the existing compositor and
wait for readiness before activation. Handle shell crashes, timeouts,
failed creation, disconnect, reconnect and logoff separately. Ensure stop
unblocks peer and IPC waits, joins workers and closes handles. Start
with one authenticated session per dedicated prefix; a Wine desktop
alone is not a user security boundary. Multi-user isolation needs a
separate design for Wine tokens, registry/display state and prefixes.

### Phase 4 — reproducible FreeRDP dependencies (planned)

Document and pin the custom FreeRDP 3.33.1 build, exact source revision,
distribution package versions, CMake options, codec development packages
and runtime shared libraries. Configure currently probes freerdp3, winpr3
and optional freerdp-server3 (3.33+ for RDPGFX); RDPSND requires matching
server APIs. FreeRDP 2/classic bitmap fallback is distinct from full
RDP-only deployment. Record how to confirm actual codec capabilities
(raw, AVC420, AVC444, software and hardware encoding) with configure
output, pkg-config, library dependencies and client negotiation tests.
Recover the exact custom build flags from the known working build;
do not assume distribution packages provide every codec.

### Phase 5 — minimal Ubuntu OCI image (planned)

Use a pinned Ubuntu base, multi-stage compilation, matching custom
FreeRDP artifacts and only the runtime shared libraries, fonts, locale
and Wine components required by the headless build. Configure with
--enable-rdp-only --with-freerdp --disable-win16 --enable-win64.
Run as an unprivileged user with an external persistent Wine prefix and
read-only mounted credentials. Do not bake secrets into image layers.
Use a foreground TermService supervisor as entrypoint, without systemd
inside the container, with signal propagation, readiness and resource
limits. A published port alone will not expose a listener bound to
container loopback; design opt-in remote access explicitly. Defer
legacy 32-bit and new WoW64 support until 64-bit deployment is stable.

### Phase 6 — live client resizing (planned)

Initial connection and reconnect already support bounded client-selected
resolution. Live changes require the RDP Display Control dynamic virtual
channel (MS-RDPEDISP), matching FreeRDP server API probes and validated
monitor layouts. Start with a single monitor; coalesce rapid resizes,
preserve applications and reuse the existing owner resize transaction.
Publish display mode, resize compositor, refresh shell work area and
notify applications. Coordinate input mapping, framebuffer generations,
classic bitmap refresh and RDPGFX surface/encoder resets. Do not block
the peer on the GUI owner while holding the transport lock. Test repeated
resizing, full screen, reconnect, invalid sizes, allocation failure,
active D3D applications and disconnect during resize. Multiple monitors,
per-monitor DPI and RemoteApp are later work.

### Additional milestones

- Automated headless CI for authentication, reconnect, shutdown, input,
  graphics, codecs and audio.
- Explicit configuration schema, readiness, structured logs and resource
  accounting; separate session/transport policy from graphics.
- Security review: credential rotation, rate limits, bounded handshakes
  and frame queues, authenticated IPC, isolated prefixes and least privilege.
- Codec negotiation and telemetry before accelerated D3D/OpenGL presentation.
- Opt-in clipboard and drive redirection with an explicit security policy.

## 1. Invocation and configuration

Explorer in this branch already accepts
`/desktop=name[,widthxheight[,driver]]`. In programs/explorer/desktop.c,
manage_desktop() passes the optional driver name to load_graphics_driver(),
which loads wine<name>.drv and publishes GraphicsDriver under the desktop's
volatile video GUID. Other processes load that driver via win32u/driver.c.

Explicit driver selection (configure NLA credentials first, see section 6):

    ./wine explorer /desktop=shell,1024x768,rdp termsv.exe /start

The shorter form selects RDP when the registry enables it for the
named virtual desktop:

    ./wine explorer /desktop=shell,1024x768 termsv.exe /start

The last argument is a Windows command that Explorer starts AFTER selecting
the driver and creating the desktop; termsv.exe cannot by itself select a
driver early enough. Do not infer a graphics backend from executable names.

The winecfg Graphics checkbox "Serve this virtual desktop over RDP" stores
an opt-in REG_SZ value "rdp" under HKCU\\Software\\Wine\\Explorer\\DesktopDrivers
using the selected desktop name (Default or application name). Explicit
driver arguments override it. The existing virtual-desktop availability
check is retained, including the macOS restriction. No global Graphics
value is changed. Unchecking RDP or disabling virtual desktop mode clears
the named preference. For the explicitly named shell desktop, use:

    ./wine reg add 'HKCU\\Software\\Wine\\Explorer\\DesktopDrivers' /v shell /t REG_SZ /d rdp /f

This enables the original /desktop=shell,1024x768 termsv.exe /start syntax.
The selected driver and startup configuration apply to a new desktop.
Explicit RDP load or owner startup failures stop before the child command.

A newly created RDP desktop opts out of wineserver's one-second idle
close timeout. It remains available when the last application exits or
the client disconnects. Persistence is not inherited by other desktops
and does not alter an existing named desktop. Stop the listener with
termsv.exe /stop; explicitly close the desktop or terminate the isolated
prefix's wineserver to end the session. For the full Wine Start menu and
taskbar use the special name shell, or enable the shell on another name:

    ./wine reg add 'HKCU\Software\Wine\Explorer\Desktops\rdptest' /v EnableShell /t REG_DWORD /d 1 /f
    ./wine explorer /desktop=rdptest,1024x768,rdp termsv.exe /start

Restart the prefix's wineserver after rebuilding the persistence change.
Regression test with no applications running, after closing the final
application, and after client disconnect/reconnect; normal non-RDP
virtual desktops must still close on idle.

## 2. Components

    Windows applications / Explorer
                |
          user32 / gdi32 / win32u
                |
           winerdp.drv (PE)
                | Wine Unix calls
           winerdp.so (native)
                | local surface IPC
      desktop owner / compositor
                | framebuffer + damage / input
          FreeRDP listener + peer
                | TLS + authentication
             RDP client

The PE DLL handles Wine driver entry and Unix-call dispatch, following
winewayland.drv's split architecture. The native Wine-facing driver
registers user_driver_funcs using __wine_set_user_driver() and
WINE_GDI_DRIVER_VERSION only once it can provide a usable backend.
rdp_transport.c is the FreeRDP/WinPR-facing translation unit. Do not
mix native WinPR and Wine definitions of HANDLE, WCHAR, BOOL and related
types in one translation unit. Use a narrow C boundary of fixed-width
values, opaque handles and explicitly owned buffers.

Explorer is the initial desktop owner. Each application may load
winerdp.drv, but applications must never create their own TCP listeners.
Use the desktop GUID and a per-user, private IPC endpoint to identify
the owner, enforce permissions and avoid cross-prefix/desktop collisions.
programs/termsv delegates start, stop, status and disconnect to Explorer
using a private integer-only window message. The transport uses a native
owner worker thread. A helper process may later provide stronger crash
isolation. No network workers are started in DllMain.

## 3. Headless display and software composition

Use the existing Wine virtual desktop, not a fake host display connection.
Study winewayland.drv/display.c, winex11.drv/desktop.c,
winewayland.drv/window_surface.c, include/wine/gdi_driver.h and win32u
surface handling. Implement a single synthetic adapter, monitor and
32-bit mode via pUpdateDisplayDevices. Implement pCreateDesktop where
needed, validate width/height and use existing Wine display settings
and device-manager callbacks. Start with a fixed resolution and 96 DPI.

Implement pCreateWindowSurface, pWindowPosChanged, pDestroyWindow and
the required window lifecycle callbacks. Reuse win32u's software DIB/GDI
rendering and window_surface helpers rather than implement every GDI call.
Wine applications run in separate processes: per-process DIBs are not
a complete desktop. Transfer committed surface pixels and damage to the
owner via authenticated local IPC and bounded shared-memory buffers;
use the Wine desktop/window identifiers, z-order, visible regions, shape,
position and alpha to compose a single top-down 32-bit framebuffer.
Handle child windows, popup stacking, move/resize and expose damage.
Serialize metadata and buffer lifetime, validate sizes/strides/offsets
and clip dirty rectangles. A 1024x768 BGRA framebuffer uses 3 MiB; use
checked arithmetic and bounded queues. Clear newly exposed regions and
send a complete frame after reconnect.

Initial renderer: CPU-only GDI; OpenGL, Vulkan, Direct3D acceleration,
GPU capture, hardware codecs, dynamic display resize and multiple monitors
are not promises for the first milestone.

## 4. FreeRDP transport

rdp_transport.c uses a native IPv4 TCP listener and FreeRDP's server-side
peer API (freerdp_peer_new, context, initialization, event handles,
callbacks and BitmapUpdate). The native listener is hard-coded to
127.0.0.1 and accepts one active peer at a time. Only the worker operates
the peer. The owner publishes a latest-frame copy under a short mutex;
the worker keeps a separate snapshot and a last-sent image. It compares
64x32 tiles, packs changed rectangles as bottom-up 32-bit BGRA raw
bitmaps, and sends at most 128 tiles per iteration. A blocked peer drains
its output buffer before new updates. Activation, refresh and reconnect
force complete refreshes; intermediate frames may be skipped. The
client must request the fixed desktop resolution, 32-bit color and
fast-path output. Classic bitmap output remains the default. Optional
RDPGFX uses drdynvc exclusively for graphics, with raw or AVC420 output.
A duplicate socket descriptor permits shutdown to interrupt an active
handshake/peer, and the owner checks a 30-second handshake deadline.

Prefer FreeRDP 3 with FreeRDP 2 as a build-time fallback for the common
listener API; maintain any incompatible server APIs in the transport
adapter, not in the Wine graphics code. The core libfreerdp exports the
listener API. Additional server-channel libraries (freerdp-server2/3)
will be detected only when their functionality is used.

## 5. Input and lifecycle

Translate RDP keyboard scancodes (including extended and release flags),
Unicode input, mouse motion/buttons/wheel and synchronization into Wine
input events through the appropriate win32u injection path. Deliver on
a Wine-aware desktop thread, respecting focus, capture, coordinate bounds
and keyboard layout. Release pressed keys/buttons on disconnect.
Support reconnect to the existing desktop; do not terminate applications
on a network interruption. On desktop shutdown signal the worker, close
listener/peer, join threads, release IPC/surfaces and unregister state
in dependency order. Never wait for a worker under the loader lock.

## 6. Security and experimental connection setup

The network transport is opt-in and refuses root execution. It binds
only 127.0.0.1, never a public interface. All of the following owner
environment variables must be configured to start a listener:

    WINE_RDP_CERT=/absolute/path/server.crt
    WINE_RDP_KEY=/absolute/path/server.key
    WINE_RDP_SAM=/absolute/path/SAM
    WINE_RDP_USER=rdpuser

WINE_RDP_PORT is optional (default 3389; accepted range 1024-65535).
The paths must be regular files and not symbolic links. Key/SAM must be
owned by the Unix user and inaccessible to group/other. The certificate
must be owned by the user or root and not group/other writable. The
configured username must have a nonempty NT hash in the SAM. FreeRDP 3
also parses the RSA certificate and key at startup; FreeRDP 2 checks
their usability during the TLS handshake. Use a matching RSA pair.

NLA/CredSSP is required: plain TLS-only and legacy RDP negotiation are
disabled. FreeRDP 3 explicitly enables NTLM and excludes Kerberos for
local SAM accounts. SAM lookup lengths exclude the terminating NUL.
FreeRDP 3.33+ uses SspiNtlmHashCallback to validate the actual NTLM
account and supply its response key; FreeRDP still verifies the password
proof and completes CredSSP before Logon authorizes the session. Older
versions use the populated Logon identity. Activation and input require
that FreeRDP marks the peer authenticated. No password is stored in Wine's
registry. The SAM contains password-equivalent hashes; protect it like
a private key. The service is not an OS account login system: an
authenticated peer controls the owning Wine desktop and its Unix user's
applications. Do not expose this unvalidated implementation directly
to a LAN or the Internet.

Example development setup on a POSIX host, using a disposable prefix.
The following generates a self-signed test certificate and SAM; use
a trusted certificate for deployment and verify the certificate on
the client rather than disabling certificate checks.

    umask 077
    mkdir -p "$HOME/.config/wine-rdp"
    openssl req -x509 -newkey rsa:3072 -nodes -days 30 \\
        -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1' \\
        -keyout "$HOME/.config/wine-rdp/server.key" \\
        -out "$HOME/.config/wine-rdp/server.crt"
    chmod 600 "$HOME/.config/wine-rdp/server.key"
    python3 programs/termsv/create-sam.py rdpuser "$HOME/.config/wine-rdp/SAM"
    export WINE_RDP_CERT="$HOME/.config/wine-rdp/server.crt"
    export WINE_RDP_KEY="$HOME/.config/wine-rdp/server.key"
    export WINE_RDP_SAM="$HOME/.config/wine-rdp/SAM"
    export WINE_RDP_USER=rdpuser
    export WINE_RDP_PORT=3390
    export WINEPREFIX=/tmp/wine-rdp-test
    export WINEDEBUG=+rdpdrv,+explorer
    env -u DISPLAY -u WAYLAND_DISPLAY ./wine explorer /desktop=shell,1024x768,rdp termsv.exe /start

The provisioning helper prompts for a dedicated password (at least
12 characters), hashes it with OpenSSL via stdin, and creates the SAM
without printing the password/hash or overwriting an existing file.
Python and OpenSSL are provisioning tools, not runtime requirements.

From a remote workstation use an SSH tunnel to the host:

    ssh -N -L 3390:127.0.0.1:3390 user@wine-host

Then connect an RDP client to 127.0.0.1:3390 as rdpuser, using NLA,
1024x768, 32-bit color and the verified server certificate. For a
FreeRDP client (the executable name may be xfreerdp3 or xfreerdp):

    wlfreerdp3 /v:localhost:3390 /u:rdpuser /size:1024x768 /bpp:32 /sec:nla '/auth-pkg-list:ntlm,!kerberos'

This was the tested client on Wayland (the Wayland client is deprecated;
use the SDL3 client or X11 client when available). Keep certificate
verification enabled. For an interactive smoke test, launch notepad.exe
instead of termsv.exe: the configured listener starts automatically.

Do not put passwords in command-line arguments. The first connection
must be validated using a disposable account and prefix; also verify
wrong passwords, unknown users and TLS-only/RDP-only clients are rejected.

The termsv.exe command is an owner control client, not a second listener.
Run it inside the existing RDP desktop:
  /start starts/reuses the listener with the owner's env
  /status reports the loopback port or compositor-only state
  /disconnect disconnects the current peer without closing applications
  /stop stops the TCP listener without closing the compositor

With all WINE_RDP_* variables unset, explicit RDP desktop selection
continues to support in-memory composition with no TCP listener.
Partial credential configuration or a bind failure aborts owner startup.
Optional RDPGFX and RDPSND playback are described below. No clipboard,
drive, printer or microphone is forwarded.

## 7. Build integration

configure.ac adds --without-freerdp / --with-freerdp. The automatic
probe prefers matching freerdp3 and winpr3 pkg-config modules and falls back
to freerdp2 and winpr2 if the required listener, peer, NLA, WinPR and settings APIs cannot link.
No FreeRDP headers are included in the PE DLL.
Optional missing dependencies disable the module; an explicitly requested
dependency fails configure if neither version works.
Use FREERDP3_CFLAGS/FREERDP3_LIBS or FREERDP2_CFLAGS/FREERDP2_LIBS for
target-specific dependency overrides. Native cross builds must use target
Unix pkg-config paths and libraries, never MinGW or host-architecture libs.

Regenerate configure from configure.ac after build-system changes with the repository's Autoconf
version (2.73 at the time of writing), then configure in a separate build
directory. For example on Debian, install the matching FreeRDP development
package and pkg-config (freerdp3-dev or freerdp2-dev, depending on distro).

    autoconf
    mkdir -p ../wine-rdp-build
    cd ../wine-rdp-build
    ../wine/configure --with-freerdp
    make -j2

Adapt the source path and architecture-specific flags to your build.
This experimental backend is deliberately NOT counted as a usable graphics driver by
the existing X11/Wayland/macOS configuration checks. For a headless
experimental build, explicitly pass --without-x --without-wayland if needed;
the existing Wine prerequisites and other optional dependencies still apply.
Use --without-freerdp to verify that normal Wine builds are unaffected.

After building, with an isolated Wine prefix, select rdp explicitly and
enable WINEDEBUG=+rdpdrv,+explorer to observe driver registration, monitor
setup, surface creation and flushes. Explicit RDP selection fails early
when the graphics driver or owner cannot start.

## 7.1 Software framebuffer implementation

framebuffer.c provides a bounded native BGRA image, dirty rectangle union,
generation tracking, 32-bit DIB updates (including bottom-up conversion),
1-bit MSB-first shape masks, constant/per-pixel premultiplied alpha and
clipped source-over composition. No FreeRDP or Wine headers are required
for the pixel implementation itself.

window_surface.c uses Wine's window_surface_create() to allocate DIBs and
publishes a private copy of dirty pixels from the flush callback while Wine
holds the surface lock. A separate scene mutex serializes the snapshot
and geometry lifetime. The process-local memory budget is 128 MiB for
DIBs and retained color buffers, excluding Wine's own ancillary allocations.
The per-image bound is 64 MiB / 8192 pixels per dimension. The process-local
composition hook remains useful for isolated development. Shared surfaces
now use the mapped pixels as the retained cache rather than allocating a
third copy. Explorer assembles the desktop-wide image using wineserver's
top-level ordering. Explorer now paints wallpaper and launchers into
a 32-bit memory DIB and passes it to the compositor as its background.
Direct arbitrary screen DC readback/drawing, exact visible regions and
layered child windows still need separate work. The driver advertises
one synthetic monitor; the creator records its mode and Explorer
publishes dimensions on the desktop window for other processes. The
1024x768 bootstrap mode is used only when no size is published.
Dynamic resize and non-96-DPI behavior still need validation.

Standalone pixel regression test from the source root:

    cc -std=c99 -Wall -Wextra -Werror -DRDP_FRAMEBUFFER_STANDALONE \\
        -Idlls/winerdp.drv dlls/winerdp.drv/framebuffer.c \\
        dlls/winerdp.drv/tests/framebuffer.c -o /tmp/rdp-framebuffer-test
    /tmp/rdp-framebuffer-test

Development smoke test (unset WINE_RDP_* credentials/port; no remote listener):

    WINEPREFIX=/tmp/wine-rdp-test WINEDEBUG=+rdpdrv,+explorer \\
        env -u DISPLAY -u WAYLAND_DISPLAY ./wine explorer /desktop=shell,1024x768,rdp notepad.exe

Look for driver registration, display and surface trace output. Do not
expect an RDP client to connect.

## 7.2 Desktop owner and shared surface protocol

Explorer explicitly starts winerdp.drv's owner after creating a named
virtual desktop and before starting its shell or child command. The PE
exports use fixed-width Unix-call parameters (native and WoW64), with
a 64-bit integer encoding the synchronous background DIB pointer.
Explorer publishes a global atom containing the private socket pathname
on its desktop window. A Wine-created compositor worker ticks on its own
performance-counter deadline (60 Hz target by default, configurable
15–240 Hz). Explorer's timer services only owner maintenance: background
painting and resize transactions. Input and ordinary composition do not
depend on the timer, including during filtered nested message loops.
Explorer removes the property and stops/joins the workers on normal exit.
An explicit rdp selection that cannot load or start fails before launching
the requested application. No listener is created in DllMain.

ipc.c creates a random per-desktop 0700 directory under /tmp and a 0600
Unix datagram socket. The versioned fixed-width message contains HWND,
Wine PID, producer generation and dimensions; SCM_RIGHTS passes a
read-only descriptor. shared_surface.c creates a private 0600 backing file
inside that directory, opens independent writer/reader descriptions,
unlinks the file, and maps it MAP_SHARED. The pixel mapping contains a
fixed-size metadata header followed by premultiplied BGRA pixels. No
bitmap pixels travel through the socket. File-backed mappings can be
paged to the host filesystem; the design assumes the Unix user is
trusted (not a sandbox boundary against processes of the same UID).
A crash may leave the empty private endpoint directory/socket, but normal
shutdown removes it and anonymous mappings are reclaimed on last close.

A writer holds the process scene lock and an exclusive flock while
publishing pixels and geometry; the owner takes a nonblocking shared
flock and never calls Wine with a surface lock held. Independent open
descriptions make this work even for Explorer's own surfaces. A busy
writer postpones a desktop frame rather than displaying a partial image.
Each producer sends a registration once the surface is visible and has
pixels; socket queue pressure is retried by subsequent flush/position
callbacks. The owner validates dimensions, file type, owner, permissions,
length, link count, descriptor access, HWND/PID and desktop parent,
limits registrations to 256 surfaces and mapped bytes to 256 MiB, and
replaces older generations. There is not yet an acceptance ACK or recovery
from owner capacity rejection; add these before production.

compositor.c takes a wineserver top-level window-list snapshot each
tick and composites from bottom to top into an opaque scratch framebuffer.
It checks live window ownership and visibility, skips minimized windows,
and retires destroyed/dead surfaces. The retained final image is swapped
only after successful composition and tracks a bounding rectangle of
changed pixels. The full redraw guarantees old positions are cleared.
The background comes from Explorer's offscreen DIB. Per-window position
comes from win32u callbacks; mixed DPI, clipping/child surfaces and races
during window-tree changes need integration testing. A compositor mutex
excludes owner background/resize transactions from ordinary composition;
the transport copies the frame into its own snapshots before transmission.

rdp_input.c consumes a bounded 512-event native queue on a dedicated
Wine thread attached to the same desktop. It uses NtUserSendHardwareInput
with SEND_HWMSG_DESKTOP and raw pixel coordinates. wineserver validates
that the caller belongs to the desktop window's owning process and that
the window is the caller's own desktop top window, then uses normal focus,
capture and hit-testing instead of targeting the desktop window itself.
This fixes SendInput rejection on a non-current input desktop. It
handles scancodes, extended keys, Unicode, absolute mouse motion,
buttons, horizontal/vertical wheel and keyboard toggle synchronization.
On disconnect or queue overflow it discards outstanding events and
releases tracked keys/buttons before processing a new peer. This still
uses Wine's current input-desktop switching; independent concurrent
sessions, cursor shapes, relative mouse motion, uncommon E1 sequences,
keyboard layouts and mixed DPI need further work.

Standalone bitmap tile test (no Wine or FreeRDP needed):

    cc -std=c99 -Wall -Wextra -Werror -DRDP_FRAMEBUFFER_STANDALONE \\
        -Idlls/winerdp.drv dlls/winerdp.drv/bitmap.c \\
        dlls/winerdp.drv/tests/bitmap.c -o /tmp/rdp-bitmap-test
    /tmp/rdp-bitmap-test

Standalone descriptor/mapping regression test (POSIX host):

    cc -std=c99 -D_GNU_SOURCE -Wall -Wextra -Werror \\
        -DRDP_FRAMEBUFFER_STANDALONE -Idlls/winerdp.drv \\
        dlls/winerdp.drv/framebuffer.c dlls/winerdp.drv/ipc.c \\
        dlls/winerdp.drv/shared_surface.c dlls/winerdp.drv/tests/shared_surface.c \\
        -o /tmp/rdp-shared-surface-test
    /tmp/rdp-shared-surface-test

The previous PPM capture facility was useful for the pre-transport
milestone. It is no longer needed for ordinary integration tests.
The PPM writer and WINE_RDP_FRAME_DUMP have been removed. Use the RDP
client and numeric performance counters instead. Existing captures can
contain sensitive application content; remove them when no longer needed. Retain the
in-memory framebuffer, shared window surfaces and last-sent state
needed for composition, damage detection and reconnect.

## 8. Implementation milestones and validation

1. Build-only scaffold and dependency probe (implemented). Test FreeRDP
   3, FreeRDP 2, no dependencies, explicit disable, explicit missing
   dependency and native/WoW64 builds. No TCP listeners should appear.
2. Synthetic display and per-desktop driver selection; winecfg checkbox;
   verify metrics and basic window creation with DISPLAY and
   WAYLAND_DISPLAY unset. Make explicit selection fail closed.
3. Cross-process software compositor (initial implementation); verify Explorer, Notepad, menus,
   overlapping windows, invalidation, movement and resource cleanup.
4. Authenticated loopback transport, bitmap updates and input
   (interactive smoke test passed with FreeRDP 3.33.1 on Linux x86-64).
   Test FreeRDP 2, mstsc and macOS Windows App. Verify auth rejection,
   disconnect/reconnect, output throttling and deterministic teardown.
5. termsv.exe control utility, named winecfg configuration and lifecycle
   (initial source implementation). Direct non-loopback deployment remains
   deliberately disabled pending security and integration review. Add
   screen DC readback/drawing, surface registration acknowledgement,
   fixed-mode enforcement, exact clipping, and broader regression tests.
6. Optional clipboard, audio, dynamic resolution, RDPGFX and GPU paths,
   only after baseline security and correctness.

Target Linux x86-64 first, then ARM64 and RISC-V64, and finally macOS/BSD
where the native dependencies are available. Test with a fresh Wine
prefix and verify no X11/Wayland/Quartz driver is loaded for RDP desktops.
Run existing user32/gdi32 tests and ordinary graphics-driver regressions
with RDP disabled.

## 9. Performance and gaming roadmap

The existing software path is the correctness fallback. Work in
reviewable changesets and do not equate a nominal timer frequency
with measured presented FPS. Keep RDP NLA and the loopback-only listener
unchanged during this phase.

### Phase A — low-latency software desktop

1. Remove the PPM file writer; add opt-in aggregate timing and byte
   counters (monotonic clocks, no image contents). Count input queue
   delay, composition time, committed frames, publication/skipped
   frames, tiles/bytes submitted, write blocking and refreshes.
   Keep the current interactive smoke test as a baseline.
2. Replace the fixed 50 ms owner timer with configurable frame pacing:
   default target 60 Hz; allow 30/60/90/120/144 Hz requests with a
   bounded range. A Windows message timer is an interim solution;
   use a monotonic deadline and a waitable/wakeable owner loop for
   accurate higher rates. Advertise a consistent synthetic refresh
   rate; correct the observed duplicate DISPLAY1/DISPLAY2 geometry
   (1024x1536 virtual screen for a 1024x768 RDP desktop).
3. Add a native worker wake event to the FreeRDP event handles so
   publishing a changed frame wakes the transport immediately.
   Preserve single-thread peer ownership, bounded work and prompt
   shutdown. Wake the desktop on input/surface updates with a
   coalesced notification; keep a periodic recovery tick.
4. Track per-surface serials, old/new bounds, dirty tiles and z-order
   invalidation. Recompose only affected regions, including uncovered
   pixels after moves, resize, minimize, destruction and alpha changes.
   Skip idle composition and unchanged snapshots. Keep a full-refresh
   fallback and compare incremental output against full composition
   in regression tests.
5. Batch compatible bitmap rectangles per BitmapUpdate within negotiated
   protocol/fragmentation limits; replace the fixed 128-tile-per-50-ms
   budget with bounded byte/time work, fairness and immediate continuation
   when work remains. Use the newest completed frame, drop superseded
   unsent work, and never queue unbounded stale frames or lose refresh
   damage. Avoid full-frame copies where ownership permits.

Targets (not measurements): responsive 60 Hz desktop at 1080p on
suitable hardware/network; 120 Hz or higher when measured client,
encoder, transport and compositor capacity permit. Raw BGRA at 1080p60
is about 498 MB/s (3.98 Gbit/s) before overhead, so increasing timers
alone is not a gaming solution. A client does not universally negotiate
one maximum FPS in classic bitmap mode. Measure frame age, throughput
and client presentation; adapt to congestion, not just refresh metadata.

### Phase B — RDP graphics pipeline and compression

6. Probe matching freerdp-server3 (and supported optional codec APIs).
   Add a narrowly scoped drdynvc/RDPGFX channel manager in the transport
   worker. Negotiate client graphics capabilities; create/map an RDPGFX
   surface and send frame boundaries, track acknowledgements and bound
   in-flight frames. Keep classic bitmaps for unsupported clients.
   Do not enable unrelated clipboard/device/drive forwarding.
7. Implement software H.264/AVC420 encoding first using available
   FreeRDP codec support or an optional encoder adapter; negotiate AVC444
   only where supported and useful for text. Consider other codecs only
   after checking client support. Handle keyframes, reset, resize,
   color conversion and reconnect. Add adaptive bitrate/frame pacing
   and drop obsolete frames under backpressure.
8. Introduce optional hardware encoding (Linux VA-API initially on
   supported Intel/AMD devices; NVENC on supported NVIDIA devices,
   then VideoToolbox on macOS). Detect capabilities and preserve software
   encoding and classic bitmap fallback. Compare CPU use, quality,
   latency and actual encoder FPS.

### Phase C — accelerated Wine application rendering

9. Add a headless GPU capability probe and adapter mapping (DRM render
   nodes, Vulkan physical-device UUID and matching PCI identity). Build
   Wine with Vulkan enabled; verify the actual renderer rather than
   silently using a software Vulkan ICD. No X11 or Wayland requirement.
10. Implement RDP client_surface lifecycle using pCreateClientSurface
    and the existing win32u surface callbacks. For OpenGL investigate
    the existing win32u EGL pbuffer/framebuffer paths and surfaceless
    EGL; present into a bounded readback surface before optimizing.
    For Vulkan investigate the existing null-driver VK_EXT_headless_surface
    mapping in win32u/vulkan.c and pVulkanInit/driver surface hooks.
    A headless surface is not itself a capture mechanism: implement
    explicit swapchain image acquisition, capture before presentation,
    synchronization, format/layout/queue ownership and resize handling.
    Where headless WSI is unavailable, evaluate explicit virtual
    swapchains rather than requiring a host compositor. Start with
    a simple native Vulkan triangle and OpenGL test.
11. Feed completed GPU frames to the existing desktop compositor,
    initially via asynchronous staging readback. Integrate DXVK
    (D3D9/10/11) and vkd3d-proton (D3D12) only after native Vulkan
    presentation is validated; test wined3d OpenGL independently.
    Preserve normal GDI windows, layering, clipping and window movement.
12. Add an optional Linux GPU-native path using compatible external
    memory / DMA-BUF formats, modifiers, fences and a GPU compositor.
    Pass GPU buffers across processes with validated descriptors and
    lifetimes. Convert to encoder-compatible NV12/P010 as supported
    and avoid CPU readback when device/driver interoperability permits.
    Retain bounded staging fallback when zero-copy is not available.
13. Gaming usability: relative mouse input, pointer lock, cursor
    shape/visibility, input wakeups, audio, fullscreen/borderless
    presentation, dynamic resolution and frame pacing. Test 60/120 Hz
    client rendering, reconnect under load, resize, resource cleanup,
    incorrect credentials and non-RDP driver regressions.

GPU application rendering, GPU composition and hardware video encoding
are separate capabilities. A hardware encoder alone cannot accelerate
Direct3D, and rendering offscreen alone cannot deliver frames over RDP.
Do not claim support for a game/API until visible remote presentation
and input are verified. Prioritize Linux x86-64 and the existing
FreeRDP 3.33.1 environment; keep Linux ARM64/RISC-V and macOS portable
through optional backends. The implementation status and test sequence
for the current changesets follow.

## 10. Performance and accelerated graphics implementation status

Source changesets (not yet independently compiled or runtime-tested):

- 031c227: remove disk captures, add numeric stats and requested FPS.
- c7c4e59: frame-publication wake event, damage copies, fair tile continuation.
- 95d4dc3: incremental scene composition; conservative old/new window bounds.
- 7a8312c: deadline-driven owner loop with message timer recovery.
- 6adf359: bounded bitmap batches with a time budget.
- fe4e31c: optional RDPGFX negotiation, uncompressed and AVC420 surfaces.
- 63ee374: fixed virtual display source and requested refresh metadata.
- c2ec73e: opt-in surfaceless EGL/OpenGL framebuffer readback.
- 2dec43d: opt-in pre-present Vulkan swapchain readback.
- 682323e: optional API/configuration hardening and graphics frame stats.

### Rebuild and test in order

Regenerate configure with autoconf, reconfigure with the existing build
options, and rebuild. The generated config.h template includes the
optional graphics definition. RDPGFX requires matching FreeRDP 3.33+
server, core and WinPR development libraries and a successful link probe.
FreeRDP 2 and builds without the optional graphics API retain classic
bitmaps. Enable Wine's EGL and Vulkan development dependencies for GPU
tests; inspect configure output to confirm those features were built.

Use the existing NLA credentials from section 6 and an isolated prefix.
Restart Wine processes in that prefix after rebuilding.

    unset WINE_RDP_GFX WINE_RDP_GPU WINE_RDP_FRAME_DUMP
    export WINE_RDP_FPS=120
    export WINE_RDP_STATS=1
    env -u DISPLAY -u WAYLAND_DISPLAY ./wine explorer /desktop=rdptest,1024x768,rdp notepad.exe

First repeat the interactive Notepad test. Test 60, 120 and 144 Hz and
measure compositor ticks, changed frames, composition and input queue latency,
tile throughput, payload bandwidth and write blocking. Check display
geometry, overlap, movement, minimize, resize and reconnect. The FPS
setting accepts 15–240, defaults to 60, and is a target rather than a
guarantee or a client-negotiated limit. Input wakes the independent Wine
input worker; surface changes are sampled by the compositor worker.

Next restart the desktop with one of:

    export WINE_RDP_GFX=raw
    export WINE_RDP_GFX=avc420
    export WINE_RDP_GFX=hw
    export WINE_RDP_BITRATE=10000000

These are separate alternatives, not cumulative settings. Request GFX
support on the RDP client. raw uses a top-down BGRX surface; avc420 requests
FreeRDP's H.264 encoder; hw requests its hardware acceleration option
(the library and installed encoder determine actual availability).
The bitrate is a requested encoder setting in bits/s (1–100 million);
no measured bitrate guarantee. If an encoder cannot initialize, the
graphics surface can use raw output instead. Unsupported GFX negotiation
before channel open falls back to classic; failures after opening can
disconnect, so reconnect with WINE_RDP_GFX unset. Graphics frames are
bounded to 16 MiB uncompressed and one outstanding acknowledgement by
default. WINE_RDP_GFX_INFLIGHT=2..4 enables a bounded adaptive window.
The five-second ACK timeout deliberately fails closed instead of
buffering stale frames. No AVC444, automatic bitrate tuning, clipboard
or drive redirection is implemented. Optional RDPSND is described below. Frame submission
and ACK rates are not necessarily client display FPS.

For headless GPU capability diagnostics (Linux):

    python3 programs/termsv/probe-gpu.py

RDP probes EGL by default; set WINE_RDP_GPU=0 to disable accelerated presentation.
First test a known windowed OpenGL sample, then a simple windowed
Vulkan sample. The OpenGL path reuses the existing Wine EGL backend
and reads its framebuffer into the ordinary GDI surface. Vulkan
requires host headless WSI, transfer-source support, a single graphics
queue family, a supported BGRA8 single-layer swapchain, and a simple
single-swapchain present without pNext extensions. Synchronous readback
remains the default. WINE_RDP_ASYNC_GL=1 opts into fenced double-buffered
GL readback; Vulkan reuses mapped staging memory and command resources.
Neither path is zero-copy acceleration.
Unsupported Vulkan configurations retain ordinary presentation, which
may not produce visible RDP content. Check the renderer is hardware,
not llvmpipe/lavapipe. Test with Vulkan validation enabled.

Remaining: build/runtime regression tests; exact per-surface dirty tiles
(beyond consecutive dirty rectangles); input/surface wakeups; adaptive
bitrate; AVC444; asynchronous Vulkan staging; explicit physical-device
mapping and headless swapchain emulation; DMA-BUF/fence sharing and GPU
composition; verified VA-API/NVENC/VideoToolbox encoding; DXVK/vkd3d game
tests, pointer lock, relative input, and dynamic resolution. The initial
RDPSND playback path also requires integration testing.

## 11. DirectDraw / Winetest follow-up

The developer reported progress through DirectX Winetest modules, with
intermittent white test windows and timeout recovery. The supplied trace
shows repeated ChoosePixelFormat and WineD3D GL adapter initialization
failures; DirectDraw subsequently falls back to non-3D capabilities.
These messages do not establish a compositor deadlock or a particular
failing subtest. Capture Winetest's individual subtest name and the
application-side log as well as the desktop log.

For a shell-only session, use the developer-validated invocation:

    ./wine explorer /desktop=shell,1024x768,rdp null.exe

For Direct3D / OpenGL testing, the RDP driver probes EGL by default.
WINE_RDP_GPU=0 explicitly disables the GPU presentation path.
Use WINEDEBUG=+rdpdrv,+wgl,+d3d for a targeted test, and WINEDEBUG=-all
with WINE_RDP_STATS=1 for performance measurements. Start with classic
bitmaps (unset WINE_RDP_GFX) to isolate rendering from codec negotiation.
Check the actual EGL renderer with the GPU probe; a software EGL
renderer is useful for correctness comparison, not hardware benchmarking.

Commit 37b59aa adds an opaque DIB fast path, bulk copies of contiguous
opaque spans and regression cases for mixed-alpha pixels. The compositor
no longer discards candidate regions solely because a producer's pixel
serial advanced between metadata collection and the locked blit; geometry
changes still invalidate the candidate and later pixel changes remain
eligible for the next tick. EGL initialization and pixel-format diagnostics
are also tightened. These changes do not implement missing DirectDraw
or Direct3D functionality and require runtime validation.

Next: isolate ddraw/d3d, ddraw/ddraw7, ddraw/ddrawmodes and opengl32/opengl
tests; validate EGL configuration and window pixel formats before
investigating surface flip/present, cooperative levels, mode restoration
and any reproducible timeout. Compare with non-RDP and software-renderer
runs. Optimize asynchronous readback and damage publication only after
the rendering and test lifecycle are correct.

## 12. Further rendering optimization and audio output

The following changesets build on the successful interactive desktop.
They are source implementations awaiting full Wine build and runtime
validation; no measured FPS improvement is claimed.

- a744659: version 2 of the private surface IPC publishes local dirty
  bounds for each pixel serial. The compositor uses these only for
  consecutive serials with unchanged geometry, identity and ordering;
  otherwise it invalidates old/new full window bounds. Rebuild and
  restart all Wine processes in the test prefix. Tests cover valid,
  skipped and out-of-range serial damage and descriptor compatibility.
- b266bd7: optional two-PBO OpenGL readback with nonblocking fence checks.
  First frame, single-buffered drawing and unsupported drivers use the
  synchronous path. With continuous SwapBuffers, only the newest ready
  frame is presented and excess capture work is dropped. Resize and
  context replacement discard pending transfers. The final queued frame
  may require a subsequent swap, so keep this disabled for pixel-exact
  regression testing or isolated single-frame rendering.
- c151b3c: Vulkan keeps a coherent mapped staging buffer, command pool,
  command buffer and fence for the lifetime of a supported swapchain;
  it resets and re-records commands instead of allocating every frame.
  The current fence wait is still synchronous; no GPU zero-copy or
  arbitrary multi-queue ownership is implemented.
- 0bce75d: optional adaptive RDPGFX window (1 to 4 outstanding frames),
  based on acknowledgement latency and reported backlog. Refreshes
  wait for previous frame ACKs; timeout still bounds stalled sessions.

For baseline rendering tests:

    export WINE_RDP_GPU=1 WINE_RDP_FPS=120 WINE_RDP_STATS=1
    unset WINE_RDP_GFX WINE_RDP_ASYNC_GL
    ./wine explorer /desktop=shell,1024x768,rdp null.exe

Test OpenGL and DirectDraw first. For continuous OpenGL performance
testing, restart with WINE_RDP_ASYNC_GL=1 and compare against synchronous
readback. For RDPGFX experiments restart with WINE_RDP_GFX=avc420 and
WINE_RDP_GFX_INFLIGHT=3. Default is one outstanding frame for correctness.
Do not enable all experimental features for the first regression run.

### Audio playback (RDPSND)

Commits ddd635f and 37c52ad add an optional standard RDPSND server
channel and a Linux audio-routing helper. The configure probe checks
the RDPSND server APIs in the same FreeRDP 3.33+ server library package
used for RDPGFX. Audio can be enabled while using classic bitmap graphics.
FreeRDP builds without the optional channel support remain silent.

The helper creates a separate PulseAudio-compatible null sink and reads
only its monitor with parec. The server receives fixed 20 ms PCM16LE,
48 kHz stereo packets over a private Unix datagram socket. The peer
worker negotiates a matching PCM format after NLA and activation, sends
samples and tracks a bounded six-block confirmation window. Old samples
are dropped under backpressure, and audio is discarded without an
authenticated active peer. No microphone, host-wide desktop capture,
audio file, or local physical playback device is required. The user
must explicitly route Wine audio to this sink; same-UID processes are
trusted as elsewhere in the RDP local IPC model.

Install the PulseAudio command utilities (on Debian/Ubuntu,
pulseaudio-utils); a running PulseAudio or PipeWire-Pulse user server
and a Wine build with winepulse.drv are required. Keep existing NLA
credential variables exported. Regenerate configure, reconfigure and
rebuild; confirm the optional RDPSND link check succeeded. Stop the
old test-prefix wineserver before launching:

    unset WINE_RDP_GFX WINE_RDP_ASYNC_GL
    export WINE_RDP_FPS=120 WINE_RDP_STATS=1
    python3 programs/termsv/rdp-audio.py -- ./wine explorer /desktop=shell,1024x768,rdp null.exe

The wrapper exports PULSE_SINK for Wine's default playback route and
WINE_RDP_AUDIO_SOCKET for the transport. It does not modify the host
default sink. If an application explicitly selects a different endpoint,
choose the Wine_RDP output device in winecfg or the application. Use a
fresh isolated test prefix or terminate old Wine processes first so they
do not retain a prior audio environment. The wrapper unloads its sink
and stops capture when the launched foreground process exits.

Connect using FreeRDP with /sound (or a supported sound backend such
as /sound:sys:pulse); on Microsoft clients choose "Play on this computer".
Watch for "private PCM audio source ready" and "RDPSND active, 48000 Hz
stereo PCM". Play a test sound through Wine, verify output in the client
and silence on the host, and test disconnect/reconnect and video load.
Check pactl list short sinks and pactl list short sink-inputs if no sound.
This is playback-only; compressed audio, microphone, explicit per-session
native Wine audio driver, audio/video clock synchronization and measured
latency remain future work. If the client rejects the PCM format or the
channel is absent, desktop graphics should continue without sound.

## 13. Logging and performance diagnostics

High-frequency surface-flush and committed-frame traces use the
separate rdpframe Wine debug channel. Normal rdpdrv tracing retains
driver initialization, surface creation/registration and listener
lifecycle diagnostics without logging every changed rectangle.

    export WINEDEBUG=+rdpdrv
    export WINE_RDP_STATS=1

For targeted frame/damage investigation only:

    export WINEDEBUG=+rdpdrv,+rdpframe

For performance benchmarks use WINEDEBUG=-all with WINE_RDP_STATS=1.
Aggregate statistics and FreeRDP/WinPR diagnostics are independent
of the Wine debug channels. Do not enable per-frame or verbose
Explorer message tracing when measuring throughput or latency.

## 14. Window station regression testing

The user32 winstation test reported 337 assertions, 13 failures and 10
TODO results in a named shell desktop. Seven failures were comparisons
against the literal name Default in test_inputdesktop. Named desktop
objects must retain their real names. The test now derives its expected
initial name from the calling thread's desktop and still verifies input
desktop identity, desktop switching, handle independence, SendInput
success on the input desktop and rejection on an inactive desktop.

The remaining six failures were caused by Explorer creating its desktop
with DESKTOP_ALL_ACCESS (0x1ff), omitting standard rights. Child
processes duplicate that handle with DUPLICATE_SAME_ACCESS; in particular,
GetUserObjectSecurity cannot read its DACL without READ_CONTROL.
Explorer now requests STANDARD_RIGHTS_REQUIRED | DESKTOP_ALL_ACCESS
(0xf01ff), including for non-RDP virtual desktops. Existing security
checks are unchanged. Rebuild Explorer and restart the test desktop
before repeating user32 winstation. Do not interact with the remote
client during the input-desktop switching tests.

The separate focus/activation failures in user32 win and existing
cross-desktop foreground TODO results still require investigation.
These changes are source-reviewed, not runtime-validated.

## 15. High-FPS compressed graphics

The following source changesets prioritize compressed client presentation
without changing NLA, desktop security or the classic bitmap fallback.

- 660616d: accumulated dirty bounds across compositor publications and
  partial snapshot copies; AVC420 converts changed regions rather than
  requesting full-screen conversion each time. Missing producer serials
  still require a full copy. Tests cover rectangle copy and accumulated
  bounds.
- b27c8be: independent graphics rate, monotonic pacing, TCP_NODELAY,
  optional payload pacing, coalesced-frame and copy statistics.
- e6e6104: opt-in dedicated H.264 encoder thread. One immutable snapshot
  and one result are in flight per encoder; the peer worker retains
  exclusive ownership of FreeRDP channel and socket operations. No
  unbounded queue or dropping encoded reference frames. If a refresh
  supersedes a job, reset the codec before sending again. On disconnect,
  join the encoder before releasing snapshot/context storage.
- 1c9d551: optional AVC444 v1 for RDPGFX 10.x, with AVC420 for clients
  advertising only AVC420. Raw graphics fallback uses tightly packed
  dirty rectangles, not full frames. Changed but zero-byte encoder
  output triggers a bounded full-refresh retry; persistent failure
  disconnects rather than leaving an indefinitely stale desktop.
- 475b734: retain Explorer's frame cadence across rounding of message
  waits, optional congestion-based bitrate requests, and try software
  H.264 if hardware encoder initialization fails.

Configuration (all new graphics features remain opt-in):

| Variable | Default | Meaning |
| --- | --- | --- |
| WINE_RDP_FPS | 60 | Owner/composition target, 15–240 Hz |
| WINE_RDP_GFX_FPS | WINE_RDP_FPS | Independent graphics/encoder target, 15–240 |
| WINE_RDP_GFX | unset | Classic bitmaps; raw, avc420, avc444 or hw select RDPGFX |
| WINE_RDP_GFX_ASYNC | unset | 1 enables the dedicated codec worker |
| WINE_RDP_GFX_INFLIGHT | 1 | Adaptive ACK window maximum, 1–4 |
| WINE_RDP_BITRATE | 10000000 | Requested H.264 bitrate in bits/s, 1–100 million |
| WINE_RDP_GFX_MAX_MBPS | unset | Optional payload pacing in decimal Mbit/s, 1–1000 |
| WINE_RDP_GFX_ADAPTIVE | unset | 1 requests bitrate adaptation |
| WINE_RDP_GFX_CONTENT | screen | video requests real-time video encoder usage |
| WINE_RDP_STATS | unset | 1 enables numeric performance measurements |

The optional adaptive bitrate controller reduces its requested rate
on socket backpressure, increased ACK latency or reported client
backlog, and recovers gradually after recent successful ACKs. The
requested floor is one quarter of the configured bitrate (at least
1 Mbit/s). Encoder backends differ in support for live rate changes:
OpenH264 handles them, but other backends may not. The independent
payload pacing option bounds scheduling debt to one second and is not
a strict network bitrate cap. H.264 still encodes full video pictures
even when only dirty regions are converted to YUV. No client FPS,
hardware encoder performance or zero-copy behavior is guaranteed.

For the first compressed test, rebuild and restart the test prefix.
Keep the previously configured NLA credentials. Begin at 1024x768 or
1080p and avoid verbose per-frame tracing:

    export WINE_RDP_FPS=120 WINE_RDP_GFX_FPS=120
    export WINE_RDP_GFX=avc420 WINE_RDP_GFX_ASYNC=1
    export WINE_RDP_GFX_INFLIGHT=3 WINE_RDP_BITRATE=20000000
    export WINE_RDP_STATS=1 WINEDEBUG=-all WLOG_LEVEL=WARN
    env -u DISPLAY -u WAYLAND_DISPLAY ./wine explorer /desktop=shell,1024x768,rdp null.exe

With FreeRDP 3.33.1:

    wlfreerdp3 /v:localhost:3390 /u:rdpuser /size:1024x768 /bpp:32 /sec:nla '/auth-pkg-list:ntlm,!kerberos' /gfx:AVC420,frame-ack:on

Use the existing audio wrapper if RDPSND is desired. Compare 60 and
120 Hz under the same workload; then test 144 Hz if the encoder and
client can sustain it. Try hw for hardware-assisted AVC420 and avc444
with /gfx:AVC444,frame-ack:on for text quality (usually more demanding
than AVC420). Test adaptive bitrate separately; for a constrained
link, request WINE_RDP_GFX_ADAPTIVE=1 and WINE_RDP_GFX_MAX_MBPS=20.
For an explicit 2D-only baseline set WINE_RDP_GPU=0. Enable the
GPU path (unset WINE_RDP_GPU or set it to 1) and WINE_RDP_ASYNC_GL=1
only after establishing the compressed baseline.

Look for the negotiated codec and encoder-worker startup message.
Stats include gfx_frames/s, gfx_acks/s, encode_ms, copy_MB/s,
dirty_Mpixels/s, nochange, coalesced, payload_mbps, ack_ms, inflight
and target_kbps. ACK rate is not the actual displayed FPS. Measure
client display separately. The hardware encoder option in the log
is a library option, not proof of GPU utilization. Current RDPGFX
frame allocation is capped at 16 MiB uncompressed (1080p and 1440p
fit; 4K does not). Classic bitmaps remain the fallback for unsupported
negotiation before opening the graphics channel. Clear WINE_RDP_GFX
if a negotiated codec fails; clear WINE_RDP_GFX_ASYNC for a synchronous
comparison. Do not disable frame acknowledgements.

Test refresh and suppress/resume while encoding, reconnect under load,
rapid window movement, slow clients, audio playback during encoding
and unchanged idle desktops. These changes have not been compiled
or runtime-tested in the development assistant's environment. Remaining
work includes GPU-native buffer sharing, asynchronous Vulkan transfers,
verified hardware encoder interoperability, independent client presentation
measurements and full DirectDraw/Direct3D and USER32 compatibility.

## 16. WineD3D and headless GPU presentation

The reported DirectDraw errors occur during WineD3D's capability
probe, before it creates a 3D device or submits a rendered frame.
WineD3D calls ChoosePixelFormat on a small hidden window, creates
a WGL context, and later presents its swapchain through WGL.
No application-owned RDP connection or change to Direct3D's public
interfaces is needed. RDPGFX encoding belongs to the desktop transport
after composition, not to individual WineD3D devices.

Source changesets:

- af713c7: RDP now requests the headless EGL/FBO driver by default.
  WINE_RDP_GPU=0 is the explicit opt-out. First try Mesa's surfaceless
  platform, then a compatible EGL device platform. For explicit
  selection set WINE_RDP_RENDER_NODE=/dev/dri/renderD128 (the actual
  accessible render node may differ). Explicit selection must match
  the advertised EGL render node; it never silently selects another
  GPU. The selected EGL display must expose desktop GL configurations
  and the required context extensions. Wine's UseEGL configuration
  and compiled EGL availability still apply. Log root renderer,
  vendor, GL version and window pixel-format count with +wgl.
  WineD3D now checks DescribePixelFormat and SetPixelFormat failures
  instead of continuing with an invalid format. OpenGL driver
  interface version changed; rebuild all affected drivers.
- 39049e2: preserve the requested virtual FBO pixel format on RDP
  (depth/stencil, double buffering and multisample attributes);
  reject failed internal headless contexts, check context activation,
  and flush the presented backing window surface instead of scanning
  all surfaces where the backing surface is available.
- 8b27314: optional WINE_RDP_ASYNC_VK=1 experimental Vulkan capture.
  First capture is synchronous. Later transfers signal a per-image
  present semaphore, and the next supported presentation polls the
  staging fence. If still busy, skip capture instead of waiting;
  the application still presents using its original waits. A failed
  host present disables capture for that swapchain. Device-idle
  teardown retires internal transfers. The final queued readback
  may not appear until another present. This path retains the existing
  single-queue-family, single-swapchain, ordinary BGRA8, host headless
  WSI and transfer-source requirements. It is not a full Vulkan WSI
  replacement, and is not yet validated under Vulkan validation layers.

### Targeted diagnostics

Rebuild, restart the isolated Wine prefix and start the RDP desktop
with WINE_RDP_GFX unset, WINE_RDP_ASYNC_GL and WINE_RDP_ASYNC_VK unset,
and WINE_RDP_GPU=1 (or unset). Enable WINEDEBUG=+rdpdrv,+wgl,+d3d.
If configured with UseEGL disabled, enable it for the test prefix
and check any per-app override. Verify the host EGL and Vulkan
capabilities using programs/termsv/probe-gpu.py.

Run the existing opengl32 opengl, ddraw d3d, ddraw ddraw7, and
d3d9 device tests from the RDP desktop. A small independent smoke
test is provided in programs/termsv/probe-wgl.c. Build with the
matching Wine build-tree winegcc, or a Windows-target compiler
with Windows OpenGL and D3D9 import libraries. For example, on x86-64
with MinGW installed:

    x86_64-w64-mingw32-gcc -Wall -O2 programs/termsv/probe-wgl.c -o /tmp/rdp-probe.exe -lopengl32 -ld3d9 -lgdi32 -luser32

Launch that executable *inside* the RDP desktop. Optional argument
wgl or d3d9 isolates the stage. The probe prints format count, chosen
format, actual renderer and D3D9 adapter; each stage draws red, green,
then blue. Exit zero establishes API success, not whether the remote
client displayed the colors. A client visual check is required.
Use native WineD3D rather than DXVK for this probe.

After classic bitmap presentation works, repeat with:

    export WINE_RDP_GFX=avc420 WINE_RDP_GFX_ASYNC=1
    export WINE_RDP_FPS=120 WINE_RDP_GFX_FPS=120
    export WINE_RDP_GFX_INFLIGHT=3 WINE_RDP_BITRATE=20000000
    export WINE_RDP_STATS=1

Restart the desktop with these variables and connect with a client
advertising AVC420. Only then test asynchronous GL or Vulkan
readback. The source changes and probe have not been compiled or
run by the assistant.

### Remaining GPU-native work

The current supported transport still consumes CPU BGRA framebuffers.
A real zero-copy pipeline requires a GPU image ownership contract
between application processes and the desktop compositor: DMA-BUF
format/modifier, dimensions, plane layout, file-descriptor lifetime,
explicit fence ownership, fallback on unsupported import, and
GPU-to-GPU composition of ordinary GDI windows and accelerated
surfaces with correct clipping and z-order. EGL render-node selection
alone does not implement that contract. Vulkan devices must also be
matched by DRM/PCI identity or UUID, not by enumeration index.
Finally an encoder accepting GPU-resident images (e.g. VA-API/NVENC)
must be integrated; FreeRDP's current public avc420_compress API takes
CPU source pixels. Hardware encoder selection is not zero-copy.
Do not bypass composition or send private application rendering
commands directly to standard RDP clients.

## 17. Native RDP playback without host audio dependencies

The MMDevAPI error "No driver from pulse,alsa,oss,coreaudio could be
initialized" means no existing host audio backend is available. Wine's
WinMM waveOut, DirectSound, WASAPI and XAudio2 implementations use
MMDevAPI, so a native Unix audio driver is preferable to a WinMM-only
plugin. winerdpaudio.so implements a shared-mode render endpoint named
Remote Audio. It does not require PulseAudio, ALSA, OSS or hardware.

The driver uses a clocked local ring buffer, event callbacks, render
buffer and padding APIs, stream/session volume, and converts mono or
stereo PCM8/16/24/32 or float32 (8–192 kHz) into fixed 48 kHz stereo
PCM16 blocks. Conversion is nearest-neighbour for now. Independent
processes send timestamped 20 ms packets to the existing private
RDPSND socket. The server mixes bounded time slots and saturates the
result. Late audio is discarded rather than delaying video/input.
The old PulseAudio bridge remains supported with its own launcher.

Rebuild (configure.ac changed; regenerate configure with autoconf):
    
    git pull --ff-only
    autoconf
    ./config.status --recheck
    ./config.status
    make -j$(nproc)

Ensure the build includes dlls/winerdpaudio.drv and the FreeRDP RDPSND
server API check succeeds. Stop existing processes in the test prefix
and launch using the existing NLA credentials:

    python3 programs/termsv/rdp-native-audio.py -- ./wine explorer /desktop=shell,1024x768,rdp null.exe

Use /sound in FreeRDP, or "Play on this computer" in Windows RDP.
The native launcher sets WINE_RDP_AUDIO_NATIVE=1 and a private
WINE_RDP_AUDIO_SOCKET. MMDevAPI automatically selects winerdpaudio for
--enable-rdp-only builds, WINE_RDP_ONLY=1 sessions, or explicit
WINE_RDP_AUDIO_NATIVE=1 sessions, unless an empty Audio registry value
disables audio. WINE_RDP_AUDIO_NATIVE=0 overrides automatic selection
and preserves the legacy PulseAudio bridge (its launcher sets this).
Ordinary Wine sessions retain normal backend selection. Apps must
inherit the socket path (launch from within Explorer) for remote
delivery. The render endpoint remains available without a socket
or connected client. No local audio daemon is required. Enable
WINEDEBUG=+mmdevapi,+rdpaudio for diagnosis.

In winecfg verify Remote Audio and play a sound. A standalone WinMM
smoke probe exercises 44.1 kHz mono PCM, conversion and waveOut completion:

    x86_64-w64-mingw32-gcc -Wall -O2 programs/termsv/probe-audio.c -o /tmp/rdp-audio-probe.exe -lwinmm

Launch the executable inside the remote desktop. Two quiet tones should
play on the RDP client; successful completion alone does not prove the
client heard them. Then test winmm
waveOut, DirectSound and mmdevapi render tests. Validate simultaneous
streams, volume, disconnect/reconnect and audio under compressed
graphics load. The initial endpoint does not support capture, loopback,
exclusive mode, MIDI, dynamic rate adjustment or remote clock feedback.
Actual playback latency is not measured. This implementation is
source-reviewed but not yet built or tested end-to-end.

The OpenGL readback trace also now uses %d for Unix-side LONG values.

## References

- Wine: programs/explorer/desktop.c, programs/winecfg/x11drvdlg.c,
  dlls/win32u/driver.c, include/wine/gdi_driver.h, dlls/winewayland.drv.
- FreeRDP listener and peer headers:
  https://github.com/FreeRDP/FreeRDP/tree/3.15.0/include/freerdp
  and https://github.com/FreeRDP/FreeRDP/tree/2.11.7/include/freerdp
- FreeRDP sample server: https://github.com/FreeRDP/FreeRDP/tree/3.15.0/server/Sample


## Dedicated headless RDP build and prefix bootstrap

Use `--enable-rdp-only` for a server without X11, Wayland, macOS or Android
graphics backends. FreeRDP is required. The ordinary build remains unchanged.
For a 64-bit Linux build, configure from a clean build directory:

    ../wine/configure --enable-rdp-only --with-freerdp --disable-win16 --enable-win64
    make -j4

For an existing mixed-driver build, set `WINE_RDP_ONLY=1` before the first
Wine process starts. In both cases automatic Explorer instances default to the
null graphics driver, while the named RDP desktop selects RDP explicitly (or
through the existing per-desktop registry preference). Host driver selections
are rejected in this mode. The global Graphics registry override is ignored
for bootstrap. This is a session policy, not a security sandbox.

Use a separate prefix for validation. Keep the previously provisioned NLA
credentials and use matching client/server dimensions:

    export WINEPREFIX="$HOME/.wine-rdp-test"
    export WINE_RDP_ONLY=1
    unset DISPLAY WAYLAND_DISPLAY WINEDLLPATH
    ./wine wineboot --init
    ./server/wineserver -k
    ./server/wineserver -w
    ./wine explorer /desktop=shell,1920x1080,rdp null.exe

The configure script registers the Unix-only native audio module when the
RDP driver and FreeRDP RDPSND APIs are available. RDPSND is optional.
Check `include/config.h` for HAVE_FREERDP_AUDIO and the build tree for
`dlls/winerdpaudio.drv/winerdpaudio.so`. Launch the native audio wrapper
only when that module and the server's RDPSND support are built.

For a stale driver ABI, do not bypass the version check. Check the loaded
paths with strace and use a fresh build directory; a disabled backend's
old generated files may remain after reconfiguration. RDP registration
now returns an initialization failure if win32u rejects its ABI or already
has another driver installed. No live driver table is replaced.

Smoke checks: initialize a new prefix with no DISPLAY or WAYLAND_DISPLAY,
start the named RDP desktop, verify the listener reports the requested
dimensions, connect with matching dimensions and NLA, and launch Notepad.
Repeat with an explicit mismatched client resolution and WINE_RDP_RESIZE=fixed (must be rejected),
and with native audio enabled if available. Also verify ordinary builds
without RDP-only mode still select their usual host graphics driver.


## Client-selected desktop size (initial connection and reconnect)

The size in `/desktop=shell,1024x768,rdp` is the initial fallback, not a
mandatory client mode. An authenticated single-monitor peer can request a
different size (640x480 through 4096x2160, subject to the framebuffer byte
limit). The Explorer owner thread publishes the new Wine display mode and
resizes its desktop/compositor without closing the IPC endpoint or existing
application surfaces. The peer worker waits for that transaction before
activation and creates new bitmap and RDPGFX encoder state for each peer.
Use `WINE_RDP_RESIZE=fixed` for the previous exact-match policy. Set
`WINE_RDP_MIN_WIDTH`, `WINE_RDP_MIN_HEIGHT`, `WINE_RDP_MAX_WIDTH` and
`WINE_RDP_MAX_HEIGHT` to override bounds for changes to the initial mode.
The hard framebuffer dimension and byte limits still apply.

    ./wine explorer /desktop=shell,1024x768,rdp null.exe
    wlfreerdp3 /v:127.0.0.1:3390 /u:rdpuser /size:1920x1080 /bpp:32 /sec:nla

Disconnect and reconnect with /size:1280x720 or /size:2560x1440 without
restarting Wine. Verify GetSystemMetrics, EnumDisplaySettings, desktop
surfaces, cursor edges, full refresh, and retained windows at each size.
Test classic bitmaps first, then RDPGFX raw, AVC420 and AVC444. Test the
fixed policy, out-of-range sizes, missing authentication, allocation failure,
and shutdown during negotiation. Live Display Control DVC resizing is not
implemented yet; changing the size of an already-active peer is rejected.
Wine's display device registry is currently shared by the window station;
run one RDP desktop per prefix while this implementation is experimental.


## Standalone native audio regression testing

A dedicated RDP-only build selects Remote Audio even outside Explorer,
provided the native audio module was built. For a mixed-driver build,
explicitly select native audio:

    export WINE_RDP_AUDIO_NATIVE=1
    unset WINE_RDP_AUDIO_SOCKET
    WINEDEBUG=+mmdevapi,+rdpaudio,+dsound ./wine dlls/dsound/tests/x86_64-windows/dsound_test.exe dsound8

Use the test executable produced by your build architecture. For a
make-based run, export the same environment and use:

    make dlls/dsound/tests/dsound8.ok

The local playback clock, render buffers and event callbacks operate
without a receiver. Invalid or insecure socket paths disable forwarding,
not the endpoint. A stream with a valid private destination resumes
delivery when a receiver starts at that path. Use the native audio
launcher for real remote playback; silent tests do not verify audibility
or client latency. Capture and exclusive mode are still unsupported.

## GDI-only display DCs and pixel formats

Standalone display DCs use Wine's software DIB rasterizer, including
per-DC bounds accumulation and ResetDC rebinding to the current display
bitmap. The process-local screen bitmap is not a cross-process desktop
capture or compositor output; normal window DCs still use their actual
window surfaces. A referenced old bitmap stays alive until its DC releases
it if the display size changes.

With WINE_RDP_GPU=0, or if the RDP EGL initialization fails, the driver
can enumerate a generic GDI-only pixel format without creating GL
contexts or claiming PFD_SUPPORT_OPENGL. Real EGL formats take precedence
when initialization succeeds. Test both modes on the RDP desktop:

    WINE_RDP_GPU=0 make dlls/gdi32/tests/dc.ok
    rm -f dlls/gdi32/tests/dc.ok
    WINE_RDP_GPU=1 make dlls/gdi32/tests/dc.ok

The test processes must actually select winerdp.drv (not the null
bootstrap driver). Restart processes between configurations. Check the
GetBoundsRect and DescribePixelFormat assertions, and test normal window
painting, BitBlt, ResetDC and resizing. This is not a software OpenGL
implementation; Direct3D still requires an operational EGL backend.

## Modal input and compositor regression checks

The desktop owner previously drained the remote input queue only during
RdpDesktopTick. A caption close button enters win32u track_close_button,
which waits indefinitely for WM_MOUSEFIRST..WM_MOUSELAST. The observed
GDB stack reached wait_select_reply through NtUserGetMessage, with the
transport worker still running. The next mouse release could remain in
the RDP queue because this filtered message loop does not dispatch the
Explorer timer.

The PE driver now creates two Wine threads outside DllMain, explicitly
attaches them to the owning desktop, and joins them before destroying or
replacing the transport. The SEND_HWMSG_DESKTOP server check now allows
the owning process's worker on the same desktop, while rejecting other
processes, non-top-window handles and injected input as before. The input consumer receives FIFO events and
current transport dimensions under the same lock, with a condition wake
on queued input and disconnect/resize resets. A bounded idle wait allows
shutdown. The input thread alone owns pressed key/button state and releases
it before exiting. The compositor independently samples and publishes the
scene at WINE_RDP_FPS; only background rendering and display-mode changes
remain on Explorer's thread. A try-lock protects owner/background buffer
changes without making a busy compositor block the shell. The owner pumps
sent messages while joining workers, not arbitrary posted messages.

Use WINE_RDP_STATS=1 and WINEDEBUG=+rdpdrv for the following manual
regression matrix, restarting the desktop between graphics modes:

- Test classic bitmaps (unset WINE_RDP_GFX), raw RDPGFX and AVC420.
- Open the shell Run dialog, press and hold its caption X, then release.
  Repeat with a move outside the button before release; the dialog must
  remain open when canceled. Repeat at least 20 times.
- Open Run again, enter notepad, close/minimize/maximize/restore its
  window, drag the caption, resize borders, drag a scrollbar, and open
  and dismiss menus and modal dialogs.
- While a button or modifier is held, disconnect and reconnect. Verify
  the next interaction is not stuck in a captured/pressed state.
- Repeat with a different client resolution; verify the first input after
  reconnect uses the new desktop dimensions.
- Exercise termsv /status, disconnect, stop and start, then close the
  desktop. Verify that no worker continues accessing a freed session.
- During a held caption button, compositor ticks and input statistics
  should continue even if owner_tick_age_ms rises. Mouse button down/up
  traces should be paired; no keys are logged individually. Check frame
  acknowledgement statistics and distinguish channel warnings from UI
  stalls. Background changes and display-mode changes still require the
  owner to return to its maintenance loop.

These are manual integration tests, not a substitute for build/runtime
validation on the target machine. The normal win32u caption tracking and
wineserver wait implementation remain unchanged.

### Client-side default cursor

After peer activation or output resumption the FreeRDP network worker
sends a SYSPTR_DEFAULT system pointer update, independent of the bitmap
or AVC/RDPGFX stream. This avoids relying on the client's initial cursor
visibility. The pointer is not baked into the compositor framebuffer.
Check for "winerdp: default system pointer sent" and verify that the
client arrow remains visible across connect, reconnect, output
suppression/resumption and modal mouse tracking, with classic bitmaps,
raw RDPGFX and AVC420. Windows-specific cursor shapes, hiding and pointer
position updates remain future work. No input-thread changes are needed.

### Native pointer redirection and GPU regression run

Application processes convert their own cursor bitmaps in the user-driver
SetCursor hook. The private per-desktop directory contains atomically
replaced cursor-shape and cursor-pos mailboxes; no process-local handle
or pointer is transmitted. The network thread sends RDP PointerNew,
PointerSystem (default or hidden) and PointerPosition updates. Pointer
shapes are independent of video frames; legacy AND/XOR and BGRA alpha
cursors are supported up to 96x96 subject to negotiated client capability.
Unsupported sizes or failed shape conversion fall back to the default.
Animated cursors use the first frame; exact invert appearance and remote
pointer warps depend on the client. Wine keeps logical cursor and clipping
state; host pointer lock/relative input are not implemented. The latest
shape is resent on reconnect and output resumption; stale position updates
are not replayed on a new peer. This is a same-UID protocol, not a security
boundary between processes sharing a Unix account.

Standalone regression test (no Wine or FreeRDP libraries required):

    cc -D_GNU_SOURCE -DRDP_FRAMEBUFFER_STANDALONE -std=c99 -Wall -Wextra -Werror -Idlls/winerdp.drv dlls/winerdp.drv/cursor_wire.c dlls/winerdp.drv/ipc.c dlls/winerdp.drv/tests/cursor.c -o /tmp/rdp-cursor-test
    /tmp/rdp-cursor-test

Manually verify arrow, edit-control I-beam, resize cursors, custom cursors,
ShowCursor/SetCursor(NULL), programmatic position, clipping, reconnect,
and crossing process/window boundaries with both bitmap and AVC420 output.
Run user32 cursoricon and input tests on the RDP desktop.

For a native WineD3D GL baseline use WINE_RDP_GPU=1 and the appropriate
WINE_RDP_RENDER_NODE. Enable HKCU\\Software\\Wine\\Direct3D renderer=gl;
remove software GL overrides and DXVK/native d3d DLL overrides. Keep
WINE_RDP_ASYNC_GL and WINE_RDP_ASYNC_VK unset for exact pixel tests. Run the
WGL/D3D9 probe before the full winetest suite; launch winetest on the RDP
desktop, use -o for a local report (no upload), and do not exclude tests.
Use the same build and prefix as the desktop. Check GL_RENDERER and EGL
adapter identity: GPU rendering is distinct from GPU encoding. Software
H.264, CPU compositor and readback are still used unless separately
supported and verified. Vulkan/D3D12 remain limited by host headless WSI
and the existing swapchain readback constraints.

### Foreground activation and local keyboard focus

The listview regression run showed 17 failures in label editing, focus
transfer and edit termination, plus skipped foreground-dependent tests.
The exact denied activation has not yet been captured in a trace. The
RDP desktop owner now shows its background without activation, and the
shell loop translates keyboard messages normally. On a persistent desktop,
wineserver no longer lets an older foreground queue with no active window
block a valid foreground request. An existing active foreground window
still receives the ordinary foreground authorization protection. On a
published RDP desktop, SetFocus may fall back to same-thread local
activation if foreground ownership was specifically denied; the normal
server queue checks, CBT hooks and focus notifications still apply. It
does not force the requesting window into the foreground. The RDP driver
logs completed activation without invoking host window-manager functions.

Run comctl32:listview and quartz:videorenderer independently on the RDP
desktop, then user32:win and user32:input. Verify label editing by Enter,
Escape and loss of focus. Repeat after closing the last application and
starting another, and while a separate application remains foreground.
Verify the latter does not lose foreground ownership merely because a
background thread sets focus on its own edit control. With WINEDEBUG=+win,+rdpdrv,+server,
inspect RDP foreground denied, local activation and RDP foreground
activated messages. Do not interact with the client during automated
focus tests. These are targeted, source-reviewed changes, not a verified
fix for all 17 failures; no test expectations are weakened.

### Legacy DirectDraw modes on a 32-bit RDP output

The RDP source previously exposed just the negotiated 32-bpp mode.
DirectDraw SetDisplayMode(640,480,8) was rejected before any palette
operations. The fixed virtual source now uses win32u's existing virtual
mode generator (8, 16 and 32 bpp, standard resolutions up to the negotiated
output size, 60 Hz and the configured refresh rate). The physical mode
remains the RDP output, including the 32-bit BGRA compositor and codec
buffers. Existing Wine virtual/raw coordinate mapping and scaled window
surfaces handle smaller logical modes. WineD3D already supports palettized
DirectDraw surfaces, including applying the palette to the source DC
before a GDI presentation. Do not change transport color depth.

Keep logical Current and Registry settings separate. Normal display-device
refreshes preserve a supported logical mode and do not overwrite the
restore mode. Explicit RDP initialization/resize resets the logical mode
to the newly published native 32-bpp output; the separate registry Depth
value is synchronized with Current. Other drivers retain their existing
mode enumeration and restore behavior. This is mode-setting support, not
proof that every palette realization, primary-surface GDI operation or
fullscreen rendering path works correctly.

On a connected desktop of at least 640x480, build and run the mode probe:

    x86_64-w64-mingw32-gcc -Wall -Wextra programs/termsv/probe-display.c -o /tmp/rdp-display.exe -luser32 -lgdi32

Run Z:\\tmp\\rdp-display.exe inside the RDP desktop. It exercises mode
enumeration, CDS_TEST, a real 640x480x8 switch, 16-bpp switching,
and restoration of the original mode. The standalone probe verifies mode
state; the full ddraw1 palette tests verify DirectDraw behavior. Test both
classic and AVC420 transport. Confirm that the RDP client's negotiated
resolution and depth remain unchanged, fullscreen content is scaled,
mouse coordinates remain correct, and restoring the original mode leaves
the desktop usable. Run ddraw1, ddraw2, ddraw4, ddraw7 and user32:sysparams
before repeating the full winetest run.

## 18. GPU-accelerated remote gaming roadmap

Goal: run Windows 3D games in a headless Wine session, render on the
physical GPU, compose and encode on GPU where possible, and deliver
standard RDPGFX frames without introducing X11, Wayland, Xvfb or a host
desktop. Rendering, composition, video encoding and network transport
are independent capabilities. Keep WineD3D, DXVK and VKD3D independent
of the RDP protocol; the graphics presentation boundary should supply
images, not Direct3D commands, to the session compositor.

    D3D8/9/10/11 -> WineD3D (GL/Vulkan) or DXVK (Vulkan)
    D3D12        -> VKD3D / vkd3d-proton (Vulkan)
                        |
                 GPU render target
                        |
                 headless presentation
                        |
           GPU surface export / acquire fence
                        |
         GPU desktop compositor <- CPU GDI uploads
                        |
                 RGB to NV12 conversion
                        |
            VA-API / NVENC / other encoder
                        |
                RDPGFX AVC420 bitstream
                        |
                       client

The existing CPU BGRA compositor and bitmap path remain the baseline
and fallback. Neither the gaming profile nor the current hardware
encoder option eliminates GPU readback. GPU-native paths must be
explicitly enabled and negotiated; do not silently disable rendering
or discard the last valid CPU surface on failed import. Do not change
the default graphics-driver selection, the non-RDP backends, Wine's
public Direct3D API, existing surface IPC or authentication semantics.

### 18.1 Initial implementation: opt-in stream policy and D3D11 probe

Set WINE_RDP_PROFILE=gaming before starting termsv.exe /host (or the
existing explicit RDP desktop). The profile supplies defaults only for
unset variables:

    WINE_RDP_GFX=hw
    WINE_RDP_BITRATE=20000000
    WINE_RDP_GFX_INFLIGHT=2
    WINE_RDP_GFX_ASYNC=1
    WINE_RDP_GFX_CONTENT=video
    WINE_RDP_GFX_ADAPTIVE=1

The existing 60 FPS default, WINE_RDP_FPS and WINE_RDP_GFX_FPS
overrides, dimension limits and codec negotiation remain unchanged.
All explicitly set variables, including empty values and "0", override
the profile and retain existing parser behavior. WINE_RDP_PROFILE
unset, desktop or any other value preserves the previous configuration.
The profile does not set WINE_RDP_GPU, WINE_RDP_RENDER_NODE,
WINE_RDP_ASYNC_GL or WINE_RDP_ASYNC_VK; choose these explicitly when
testing. It does not cause a network listener to start without the
existing credentials. Builds without RDPGFX retain classic bitmaps;
existing codec negotiation and software/raw fallback remain in place.
The startup log describes requested settings, not verified hardware use.

    export WINE_RDP_PROFILE=gaming WINE_RDP_GPU=1
    export WINE_RDP_STATS=1
    ./wine termsv.exe /host

For testing a specific renderer, build probe-d3d11.c using the
matching 64-bit Windows cross compiler:

    x86_64-w64-mingw32-gcc -Wall -O2 programs/termsv/probe-d3d11.c -o /tmp/rdp-d3d11.exe -ld3d11 -ld3dcompiler -ldxgi -luser32

Launch /tmp/rdp-d3d11.exe within the existing RDP desktop (e.g. using
its Run dialog and Z:\\tmp\\rdp-d3d11.exe). The probe requests a
hardware D3D11 device (no explicit WARP fallback), compiles and draws a
colored triangle over a changing background, presents a 1280x720
windowed swapchain at a target of 60 calls/s for ten seconds, and reports
feature level, DXGI adapter identity, software flag and CPU Present
call durations. Device type/adapter flags alone do not prove physical
GPU usage; correlate with the actual host renderer and GPU metrics.
A visible triangle and changing background must be confirmed on the
client. CPU Present timings are not GPU timings or end-to-end latency.
Run the existing WGL and D3D9 probes first, then D3D11 on native
WineD3D and separately in an isolated DXVK test prefix; do not replace
default Wine DLLs or settings globally. These probes are diagnostic
applications, not bundled games or runtime dependencies.

Standalone profile regression test (no Wine/FreeRDP headers):

    cc -std=c11 -Wall -Wextra -Werror -pedantic -Idlls/winerdp.drv dlls/winerdp.drv/tests/stream_profile.c -o /tmp/rdp-profile-test
    /tmp/rdp-profile-test

### 18.2 Experimental RGBA8 Vulkan presentation

The existing Vulkan capture supports BGRA8 UNORM/SRGB. For applications
that use R8G8B8A8 (including possible DXVK swapchain choices), the opt-in
WINE_RDP_VK_RGBA=1 allows ordinary single-layer RGBA8 UNORM/SRGB images
on readback-enabled client surfaces, with the same transfer-source,
queue-family, dimension and synchronization restrictions. Synchronous
and asynchronous capture both pass the format to GDI. Explicit
BI_BITFIELDS masks describe R,G,B,A byte order without a separate
CPU swizzle buffer. This is still a CPU-readback compatibility path,
not GPU-native composition or HDR/color-space conversion. The old BGRA
and OpenGL readback callers retain BI_RGB, and normal presentation is
unchanged. If the host rejects added transfer-source usage with
FORMAT_NOT_SUPPORTED or INITIALIZATION_FAILED on initial creation,
retry with the original usage and disable capture for that swapchain.
Do not retry with an oldSwapchain: Vulkan may retire it even when
replacement creation fails.

The D3D11 probe now defaults to BGRA and accepts "rgba" to request
the alternate backbuffer. Start the desktop with WINE_RDP_VK_RGBA=1
for RGBA testing. DXGI backbuffer format does not guarantee the
actual host Vulkan swapchain format; inspect the Vulkan trace.
Test red and blue channel order, synchronous and asynchronous
capture, and the unchanged default BGRA path. A GPU and matching
Wine/FreeRDP build are required for runtime validation.

### 18.3 Milestones and compatibility gates

1. Validate EGL device selection, WineD3D GL and D3D9/OpenGL
   presentation on a physical GPU; test ordinary USER32/GDI and
   non-RDP drivers unchanged. Record GPU/driver identity and fallback.
2. Validate D3D11 shader and DXGI swapchain presentation, with the
   existing CPU readback first. Test native WineD3D and isolated DXVK.
   Record host Vulkan WSI/extensions and run Vulkan validation.
3. Complete headless Vulkan presentation for supported host WSI and
   investigate a Wine-managed swapchain where host headless surface
   support is missing. Cover acquire/present, semaphores and fences,
   out-of-date/suboptimal results, resize, fullscreen, multiple
   swapchains and device loss. Preserve normal host WSI behavior.
4. Introduce an encoder abstraction using existing FreeRDP H.264 as
   the baseline; prove a separately selected VA-API or NVENC path
   accepts GPU-resident frames and generates protocol-compatible
   AVC420 access units, parameter sets and RDPGFX region metadata.
   Keep raw/classic and software codecs. Test client negotiation,
   keyframes, rate changes, reconnect and resize before making this
   available in the gaming profile.
5. Define a versioned GPU surface IPC separate from the CPU protocol.
   Include desktop/session and surface identity, generation, dimensions,
   DRM format, per-plane offsets/strides/modifiers, descriptor indices
   and explicit acquire/release synchronization. Pass FDs via SCM_RIGHTS,
   never numeric FD values in a cross-process payload. Validate sender
   and window ownership, dimensions, plane count, modifiers, descriptor
   count, resource limits and supported imports. Bound all queues;
   close rejected descriptors and handle crashes/device loss.
6. Implement an optional GPU compositor and GPU conversion to NV12.
   Preserve Wine z-order, clipping, alpha, child windows, cursor and
   mixed GDI/accelerated content; upload only necessary CPU surfaces.
   Use GPU-to-GPU sharing and synchronization where supported. Match
   EGL/Vulkan/encoder devices by DRM render node, PCI identity or UUID.
   Start on one Linux GPU; retain CPU fallback on unsupported import.
7. Connect GPU compositor output to the hardware encoder without
   full-frame CPU readback. Only compressed bitstream crosses to CPU.
   Account for any hidden copy/conversion and cross-device transfer.
   Optimize opaque fullscreen direct presentation only when no overlay,
   other window, cursor composition or transform invalidates it.
8. Improve gaming scheduling and input: bounded latest-frame queue,
   drop stale intermediate frames, separately instrument rendering,
   capture, composition, encode, socket, client decode/display and
   input latency. Add raw/relative mouse, confinement and focus
   recovery, then XInput/DirectInput controller forwarding via an
   explicitly negotiated channel and compatible client.
9. Validate D3D12/vkd3d-proton after the Vulkan path works. Add
   GPU-enabled OCI deployment with only needed render devices and
   runtime libraries, no privileged container, persistent prefix and
   private credentials. Defer multi-user GPU scheduling until
   per-session isolation and service-owned transport are established.

Do not forward arbitrary H.264 packets: standard RDPGFX requires
negotiated codec, surface/frame operations and corresponding metadata.
Prefer AVC420 for high motion and AVC444 for desktop text when supported.
Potential future transport adapters (e.g. a Moonlight-compatible server
or WebRTC) are distinct protocols, not features of standard RDP clients.
Keep the renderer/compositor interface transport-neutral where practical.

### 18.4 Performance and validation targets

First target 1080p60 on one supported physical GPU, 10-25 Mbit/s
adaptive encoding, capture/composition under 5 ms, hardware encoding
under 8 ms and host input dispatch under 5 ms. These are goals, not
measured results. Later target 1440p/4K and up to 120 FPS, subject to
client capability, bandwidth and GPU resources. A single 1080p BGRA
readback at 60 FPS is approximately 498 MB/s (decimal); avoiding repeated
copies and synchronization is important. Retain software encoding and
CPU readback as explicit comparison baselines.

Use the same isolated prefix, client, scene, resolution and codec for
comparisons; record host GPU/CPU utilization and codec actually used,
presented/captured/encoded/sent frames, dropped or coalesced frames,
frame-ack timing and independent client display/input-to-photon timing.
Do not equate frame acknowledgements with display presentation. Test
classic bitmap, raw RDPGFX, AVC420 software and requested hardware,
AVC444, resize/reconnect, bad credentials, shell shutdown, device loss
and CPU fallback. Validate on Intel/AMD VA-API first where available,
then NVIDIA NVENC; Apple VideoToolbox and Vulkan Video are later
backend candidates. No mandatory new GPU or codec build dependencies
are introduced by this initial milestone.

### 18.5 GPU foundation and encoder backend separation

The first foundation changes add gpu_device, gpu_surface, encoder and
encoder_freerdp modules without introducing new library dependencies.
The existing FreeRDP AVC420/AVC444 encoder is the only registered
backend. Its hardware request/software fallback, rate control, full
refresh recreation, reference-frame handling, region metadata and
packet size limits remain intact. The existing peer/encoder thread
handoff remains unchanged; the transport still owns all RDPGFX
framing and acknowledgements. The backend interface accepts a tagged
CPU framebuffer or future GPU surface and rejects unsupported input.
Its current output adapter still contains RDPGFX-specific metadata;
a native backend must supply compatible metadata before it can be
selected. No VA-API or NVENC backend is wired in yet.

Opt-in device diagnostics:

    export WINE_RDP_GPU_DIAG=1
    export WINE_RDP_RENDER_NODE=/dev/dri/renderD128
    ./wine termsv.exe /host

Use the actual render node. If the node is unset, diagnostics enumerate
accessible verified DRM render nodes without selecting one. Linux uses
the character device major/minor and canonical sysfs device path;
non-Linux hosts report unavailable. This is advisory only, not a
change to EGL/Vulkan selection or proof of encoder capabilities.
The diagnostic does not run unless requested.

The local GPU layout contract supports linear XRGB8888, ARGB8888 and
even-sized NV12, bounded dimensions/object sizes, validated strides,
offsets, plane/object indices and generation. It duplicates borrowed
object and optional acquire-fence FDs with close-on-exec, rejects
undersized objects, and checks acquire readiness without waiting.
The caller must initialize a surface before acquire, close it on
retirement, and retain borrowed descriptors during the operation.
This is a local foundation, not a wire ABI: no new IPC messages are
accepted, no untrusted DMA-BUF is imported, no GPU producer or
compositor is wired in, and no release fence is implemented yet.
FD sizes are verified where supported; objects with unknown size
are rejected. The eventual importer must verify actual DMA-BUF and
sync-file types, device compatibility, sender/window ownership,
modifiers, and release synchronization before accessing an image.

Standalone contract regression test (POSIX, no Wine or FreeRDP):

    cc -std=c11 -D_GNU_SOURCE -DRDP_GPU_STANDALONE -Wall -Wextra -Werror -Idlls/winerdp.drv dlls/winerdp.drv/tests/gpu_contract.c dlls/winerdp.drv/gpu_device.c dlls/winerdp.drv/gpu_surface.c dlls/winerdp.drv/encoder.c -o /tmp/rdp-gpu-contract
    /tmp/rdp-gpu-contract

Test legacy classic/raw/AVC420/AVC444 and gaming profile with both
synchronous and asynchronous encoding, wrong credentials, reconnect,
full refresh, and a build without RDPGFX. Compare encoded colors,
region metadata and frame counts against the previous implementation.
Next add a separately negotiated Linux GPU import/export backend and
a VA-API encoder prototype, with real descriptor/fence validation and
a CPU fallback. Do not change the existing CPU surface protocol until
the GPU transport and ownership tests pass.

### 18.6 Intel Linux first hardware target

Start with one Intel render node and the Linux Mesa EGL/OpenGL and ANV
Vulkan drivers, plus the Intel VA-API media driver. Rendering and video
encoding must be verified independently. The iHD driver is preferred
on supported newer Intel graphics; older GPUs may require i965.
Support depends on exact GPU generation, kernel driver (i915 or xe),
firmware and distro media-driver build. A VAProfileH264 decode-only
entry point (VLD) is insufficient; require EncSlice or EncSliceLP.
Do not force a driver globally or select a second GPU silently.

On Ubuntu/Debian, install the tools and optional native prototype
development libraries (package availability varies with release):

    sudo apt install mesa-utils mesa-vulkan-drivers vulkan-tools vainfo ffmpeg intel-gpu-tools pciutils
    sudo apt install build-essential pkg-config libva-dev libdrm-dev libavcodec-dev libavutil-dev

Install the appropriate Intel VA driver (intel-media-va-driver, or
intel-media-va-driver-non-free where available and required for encode;
i965-va-driver for compatible older GPUs). Check vainfo rather than
assuming a package or GPU supports encode. Some packages are in
multiverse/non-free repositories. Do not install competing iHD
variants simultaneously. Use LIBVA_DRIVER_NAME=iHD or i965 only as a
per-command diagnostic override. The Wine RDP-only configure flags
remain unchanged. Do not add libva/FFmpeg as mandatory Wine dependencies.

    ls -l /dev/dri/renderD*
    id
    vainfo --display drm --device /dev/dri/renderD128
    vulkaninfo --summary
    python3 programs/termsv/probe-gpu.py

Select the actual node. The dedicated unprivileged Wine user must
have read/write access to it (usually render group or a device ACL).
If group membership is changed, restart the login or service session.
Do not run Wine as root or chmod render nodes globally. GPU utilization
can be observed with intel_gpu_top (may require additional permission).

Independent end-to-end H.264 hardware smoke test:

    sh programs/termsv/probe-intel-vaapi.sh /dev/dri/renderD128 /tmp/intel-vaapi-test

The script creates a NEW private directory, saves VA and Vulkan
diagnostics, explicitly invokes h264_vaapi (no software fallback),
checks dimensions/decoded frame count and independently decodes the
result. The input is synthetic CPU-generated video uploaded as NV12,
not captured game output. The output is not an RDP stream.

Native optional backend prototype:

    sh programs/termsv/build-vaapi-probe.sh /tmp/rdp-vaapi-probe
    /tmp/rdp-vaapi-probe /dev/dri/renderD128 /tmp/rdp-intel-720p.h264 1280 720 300 --dmabuf
    ffprobe -v error -count_frames -show_streams /tmp/rdp-intel-720p.h264
    ffmpeg -v error -xerror -i /tmp/rdp-intel-720p.h264 -f null -

Use a new output filename on every run. Repeat at 1920x1080.
The source modules encoder_vaapi and gpu_dmabuf are optional standalone
prototypes compiled against the system libraries, not Wine's bundled
FFmpeg or custom FreeRDP build. The encoder creates an explicit VAAPI
device, NV12 hardware frames, and h264_vaapi with no B-frames and a
one-second GOP; requests a small async depth when supported, drains
delayed packets, and reports real packet/frame counts and timing.
There is no software fallback inside this diagnostic: failure must
remain visible. It is intentionally not registered with the RDP
encoder interface until stream conformance and latency are tested.

The DMA-BUF test uploads a known NV12 pattern, synchronizes the source,
exports a native DRM PRIME 2 descriptor and imports it into a second
VA surface on the same display. Logs include object sizes, pitches,
offsets and actual DRM modifiers, including Intel tiled layouts.
It performs a diagnostic readback and compares visible Y and UV bytes.
Driver-created descriptors are trusted local objects, not external IPC
input. The source stays alive until import destruction; exported FDs
are closed even on failure. This does not add general tiled modifier
support to the existing linear GPU layout validator. Exit status 3
means encoding succeeded but the optional DMA-BUF test failed.
By default the encode benchmark uses CPU-uploaded VA frames. To exercise
the imported image as the actual encoder input, use a separate test:

    /tmp/rdp-vaapi-probe /dev/dri/renderD128 /tmp/rdp-intel-import.h264 1280 720 60 --dmabuf-encode
    ffmpeg -v error -xerror -i /tmp/rdp-intel-import.h264 -f null -

This mode uploads a synthetic NV12 frame, synchronizes, exports it and
re-imports the DMA-BUF, then submits the imported VA surface to the
encoder without another CPU pixel transfer. An AVBufferRef owns the
import and holds the source frame/device alive until the encoder
releases its reference. Failures in this explicitly selected mode
are fatal rather than silently substituting another input. Export and
import occur per frame for validation, not as the final low-latency
pool design. Actual game-producer-to-encoder GPU sharing and explicit
cross-process release fences remain future work.

For the existing Wine streaming path, after verifying the above:

    export WINE_RDP_PROFILE=gaming WINE_RDP_GPU=1 WINE_RDP_GPU_DIAG=1
    export WINE_RDP_RENDER_NODE=/dev/dri/renderD128 WINE_RDP_STATS=1
    ./wine termsv.exe /host

This still selects the existing FreeRDP encoder. The hardware option
is not proof of GPU encoding; check the Intel video engine and compare
against WINE_RDP_GFX=avc420. Run WGL, D3D9, D3D11 BGRA then optional
RGBA Vulkan capture, and isolated DXVK. Use the same GPU, prefix,
client resolution and bitrate for comparisons. Do not enable native
VAAPI in live RDP until we can supply compliant AVC420 metadata,
validate parameter sets and keyframes, preserve reference-frame
ordering, and handle resize/reconnect and fallback.

Next Intel milestone: validate this local imported-image encoding
path on physical hardware, then expose a reusable cross-process GPU
NV12 import path with verified device identity, descriptor validation
and release synchronization. Feed game-produced GPU images into the VA
encoder (no CPU upload) and adapt compressed output to RDPGFX. Add VAAPI VPP or Vulkan GPU color conversion and a
GPU compositor after that. Do not broaden this first milestone to
NVENC, VideoToolbox or Vulkan Video. The native prototype and physical
hardware runtime still require build/validation on an Intel host.

Reference APIs: libva va_drmcommon.h (DRM PRIME 2), Intel media-driver
documentation, and FFmpeg libavutil hardware frames / h264_vaapi.

## 19. RDP regression triage (2026-12-21)

Target fewer than 50 genuine unexpected failures, without marking
tests todo or changing test expectations. This batch addresses
multichannel wave output, absence of a microphone endpoint, missing
MCI input files, foreground/local activation and RDP shell registration,
and the default owner of existing administrative tokens.

The RDP render endpoint accepts valid WAVEFORMATEXTENSIBLE PCM/float
speaker layouts up to eight channels and downmixes to the existing
stereo transport. Mono/stereo behavior remains unchanged. It does not
advertise a microphone; RDPEAI audio input remains unimplemented.
DirectSound returns DSERR_NODRIVER rather than E_INVALIDARG when
default capture lookup reports no driver. MCI MPEGVideo translates
missing-file HRESULTs rather than returning a generic internal error.
This does not create the missing recording or imply capture works.

RDP-only window changes preserve server foreground authorization:
local activation on same-thread ShowWindow/SetWindowPos is separate
from switching foreground processes. Clearing foreground to the RDP
desktop no longer activates the desktop owner. The named RDP shell
registers before launching applications. Administrative token owner
selection follows elevation type, without changing groups, privileges
or default DACL.

Known unresolved: secur32 NTLM STATUS_UNSUCCESSFUL may come from
ntlm_auth spawn (check command -v ntlm_auth, ntlm_auth --version and
WINEDEBUG=+msv1_0,+secur32,+winediag). Install the distribution winbind
package if absent. Do not bypass authentication. TokenLinkedToken on
a Default elevation token currently returns success with a null handle;
the test then queries it and crashes. Correct linked-token semantics
and Explorer token inheritance require separate review; do not invent
a privileged linked token to make the test pass.

Run the same tests before and after, in the dedicated RDP desktop:
user32 win, quartz vmr7, winmm wave/mci, dsound capture/duplex,
advapi32 security and secur32 ntlm. Compare actual unexpected failures,
skips, crashes and test completion independently; do not count todos
as regressions. Full compilation and runtime regression validation
are required on the host.
