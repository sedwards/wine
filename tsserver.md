# Native RDP virtual desktops in Wine

## Status and scope

This branch registers an experimental software graphics backend after
probing the native FreeRDP listener API. Explorer now owns a desktop
compositor, and application processes publish software DIB surfaces via
private local descriptor IPC. Cross-process top-level window composition
is implemented for development testing. No TCP or RDP listener is opened;
input injection, authentication, termsrv.exe and winecfg control remain
pending. A Unix-domain socket is opened only for local surface registration.

The objective is to run a Wine Explorer virtual desktop without an X server,
Wayland compositor, macOS WindowServer/Quartz graphics driver, Xvfb or xrdp.
FreeRDP supplies the server-side RDP protocol; Wine remains responsible for
Windows application execution, desktop and window state, GDI rendering and
session policy. Initial scope is one desktop and one active remote peer.

## 1. Invocation and configuration

Explorer in this branch already accepts
`/desktop=name[,widthxheight[,driver]]`. In programs/explorer/desktop.c,
manage_desktop() passes the optional driver name to load_graphics_driver(),
which loads wine<name>.drv and publishes GraphicsDriver under the desktop's
volatile video GUID. Other processes load that driver via win32u/driver.c.

Explicit driver selection for development (no RDP connection yet):

    ./wine explorer /desktop=shell,1024x768,rdp termsrv.exe

The requested shorter form should work after winecfg selects RDP for the
named virtual desktop:

    ./wine explorer /desktop=shell,1024x768 termsrv.exe

The last argument is a Windows command that Explorer starts AFTER selecting
the driver and creating the desktop; termsrv.exe cannot by itself select a
driver early enough. Do not infer a graphics backend from executable names.

Proposed winecfg Graphics checkbox: "Serve this virtual desktop over RDP".
Store an opt-in driver value under HKCU\\Software\\Wine\\Explorer\\DesktopDrivers
with the desktop name as the value name and "rdp" as REG_SZ data. Resolve it
in manage_desktop() after parsing the name but before load_graphics_driver().
Explicit driver arguments override the registry. Reuse Explorer\\Desktops
for dimensions. Disable the option unless virtual desktop mode is selected;
make the option available even on a local macOS driver if starting a separate
RDP desktop is supported. Clear the per-desktop value when unchecked. Avoid
changing HKCU\\Software\\Wine\\Drivers\\Graphics globally or adding rdp to
default_driver. Keep current local desktops unchanged. An explicitly requested
RDP desktop must fail with a useful error if initialization fails, without
falling back to another display backend or starting the child application.
Changes to settings apply when starting a new desktop, not a running one.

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
A later programs/termsrv executable can provide explicit start/stop/status
and session administration, but should delegate to the unique owner.
Initially the transport may live in a dedicated owner worker thread;
isolate it in a native helper process if crash containment or privilege
separation warrants it. Never start network workers in DllMain.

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

Use the native FreeRDP listener/peer API, not the RDP client API or mstsc.
freerdp_listener_new/free, listener Open and event-handle operations,
freerdp_peer and its server-side callbacks are the starting points.
The allocation probe is implemented; opening sockets is not.

The owner starts a worker only after the synthetic desktop is ready.
Listener accepts one peer, creates peer context and installs callbacks.
Integrate listener and peer event handles with a stop event and a bounded
frame/input queue. Keep network IO outside Wine user/server locks and
avoid calling Wine UI functions on the transport thread. On activation,
negotiate resolution/capabilities, initially send bounded bitmap updates
and later add optional surface commands, codecs and RDPGFX. Convert
stride, pixel layout and orientation explicitly. Cap frame rate, coalesce
damage and avoid unbounded buffering when the client is slow.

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

## 6. Security requirements before opening a TCP socket

Default to disabled; initial operational milestone binds to loopback only
(e.g. 127.0.0.1:3389, configurable to avoid conflicts). Require explicitly
configured authentication and TLS with certificate/private-key validation;
prefer NLA/CredSSP when supported by the selected FreeRDP version and
credential backend. Never accept arbitrary credentials, silently fall back
to legacy security, store plaintext credentials in the registry, or expose a
desktop merely because a client connected. An SSH tunnel may be used for
additional access control, not as a substitute for the designed auth checks.
Require explicit opt-in for non-loopback binds. Run without root privileges;
do not expose the Unix account or Wine prefix to unauthenticated users.
Limit peer count, input rate, dimensions, allocations and handshake time.
Disable drive, clipboard, printer, audio and other virtual channels by default.
Document credential provisioning, session ownership and threat model.

## 7. Build integration

configure.ac adds --without-freerdp / --with-freerdp. The automatic
probe prefers matching freerdp3 and winpr3 pkg-config modules and falls back
to freerdp2 and winpr2 if the headers and listener symbols cannot link.
No FreeRDP headers are included in the PE DLL.
Optional missing dependencies disable the module; an explicitly requested
dependency fails configure if neither version works.
Use FREERDP3_CFLAGS/FREERDP3_LIBS or FREERDP2_CFLAGS/FREERDP2_LIBS for
target-specific dependency overrides. Native cross builds must use target
Unix pkg-config paths and libraries, never MinGW or host-architecture libs.

