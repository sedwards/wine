# Wine on Linux RISC-V64: getting started and development guide

> **Experimental port — work in progress.** This guide describes the `riscv64` development branch of this fork, not an upstream-supported Wine configuration. Code merged into the branch is not necessarily verified on RISC-V hardware.

## Source repository and WineHQ wiki checkpoint

This is an independent experimental development fork of Wine, not an
official upstream Wine release or an upstream-supported architecture.

- **GitHub fork:** [sedwards/wine](https://github.com/sedwards/wine)
- **Active development branch:** [riscv64](https://github.com/sedwards/wine/tree/riscv64)
- **Living development guide:** [risc-v.md](https://github.com/sedwards/wine/blob/riscv64/risc-v.md)
- **NTDLL stack layout:** [RISCV64-stack-layout.md](https://github.com/sedwards/wine/blob/riscv64/dlls/ntdll/RISCV64-stack-layout.md)
- **Upstream project:** [WineHQ](https://www.winehq.org/)
- **Source checkpoint (November 27, 2026):** [0db331e6fc58](https://github.com/sedwards/wine/tree/0db331e6fc589c32eb0f8da68752fcea47eff43a), including the latest experimental SEH code and stack layout notes.

To reproduce the checkpoint rather than follow the moving branch:

```sh
git clone --branch riscv64 https://github.com/sedwards/wine.git wine-riscv64
cd wine-riscv64
git switch --detach 0db331e6fc589c32eb0f8da68752fcea47eff43a
```

For readers arriving from the WineHQ wiki: this checkpoint records native
Linux RV64 Winelib bring-up, not general Windows binary compatibility.
The observed hardware milestones and pending validation below are
intentionally distinguished from source-only implementation progress.
Refer to the live branch for subsequent changes; use the pinned revision
when reproducing the checkpoint.

## Scope and project goals

The immediate goal is to build and run Wine's **native Linux RISC-V64 / Winelib (ELF)** path, then make thread startup, syscall dispatch, exception handling, context restoration, and unwinding reliable. This is distinct from running existing x86/x86-64 Windows binaries.

- **Current development branch:** `riscv64`. The historical `riscv64-context-experimental` branch was incorporated into it.
- **Primary target:** a Linux RISC-V64 machine, such as the Orange Pi RV, with a native GCC toolchain.
- **Near-term objective:** stabilize native Winelib process creation, NTDLL regression tests, exception continuation, callbacks and GUI startup on hardware.
- **Future possibilities:** native RISC-V64 Windows PE/COFF binaries, RISC-V vector support, and x86/x86-64 translation. None is a prerequisite for the ELF bring-up.

Prefer small, reviewable architecture-specific changes and preserve Wine's shared server protocol ABI. Do not disable assertions or assume a successful compile proves exception correctness.

## 1. Prepare the build machine

On Debian-derived RISC-V64 distributions, install the standard build dependencies required by your checkout and configuration. Useful diagnostic tools include:

```sh
sudo apt update
sudo apt install build-essential git pkg-config gdb binutils strace   autoconf automake libtool
```

Optional tools for investigating PE/COFF and repository history:

```sh
sudo apt install clang lld llvm gh xxd tree
apt-cache policy clang lld llvm
```

Package names and availability vary by distribution. `libc6-dev-riscv64-cross` is for cross-compilation and is **not required** for a native RISC-V64 build.

Confirm the native architecture:

```sh
uname -m
gcc -dumpmachine
gcc -dM -E - </dev/null | grep -E '__riscv|__SIZEOF_POINTER__'
```

A native 64-bit RISC-V compiler should report `__riscv_xlen 64`.

## 2. Check out and build

```sh
git clone https://github.com/sedwards/wine.git
cd wine
git switch riscv64
```

For an existing checkout:

```sh
git fetch origin
git switch riscv64
git pull --ff-only origin riscv64
```

Use a **separate build directory** when practical, so generated files and configuration changes are isolated:

```sh
mkdir -p ../wine-riscv-build
cd ../wine-riscv-build
../wine/configure --without-mingw
make -j2 2>&1 | tee /tmp/wine-riscv-build.log
```

The in-tree build used during bring-up is also supported by this fork's existing workflow:

```sh
cd ~/source/wine
./configure --without-mingw
make -j2 2>&1 | tee /tmp/wine-riscv-build.log
```

Choose **one** build layout and use it consistently. Do not run `make clean` or `make install` as part of routine debugging; first establish that the build and tests work. `--enable-archs=riscv64` was experimented with in older notes but is **not the default recommended configuration** for this native ELF bring-up. Confirm support in `./configure --help` before using it.

### Build one object while debugging

From the configured build directory:

```sh
make -B dlls/ntdll/unix/signal_riscv64.o
make -j2 2>&1 | tee /tmp/wine-riscv-build.log
```

Use the build system's generated compiler flags rather than replacing `CFLAGS` wholesale. The historical `-fshort-wchar` workaround is not a default requirement.

If `configure` itself was changed, regenerate it using the project's documented build procedure before reconfiguring. `autoreconf -fi` appeared in early experiments but should not be applied automatically to an otherwise configured tree.

### Whole-program ELF build coverage

The acceptance target is parity with the same Wine revision on native x86-64/AArch64,
including GUI programs and services. Existing PE binaries and CPU translation are not
required. There are currently 116 program modules: 111 native ELF targets, four Win16
exclusions (`rundll.exe16`, `winevdm`, `winhelp.exe16`, `winoldap.mod16`), and `dpnsvr`,
which upstream also excludes on native ARM64. Tests beneath program directories are
additional targets, not counted as application modules.

After building, audit the configured rules and actual ELF files from the source root:

```sh
python3 tools/riscv64-programs ../wine-riscv-build > /tmp/wine-riscv-programs.json
```

The command exits nonzero for missing rules, missing outputs, or incorrect ELF targets.
Its JSON inventory explicitly separates build status from runtime validation. PE
placeholders do not count as built ELF applications. This audit does not certify
application behavior: each applicable program still needs functional testing against
the reference build, first under full-system QEMU and then on native hardware.

For cross-builds, prepare `__tooldeps__` **and** `nls/all` in the native host-tools build;
otherwise resource compilers can fail to load `locale.nls`. Use a disk-backed build
directory with enough space for the complete build; the initial debug build exhausted
a small temporary filesystem. `--disable-tests` can prioritize application bring-up,
but it also disables `winetest`; the audit reports that as `disabled-by-config`,
not an exclusion. A test-enabled build is required for final acceptance.

Earlier validation established loader and wineserver version commands under QEMU user emulation. Native Orange Pi RV builds have since executed Wine initialization, command-line programs and NTDLL thread, synchronization and pipe tests (see section 7). Whole-program ELF build coverage and functional parity remain unverified; do not interpret the inventory or a successful version command as application acceptance. QEMU user emulation without binfmt integration cannot transparently execute RISC-V child loaders; service/process acceptance requires a complete target environment with local Unix sockets.

## 3. Smoke-test startup

From the **configured build directory**, using its Wine launcher:

```sh
export WINEPREFIX="$HOME/.wine-riscv-context-test"
WINEDEBUG=+timestamp,+pid,+seh,+process \
  timeout -s TERM -k 10s 120s ./wine cmd.exe /c ver \
  > /tmp/wine-riscv-context.log 2>&1

printf 'exit status: %s\n' "$?"
grep -E 'LdrInitializeThunk|NtContinue|err:|SIG' /tmp/wine-riscv-context.log
```

This command is a **diagnostic**, not a guarantee that a Windows PE program will start on this port. Test a small native Winelib ELF executable separately; inspect its format with `file` and `readelf -h`. Use a fresh `WINEPREFIX` to isolate initialization failures. A wineserver exit or clean shutdown **does not** by itself establish that Wine initialized successfully.

Only enable a debug channel if it exists in the current source. In particular, `+riscv64` is not guaranteed to be registered.

## 4. Current implementation status

Status as of **November 25, 2026**: the native ELF port builds and executes substantial portions of NTDLL on Orange Pi RV (glibc 2.36). Distinguish source implementation, observed runtime progress and full conformance. The callback return correction has now been runtime-validated by a successful native Notepad launch in X11/TigerVNC; broader GUI and callback conformance remains unverified.

| Area | Status / next validation |
| --- | --- |
| Native pthread/TLS stack separation | Implemented in `27f3efd05073`. Separate glibc-managed pthread and Wine syscall stacks eliminated the previously observed allocator errors in subsequent runs. Full lifecycle stress testing remains necessary. |
| Native thread initialization and termination | Thread workers start, execute, detach and reach Linux thread exit in observed runs. Some CreateThread calls still fail; raw Linux thread exit bypasses normal pthread cleanup. Restore safe native pthread exit and validate join/reclamation. |
| Syscall and Unix-call dispatch | Implemented; thread and sync suites reach summaries. Audit argument counts, output parameters, return values, last-error handling and nested/cross-stack transitions. |
| Native Unix protected exception recovery | `3838dfcedf0d` adds native libc longjmp recovery via data->jmp_buf. No protected recovery was observed in the supplied Notepad diagnostic run; exercise it explicitly. |
| Unprotected syscall fault recovery | `24517db42f6f` restores SP to the saved syscall frame. This fallback may abandon native cleanup and leave locks held; it does not establish correct exception recovery. |
| User-mode callbacks | `KeUserModeCallback` and `NtCallbackReturn` implemented experimentally. `9000c5b1ef3b` corrects a confirmed 768-byte return-frame displacement and adds C layout assertions; the corrected path enabled Notepad to open under X11/VNC. Nested callbacks and broader USER-lock behavior still require validation. |
| Stack layout documentation | Completed in `b2af3b3eb1c2`; see [NTDLL RISC-V64 stack layout](dlls/ntdll/RISCV64-stack-layout.md). |
| Context capture and restoration | RtlCaptureContext, RtlRestoreContext, NtContinue and SIGUSR2/rt_sigreturn transitions implemented experimentally. Latest signal test loops on a continuable software exception (0xe0424242); verify PC/RA/SP and progress after continuation. |
| Floating-point context | LP64D syscall/Unix-call entry captures all 32 FP registers and FCSR; normal returns restore callee-saved FP state and FCSR. Full hardware register-preservation coverage pending. |
| Nested syscall frames | Frame chaining and nonlocal-continuation cleanup implemented; complex exception paths and nested callback ownership remain unverified. |
| Native ELF/DWARF unwind | Connected to native exception dispatch and frame walking. Earlier isolated QEMU CFI tests passed; full runtime/hardware validation pending. |
| Windows RtlVirtualUnwind / RtlUnwindEx / SEH | Incomplete; ELF unwind support does not establish full Windows SEH. |
| APC and remote thread context | SIGUSR1 suspension and remote context exchange implemented; dispatcher-boundary races and APC integration still require validation. |
| Windows-side setjmp / longjmp | Initial RV64 implementation; validate jump-buffer layout and nonlocal transfers separately from native libc longjmp. |
| Native Winelib child process creation | Outstanding: thread and sync tests report CreateProcess error 2; the developer confirms native executables require explicit Unix paths for reliable launching. Notepad logs also show start.exe's bare-name GetBinaryTypeW and CreateProcessW attempts failing with error 2. Verify path resolution and child launch separately from ELF image recognition. |
| Named pipes and RPC | Pipe suite executes many sections but has numerous failures; audit I/O arguments, output parameters, status conversion and APC/completion paths before rewriting shared pipe logic. |
| GUI / Common-Controls | Notepad now opens under X11/VNC after the callback correction. The latest log has no USER-lock assertion or Common-Controls error, but contains EGL warnings, a separate SIGSEGV and bare-name launch errors. Common-Controls v6 and broader GUI functionality still require validation. |
| RISC-V vector extension, native Windows PE/COFF and x86 translation | Future/exploratory; not prerequisites for native ELF bring-up. |

### Recent architectural fixes

The original pthread allocation overlapped the address range used for Wine's root syscall frame. Giving glibc its own native stack avoids that conflicting ownership. The callback return assembly had a separate confirmed error: syscall_cfa is the allocation base plus 768, while the return assembly had treated it as the base. The new return path subtracts 768 before restoring SP, retrieving callback outputs and restoring saved registers.

Do not remove the USER-lock assertion to work around GUI failures. Validate the callback correction first; investigate any remaining faults at their first native instruction.

### RISC-V64 server-context layout

Wine's `struct context_data` protocol has a fixed **1712-byte** layout. Early RISC-V64 code serialized all 32 integer registers into the integer union, growing the structure to **1728 bytes** and triggering the server's static assertion.

The branch now uses **30 transmitted integer registers**: `x1` and `x3`–`x31`. `x0` is architecturally zero; `x2` (SP) is represented by the control-register union. The corresponding packing/unpacking code lives in `dlls/ntdll/unix/thread.c`.

**Do not change or comment out the assertion** in `server/request_handlers.h`. The goal is to retain the shared protocol layout. If the build still reports a size mismatch, verify that generated headers match the current `server/protocol.def`, and measure the layout rather than changing the expected size.

After changing `server/protocol.def`, regenerate its checked-in headers from the source root:

```sh
tools/make_requests
```

The generated `include/wine/server_protocol.h` must also contain `x[30]`. Building against an older `x[32]` header still violates the layout assertion even when the protocol source is correct. Rebuild both Wine and wineserver together after a protocol version change.

## 5. Debugging and validation

Useful starting points:

```sh
# Confirm object and executable formats
file dlls/ntdll/unix/signal_riscv64.o
readelf -h dlls/ntdll/unix/signal_riscv64.o

# Inspect native unwind metadata
readelf --debug-dump=frames dlls/ntdll/unix/signal_riscv64.o

# Trace process and signal activity
strace -f -o /tmp/wine-riscv-strace.log ./wine --version

# Inspect the first build error
grep -n -m 10 -E 'error:|undefined reference|Error [0-9]' /tmp/wine-riscv-build.log
```

For a reproducible crash, collect the executable name, exact command, build commit, signal, `gdb bt`, `info registers`, and relevant `x/i` and `x/gx` output. For context and unwind defects, test leaf and non-leaf functions, saved `ra`/`s0`–`s11`, FP state, nested syscall callbacks, and nonlocal exception exits. Distinguish **native ELF DWARF unwinding** from **Windows PE unwind metadata**.

### Thread/context regression coverage

The RISC-V64 cases in `dlls/ntdll/tests/thread.c` check suspended startup, suspension of a running register loop, remote integer/FP updates, integer-only SP/PC preservation, FCSR, and native `gp`/`tp` preservation. With a working target Wine runtime, run:

```sh
make dlls/ntdll/tests/thread.ok
# Clear cached results before repeating:
make dlls/ntdll/tests/testclean
```

Cross-compiling the test object is only a compilation check. Isolated QEMU checks of dispatcher assembly and Linux signal-context helpers do not establish full Wine startup, suspension at every dispatcher instruction, Windows SEH, or callback correctness.

### ELF frame walking

Native exception dispatch and `RtlWalkFrameChain` now consult ELF unwind information
through the Unix builtin-unwind bridge before falling back to leaf unwinding. A saved
return address is looked up one byte before its PC to handle compressed instructions;
an interrupted instruction uses its exact PC. Leaf frames may preserve SP if PC advances,
and an undefined DWARF return register terminates the walk.

`dlls/ntdll/tests/exception.c` includes a RISC-V64 recursive frame-walk test covering
frame counts, skip flags, and output bounds. Run `make dlls/ntdll/tests/exception.ok`
with a working target runtime. The changed signal objects and exception test have
cross-compiled; isolated tests using assembler-generated ELF CFI passed under QEMU.
This does not complete `RtlUnwindEx`, language-specific handlers, or collided unwind.

### Development priorities

1. Validate the new RtlRaiseException caller-context correction with the signal suite; investigate any remaining NtContinue PC/RA/SP restoration or exception continuation failures.
2. Correct native Winelib executable resolution and child process creation; rerun thread and sync tests with a consistent prefix and build.
3. Symbolize the remaining GUI access violation and investigate possible 64-bit pointer truncation before changing pointer arithmetic.
4. Validate nested callbacks, callback output pointers, syscall frame ownership and native protected fault recovery; expand GUI coverage beyond the successful Notepad launch (menus, file dialogs and other programs).
5. Audit syscall argument marshalling, return/status conversion, TEB last-error values, named pipes, APCs and asynchronous I/O completion.
6. Restore safe native pthread termination and validate pthread_join, TLS destructors and resource reclamation; retire diagnostic bypasses only after verification.
7. Resolve Common-Controls activation contexts and remaining GUI/graphics issues.
8. Complete Windows SEH/unwind support and broader register, dispatcher-boundary and regression coverage. Preserve shared server protocol ABI.

## 6. Historical experiments and optional future work

The following notes are **retained for research**, not recommended build steps.

### LLVM / RISC-V64 COFF experiments

An earlier attempt to generate Windows-style PE/COFF files with Clang and LLD did not establish a working Wine PE runtime. Compiler support for a target triple, COFF object generation, PE linking, Wine loader recognition, and executable startup are **separate questions**. Support varies with installed LLVM versions.

To check whether a particular Clang accepts a COFF target:

```sh
clang --version
ld.lld --version
command -v lld-link

cat >/tmp/riscv-pe-test.c <<'EOF'
int main(void) { return 0; }
EOF

clang --target=riscv64-windows-coff -c /tmp/riscv-pe-test.c \
  -o /tmp/riscv-pe-test.obj
file /tmp/riscv-pe-test.obj
```

Even a successful `.obj` compilation **does not** imply that `clang --target=riscv64-windows-coff -fuse-ld=lld ...` can link a usable executable, or that Wine can load it. Earlier bring-up logs included `STATUS_INVALID_IMAGE_WIN_64 (c000035a)`; investigate machine validation separately from compiler/linker support. Claims of full upstream LLVM RISC-V Windows COFF support in old notes were not independently verified for the installed toolchain.

### Historical local workarounds — do not apply automatically

The old scratch notes recorded these commands:

```sh
# Historical linker workaround, not a default build setting:
make -j4 LDFLAGS="-Wl,-u,__wine_riscv64_get_teb -latomic"

# Historical investigation of preloader placement:
make -C loader wine-preloader \
  WINEPRELOADER_LDFLAGS="-nostartfiles -nodefaultlibs -static -Wl,-Ttext=0x200100000" \
  -B V=1

# Historical workaround for a missing build-tool path:
ln -s ../winebuild/winebuild tools/winegcc/winebuild
```

Do **not** create the symlink, override linker flags, or force a preloader address without first reproducing and understanding the underlying issue on a clean tree. These are debugging artifacts, not project requirements.

### Future architecture options

- Native RISC-V64 PE/COFF generation and loader support.
- RISC-V vector register context and unwind handling.
- WOW64 or x86/x86-64 binary translation through a separately designed emulation layer.

None should block the native Linux/Winelib ELF milestone.

## Contributing and reporting results

Keep changes small, architecture-scoped, and consistent with existing x86-64/AArch64 Wine patterns. Prefer protocol-neutral solutions; include tests and explain ABI assumptions. For a useful bug report, record the commit (`git rev-parse HEAD`), toolchain versions, configure options, failing command, first error, and GDB trace where applicable.

This guide reflects the development branch as of **November 25, 2026**. Record source changes separately from hardware validation; update observed results with the tested commit, environment and exit status.

## 7. Current hardware smoke-test results (November 25, 2026)

Target: Orange Pi RV, native Linux RISC-V64 ELF/Winelib build, glibc 2.36. Regression summaries below predate callback fix `9000c5b1ef3b`; the Notepad result includes the subsequent hardware retest. These are not a certification of the latest branch.

| Test | Observed result |
| --- | --- |
| wineboot | Explicit `./wine programs/wineboot/wineboot.exe.so --init` previously returned 0 and created system.reg and user.reg. Short-name resolution has not been consistently reliable. |
| cmd | Native ELF command prompt reached; interactive console I/O remains unverified. |
| thread | After stack separation, reached summary; subsequent jmp_buf build reported 63 assertions, 19 failures, 0 skipped. Failures include child process creation, process termination statuses and CreateThread error 203. No matched allocator-corruption diagnostics in the separate-stack run. |
| sync | 433 assertions, 2 failures, 1 todo, 0 skipped. Both ordinary failures concern child creation/wait; not full synchronization conformance. |
| pipe | Many test sections executed, with numerous failures in creation, writes, cancellation and completion. No final summary supplied. |
| signal | Initially empty output; diagnostic rerun repeatedly delivered software exception 0xe0424242 and resumed via NtContinue/SIGUSR2 without reaching a summary. Treat as a continuation loop, not a pass. Earlier reported successful signal runs do not establish the current result. |
| Notepad / GUI | Successfully opened under X11/TigerVNC after the callback offset correction. Earlier repeated callback result-store faults and USER-lock assertions are absent from the new log. Remaining EGL warnings, one different SIGSEGV and bare-name launch failures require investigation. |
| Native thread shutdown | Observed FLS cleanup, DLL_THREAD_DETACH, NtTerminateThread and raw native exit. Complete process shutdown, pthread join and reclamation are not established. |

No direct x86-64 comparison is available for these runs. Do not infer parity from assertion counts or presume every failure is architecture-specific. Exit status was not supplied for all runs; reaching a summary does not prove clean process shutdown.

A TigerVNC/Openbox/xterm session and glxgears previously worked on the target. This does not prove Wine GUI correctness. Test using a known initialized prefix to separate application startup from wineboot and service initialization.

### Native GUI milestone and executable lookup limitation

The developer confirmed that Notepad ran in the X11/VNC session after the
callback correction. A fresh prefix was created in that run. No successful
menu/file-dialog test or clean exit status was supplied.

The developer also confirms that native Winelib binaries are not reliably
found unless an explicit Unix path is supplied. From the configured build
directory, use the actual built ELF path when bare Windows names fail:

```sh
./wine programs/notepad/notepad.exe.so
```

The latest log contains:

```text
RV64-LAUNCH start: file=notepad.exe recognized=0 type=0 error=2
RV64-LAUNCH start: CreateProcessW failed file=notepad.exe error=2
```

The current start.exe fallback attempts CreateProcessW after GetBinaryTypeW
fails, then allows ShellExecuteEx to run. The log alone does not establish
which path ultimately opened Notepad. Audit executable search, DOS/Unix path
conversion, builtin ELF discovery and child process launch. Do not assume
that changing image recognition alone will fix path resolution.

A separate SIGSEGV accessed 0x750b2d2b while nearby registers contained
addresses such as 0x5750b2cd0 and 0x5750b2cf4. Possible loss of upper pointer
bits is a hypothesis, not a confirmed cause; symbolize the faulting PC and
inspect its instruction before changing code. The EGL hardware-device/software
rendering warnings are also unresolved but did not prevent the observed launch.

### Repeatable native regression runs

From the configured build directory:

```sh
export WINEPREFIX="$HOME/.wine-riscv64"
unset GLIBC_TUNABLES WINE_RISCV_SKIP_PTHREAD_JOIN WINE_RISCV_DIAG
./server/wineserver -k
./server/wineserver -w

for test in thread sync pipe signal; do
    timeout -k 5s 180s env WINEDEBUG=-all \
        ./wine dlls/ntdll/tests/ntdll_test.exe.so "$test" \
        > "/tmp/rv64-$test-results.log" 2> "/tmp/rv64-$test-diagnostics.log"
    printf '%s exit status: %s\n' "$test" "$?"
done
```

Use the same prefix and build revision when comparing results; isolate each test with a fresh wineserver if startup or shutdown contaminates subsequent runs. A timeout (124) or empty log is not a pass. Enable WINE_RISCV_DIAG only for targeted debugging: the per-syscall logging can generate millions of lines and affect scheduling.

For callback validation:

```sh
objdump -d --disassemble=riscv64_user_mode_callback_return dlls/ntdll/ntdll.so
timeout -k 5s 120s env WINEDEBUG=-all ./wine notepad.exe \
    > /tmp/rv64-notepad.log 2>&1
printf 'exit status: %s\n' "$?"
```

Verify the subtraction of 768 before restoring SP. Run the GUI command from a working X11/VNC session. If bare-name lookup fails, use the explicit built ELF path shown above. Close Notepad normally to assess process exit; a timeout while a working window remains open is not itself a GUI failure.

## 8. RISC-V64 syscall-frame lifecycle tracing

The experimental `signal_riscv64.c` implementation now emits frame lifecycle markers when `WINE_RISCV_DIAG=1`:

| Marker | Meaning |
| --- | --- |
| `RV64-FRAME prepare ROOT` | Cross-stack entry reuses the current root frame; includes entry SP, frame, predecessor, CFA and target SP. |
| `RV64-FRAME prepare NESTED` | A nested frame is allocated on the Unix stack and linked to its predecessor. |
| `RV64-FRAME finish POP` | Completed nested frame is popped and its predecessor restored as active. |
| `RV64-FRAME finish RETAIN` | Active frame remains selected at the end of the call. |

The retained `RV64-FLOW continue REQUEST` and `RV64-FLOW sigreturn APPLY` markers provide PC, SP, RA, flags and frame-link information. The former `RV64-FRAME sigreturn CONSUME` and redundant checkpoints were removed during diagnostic consolidation. With `WINE_RISCV_DIAG` unset, SIGSEGV logging is limited to compact `RV64-FAULT` records (up to eight per process); opt in for full register dumps. SIGUSR2 handler logging uses the existing bounded, `write(2)`-based diagnostic formatter; do not add Wine TRACE/WARN, malloc, or pthread calls inside the signal handler.

```sh
cd ~/source/wine
WINE_RISCV_DIAG=1 WINEDEBUG=-all,+seh \
  timeout -k 5s 60s ./wine dlls/ntdll/tests/ntdll_test.exe.so syscall \
  > /tmp/rv64-syscall.log 2>&1
grep -E 'RV64-FRAME|RV64-FLOW|err:|Assertion' /tmp/rv64-syscall.log
```

Frame logs are diagnostic and **do not prove correct ownership**. In particular, the cross-stack root reuse and nonlocal continuation cleanup still require targeted stress tests. Avoid changing frame ownership or the USER lock solely to silence assertions.

## 9. New NTDLL smoke tests

The `dlls/ntdll/tests/Makefile.in` registers two architecture-focused smoke tests:

- `signal.c` (`signal`): on RISC-V64, capture a CONTEXT and check nonzero PC/SP and stack alignment, then exercise vectored exception delivery with a continuable software exception. On other architectures it reports a Wine `win_skip`.
- `syscall.c` (`syscall`): on RISC-V64, repeat `NtQueryInformationThread(ThreadBasicInformation)` and compare Wine thread identity; query `NtQueryInformationProcess(ProcessBasicInformation)` and compare process identity. On other architectures it reports `win_skip`.

```sh
make dlls/ntdll/tests/ntdll_test.exe.so
./wine dlls/ntdll/tests/ntdll_test.exe.so syscall
./wine dlls/ntdll/tests/ntdll_test.exe.so signal
```

These are **initial smoke tests**, not complete syscall argument-count, nested callback, asynchronous signal, APC, register preservation, or nonlocal NtContinue tests. The pre-fix signal diagnostic run loops on a continuable exception (section 7). A caller-context correction and an exact PC/SP/RA/argument regression test have since been added; hardware validation is pending. Current syscall smoke-test results have not been supplied. Record exit codes, assertions and branch commit.

## 10. Focused debugging commands

```sh
# Capture current process/thread wait states.
ps -eo pid,ppid,stat,wchan:25,etime,comm,args | grep -E 'wine|services|rpcss'

# Inspect an idle wineserver; epoll_pwait2 is a normal wait location.
sudo gdb -q -p <WINESERVER_PID> -batch \
    -ex 'set pagination off' -ex 'thread apply all bt 12'

# Find the USER-lock assertion caller in the process that actually aborts.
# GDB may need to attach to a child process rather than the wineboot launcher.
git grep -n user_check_not_lock dlls/win32u
```

For the USER assertion, record the full stack, `user_lock_thread`, `user_lock_rec`, current Wine thread ID, native TID, and `tp`. The USER mutex is configured recursive in `sysparams_init()`; the assertion is not evidence of a nonrecursive-mutex configuration mistake.

For reproducible results always record `git rev-parse HEAD`, the exact command and environment, exit code, and whether the run used SSH, VNC, or Xvfb.

### Optional Explorer desktop diagnostic

From the configured build directory in an X11 session:

```sh
./wine explorer /desktop=shell,800x600 null.exe
```

Explorer functionality remains unverified; use this only as a GUI diagnostic.

## 11. Post-Notepad cleanup review against master

Review baseline: master `274fcfa9691bf3b7f24c0833ad33e9d57c3df65f`,
common ancestor `97027f879ba9a36dbe594720d4710818536e5433`.
The comparison reported 413 branch commits ahead and 112 behind before
this documentation update. Master integration is a separate task from
cleanup; do not replace shared files wholesale with current master.

Preserve the working Notepad source baseline (requested tag:
`rv64-notepad`) before changing runtime code.

### Low-risk diagnostic cleanup

Remove temporary services.exe trap, kernel32 thread startup instrumentation,
RPC wait/listen diagnostics, boot and TLS environment diagnostics,
per-request server logging, FLS and DLL shutdown tracing, and obsolete TLS
exit checkpoints. Consolidate signal/syscall tracing separately, keeping
useful frame checks and signal-safe diagnostics for the outstanding
continuation failure. Preserve regression assertions and executable lookup
diagnostics until the associated defects are resolved.

### Behavioral changes requiring separate validation

| Area | Review recommendation |
| --- | --- |
| Virtual memory initialization | Compare with master's single protection-table allocation and write-execute probe. Branch appears to duplicate allocations on other 64-bit CPUs; verify RV64 address limits before changing. |
| Executable lookup | Audit suppression of fake PE placeholders in tools/makedep.c and prefix installation, then SearchPathW/CreateFileW and builtin ELF discovery. Missing placeholders are a hypothesis, not a confirmed cause. Retain launch fallback until a replacement works. |
| IMM32/Win32u detach | Test whether the no-create IME query is still needed; revert coordinated API changes together only after validation. |
| DLL entry ABI wrapper | Retain required calling convention and CFI; reevaluate speculative register repair separately. |
| Exception termination limits | Replace arbitrary repeat-count exits with validated stack/context handling after fixing the signal loop. |
| Native thread termination | Restore normal pthread cleanup on the original native stack; do not blindly replace raw SYS_exit. |
| TLS fallback registry | Test standard pthread lookup and signal-safe identity before removing the registry or join quarantine. |
| Master integration | Merge separately and regenerate build artifacts; validate other architectures as well. |

Retain the verified pthread stack separation and callback offset correction,
native longjmp recovery, syscall frame restoration, architecture definitions,
dispatchers, context handling, ELF unwind support and regression tests.
After each cleanup group rebuild and test explicit-path CMD, thread, sync,
pipe, signal and Notepad under X11. Compare against the recorded baseline;
existing failures are not new regressions unless the result changes.

## 12. Signal cleanup and Mount Manager investigation (November 26, 2026)

Hardware observations after the first diagnostic cleanup: Explorer, Notepad,
WordPad, Task Manager and OLE Viewer run under X11/VNC, according to the
developer. Mount Manager fails, and clients depending on it also fail.
Thread (63 assertions, 19 failures) and sync (433 assertions, 2 failures)
summaries remain unchanged; pipe failures persist and no pipe summary was
supplied. No new signal result was supplied.

The second cleanup series removes hardcoded syscall-number diagnostics,
repetitive syscall/TLS tracing and duplicate signal continuation records.
Frame validation, callback restoration, native longjmp recovery and
nonvolatile preservation are retained.

The former C RtlRaiseException captured its own internal continuation
rather than its caller. Commit `0be31122ef11` introduces an assembly wrapper
that reconstructs the caller PC, RA, SP and a0 in a CONTEXT and follows the
debugger-aware dispatch pattern used on other architectures. The new test
in `dlls/ntdll/tests/signal.c` compares these fields with an assembly caller's
known values. The change is source-verified, not yet hardware-validated;
the earlier signal loop is not yet established as resolved.

Mount Manager startup requires builtin driver and Unix-library discovery,
__wine_init_unix_call, device and symbolic-link creation, harddisk driver
initialization and worker thread creation. Its failure cannot yet be
attributed to exception handling. Capture +mountmgr,+ntoskrnl,+service,+seh
and +module traces from wineboot with the corrected runtime before changing
the driver. Preserve the executable lookup investigation, since missing
Windows-visible files may also affect service and driver startup.

Next steps: rebuild and run signal independently with a timeout, then
capture Mount Manager startup and device-control failures. Retest the
working GUI applications and thread/sync/pipe suites. Keep signal
diagnostics opt-in and retain the known pre-cleanup baseline.

## 13. Exception stack alignment with master (November 27, 2026)

The first signal test after the caller-context correction exited with status
139, reporting two SEGV_ACCERR faults near the interrupted stack pointers.
The prefix update trace confirms that rundll32 is created and its initial
thread runs, but does not establish that SetupAPI PreInstall is reached.
Mount Manager registration remains unverified.

The first exception cleanup series adopts the shared Wine stack preparation
path for synchronous signal delivery, preserves the EXCEPTION_RECORD modified
by virtual_handle_fault(), extracts handle_syscall_fault(), preserves the
actual exception status on syscall recovery, and uses overlap-safe context
copying with a local exception-record snapshot in call_user_exception_dispatcher().

The existing intermediate signal exception trampoline, recursion limits and
syscall-driven frame allocation remain in place for this validation stage.
The shared virtual.c implementation is unchanged. Read/write/execute fault
classification remains incomplete. The earlier caller-context fix and callback
stack correction are retained.

Rebuild and run signal, exception, syscall, thread, sync and pipe tests, and
retest the working GUI applications before unifying the frame layouts and
switching to direct KiUserExceptionDispatcher delivery as on ARM64. These
changes are source-reviewed but not yet compiled or hardware-validated.
The cause of the original stack access faults and Mount Manager failure is
not yet established.

## 14. SEH termination and direct exception delivery

The symbolized signal crash identified virtual_unwind() and
call_seh_handlers() on the exhausted Windows stack, with a secondary fault
in logging. After the first SEH boundary corrections, Task Manager shutdown
no longer showed the stack overflow in the reported run. The signal test
exited 66 with no output; this matches the low byte of its test exception
0xe0424242 but does not establish the reason for termination.

The subsequent series unifies signal and syscall exception frame layouts,
uses send_debug_event() and virtual_setup_exception() to deliver synchronous
exceptions directly to KiUserExceptionDispatcher, and removes the intermediate
signal trampoline. The Windows-side dispatcher now calls dispatch_exception
directly, with compile-time checks on its record offset. The native ELF
handler search recognizes a zero caller PC after unwinding, while retaining
initial null-PC exception handling.

Native pthread stack separation, callback return correction, SIGUSR2
continuation, and the existing recursion limits remain unchanged.
Protected SEH handler wrappers, complete collided unwind semantics, native
dispatcher unwind metadata, and memory fault access classification remain
open. These commits have not been compiled or tested on RV64 hardware.

## 15. Protected SEH search, dispatcher unwinding and fault classification

**Latest observed hardware baseline (before this experimental series):**
Task Manager closed without the previously reported stack overflow after
the SEH termination changes. The signal test returned exit status 66 with
an empty log; this is consistent with the low byte of the test exception
0xe0424242, but the reason for termination remains unconfirmed. Other
previously working GUI applications have not yet been retested against
this series. Mount Manager registration/startup remains unresolved.

| Commit | Implementation |
| --- | --- |
| b851e60742e6 | Protect search-phase language and TEB handler calls with a temporary native TEB registration, recognizing nested exceptions. |
| 32fa9c8a4680 | Remove obsolete TEB registrations below the destination SP in RtlRestoreContext; correct the nested registration handler signature. |
| 14781f2d6535 | Unwind across KiUserExceptionDispatcher by restoring the saved machine context, independently preserving interrupted PC and RA. |
| 9c334d2adbc3 | Classify common RV64 load/store, compressed store and atomic faults; use a PC/address heuristic for instruction fetch faults. |
| 1ce1c99e1649 | Add native null-read and null-write signal translation regression coverage. |
| 0db331e6fc58 | Document the shared exception frame and its unwind semantics. |

The fault classifier reads instructions through Linux process_vm_readv
rather than directly dereferencing a possibly inaccessible instruction
pointer from the signal handler. If the syscall is unavailable, denied,
or the instruction cannot be classified, the conservative read-fault
fallback remains. This is not an exhaustive decoder (including vector,
extended and ambiguous instruction fetch cases).

The dispatcher unwind rule is internal to Wine's native ELF virtual
unwinder; it is not full external DWARF CFI support. The search-phase
registration wrapper is experimental. Full protected unwind-handler
invocation and collided-unwind restart semantics remain open, as do
removal of speculative recursion limits and virtual memory initialization
alignment. No upstream integration or full architecture parity is claimed.

**Validation:** rebuild, run the signal test (which includes the earlier
caller-context test before the new access-fault tests), then exception,
syscall, thread, sync and pipe tests. Retest the established GUI programs
and prefix installation. Inspect failures with +seh,+riscv64 and targeted
WINE_RISCV_DIAG=1 tracing. A completed test summary, not merely an exit
status, is required to claim the new tests passed. The changes in this
section are source-reviewed but not yet compiled or hardware-validated.

## Wine 12.0 release-candidate integration: virtual regression checkpoint

The active branch has been renamed to [riscv64](https://github.com/sedwards/wine/tree/riscv64).
The earlier pinned checkpoints remain historical references. The developer
reports synchronization with the Wine 12.0 release-candidate source and
is working through the NTDLL regression suites individually.

The virtual test on the Orange Pi RV reported a 4096-byte page size,
expected/tolerated allocation-limit failures, stack commitment TODOs,
and a child CreateProcessA failure (error 2). Subsequent remote mappings
failed with STATUS_INVALID_HANDLE (0xc0000008). The test ultimately raised
an unhandled access violation after failed image mappings and a potential
unsigned size underflow. There was no completed test summary.

| Commit | Change |
| --- | --- |
| 30789c8a0ec0 | Search for an existing native .exe.so image when the Windows-visible .exe name cannot be found. |
| 13aa1166483b | Quote the child command line, report its executable name, initialize process information and stop dependent remote mapping tests if child creation fails. |
| 3c0c2548b4e7 | Guard image-offset mapping, allocation and buffer comparison against invalid results and size underflow. |
| 6d4e655291d1 | Handle UNKNOWN processor architecture in native RV64 GetSystemInfo without assigning an unofficial Windows ABI value. |
| 4fefbfe6698c6 | Consolidate 64-bit protection-table initialization, retaining the RV64 mmap-backed table. |
| a22c3cbdeea0 | Clamp native RV64 allocation/reporting limits to the detected host address space. |
| 30ee2f88a167 | Add a bounded native test executable self-launch check. |

The existing Unix ELF process-image path remains responsible for image
loading. The new fallback is limited to missing .exe names and does not
override an existing PE file. Child creation failures remain visible as
failed assertions, not todos. Remote mapping correctness requires a
successful child launch and a fresh completed test run.

The stack allocation function and host address-space probe were compared
with master and found identical. Stack commitment TODOs are left intact;
they are not evidence of an RV64-specific regression. The CPU machine
identifier remains IMAGE_FILE_MACHINE_RISCV64, while SYSTEM_INFO retains
PROCESSOR_ARCHITECTURE_UNKNOWN because no Windows RV64 architecture
constant is defined. No speculative public ABI value has been introduced.

Rebuild and run the virtual suite, recording its exit status, complete
summary and first failure. Test child launch in thread, sync, pipe and
process next. The changes above are source-reviewed, not yet compiled
or hardware-validated.

### Virtual regression follow-up: relocatable syscalls and remote mappings

The subsequent hardware run no longer reported CreateProcessA error 2,
invalid-handle error 6, or the UNKNOWN processor architecture warning.
The first remote mapping/read apparently succeeded, but a child reported
a null heap handle and an access violation at address 0x8a0. Later remote
mappings returned STATUS_PROCESS_IS_TERMINATING (0xc000010a). A separate
explicit unsupported image-machine test returned STATUS_DLL_NOT_FOUND
rather than STATUS_NOT_SUPPORTED. The parent reached test_syscalls after
the XState skip, then faulted at an address inside a copied code page.
The suite did not complete.

| Commit | Change |
| --- | --- |
| 69471a5f334e | Reserve a process-private dispatcher slot at 0x7ffe1000, tracked by the virtual memory manager. |
| ef8b1ac1af93 | Replace GOT-relative RV64 syscall thunks with fixed-width LUI/ADDI and fixed dispatcher slot loads. |
| f98d93a26ec9 | Reject explicit mismatched image machines before native RV64 builtin resolution. |
| c590388c7fbb | Decode and patch RV64 syscall IDs in regression tests; flush copied executable instructions. |
| 8d4770124b65 | Extend the RV64 mapping child lifetime to 60 seconds and report unexpected termination. |
| 6469a8a79ceac | Guard heap_set_debug_flags against a failed heap lookup. |
| 6ffef9468b1d | Trace remote mapping system APC entry and completion (+server). |
| 049a566ae8d5 | Guard syscall image comparison after failed file or image mapping. |

The native syscall thunk ABI uses t2 for the service ID, t1 for the
dispatcher pointer, and preserves ra and argument registers. The new
20-byte sequence disables compressed instructions and relaxation and
does not depend on its own address. The dispatcher slot follows the
x86-64 convention but is mapped separately from KUSER_SHARED_DATA.
Rebuild all consumers of include/wine/asm.h; old and new thunks should
not be mixed with an old Unix ntdll implementation.

The heap guard fixes one identifiable null-dereference path but is not
proof that the child's crash occurred in that function. The underlying
heap failure and any RV64 context preservation defect during system
APCs still require symbolization and hardware testing. No speculative
APC context rewrite has been made. Use WINEDEBUG=-all,+server,+heap,+seh
to inspect remote mapping entry/exit, child termination and heap
diagnostics. Standalone virtual sleep now waits 60 seconds on RV64;
the parent normally terminates the child after the mapping tests.

Stack TODOs remain unchanged. All changes above are source-reviewed,
not compiled or hardware-validated.

## Virtual regression completion and remaining RV64 ABI fixes (December 15, 2026)

The reported hardware run following the relocatable syscall series
completed **2462 tests (112 todo, 0 flaky, 17 failures), 1 skipped**.
This is the first completed virtual-suite baseline reported in this
development sequence. Eight ordinary failures concern the low-byte
semantics of NtQueryDefaultLocale; seven concern image/data mappings;
two report the remote mapping child dying (status 0xffffffff).
The child logged an invalid null heap and a fault at address 0x8a0.
The cause of the null heap is not yet confirmed.

| Commit | Change |
| --- | --- |
| 30c60247c255 | Normalize the locale syscall BOOLEAN and LANGID arguments before the generic LP64D service call. |
| 8042352da8fb | Return the actual native Winelib image size from ELF builtin lookup. |
| ff8e3ce9a07d | Map explicit PAGE_READONLY fake PE image sections independently of the executable ELF builtin. |
| 6d98bfbaa1d1 | Exercise a regular data mapping over the actual placeholder file size, with handle cleanup. |
| 2698feae4761 | Initialize remote APC extended parameters, close rejected mapping handles, and trace TEB/PEB/heap/native TP/syscall-frame state. |
| a317bce7a388 | Test a wide argument to the locale setter and guard independent image mapping assertions. |
| bf304c83c1c6 | Update the native NTDLL startup lookup to supply the new image-size output. |
| 84be6da2401b | Stop RV64 RtlAllocateHeap from dereferencing a null heap after lookup fails; report the caller and heap state. |
| 12b48791623f | Avoid dereferencing an absent PEB in the invalid-heap diagnostic. |
| bd35fdddda47 | Keep an independent image view mapped so relocation assertions do not depend on an ELF module occupying its placeholder PE address. |

The existing syscall argument table specifies slot counts, not scalar
widths. The locale correction is deliberately targeted; full typed
syscall normalization (including other narrow arguments and LP64D
32-bit extension rules) remains a separate task. No blanket masking of
64-bit values is used.

Explicit read-only placeholder image mapping is experimental. It uses
the existing PE mapper and its real status and size, not a synthesized
relocation status. Executable module loading continues to use the native
ELF fallback. The independent view may expose limitations of small
placeholder images, including tests requiring a sufficiently large
image for nonzero offsets. The existing upstream partial-image and stack
commitment TODOs are retained; complete partial-image semantics have not
been implemented by this series.

RtlAllocateHeap previously continued after unsafe_heap_from_handle
returned NULL, using an uninitialized flags output and potentially
accessing heap->bins. This is a plausible explanation for the observed
fault, not proof of the caller or of the reason a null heap was passed.
The RV64 guard returns an invalid-handle failure and records the caller.
Remote APC traces should distinguish a lost PEB heap from an invalid
argument or corrupted execution context. The root cause still requires
hardware tracing and symbolization.

All changes in this section are source-only and have not been compiled
or validated on the board. Rebuild, rerun the complete virtual suite,
then compare against the 2462-test baseline. Because regression coverage
has been added, compare failure locations as well as totals. Do not
report zero failures until a new test summary confirms it.

## RV64 heap initialization and named-pipe status investigation

Baseline supplied by the native Orange Pi RV run:

| Suite | Tests | TODO | Failures | Skipped |
| --- | ---: | ---: | ---: | ---: |
| virtual | 2468 | 111 | 3 | 2 |
| pipe | 2281 | 32 | 168 | 0 |

The virtual failures comprise remote child termination with STATUS_NO_MEMORY,
subsequent unmapping with STATUS_PROCESS_IS_TERMINATING, and an unexpected
success of the 0x5000 image-size TODO assertion. The previous child logged
an invalid allocation with both the internal heap and PEB process heap null.
This is consistent with initial heap creation failing, but does not prove why.
The pipe log shows ERROR_MR_MID_NOT_FOUND (317), cancellation statuses 0x98,
0xa4 and 0xac, and secondary invalid-handle/object-type failures. Several
writes and connects appear to complete despite the reported return failure.
The null and 0xdeadbeef faults in the synchronous cancellation test are
intentional invalid-address probes, not new crashes.

Changes applied as separate commits:

| Commit | Change |
| --- | --- |
| 4262172133d4 | Trace heap reserve/commit and release a failed reservation. |
| 3f234edab292 | Trace and check process heap initialization before loader allocation. |
| 3bfe11b93582 | Trace remote APC exit heap/TLS state and wait results. |
| cda134aae63a | Trace file-object open/read/write/cancel completion statuses. |
| 6fcd695aac8e | Trace syscall service arguments, results and active frames. |
| 30d18631745d | Add native pipe status/IOSB consistency coverage. |
| 1410b564d705 | Add a synchronized child-ready mapping test; keep original early-start tests. |
| a4578581dcfa | Require the successful 0x5000 image-size assertion on RV64; retain other TODOs. |
| 7df654ec74e3 | Use exact typed adapters for 30 NT services, including memory, I/O, wait, context and locale calls. |
| d9b509a8f940 | Use overlap-safe APC context copying and restore LP64D nonvolatile FPRs/FCSR on control-only continuation. |
| 365fd40b2d16 | Trace immediate and deferred server select replies. |
| e80686bfd2db | Trace async satisfaction status at wineserver without changing pipe semantics. |
| 2d14d3478008 | Trace raw service result at the dispatcher frame teardown boundary. |

The typed adapters use actual NT prototypes and preserve the sign-extended
32-bit NTSTATUS return convention. Other services, including win32u,
retain the existing full-width generic bridge. No blanket truncation or
status remapping is introduced. The native server async and pipe state
machine semantics remain unchanged. The cause of the unexpected nonzero
statuses has not yet been demonstrated; further changes to nested frame
ownership and APC result handling should be driven by traces.

### Suggested validation

```sh
git pull --ff-only origin riscv64
make -j2

WINEDEBUG=-all,+timestamp,+pid,+tid,trace+heap,trace+virtual,trace+server,trace+seh \
    ./wine dlls/ntdll/tests/ntdll_test.exe.so virtual > /tmp/rv64-virtual-apc.log 2>&1
printf 'virtual exit: %s\n' "$?"

WINEDEBUG=-all,+timestamp,+pid,+tid,trace+file,trace+server,trace+seh \
    ./wine dlls/ntdll/tests/ntdll_test.exe.so pipe > /tmp/rv64-pipe-status.log 2>&1
printf 'pipe exit: %s\n' "$?"

WINEDEBUG=-all,err+heap,warn+heap \
    ./wine dlls/ntdll/tests/ntdll_test.exe.so heap > /tmp/rv64-heap.log 2>&1
printf 'heap exit: %s\n' "$?"
```

Compare RV64-HEAP, RV64 remote APC, RV64-IO, RV64-WAIT, RV64-ASYNC and
RV64-SVC records by process/thread and handle. The diagnostics are opt-in
through Wine debug channels; they can substantially increase log volume.
Run virtual and pipe once without traces as well to detect timing-sensitive
behavior. Test counts will increase because new assertions were added.
Retest thread, sync, signal, exception, and the established GUI applications
before declaring the ABI changes stable. Source changes have not yet been
compiled or executed on the target board.

### Follow-up: ordinary context updates must not replace syscall results

The next native pipe run executed 2287 assertions with 170 failures, 32 TODOs
and no skips. The earlier baseline was 2281 assertions with 168 failures.
Both added failures came from the new native pipe consistency test, which
reported NtCreateFile status 084efcb8, IOSB.Status 00000000, and handle 74.
The successful IOSB and returned handle are strong evidence of a return
value problem rather than an unsuccessful pipe connection.

The RV64 NtSetContextThread implementation previously set the integer
restore bit whenever the saved integer context was updated. Unlike the
ARM64 and x86-64 implementations, this made the dispatcher resume the
saved a0 instead of the actual service result. A SIGUSR1 system APC during
a syscall can exercise this path through wait_suspend. In particular, an
output-handle pointer or input handle saved in a0 could be mistaken for
an NTSTATUS. The mechanism is a source-level defect consistent with the
observations; the exact runtime origin of the reported status remains to
be verified.

* 2c8b6ec50fca: Exclude the integer restore bit from ordinary
  NtSetContextThread updates; keep explicit full integer restoration in
  signal_set_full_context, used by NtContinue and NtContinueEx.
* 1111938a0f0d: Document the audited SIGUSR1, user APC and exception
  dispatcher callers. The user APC/exception entry stubs obtain their
  arguments from SP, and their saved execution context is resumed through
  NtContinue rather than the initial dispatcher handoff.
* b55c309e9837: Trace original a0, service result, saved a0, restore flags
  and selected a0 at service completion and frame teardown. With
  WINE_RISCV_DIAG=1 the signal handler also records the a0 placed into
  the actual Linux ucontext using its existing signal-safe write helper.

Rebuild and run the pipe and virtual suites without tracing first.
The existing RV64 native pipe consistency test should now reach read,
write and cancellation assertions if the open succeeds; its assertion
count may therefore increase again. Run the signal, exception, thread
and sync suites as well because explicit context continuation must
remain functional.

If failures remain, collect a trace:

```sh
WINE_RISCV_DIAG=1 WINEDEBUG=-all,+timestamp,+pid,+tid,trace+seh,trace+file,trace+server \
    ./wine dlls/ntdll/tests/ntdll_test.exe.so pipe > /tmp/rv64-pipe-return.log 2>&1

grep -nE 'RV64-RETURN|RV64-IO|RV64-WAIT|RV64-ASYNC|Test failed|tests executed' \
    /tmp/rv64-pipe-return.log > /tmp/rv64-pipe-return-filtered.log
```

For ordinary successful NtCreateFile, the id 0055 service result and
selected a0 should both be zero even when the original a0 is a pointer.
Explicit NtContinue can legitimately select the saved integer-context a0.
The changes have been source-reviewed but not built or run on the target.

### Native registered exception unwind and winetest startup

Winetest reported STATUS_INVALID_UNWIND_TARGET (c0000029) followed by an
X11 BadWindow error during X_UnmapWindow. The RV64 unwind loop rejected
establisher addresses above the target before processing native TEB
registration records. Unlike ARM64, it also failed to stop when the target
registration was inside the current native frame, and only advanced its
local registration pointer rather than unlinking completed records.

The corrections stop at the containing frame, leave the destination
registration linked for winecrt0's unwind_target, pop completed registration
records, and preserve the original exception record on unwind failures.
Collided unwind recovery uses a temporary native TEB registration and the
same ELF/PE virtual unwind bridge rather than PE-only metadata; restarts are
bounded. Native user callbacks now use the shared dispatch_user_callback
exception recovery path. These changes need target regression testing;
they do not establish that X11 or Mount Manager caused the original exception.

Run the isolated nested native registration regression first:

```sh
WINEDEBUG=-all,+riscv64,+seh ./wine dlls/ntdll/tests/ntdll_test.exe.so exception rv64_registered_unwind
```

Then run winetest with a specific subtest and console reporting:

```sh
WINE_RISCV_DIAG=1 WINEDEBUG=-all,+timestamp,+pid,+tid,+riscv64,+seh,+module,+x11drv \
    ./wine programs/winetest/winetest.exe.so -c -o 'Z:\tmp\winetest.log' ntdll:pipe \
    > /tmp/rv64-winetest.log 2>&1
```

The startup messages identify the visible desktop, MountPointManager,
WoW64 registry and display probe stages. Console mode does not bypass any
of these checks. If window destruction still fails, collect the X11 and
unwind traces rather than suppressing BadWindow globally.

### Winetest desktop mode: recursive faults, Mount Manager and stale XIDs

The first winetest retest passed all startup checks but reported recursive
descending faults and X_UnmapWindow BadWindow. A subsequent virtual desktop
run reported two recursion guard terminations, then MountPointManager
open error 2. The guard's previous descending-stack heuristic could kill
an otherwise recoverable process; the logs did not identify the victim.

The heuristic now reports suspected recursion by default, with Linux
PID/TID, Wine PID/TID, first and current PC/SP/RA/fault address and NT
status. It checks matching fault signatures, resets tracking on a restored
stack level, and reports the original integer register image with
WINE_RISCV_DIAG=1. Set WINE_RISCV_ABORT_RECURSION=1 only for a deliberate
fail-fast diagnostic run. Real stack-bound checks and the separate
repeated sigreturn continuation guard remain in place.

The X11 changes refresh and validate the desktop's cursor clipping XID,
invalidate local caches on DestroyNotify or stale resources, and scope
BadWindow recovery to that exact clipping window during grab/unmap.
Unrelated X errors remain fatal according to the existing driver policy.
The shared desktop property is not deleted by clients, to avoid racing a
replacement desktop. These are defensive lifetime corrections, not proof
that the reported invalid XID was the clipping window.

Targeted tests (run with a visible X11 desktop, in a test prefix):

```sh
./wine dlls/ntdll/tests/ntdll_test.exe.so exception rv64_registered_unwind
./wine dlls/user32/tests/user32_test.exe.so input test_clip_window_lifetime
```

Use the same prefix for these commands and for winetest. Stop its processes
with wineserver -k/-w before a fresh session if no applications need to
remain running. Capture a targeted winetest run:

```sh
WINE_RISCV_ABORT_RECURSION=0 WINE_RISCV_DIAG=1 \
    WINEDEBUG=-all,+timestamp,+pid,+tid,+riscv64,+seh,+module,+process,+service,+x11drv \
    ./wine programs/winetest/winetest.exe.so -c -o 'Z:\tmp\winetest.log' ntdll:pipe \
    > /tmp/rv64-winetest-desktop.log 2>&1
```

The new winetest markers identify report dialogs, test resource extraction
and execution. The complete log contains memory maps and X request
serials; correlate the Wine process IDs with module/process traces.
Mount Manager error 2 is ERROR_FILE_NOT_FOUND, so if it persists, verify
the service/device creation separately rather than bypassing the check.

### RV64 unwind metadata and failed continuation recursion

The mountmgr.txt log identified two startup processes (Wine PID/TID
0050/0054 and 0058/005c) repeatedly reporting NtContinue status c00000bb
(STATUS_NOT_SUPPORTED) from RtlRestoreContext, followed by breakpoint
exceptions (80000003) and stack overflow. The MountPointManager open
then returned Win32 error 2.

Native unwind and software exception dispatch set CONTEXT_UNWOUND_TO_CALL
(0x20000000), but the RV64 NtGetContextThread/NtSetContextThread validation
previously excluded it. The shared validation now accepts unwind and
exception-reporting metadata while limiting register restoration to the
architectural CONTROL/INTEGER/FLOATING_POINT bits. Unknown register
groups are still rejected with an explicit diagnostic. This does not
change the ordinary syscall a0 return-value rule.

A failed NtContinue in RtlRestoreContext, APC dispatch, loader startup,
or exception-handler continuation now terminates with the failure status
rather than deliberately triggering another breakpoint or redispatching
the exception. Unexpected NtCallbackReturn failures use the same path.
The original initiating exception and exact reason for the absent mount
device still require target validation.

Run these targeted tests before a full regression run:

```sh
./wine dlls/ntdll/tests/ntdll_test.exe.so exception rv64_unwound_context
./wine dlls/ntdll/tests/ntdll_test.exe.so exception rv64_registered_unwind
```

The first checks metadata acceptance, unsupported register-group rejection,
and actual NtContinue/NtContinueEx transfers. The registered unwind
regression now executes twice to detect stale TEB registration records.

Mount Manager driver startup traces distinguish Unix-call initialization,
device creation, symbolic link creation, auxiliary drivers and worker
threads. The driver's existing return-status policy is unchanged.

```sh
WINEDEBUG=-all,+timestamp,+pid,+tid,+service,+ntoskrnl,+mountmgr,+seh,+riscv64 \
    ./wine programs/wineboot/wineboot.exe.so --update \
    > /tmp/rv64-mountmgr-init.log 2>&1
./wine programs/sc/sc.exe.so query MountMgr
./wine programs/sc/sc.exe.so qc MountMgr
./wine programs/winetest/winetest.exe.so -c -o 'Z:\tmp\winetest.log' ntdll:pipe
```

These are source-reviewed changes; they require a native build and runtime
validation. Do not bypass winetest's MountPointManager startup check.

### Clean-prefix RPC/COM registration and native INF sections

A later clean winecfg prefix initialization no longer reported the
recursive NtContinue/STATUS_NOT_SUPPORTED failure, but IServiceProvider
(6d5140c1-7436-11ce-8034-00aa006009fa) marshaling failed with E_NOINTERFACE
and start_rpcss failed at OpenServiceW. The previous RpcSs diagnostic
did not distinguish a missing service from a service-control RPC error.

The RV64 setupapi platform suffix is .NTriscv64; wine.inf previously
lacked a matching native section and fell back to the generic
DefaultInstall section (which includes x86-specific resources).
The new native sections use FakeDllsWin64, register RpcSs (demand
start) during PreInstall, and stage atl100, actxprxy and rpcss PE
companions before the general installation. Wineboot avoids creating
its progress dialog during RV64 installation to reduce early explorer
and COM initialization. This ordering change is experimental.

Wineboot now checks the installer process exits and validates the
presence of RpcSs, MountMgr and the IServiceProvider proxy registration
before writing a new update timestamp. InstallHinfSectionW is a void
rundll32 entry point; a zero subprocess exit alone is not proof that all
INF operations succeeded. SetupAPI logs section, resource-registration
and service errors separately. Optional resources remain best-effort.
No manual registry entries are synthesized.

GnuTLS development files enable the secur32 Schannel backend and are
recommended for the native build. RpcSs itself imports rpcrt4 and
advapi32 and its local named-pipe/ncalrpc endpoints do not inherently
require GnuTLS. Missing GnuTLS does not explain an absent service
registration by itself. After installing libgnutls28-dev on Debian,
rerun the existing configure configuration and check for
SONAME_LIBGNUTLS in include/config.h.

The build rules already pass generated IDL registration resources and
other resources into the PE fake-module generator, which emits .rsrc.
Verify actual artifacts rather than assuming generation worked:

```sh
python3 tools/rv64-prefix-audit.py
```

The auditor checks RV64 PE32+ headers, IServiceProvider IID/CLSID
registry data, the Common Controls assembly manifest, and wineusb.inf
resource ID 1 if the optional USB module is present.

Use a fresh isolated prefix, not an existing prefix that may already
contain manually registered interfaces:

```sh
export WINEPREFIX=$(mktemp -d "$HOME/.wine-rv64-rpc-XXXXXX")
WINEDEBUG=-all,+timestamp,+pid,+tid,+wineboot,+setupapi,+service,+ole,+rpc,+module,+actctx,+ntoskrnl,+mountmgr \
    ./wine programs/wineboot/wineboot.exe.so --init \
    > /tmp/rv64-prefix-rpc.log 2>&1

./wine programs/sc/sc.exe.so query RpcSs
./wine programs/sc/sc.exe.so query MountMgr
./wine dlls/ole32/tests/ole32_test.exe.so marshal rv64_prefix_registration
./wine dlls/ole32/tests/ole32_test.exe.so marshal rv64_service_provider
```

The isolated tests distinguish service registration, proxy lookup,
factory activation, stub construction and local marshaling. RpcSs now
logs its RPC interface registrations, endpoint bindings and listen
result, and publishes initialization failures to the SCM. A demand
start service need not be running until requested.

These changes need a native rebuild and runtime validation. Optional
dependency failures and the root cause of the original marshaling error
are not yet confirmed.

### Restore upstream X11 behavior

The earlier X11 clipping-window lifetime workarounds were introduced
while startup processes were terminating during recursive exception
handling. The original BadWindow resource was never conclusively
identified as the cursor-clipping window. Subsequent RV64 continuation
and prefix initialization fixes allowed Mount Manager requests and
broad winetest execution to complete.

Restore mouse.c, window.c, event.c and x11drv.h to the upstream master
versions at 2ec53b8025b1e2575fa0a7e48c5e5626eedff337. This removes
per-call XID revalidation, extra synchronous X11 round trips, custom
clipping error suppression, DestroyNotify invalidation and speculative
pointer-grab state changes. The upstream XInput2 runtime availability
check remains intact. Retain the unexpected X protocol error trace in
x11drv_main.c and the cursor-clipping lifetime regression in user32
tests temporarily for validation.

After an incremental rebuild, run on a visible X11 desktop:

```sh
./wine dlls/user32/tests/user32_test.exe.so input test_clip_window_lifetime
./wine programs/winecfg/winecfg.exe.so
./wine programs/winetest/winetest.exe.so -c -o 'Z:\tmp\winetest-volume.log' kernel32:volume
```

Repeat winecfg and winetest in virtual desktop mode. If BadWindow
recurs, capture the complete X11 and exception logs before making
further changes. This rollback is source-verified; target runtime
validation is still required. The preceding X11 workaround description
records historical investigation, not the current driver implementation.