The generated configure script was not changed by the initial source
changeset. Regenerate it from configure.ac with the repository's Autoconf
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
setup, surface creation and flushes. Explorer's existing failure handling
may still attempt to continue without a driver; the future integration must
fail early and not launch the child on failure.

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
top-level ordering. Desktop wallpaper, exact visible regions, layered
child windows, screen DCs, and display mode synchronization require more work. Driver display enumeration advertises
one 32-bit synthetic monitor; CreateDesktop records the requested dimensions
in the creating process, and win32u's virtual source machinery supplies
the virtual desktop mode. Other processes have a 1024x768 bootstrap mode
until shared desktop metadata is implemented. Dynamic resize is not supported.

Standalone pixel regression test from the source root:

    cc -std=c99 -Wall -Wextra -Werror -DRDP_FRAMEBUFFER_STANDALONE \\
        -Idlls/winerdp.drv dlls/winerdp.drv/framebuffer.c \\
        dlls/winerdp.drv/tests/framebuffer.c -o /tmp/rdp-framebuffer-test
    /tmp/rdp-framebuffer-test

Development smoke test (use a disposable prefix; no remote listener):

    WINEPREFIX=/tmp/wine-rdp-test WINEDEBUG=+rdpdrv,+explorer \\
        env -u DISPLAY -u WAYLAND_DISPLAY ./wine explorer /desktop=shell,1024x768,rdp notepad.exe

Look for driver registration, display and surface trace output. Do not
expect an RDP client to connect.

## 7.2 Desktop owner and shared surface protocol

Explorer explicitly starts winerdp.drv's owner after creating a named
virtual desktop and before starting its shell or child command. The PE
exports use pointer-free Unix-call parameters (native and WoW64).
Explorer publishes a global atom containing the private socket pathname
on its desktop window, and invokes a compositor tick on its own thread
every 50 ms. It removes the property and stops the owner on normal exit.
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
The initial background is black: desktop wallpaper and launcher painting
are not yet captured. Per-window position comes from win32u callbacks;
mixed DPI, clipping/child surfaces and races during window-tree changes
need integration testing. The owner frame is valid on its thread only;
a future FreeRDP worker must take an immutable snapshot or add a
publication lock. No RDP transport is wired to this frame yet.

Standalone descriptor/mapping regression test (POSIX host):

    cc -std=c99 -D_GNU_SOURCE -Wall -Wextra -Werror \\
        -DRDP_FRAMEBUFFER_STANDALONE -Idlls/winerdp.drv \\
        dlls/winerdp.drv/framebuffer.c dlls/winerdp.drv/ipc.c \\
        dlls/winerdp.drv/shared_surface.c dlls/winerdp.drv/tests/shared_surface.c \\
        -o /tmp/rdp-shared-surface-test
    /tmp/rdp-shared-surface-test

For a visual smoke test, set WINE_RDP_FRAME_DUMP to a private output
prefix, e.g. /tmp/rdp-frame. Explorer writes up to 16 numbered PPM
files when the desktop image changes (0600, create-only).
These files can contain sensitive application content; remove them
after testing. Open Notepad and another application, move/overlap/minimize
their windows and inspect the frames. A subsequent test should validate
the same operations after different processes terminate unexpectedly.
Use a new dump prefix on each run.

## 8. Implementation milestones and validation

1. Build-only scaffold and dependency probe (implemented). Test FreeRDP
   3, FreeRDP 2, no dependencies, explicit disable, explicit missing
   dependency and native/WoW64 builds. No TCP listeners should appear.
2. Synthetic display and per-desktop driver selection; winecfg checkbox;
   verify metrics and basic window creation with DISPLAY and
   WAYLAND_DISPLAY unset. Make explicit selection fail closed.
3. Cross-process software compositor (initial implementation); verify Explorer, Notepad, menus,
   overlapping windows, invalidation, movement and resource cleanup.
4. Authenticated loopback RDP transport; bitmap updates and input, test
   with FreeRDP, mstsc and macOS Windows App. Verify auth rejection,
   disconnect/reconnect and deterministic teardown.
5. termsrv.exe control utility, configuration, lifecycle and secure
   non-loopback deployment. Add regression tests and documentation.
6. Optional clipboard, audio, dynamic resolution, RDPGFX and GPU paths,
   only after baseline security and correctness.

Target Linux x86-64 first, then ARM64 and RISC-V64, and finally macOS/BSD
where the native dependencies are available. Test with a fresh Wine
prefix and verify no X11/Wayland/Quartz driver is loaded for RDP desktops.
Run existing user32/gdi32 tests and ordinary graphics-driver regressions
with RDP disabled.

## References

- Wine: programs/explorer/desktop.c, programs/winecfg/x11drvdlg.c,
  dlls/win32u/driver.c, include/wine/gdi_driver.h, dlls/winewayland.drv.
- FreeRDP listener and peer headers:
  https://github.com/FreeRDP/FreeRDP/tree/3.15.0/include/freerdp
  and https://github.com/FreeRDP/FreeRDP/tree/2.11.7/include/freerdp
- FreeRDP sample server: https://github.com/FreeRDP/FreeRDP/tree/3.15.0/server/Sample
