#if 0
#pragma makedep unix
#endif

#if defined(__riscv) && (__riscv_xlen == 64)

#include "config.h"

#include <assert.h>
#include <stddef.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#ifdef __linux__
# include <sys/uio.h>
#endif
#include <unistd.h>
#include <fcntl.h>

#ifdef HAVE_SYS_PARAM_H
# include <sys/param.h>
#endif
#ifdef HAVE_SYSCALL_H
# include <syscall.h>
#else
# ifdef HAVE_SYS_SYSCALL_H
#  include <sys/syscall.h>
# endif
#endif
#ifdef HAVE_SYS_SIGNAL_H
# include <sys/signal.h>
#endif
#ifdef HAVE_SYS_UCONTEXT_H
# include <sys/ucontext.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winnt.h"
#include "winternl.h"
#include "wine/asm.h"
#include "unix_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(seh);

#include "dwarf.h"

#define REGn_sig(reg, context) ((context)->uc_mcontext.__gregs[(reg)])
#define PC_sig(context) REGn_sig( REG_PC, context )
#define RA_sig(context) REGn_sig( REG_RA, context )
#define SP_sig(context) REGn_sig( REG_SP, context )

struct syscall_frame
{
    ULONG64 x[32];
    ULONG64 pc;
    ULONG64 sp;
    ULONG64 ra;

    ULONG64 f[32];
    ULONG64 fcsr;

    ULONG restore_flags;

    struct syscall_frame *prev_frame;
    void *syscall_cfa;
    ULONG syscall_id;
    sigset_t continuation_mask; /* only used while SIGUSR2 restores this frame */
};

C_ASSERT( sizeof( struct syscall_frame ) % 16 == 0 );
C_ASSERT( offsetof( struct syscall_frame, x ) == 0 );
C_ASSERT( offsetof( struct syscall_frame, pc ) == 256 );
C_ASSERT( offsetof( struct syscall_frame, sp ) == 264 );
C_ASSERT( offsetof( struct syscall_frame, ra ) == 272 );
C_ASSERT( offsetof( struct syscall_frame, f ) == 280 );
C_ASSERT( offsetof( struct syscall_frame, fcsr ) == 536 );
C_ASSERT( offsetof( struct syscall_frame, restore_flags ) == 544 );
C_ASSERT( offsetof( struct syscall_frame, prev_frame ) == 552 );
C_ASSERT( offsetof( struct syscall_frame, syscall_cfa ) == 560 );
C_ASSERT( offsetof( struct syscall_frame, syscall_id ) == 568 );

/* Used by startup diagnostics before its definition below. */
static int riscv64_transition_diag_enabled(void);

static struct syscall_frame *init_syscall_frame( PRTL_THREAD_START_ROUTINE entry,
                                                 void *arg, TEB *teb )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame = get_syscall_frame( data );
    CONTEXT context = { CONTEXT_FULL };
    CONTEXT *ctx;
    ULONG_PTR stack_top;
    unsigned int i;

    /* The initial thread gets its frame in signal_init_process(), but
     * subsequent threads need their own frame on their kernel stack. */
    if (!frame)
    {
        alloc_syscall_frame( sizeof(*frame) );
        frame = get_syscall_frame( data );
    }

    memset( frame, 0, sizeof(*frame) );

    stack_top = (ULONG_PTR)teb->Tib.StackBase & ~(ULONG_PTR)15;
    WARN("RISCV64 initial stack base=%p limit=%p top=%p frame=%p\n",
         teb->Tib.StackBase, teb->Tib.StackLimit, (void *)stack_top, frame);

    context.Gpr.X[10] = (ULONG64)entry;
    context.Gpr.X[11] = (ULONG64)arg;
    /* Keep x4/tp reserved for native ELF thread-local storage. */
    context.Gpr.X[4]  = (ULONG64)__builtin_thread_pointer();
    context.Gpr.X[2]  = stack_top;
    context.Pc        = (ULONG64)pRtlUserThreadStart;

    if (riscv64_transition_diag_enabled())
        WARN( "RV64-START initial entry=%p arg=%p target=%p sp=%p teb=%p frame=%p\n",
              entry, arg, pRtlUserThreadStart, (void *)stack_top, teb, frame );

    if (data->suspend)
    {
        context.ContextFlags |= CONTEXT_EXCEPTION_REPORTING | CONTEXT_EXCEPTION_ACTIVE;
        wait_suspend( &context );
    }

    if (riscv64_transition_diag_enabled())
        WARN( "RV64-START post-suspend entry=%p arg=%p target=%p sp=%p flags=%#lx\n",
              (void *)(ULONG_PTR)context.Gpr.X[10],
              (void *)(ULONG_PTR)context.Gpr.X[11],
              (void *)(ULONG_PTR)context.Pc,
              (void *)(ULONG_PTR)context.Gpr.X[2],
              (unsigned long)context.ContextFlags );

    /* Apply any debugger-supplied stack before placing the initial context. */
    ctx = (CONTEXT *)((context.Gpr.X[2] - sizeof(*ctx)) & ~(ULONG_PTR)15);
    *ctx = context;
    ctx->ContextFlags = CONTEXT_FULL;

    /*
     * First enter LdrInitializeThunk with the initial CONTEXT.
     * It will initialize the loader and continue at RtlUserThreadStart.
     */
    memcpy( frame->x, ctx->Gpr.X, sizeof(frame->x) );
    for (i = 0; i < 32; ++i) frame->f[i] = ctx->F[i].Q;
    frame->fcsr = ctx->Fcsr;
    frame->ra = ctx->Gpr.X[1];
    frame->pc = (ULONG64)pLdrInitializeThunk;
    frame->sp = (ULONG64)ctx;
    frame->x[10] = (ULONG64)ctx;
    frame->x[4] = (ULONG64)__builtin_thread_pointer();
    frame->x[2] = frame->sp;
    frame->x[1] = frame->ra;

    frame->restore_flags = CONTEXT_FULL & ~CONTEXT_RISCV64;

    if (riscv64_transition_diag_enabled())
        WARN( "RV64-START loader handoff pc=%p sp=%p a0_context=%p saved_entry=%p saved_arg=%p\n",
              (void *)(ULONG_PTR)frame->pc, (void *)(ULONG_PTR)frame->sp,
              (void *)(ULONG_PTR)frame->x[10],
              (void *)(ULONG_PTR)ctx->Gpr.X[10],
              (void *)(ULONG_PTR)ctx->Gpr.X[11] );

    return frame;
}


void set_process_instrumentation_callback( void *callback )
{
}


/* Unwind and exception-reporting bits describe the context, not additional
 * register groups. Accept them without passing them to the restore machinery. */
static NTSTATUS validate_context_flags( const CONTEXT *context, DWORD *flags, const char *caller )
{
    const DWORD supported = CONTEXT_FULL | CONTEXT_EXCEPTION_REQUEST | CONTEXT_EXCEPTION_REPORTING |
                            CONTEXT_EXCEPTION_ACTIVE | CONTEXT_SERVICE_ACTIVE | CONTEXT_UNWOUND_TO_CALL;
    DWORD unsupported;

    if (!context) return STATUS_INVALID_PARAMETER;
    if ((context->ContextFlags & CONTEXT_RISCV64) != CONTEXT_RISCV64)
    {
        ERR( "%s: RV64 invalid context architecture flags=%08x\n", caller, context->ContextFlags );
        return STATUS_INVALID_PARAMETER;
    }
    unsupported = context->ContextFlags & ~supported;
    if (unsupported)
    {
        ERR( "%s: RV64 unsupported context flags=%08x unsupported=%08x\n",
             caller, context->ContextFlags, unsupported );
        return STATUS_NOT_SUPPORTED;
    }
    *flags = context->ContextFlags & (CONTEXT_FULL & ~CONTEXT_RISCV64);
    return STATUS_SUCCESS;
}

NTSTATUS signal_set_full_context( CONTEXT *context )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame = data ? get_syscall_frame( data ) : NULL;
    NTSTATUS status;

    if (!context || (context->ContextFlags & CONTEXT_RISCV64) != CONTEXT_RISCV64)
        return STATUS_INVALID_PARAMETER;
    if ((context->ContextFlags & CONTEXT_CONTROL) == CONTEXT_CONTROL &&
        (!context->Pc || !context->Gpr.X[2] || (context->Gpr.X[2] & 15)))
    {
        ERR( "RV64 rejecting invalid full context pc=%p sp=%p ra=%p flags=%08x\n",
             (void *)(ULONG_PTR)context->Pc, (void *)(ULONG_PTR)context->Gpr.X[2],
             (void *)(ULONG_PTR)context->Gpr.X[1], context->ContextFlags );
        return STATUS_INVALID_PARAMETER;
    }
    WARN("RISCV64 requested context pc=%016llx sp=%016llx ra=%016llx flags=%08x\n",
         (unsigned long long)context->Pc, (unsigned long long)context->Gpr.X[2],
         (unsigned long long)context->Gpr.X[1], context->ContextFlags);
    status = NtSetContextThread( GetCurrentThread(), context );

    /* NtContinue/NtContinueEx deliberately resume the supplied a0 rather
     * than returning their own status. Unlike NtSetContextThread, this
     * is a full execution-context transition. */
    if (!status && frame && (context->ContextFlags & CONTEXT_INTEGER) == CONTEXT_INTEGER)
        frame->restore_flags |= CONTEXT_INTEGER & ~CONTEXT_RISCV64;

    return status;
}


NTSTATUS WINAPI NtGetContextThread( HANDLE handle, CONTEXT *context )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame = data ? get_syscall_frame( data ) : NULL;
    DWORD flags;
    NTSTATUS status;

    if ((status = validate_context_flags( context, &flags, "NtGetContextThread" ))) return status;

    if (handle != GetCurrentThread())
    {
        BOOL self = FALSE;
        NTSTATUS ret = get_thread_context( handle, context, &self, IMAGE_FILE_MACHINE_RISCV64 );
        if (ret || !self) return ret;
    }

    if (!frame)
        return STATUS_ACCESS_DENIED;

    if (flags & CONTEXT_INTEGER)
    {
        context->Gpr.X[0] = 0;
        context->Gpr.X[1] = frame->ra;
        /* Keep the integer register image complete even if the caller
         * did not request CONTEXT_CONTROL.  SP itself is only writable
         * through CONTEXT_CONTROL, as on the other native ports. */
        context->Gpr.X[2] = frame->sp;
        memcpy( context->Gpr.X + 3, frame->x + 3, 29 * sizeof(frame->x[0]) );
    }

    if (flags & CONTEXT_CONTROL)
    {
        context->Pc = frame->pc;
        context->Gpr.X[2] = frame->sp;
        context->Gpr.X[1] = frame->ra;
    }

    if (flags & CONTEXT_FLOATING_POINT)
    {
        unsigned int i;
        for (i = 0; i < 32; i++) context->F[i].Q = frame->f[i];
        context->Fcsr = frame->fcsr;
    }

    set_context_exception_reporting_flags( &context->ContextFlags, CONTEXT_SERVICE_ACTIVE );
    return STATUS_SUCCESS;
}


NTSTATUS WINAPI NtSetContextThread( HANDLE handle, const CONTEXT *context )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame = data ? get_syscall_frame( data ) : NULL;
    DWORD flags;
    NTSTATUS status;

    if ((status = validate_context_flags( context, &flags, "NtSetContextThread" ))) return status;
    if ((flags & CONTEXT_CONTROL) &&
        (!context->Pc || !context->Gpr.X[2] || (context->Gpr.X[2] & 15)))
    {
        ERR( "RV64 NtSetContextThread invalid control pc=%p sp=%p flags=%08x\n",
             (void *)(ULONG_PTR)context->Pc, (void *)(ULONG_PTR)context->Gpr.X[2],
             context->ContextFlags );
        return STATUS_INVALID_PARAMETER;
    }
    if (handle != GetCurrentThread())
    {
        BOOL self = FALSE;
        NTSTATUS ret = set_thread_context( handle, context, &self, IMAGE_FILE_MACHINE_RISCV64 );
        if (ret || !self) return ret;
    }

    if (!frame)
        return STATUS_ACCESS_DENIED;

    if (flags & CONTEXT_INTEGER)
    {
        frame->x[0] = 0;
        frame->ra = frame->x[1] = context->Gpr.X[1];
        memcpy( frame->x + 3, context->Gpr.X + 3, 29 * sizeof(frame->x[0]) );
    }

    if (flags & CONTEXT_CONTROL)
    {
        frame->pc = context->Pc;
        frame->sp = context->Gpr.X[2];
        frame->ra = context->Gpr.X[1];
        frame->x[1] = frame->ra;
        frame->x[2] = frame->sp;
    }

    if (flags & CONTEXT_FLOATING_POINT)
    {
        unsigned int i;
        for (i = 0; i < 32; i++) frame->f[i] = context->F[i].Q;
        frame->fcsr = context->Fcsr;
    }

    /* Match the native ARM64 and x86-64 ports: updating the saved
     * integer context does not authorize replacing the service result.
     * In particular, usr1_handler() can update this frame while an I/O
     * or memory syscall is still running. The dispatcher must return
     * that service's a0, not the argument saved on entry.
     * Only an explicit continuation (signal_set_full_context) requests
     * restoration of the complete integer register image. Do not clear
     * an already pending explicit restoration request here. */
    frame->restore_flags |= flags & ((CONTEXT_CONTROL | CONTEXT_FLOATING_POINT) & ~CONTEXT_RISCV64);
    WARN("RISCV64 saved frame pc=%016llx sp=%016llx ra=%016llx flags=%08x\n",
         (unsigned long long)frame->pc, (unsigned long long)frame->sp,
         (unsigned long long)frame->ra, frame->restore_flags);
 
    return STATUS_SUCCESS;
}


NTSTATUS set_thread_wow64_context( HANDLE handle, const void *ctx, ULONG size )
{
    return STATUS_NOT_IMPLEMENTED;
}


NTSTATUS get_thread_wow64_context( HANDLE handle, void *ctx, ULONG size )
{
    return STATUS_NOT_IMPLEMENTED;
}


/* Keep this layout synchronized with the PE-side APC entry point. */
struct riscv64_apc_stack_layout
{
    void (*func)(ULONG_PTR, ULONG_PTR, ULONG_PTR);
    ULONG_PTR args[3];
    ULONG_PTR alertable;
    ULONG_PTR reserved;
    CONTEXT context;
};
C_ASSERT( offsetof( struct riscv64_apc_stack_layout, context ) == 0x30 );

NTSTATUS call_user_apc_dispatcher( CONTEXT *context_ptr, unsigned int flags,
                                   ULONG_PTR arg1, ULONG_PTR arg2, ULONG_PTR arg3,
                                   void (*func)(ULONG_PTR, ULONG_PTR, ULONG_PTR),
                                   NTSTATUS status )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame = get_syscall_frame( data );
    struct riscv64_apc_stack_layout *stack;
    ULONG_PTR sp;
    NTSTATUS ret;

    if (!frame) return STATUS_ACCESS_DENIED;
    if (flags) FIXME( "unsupported APC flags %#x\\n", flags );
    sp = context_ptr ? context_ptr->Gpr.X[2] : frame->sp;
    stack = (void *)((sp - sizeof(*stack)) & ~(ULONG_PTR)15);
    if (context_ptr)
    {
        memmove( &stack->context, context_ptr, sizeof(stack->context) );
        /* KiUserApcDispatcher obtains its argument from SP. Do not
         * request full integer restoration here: the saved context
         * (including a0) is resumed by the dispatcher's NtContinue. */
        ret = NtSetContextThread( GetCurrentThread(), &stack->context );
    }
    else
    {
        stack->context.ContextFlags = CONTEXT_FULL;
        ret = NtGetContextThread( GetCurrentThread(), &stack->context );
        stack->context.Gpr.X[10] = status;
    }
    if (ret) return ret;
    stack->func = func;
    stack->args[0] = arg1;
    stack->args[1] = arg2;
    stack->args[2] = arg3;
    stack->alertable = TRUE;
    stack->reserved = 0;
    frame->sp = (ULONG_PTR)stack;
    frame->x[2] = frame->sp;
    frame->pc = (ULONG_PTR)pKiUserApcDispatcher;
    frame->restore_flags |= CONTEXT_CONTROL & ~CONTEXT_RISCV64;
    return status;
}

void call_raise_user_exception_dispatcher( struct thread_data *data )
{
    struct syscall_frame *frame = get_syscall_frame( data );

    frame->pc = (ULONG64)pKiRaiseUserExceptionDispatcher;
    frame->restore_flags |= CONTEXT_CONTROL & ~CONTEXT_RISCV64;
}


struct riscv64_exception_stack_layout
{
    CONTEXT context;
    EXCEPTION_RECORD record;
};
C_ASSERT( offsetof(struct riscv64_exception_stack_layout, record) == sizeof(CONTEXT) );
C_ASSERT( sizeof(struct riscv64_exception_stack_layout) % 16 == 0 );

NTSTATUS call_user_exception_dispatcher( struct thread_data *data,
                                         EXCEPTION_RECORD *rec,
                                         CONTEXT *context )
{
    struct syscall_frame *frame = get_syscall_frame( data );
    struct riscv64_exception_stack_layout *stack;
    EXCEPTION_RECORD record = *rec;
    NTSTATUS status;

    if (!frame) return STATUS_ACCESS_DENIED;
    /* KiUserExceptionDispatcher reads the exception record and CONTEXT
     * from SP. The exception's register image is resumed explicitly by
     * NtContinue after dispatch, not by this syscall's return path. */
    status = NtSetContextThread( GetCurrentThread(), context );
    if (status) return status;

    stack = (void *)(((ULONG_PTR)context->Gpr.X[2] - sizeof(*stack)) & ~(ULONG_PTR)15);
    /* The destination may overlap the caller's saved CONTEXT or record. */
    memmove( &stack->context, context, sizeof(*context) );
    stack->record = record;
    frame->sp = (ULONG_PTR)stack;
    frame->pc = (ULONG_PTR)pKiUserExceptionDispatcher;
    frame->x[2] = frame->sp;
    frame->restore_flags |= CONTEXT_CONTROL & ~CONTEXT_RISCV64;
    return STATUS_SUCCESS;
}


NTSTATUS get_thread_ldt_entry( HANDLE handle,
                               THREAD_DESCRIPTOR_INFORMATION *info,
                               ULONG len )
{
    return STATUS_NOT_IMPLEMENTED;
}


NTSTATUS signal_alloc_thread( TEB *teb )
{
    return STATUS_SUCCESS;
}


void signal_free_thread( TEB *teb )
{
}


/* Linux reserves greg[0] for PC; x0 must never be copied from it. */
static void save_context( CONTEXT *context, const ucontext_t *uc )
{
    unsigned int i;

    memset( context, 0, sizeof(*context) );
    context->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    context->Pc = PC_sig( uc );
    for (i = 1; i < 32; ++i) context->Gpr.X[i] = REGn_sig( i, uc );
#if defined(__linux__) && defined(__riscv_flen) && (__riscv_flen >= 64)
    for (i = 0; i < 32; ++i) context->F[i].Q = uc->uc_mcontext.__fpregs.__d.__f[i];
    context->Fcsr = uc->uc_mcontext.__fpregs.__d.__fcsr;
    context->ContextFlags |= CONTEXT_FLOATING_POINT;
#endif
}

static void restore_context( const CONTEXT *context, ucontext_t *uc )
{
    DWORD flags = context->ContextFlags & ~CONTEXT_RISCV64;
    unsigned int i;

    if (flags & CONTEXT_INTEGER)
        for (i = 1; i < 32; ++i)
            /* gp/tp belong to the native ELF runtime, and SP is control state. */
            if (i != 2 && i != 3 && i != 4) REGn_sig( i, uc ) = context->Gpr.X[i];
    if (flags & CONTEXT_CONTROL)
    {
        PC_sig( uc ) = context->Pc;
        SP_sig( uc ) = context->Gpr.X[2];
        RA_sig( uc ) = context->Gpr.X[1];
    }
#if defined(__linux__) && defined(__riscv_flen) && (__riscv_flen >= 64)
    if (flags & CONTEXT_FLOATING_POINT)
    {
        for (i = 0; i < 32; ++i) uc->uc_mcontext.__fpregs.__d.__f[i] = context->F[i].Q;
        uc->uc_mcontext.__fpregs.__d.__fcsr = context->Fcsr;
    }
#endif
}

/* As on ARM64/x86-64, publish the user context while wineserver suspends
 * the thread, then apply any context updates made before ResumeThread. */
static void usr1_handler( int sig, siginfo_t *info, void *opaque )
{
    ucontext_t *uc = opaque;
    struct thread_data *data = get_thread_data();
    CONTEXT context;

    /* Signals can arrive before the thread data/TEB is initialized. */
    if (!data) return;
    if (!data->teb)
        server_select( NULL, 0, SELECT_INTERRUPTIBLE, 0, NULL, NULL );
    else if (is_inside_syscall( data, SP_sig( uc ) ))
    {
        context.ContextFlags = CONTEXT_FULL | CONTEXT_EXCEPTION_REQUEST;
        if (NtGetContextThread( GetCurrentThread(), &context )) return;
        wait_suspend( &context );
        /* This is an interrupted syscall, not NtContinue. Updating the
         * saved context must leave its eventual service result in a0.
         * A thread interrupted outside the syscall instead resumes the
         * original Linux signal context below. */
        NtSetContextThread( GetCurrentThread(), &context );
    }
    else
    {
        save_context( &context, uc );
        context.ContextFlags |= CONTEXT_EXCEPTION_REPORTING;
        wait_suspend( &context );
        restore_context( &context, uc );
    }
}

/* Translate synchronous Linux traps into NT exceptions.  Keep the signal
 * handler itself free of loader and wineserver calls: those run after the
 * kernel restores the interrupted thread context. */
/* The Unix signal handoff and the PE dispatcher must agree on the RV64
 * register image.  Catch ABI drift at build time, not after rt_sigreturn. */
C_ASSERT( offsetof( CONTEXT, Gpr ) == 8 );
C_ASSERT( offsetof( CONTEXT, Pc ) == 8 + 32 * sizeof(ULONG64) );
C_ASSERT( offsetof( CONTEXT, Fcsr ) == offsetof(CONTEXT, Pc) + sizeof(ULONG64) );
C_ASSERT( offsetof( CONTEXT, F ) == offsetof(CONTEXT, Fcsr) + sizeof(ULONG64) );
C_ASSERT( offsetof( struct riscv64_exception_stack_layout, context ) % 16 == 0 );


/* Prepare first-chance exception delivery directly from the signal context,
 * following the arm64 path.  The kernel restores native gp/tp on sigreturn. */
static void setup_raise_exception( struct thread_data *data, ucontext_t *uc,
                                   EXCEPTION_RECORD *rec, CONTEXT *context )
{
    struct riscv64_exception_stack_layout *stack;
    NTSTATUS status = send_debug_event( data, rec, context, TRUE );

    if (status == DBG_CONTINUE || status == DBG_EXCEPTION_HANDLED)
    {
        restore_context( context, uc );
        return;
    }

    stack = virtual_setup_exception( data, (void *)(SP_sig( uc ) & ~(ULONG_PTR)15),
                                     sizeof(*stack), rec );
    stack->context = *context;
    stack->record = *rec;
    SP_sig( uc ) = (ULONG_PTR)stack;
    PC_sig( uc ) = (ULONG_PTR)pKiUserExceptionDispatcher;
}

/* Minimal signal-path diagnostics: no stdio, heap allocation, or Wine logging. */
static char *riscv64_diag_hex( char *p, ULONG_PTR value )
{
    static const char digits[] = "0123456789abcdef";
    unsigned int shift;
    *p++ = '0';
    *p++ = 'x';
    for (shift = sizeof(value) * 8; shift; shift -= 4)
        *p++ = digits[(value >> (shift - 4)) & 15];
    return p;
}

static char *riscv64_diag_dec( char *p, unsigned int value )
{
    char tmp[12];
    unsigned int n = 0;
    do { tmp[n++] = '0' + value % 10; value /= 10; } while (value);
    while (n) *p++ = tmp[--n];
    return p;
}

static char *riscv64_diag_text( char *p, const char *s )
{
    while (*s) *p++ = *s++;
    return p;
}

static void riscv64_report_missing_thread_data( int sig, const siginfo_t *info, const ucontext_t *uc )
{
    char buf[256], *p = buf;
    long tid;
    /* Linux RISC-V64 gettid syscall, avoiding libc TLS and pthread APIs. */
    register long a0 __asm__("a0") = 0;
    register long a7 __asm__("a7") = 178;
    __asm__ volatile ("ecall" : "+r"(a0) : "r"(a7) : "memory");
    tid = a0;

    p = riscv64_diag_text( p, "wine: RISC-V64 missing Unix thread data tid=" );
    p = riscv64_diag_dec( p, (unsigned int)tid );
    p = riscv64_diag_text( p, " sig=" );
    p = riscv64_diag_dec( p, (unsigned int)sig );
    p = riscv64_diag_text( p, " code=" );
    p = riscv64_diag_hex( p, (ULONG_PTR)(unsigned int)(info ? info->si_code : 0) );
    p = riscv64_diag_text( p, " addr=" );
    p = riscv64_diag_hex( p, (ULONG_PTR)(info ? info->si_addr : NULL) );
    p = riscv64_diag_text( p, " pc=" );
    p = riscv64_diag_hex( p, PC_sig( uc ) );
    p = riscv64_diag_text( p, " sp=" );
    p = riscv64_diag_hex( p, SP_sig( uc ) );
    *p++ = '\n';
    write( 2, buf, p - buf );
}

static int riscv64_transition_diag;
static int riscv64_abort_recursion;

static int riscv64_transition_diag_enabled(void)
{
    return riscv64_transition_diag;
}

/* Fixed-size checkpoints: write() is async-signal-safe and does not use
 * Wine logging, malloc, or pthread TLS. Enable only with WINE_RISCV_DIAG. */
#define RV64_CHECKPOINT(message) do { \
    if (riscv64_transition_diag) { \
        static const char msg[] = "RV64-DIAG " message "\n"; \
        write( 2, msg, sizeof(msg) - 1 ); \
    } \
} while (0)

static inline struct thread_data *riscv64_signal_thread_data(void)
{
    ULONG_PTR sp = (ULONG_PTR)__builtin_frame_address(0);
    return (struct thread_data *)(sp & ~signal_stack_mask);
}

struct riscv64_continuation_data
{
    struct syscall_frame *frame;
    unsigned int ready;
    ULONG_PTR last_fault_pc;
    ULONG_PTR last_fault_sp;
    unsigned int repeated_faults;
    unsigned int descending_faults;
    ULONG_PTR first_fault_sp;
    ULONG_PTR first_fault_pc, first_fault_ra, first_fault_addr;
    ULONG_PTR last_fault_addr;
    unsigned int first_fault_status, last_fault_status;
    unsigned int recursion_reported;
    ULONG_PTR last_continue_pc;
    ULONG_PTR last_continue_sp;
    unsigned int repeated_continuations;
};

C_ASSERT( sizeof(struct riscv64_continuation_data) <= sizeof(((struct teb_data *)0)->cpu_data) );

static inline struct riscv64_continuation_data *riscv64_continuation_data( struct thread_data *data )
{
    return (struct riscv64_continuation_data *)get_teb_data( data )->cpu_data;
}

/* Handle faults on Wine's Unix syscall stack before preparing a user exception. */
static BOOL handle_syscall_fault( struct thread_data *data, ucontext_t *uc,
                                  EXCEPTION_RECORD *rec, int sig )
{
    ULONG_PTR sp = SP_sig( uc );
    struct syscall_frame *frame;

    if (!is_inside_syscall( data, sp )) return FALSE;
    frame = get_syscall_frame( data );

    /* Protected Unix accesses use a native libc jump buffer.  Resume
     * their local recovery path before abandoning the system call.
     * The kernel restores the interrupted signal mask and host gp/tp
     * before entering longjmp, just as on arm64 and x86-64. */
    if (data->jmp_buf)
    {
        void *buf = data->jmp_buf;

        data->jmp_buf = NULL;
        REGn_sig( REG_A0, uc ) = (ULONG_PTR)buf;
        REGn_sig( REG_A0 + 1, uc ) = 1;
        PC_sig( uc ) = (ULONG_PTR)longjmp;
        RV64_CHECKPOINT( "syscall-stack fault recovering through native longjmp" );
        return TRUE;
    }

    if (riscv64_transition_diag_enabled())
    {
        char buf[256], *p = buf;
        p = riscv64_diag_text( p, "RV64-DIAG syscall-stack fault pc=" );
        p = riscv64_diag_hex( p, PC_sig( uc ) );
        p = riscv64_diag_text( p, " sp=" );
        p = riscv64_diag_hex( p, sp );
        p = riscv64_diag_text( p, " addr=" );
        p = riscv64_diag_hex( p, rec->NumberParameters >= 2 ? rec->ExceptionInformation[1] : 0 );
        p = riscv64_diag_text( p, " frame=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame );
        *p++ = '\n';
        write( 2, buf, p - buf );
    }
    if (frame)
    {
        frame->x[10] = (LONG)rec->ExceptionCode;
        REGn_sig( REG_A0, uc ) = (ULONG_PTR)frame;
        /* Leave the interrupted Unix C stack behind.  The continuation
         * helper grows its stack below the saved syscall frame. */
        SP_sig( uc ) = (ULONG_PTR)frame;
        PC_sig( uc ) = (ULONG_PTR)__wine_syscall_dispatcher_return;
        RV64_CHECKPOINT( "unprotected syscall-stack fault returning through saved frame" );
        return TRUE;
    }
    RV64_CHECKPOINT( "syscall-stack fault without saved frame" );
    _exit( 128 + sig );
}

/* Linux RV64 ucontext does not expose scause.  Read the instruction with
 * process_vm_readv rather than dereferencing a possibly inaccessible PC
 * from inside the signal handler.  Unknown instructions or a failed read
 * retain the historical read-fault classification. */
static ULONG_PTR get_fault_access_type( const ucontext_t *uc, const siginfo_t *info )
{
    ULONG_PTR pc = PC_sig( uc );
#if defined(__linux__) && defined(SYS_process_vm_readv)
    unsigned short insn[2];
    struct iovec local = { insn, sizeof(insn[0]) };
    struct iovec remote = { (void *)pc, sizeof(insn[0]) };
    unsigned int opcode, funct3, quadrant;
#endif

    /* Instruction fetch faults normally report the faulting PC. */
    if ((ULONG_PTR)info->si_addr == pc) return EXCEPTION_EXECUTE_FAULT;
#if defined(__linux__) && defined(SYS_process_vm_readv)
    if (syscall( SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0 ) != sizeof(insn[0]))
        return EXCEPTION_READ_FAULT;

    quadrant = insn[0] & 3;
    if (quadrant != 3)
    {
        funct3 = insn[0] >> 13;
        /* C.FSD/C.SW/C.SD and their SP-relative variants on RV64. */
        if ((quadrant == 0 || quadrant == 2) && funct3 >= 5)
            return EXCEPTION_WRITE_FAULT;
        return EXCEPTION_READ_FAULT;
    }
    opcode = insn[0] & 0x7f;
    if (opcode == 0x23 || opcode == 0x27) return EXCEPTION_WRITE_FAULT;
    if (opcode == 0x2f)
    {
        /* Atomics are writes except LR.W/LR.D (funct5 == 2). */
        local.iov_base = &insn[1];
        remote.iov_base = (void *)(pc + 2);
        if (syscall( SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0 ) == sizeof(insn[1]) &&
            (insn[1] >> 11) != 2)
            return EXCEPTION_WRITE_FAULT;
    }
#endif
    return EXCEPTION_READ_FAULT;
}

static void riscv64_fault_handler( int sig, siginfo_t *info, void *opaque )
{
    ucontext_t *uc = opaque;
    CONTEXT context;
    EXCEPTION_RECORD rec = {0};
    struct thread_data *data;
    ULONG_PTR sp = SP_sig( uc );

    /* The signal handler executes on Wine's aligned alternate stack.
     * Recover the owning Unix thread record directly; pthread_getspecific()
     * can itself depend on TLS state damaged by a context transition. */
    if (riscv64_transition_diag_enabled())
    {
        stack_t alt = {0};
        ULONG_PTR handler_sp = (ULONG_PTR)__builtin_frame_address(0);
        ULONG_PTR candidate = handler_sp & ~signal_stack_mask;
        int alt_result = sigaltstack( NULL, &alt );
        char buf[320], *p = buf;
        p = riscv64_diag_text( p, "RV64-ALTSTACK handler_sp=" );
        p = riscv64_diag_hex( p, handler_sp );
        p = riscv64_diag_text( p, " candidate=" );
        p = riscv64_diag_hex( p, candidate );
        p = riscv64_diag_text( p, " base=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)alt.ss_sp );
        p = riscv64_diag_text( p, " size=" );
        p = riscv64_diag_hex( p, alt.ss_size );
        p = riscv64_diag_text( p, " flags=" );
        p = riscv64_diag_hex( p, alt.ss_flags );
        p = riscv64_diag_text( p, " query_result=" );
        p = riscv64_diag_dec( p, alt_result );
        *p++ = '\n';
        write( 2, buf, p - buf );
        if (alt_result || !(alt.ss_flags & SS_ONSTACK) ||
            handler_sp < (ULONG_PTR)alt.ss_sp ||
            handler_sp - (ULONG_PTR)alt.ss_sp >= alt.ss_size)
        {
            static const char msg[] = "RV64-ALTSTACK invalid handler stack; aborting diagnostic fault path\n";
            write( 2, msg, sizeof(msg) - 1 );
            _exit( 128 + sig );
        }
    }
    /* Capture the interrupted architectural state before TLS lookup or
     * Wine's exception machinery can cause a recursive fault.  Keep this
     * async-signal-safe: no logging macros, allocation, locks or printf.
     * Register dumps are opt-in via WINE_RISCV_DIAG. */
    if (sig == SIGSEGV && riscv64_transition_diag_enabled())
    {
        static unsigned int reports;
        if (__atomic_fetch_add( &reports, 1, __ATOMIC_RELAXED ) < 8)
        {
            static const unsigned int saved_regs[] = { 8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };
            static const char *const reg_names[] =
            { " s0=", " s1=", " s2=", " s3=", " s4=", " s5=", " s6=",
              " s7=", " s8=", " s9=", " s10=", " s11=" };
            static const unsigned int caller_regs[] = { 5, 6, 7, 28, 29, 30, 31,
                                                        10, 11, 12, 13, 14, 15, 16, 17 };
            static const char *const caller_names[] =
            { " t0=", " t1=", " t2=", " t3=", " t4=", " t5=", " t6=",
              " a0=", " a1=", " a2=", " a3=", " a4=", " a5=", " a6=", " a7=" };
            char buf[1536], *p = buf;
            unsigned int i;

            /* These fields identify which Wine process actually faulted.
             * All register values come from the interrupted ucontext, not
             * from the live registers of this C signal handler.  This
             * checkpoint runs before any Wine TLS lookup. */
            p = riscv64_diag_text( p, "RV64-ABI fault pid=" );
            p = riscv64_diag_dec( p, (unsigned int)getpid() );
            p = riscv64_diag_text( p, " tid=" );
            p = riscv64_diag_dec( p, (unsigned int)syscall( 178 /* Linux RISC-V __NR_gettid */, 0 ) );
            p = riscv64_diag_text( p, " sig=" );
            p = riscv64_diag_dec( p, (unsigned int)sig );
            p = riscv64_diag_text( p, " code=" );
            p = riscv64_diag_hex( p, (ULONG_PTR)(info ? info->si_code : 0) );
            p = riscv64_diag_text( p, " pc=" );
            p = riscv64_diag_hex( p, PC_sig( uc ) );
            p = riscv64_diag_text( p, " addr=" );
            p = riscv64_diag_hex( p, (ULONG_PTR)(info ? info->si_addr : NULL) );
            p = riscv64_diag_text( p, " sp=" );
            p = riscv64_diag_hex( p, SP_sig( uc ) );
            p = riscv64_diag_text( p, " ra=" );
            p = riscv64_diag_hex( p, RA_sig( uc ) );
            p = riscv64_diag_text( p, " gp=" );
            p = riscv64_diag_hex( p, REGn_sig( 3, uc ) );
            p = riscv64_diag_text( p, " tp=" );
            p = riscv64_diag_hex( p, REGn_sig( 4, uc ) );
            for (i = 0; i < ARRAY_SIZE(saved_regs); ++i)
            {
                p = riscv64_diag_text( p, reg_names[i] );
                p = riscv64_diag_hex( p, REGn_sig( saved_regs[i], uc ) );
            }
            for (i = 0; i < ARRAY_SIZE(caller_regs); ++i)
            {
                p = riscv64_diag_text( p, caller_names[i] );
                p = riscv64_diag_hex( p, REGn_sig( caller_regs[i], uc ) );
            }
            *p++ = '\n';
            write( 2, buf, p - buf );
        }
    }
    /* Keep a compact, bounded fault record even without verbose tracing. */
    if (sig == SIGSEGV && !riscv64_transition_diag_enabled())
    {
        static unsigned int reports;
        if (__atomic_fetch_add( &reports, 1, __ATOMIC_RELAXED ) < 8)
        {
            char buf[256], *p = buf;
            p = riscv64_diag_text( p, "RV64-FAULT pid=" );
            p = riscv64_diag_dec( p, (unsigned int)getpid() );
            p = riscv64_diag_text( p, " tid=" );
            p = riscv64_diag_dec( p, (unsigned int)syscall( 178 ) );
            p = riscv64_diag_text( p, " pc=" );
            p = riscv64_diag_hex( p, PC_sig( uc ) );
            p = riscv64_diag_text( p, " sp=" );
            p = riscv64_diag_hex( p, sp );
            p = riscv64_diag_text( p, " ra=" );
            p = riscv64_diag_hex( p, RA_sig( uc ) );
            p = riscv64_diag_text( p, " addr=" );
            p = riscv64_diag_hex( p, (ULONG_PTR)(info ? info->si_addr : NULL) );
            p = riscv64_diag_text( p, " code=" );
            p = riscv64_diag_hex( p, (ULONG_PTR)(unsigned int)(info ? info->si_code : 0) );
            *p++ = '\n';
            write( 2, buf, p - buf );
        }
    }
    data = riscv64_signal_thread_data();

    /* Avoid a recursive SIGSEGV when pthread-specific data is absent. */
    if (!data)
    {
        riscv64_report_missing_thread_data( sig, info, uc );
        _exit( 128 + sig );
    }
    rec.ExceptionAddress = (void *)(ULONG_PTR)PC_sig( uc );
    switch (sig)
    {
    case SIGSEGV:
    case SIGBUS:
        rec.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
        rec.NumberParameters = 2;
        rec.ExceptionInformation[0] = get_fault_access_type( uc, info );
        rec.ExceptionInformation[1] = (ULONG_PTR)info->si_addr;
        break;
    case SIGILL:
        if (info->si_code > 0 && REGn_sig( 17, uc ) == 0x57464631 &&
            REGn_sig( 16, uc ) == 0x57464632)
        {
            rec.ExceptionCode = STATUS_STACK_BUFFER_OVERRUN;
            rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
            rec.NumberParameters = 1;
            rec.ExceptionInformation[0] = (unsigned int)REGn_sig( REG_A0, uc );
            save_context( &context, uc );
            TRACE( "RV64 fastfail trap pc=%p code=%#lx\n", (void *)PC_sig( uc ),
                   (unsigned long)rec.ExceptionInformation[0] );
            /* Already on the Unix signal stack: notify the debugger directly,
             * without entering the Windows syscall dispatcher recursively. */
            send_debug_event( data, &rec, &context, FALSE );
            NtTerminateProcess( GetCurrentProcess(), STATUS_STACK_BUFFER_OVERRUN );
            _exit( 1 );
        }
        rec.ExceptionCode = EXCEPTION_ILLEGAL_INSTRUCTION;
        break;
    case SIGTRAP:
        rec.ExceptionCode = EXCEPTION_BREAKPOINT;
        break;
    case SIGFPE:
        rec.ExceptionCode = EXCEPTION_FLT_INVALID_OPERATION;
#ifdef FPE_INTDIV
        if (info->si_code == FPE_INTDIV) rec.ExceptionCode = EXCEPTION_INT_DIVIDE_BY_ZERO;
#endif
#ifdef FPE_INTOVF
        if (info->si_code == FPE_INTOVF) rec.ExceptionCode = EXCEPTION_INT_OVERFLOW;
#endif
#ifdef FPE_FLTDIV
        if (info->si_code == FPE_FLTDIV) rec.ExceptionCode = EXCEPTION_FLT_DIVIDE_BY_ZERO;
#endif
        break;
    default:
        rec.ExceptionCode = EXCEPTION_ILLEGAL_INSTRUCTION;
    }

    /* Preserve the status and parameters returned by the virtual memory manager. */
    if ((sig == SIGSEGV || sig == SIGBUS) &&
        !virtual_handle_fault( data, &rec, (void *)sp )) return;

    if (handle_syscall_fault( data, uc, &rec, sig )) return;

    /* Count only faults that need Windows exception dispatch. A handled
     * guard-page fault is normal stack growth, not recursive SEH. */
    if (data->teb)
    {
        struct riscv64_continuation_data *state = riscv64_continuation_data( data );
        ULONG_PTR pc = PC_sig( uc );
        ULONG_PTR bottom = (ULONG_PTR)data->teb->DeallocationStack;
        ULONG_PTR limit = (ULONG_PTR)data->teb->Tib.StackLimit;
        ULONG_PTR top = (ULONG_PTR)data->teb->Tib.StackBase;
        ULONG_PTR addr = (ULONG_PTR)(info ? info->si_addr : NULL);
        BOOL descending = state->first_fault_sp && sp < state->last_fault_sp &&
                          state->last_fault_sp - sp <= 0x10000 &&
                          sp >= bottom && sp < top;

        if (descending)
        {
            ++state->descending_faults;
            if (pc == state->last_fault_pc && addr == state->last_fault_addr &&
                (unsigned int)rec.ExceptionCode == state->last_fault_status)
                ++state->repeated_faults;
            else state->repeated_faults = 0;
        }
        else
        {
            state->descending_faults = state->repeated_faults = 0;
            state->first_fault_sp = sp;
            state->first_fault_pc = pc;
            state->first_fault_ra = RA_sig( uc );
            state->first_fault_addr = addr;
            state->first_fault_status = rec.ExceptionCode;
            state->recursion_reported = 0;
            /* Emit the original integer context for this episode even if
             * the earlier process-wide raw-fault log budget is exhausted. */
            if (riscv64_transition_diag_enabled())
            {
                char buf[1152], *p = buf;
                unsigned int i;
                p = riscv64_diag_text( p, "RV64-SEH first-context pid=" );
                p = riscv64_diag_dec( p, getpid() );
                p = riscv64_diag_text( p, " tid=" );
                p = riscv64_diag_dec( p, syscall( 178 ) );
                p = riscv64_diag_text( p, " pc=" );
                p = riscv64_diag_hex( p, pc );
                p = riscv64_diag_text( p, " status=" );
                p = riscv64_diag_hex( p, (unsigned int)rec.ExceptionCode );
                p = riscv64_diag_text( p, " addr=" );
                p = riscv64_diag_hex( p, addr );
                for (i = 1; i < 32; ++i)
                {
                    p = riscv64_diag_text( p, " x" );
                    p = riscv64_diag_dec( p, i );
                    *p++ = '=';
                    p = riscv64_diag_hex( p, REGn_sig( i, uc ) );
                }
                *p++ = '\n';
                write( 2, buf, p - buf );
            }
        }
        state->last_fault_pc = pc;
        state->last_fault_sp = sp;
        state->last_fault_addr = addr;
        state->last_fault_status = rec.ExceptionCode;

        if (riscv64_transition_diag_enabled())
        {
            static unsigned int maps_dumped;
            char buf[512], *p = buf;

            p = riscv64_diag_text( p, "RV64-SEH dispatch pid=" );
            p = riscv64_diag_dec( p, getpid() );
            p = riscv64_diag_text( p, " tid=" );
            p = riscv64_diag_dec( p, syscall( 178 ) );
            p = riscv64_diag_text( p, " pc=" );
            p = riscv64_diag_hex( p, pc );
            p = riscv64_diag_text( p, " ra=" );
            p = riscv64_diag_hex( p, RA_sig( uc ) );
            p = riscv64_diag_text( p, " sp=" );
            p = riscv64_diag_hex( p, sp );
            p = riscv64_diag_text( p, " stack_start=" );
            p = riscv64_diag_hex( p, bottom );
            p = riscv64_diag_text( p, " stack_limit=" );
            p = riscv64_diag_hex( p, limit );
            p = riscv64_diag_text( p, " stack_base=" );
            p = riscv64_diag_hex( p, top );
            p = riscv64_diag_text( p, " descent=" );
            p = riscv64_diag_hex( p, state->first_fault_sp >= sp ? state->first_fault_sp - sp : 0 );
            p = riscv64_diag_text( p, " count=" );
            p = riscv64_diag_dec( p, state->descending_faults );
            p = riscv64_diag_text( p, " status=" );
            p = riscv64_diag_hex( p, (unsigned int)rec.ExceptionCode );
            *p++ = '\n';
            write( 2, buf, p - buf );
#ifdef __linux__
            /* dladdr and loader locks are unsafe here. Capture the actual
             * host mappings once per process for offline symbolization. */
            if (!__atomic_exchange_n( &maps_dumped, 1, __ATOMIC_RELAXED ))
            {
                int fd = open( "/proc/self/maps", O_RDONLY | O_CLOEXEC );
                if (fd >= 0)
                {
                    static const char begin[] = "RV64-MAPS begin (pid in preceding RV64-SEH record)\n";
                    static const char end[] = "RV64-MAPS end\n";
                    char maps[2048];
                    ssize_t len;
                    write( 2, begin, sizeof(begin) - 1 );
                    while ((len = read( fd, maps, sizeof(maps) )) > 0)
                        if (write( 2, maps, len ) != len) break;
                    close( fd );
                    write( 2, end, sizeof(end) - 1 );
                }
            }
#endif
        }
        /* A descending SP alone does not prove recursive SEH: separately
         * handled exceptions in progressively deeper calls look similar.
         * Report the suspected loop without killing a service by default.
         * virtual_setup_exception still enforces the real stack bounds. */
        if (rec.ExceptionCode != STATUS_STACK_OVERFLOW &&
            (state->repeated_faults >= 3 || state->descending_faults >= 12))
        {
            if (!state->recursion_reported || riscv64_abort_recursion)
            {
                char buf[768], *p = buf;
                p = riscv64_diag_text( p, "RV64-SEH suspected recursion pid=" );
                p = riscv64_diag_dec( p, getpid() );
                p = riscv64_diag_text( p, " tid=" );
                p = riscv64_diag_dec( p, syscall( 178 ) );
                p = riscv64_diag_text( p, " winpid=" );
                p = riscv64_diag_hex( p, (ULONG_PTR)data->teb->ClientId.UniqueProcess );
                p = riscv64_diag_text( p, " wintid=" );
                p = riscv64_diag_hex( p, (ULONG_PTR)data->teb->ClientId.UniqueThread );
                p = riscv64_diag_text( p, " first_pc=" );
                p = riscv64_diag_hex( p, state->first_fault_pc );
                p = riscv64_diag_text( p, " first_sp=" );
                p = riscv64_diag_hex( p, state->first_fault_sp );
                p = riscv64_diag_text( p, " first_ra=" );
                p = riscv64_diag_hex( p, state->first_fault_ra );
                p = riscv64_diag_text( p, " first_addr=" );
                p = riscv64_diag_hex( p, state->first_fault_addr );
                p = riscv64_diag_text( p, " first_status=" );
                p = riscv64_diag_hex( p, state->first_fault_status );
                p = riscv64_diag_text( p, " pc=" );
                p = riscv64_diag_hex( p, pc );
                p = riscv64_diag_text( p, " sp=" );
                p = riscv64_diag_hex( p, sp );
                p = riscv64_diag_text( p, " ra=" );
                p = riscv64_diag_hex( p, RA_sig( uc ) );
                p = riscv64_diag_text( p, " addr=" );
                p = riscv64_diag_hex( p, addr );
                p = riscv64_diag_text( p, " status=" );
                p = riscv64_diag_hex( p, (unsigned int)rec.ExceptionCode );
                p = riscv64_diag_text( p, " same=" );
                p = riscv64_diag_dec( p, state->repeated_faults );
                p = riscv64_diag_text( p, " descending=" );
                p = riscv64_diag_dec( p, state->descending_faults );
                p = riscv64_diag_text( p, riscv64_abort_recursion ? " action=abort\n" : " action=continue\n" );
                write( 2, buf, p - buf );
                state->recursion_reported = 1;
            }
            if (riscv64_abort_recursion) _exit( 128 + sig );
        }
    }

    save_context( &context, uc );
    setup_raise_exception( data, uc, &rec, &context );
    /* A debugger may consume the first-chance exception without entering
     * KiUserExceptionDispatcher. Treat that restoration like NtContinue. */
    if (data->teb && PC_sig( uc ) != (ULONG_PTR)pKiUserExceptionDispatcher)
    {
        struct riscv64_continuation_data *state = riscv64_continuation_data( data );
        if (state->first_fault_sp && SP_sig( uc ) >= state->first_fault_sp)
        {
            state->first_fault_sp = state->last_fault_sp = 0;
            state->repeated_faults = state->descending_faults = 0;
            state->recursion_reported = 0;
        }
    }
}

/* A kernel-created signal frame is safer than fabricating an rt_sigframe:
 * its extension records, signal mask and altstack layout match this kernel.
 * The signal restorer invokes rt_sigreturn, restoring all GPRs including
 * t0/t6 and the exact requested PC in one atomic kernel transition.
 * Remote context updates are exchanged with wineserver in usr1_handler.
 * SIGUSR2 is reserved here for our synchronous continuation request. */
/* Keep continuation state in Wine's TEB CPU area instead of ELF dynamic TLS.
 * The SIGUSR2 handler runs on the 64K-aligned Wine alternate signal stack,
 * allowing thread_data to be recovered without __tls_get_addr or pthread. */
static void riscv64_sigreturn_handler( int sig, siginfo_t *info, void *opaque )
{
    ucontext_t *uc = opaque;
    struct thread_data *data = riscv64_signal_thread_data();
    struct riscv64_continuation_data *continuation;
    struct syscall_frame *frame;
    unsigned int i;

    if (!data || !data->teb) return;
    continuation = riscv64_continuation_data( data );
    if (!continuation->ready) return;
    frame = continuation->frame;
    if (!frame)
    {
        RV64_CHECKPOINT( "SIGUSR2 NULL frame" );
        return;
    }
    if (riscv64_transition_diag_enabled())
    {
        struct syscall_frame *active = get_syscall_frame( data );
        char buf[512], *p = buf;
        p = riscv64_diag_text( p, "RV64-FLOW sigreturn APPLY frame=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame );
        p = riscv64_diag_text( p, " active=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)active );
        p = riscv64_diag_text( p, " prev=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame->prev_frame );
        p = riscv64_diag_text( p, " cfa=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame->syscall_cfa );
        p = riscv64_diag_text( p, " flags=" );
        p = riscv64_diag_hex( p, frame->restore_flags );
        p = riscv64_diag_text( p, " signal_sp=" );
        p = riscv64_diag_hex( p, SP_sig( uc ) );
        p = riscv64_diag_text( p, " target_pc=" );
        p = riscv64_diag_hex( p, frame->pc );
        p = riscv64_diag_text( p, " target_sp=" );
        p = riscv64_diag_hex( p, frame->sp );
        p = riscv64_diag_text( p, " target_ra=" );
        p = riscv64_diag_hex( p, frame->ra );
        *p++ = '\n';
        write( 2, buf, p - buf );
    }
    /* Returning to or above the original fault stack level completes the
     * exception episode. Do not clear tracking on nested dispatcher entry. */
    if (continuation->first_fault_sp && frame->sp >= continuation->first_fault_sp &&
        frame->sp <= (ULONG_PTR)data->teb->Tib.StackBase)
    {
        continuation->first_fault_sp = continuation->last_fault_sp = 0;
        continuation->repeated_faults = continuation->descending_faults = 0;
        continuation->recursion_reported = 0;
    }
    /* Detect the recurring 0x800-byte stack descent seen in pipe tests.
     * This is a loop guard, not an attempt to synthesize a new stack or
     * silently change the requested continuation context. */
    if (frame->pc == continuation->last_continue_pc &&
        frame->sp < continuation->last_continue_sp &&
        continuation->last_continue_sp - frame->sp == 0x800)
        ++continuation->repeated_continuations;
    else
        continuation->repeated_continuations = 0;
    continuation->last_continue_pc = frame->pc;
    continuation->last_continue_sp = frame->sp;
    if (continuation->repeated_continuations == 16 && riscv64_transition_diag_enabled())
    {
        char buf[256], *p = buf;
        p = riscv64_diag_text( p, "RV64-DIAG repeated continuation pc=" );
        p = riscv64_diag_hex( p, frame->pc );
        p = riscv64_diag_text( p, " sp=" );
        p = riscv64_diag_hex( p, frame->sp );
        p = riscv64_diag_text( p, " ra=" );
        p = riscv64_diag_hex( p, frame->ra );
        *p++ = '\n';
        write( 2, buf, p - buf );
    }
    if (continuation->repeated_continuations >= 32)
    {
        RV64_CHECKPOINT( "repeated continuation exhausted stack budget; stopping" );
        _exit( 128 + SIGSEGV );
    }
    /* Do not call libc logging functions in the signal handler: use the
     * async-signal-safe write() diagnostic helper instead. */
    continuation->ready = 0;
    continuation->frame = NULL;
    uc->uc_sigmask = frame->continuation_mask;
    PC_sig( uc ) = frame->pc;
    for (i = 1; i < 32; ++i)
        if (i != 3 && i != 4) REGn_sig( i, uc ) = frame->x[i];
    REGn_sig( 1, uc ) = frame->ra;
    REGn_sig( 2, uc ) = frame->sp;
    if (riscv64_transition_diag_enabled())
    {
        char buf[256], *p = buf;
        p = riscv64_diag_text( p, "RV64-RETURN sigreturn frame=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame );
        p = riscv64_diag_text( p, " flags=" );
        p = riscv64_diag_hex( p, frame->restore_flags );
        p = riscv64_diag_text( p, " restored_a0=" );
        p = riscv64_diag_hex( p, REGn_sig( REG_A0, uc ) );
        p = riscv64_diag_text( p, " target_pc=" );
        p = riscv64_diag_hex( p, PC_sig( uc ) );
        *p++ = '\n';
        write( 2, buf, p - buf );
    }
    /* gp and tp belong to the host ELF runtime; retain the signal-time values.
     * Check the entire integer image while the kernel's real signal context
     * is still available, rather than sampling C compiler-owned registers. */
    if (riscv64_transition_diag_enabled())
    {
        unsigned int mismatch = 0;
        for (i = 1; i < 32; ++i)
        {
            ULONG64 expected = i == 1 ? frame->ra : i == 2 ? frame->sp : frame->x[i];
            if (i == 3 || i == 4) continue; /* host gp/tp */
            if (REGn_sig( i, uc ) != expected) ++mismatch;
        }
        if (PC_sig( uc ) != frame->pc) ++mismatch;
        if (mismatch)
        {
            char buf[128], *p = buf;
            p = riscv64_diag_text( p, "RV64-CONTEXT GPR mismatch count=" );
            p = riscv64_diag_hex( p, mismatch );
            *p++ = '\n';
            write( 2, buf, p - buf );
        }
    }
#if defined(__linux__) && defined(__riscv_flen) && (__riscv_flen >= 64)
    if (frame->restore_flags & (CONTEXT_FLOATING_POINT & ~CONTEXT_RISCV64))
    {
        for (i = 0; i < 32; ++i) uc->uc_mcontext.__fpregs.__d.__f[i] = frame->f[i];
        uc->uc_mcontext.__fpregs.__d.__fcsr = frame->fcsr;
        if (riscv64_transition_diag_enabled())
        {
            unsigned int mismatch = 0;
            for (i = 0; i < 32; ++i)
                if (uc->uc_mcontext.__fpregs.__d.__f[i] != frame->f[i]) ++mismatch;
            if (uc->uc_mcontext.__fpregs.__d.__fcsr != frame->fcsr) ++mismatch;
            if (mismatch)
            {
                char buf[128], *p = buf;
                p = riscv64_diag_text( p, "RV64-CONTEXT FPR mismatch count=" );
                p = riscv64_diag_hex( p, mismatch );
                *p++ = '\n';
                write( 2, buf, p - buf );
            }
        }
    }
    else
    {
        /* A control-only continuation still replaces the normal assembly
         * epilogue. The C continuation helpers may have live callee-saved
         * floating-point registers at the signal delivery point. Restore
         * the original saved LP64D nonvolatiles and FCSR rather than the
         * helper's register image. */
        uc->uc_mcontext.__fpregs.__d.__f[8] = frame->f[8];
        uc->uc_mcontext.__fpregs.__d.__f[9] = frame->f[9];
        for (i = 18; i <= 27; ++i) uc->uc_mcontext.__fpregs.__d.__f[i] = frame->f[i];
        uc->uc_mcontext.__fpregs.__d.__fcsr = frame->fcsr;
    }
#endif
}

/* Called on the Unix stack with the desired CONTEXT already in frame.
 * raise() delivers SIGUSR2 to this thread; the signal handler edits the
 * authentic kernel ucontext and returning from it executes rt_sigreturn.
 * This intentionally does not use a manually forged signal frame. */
static void __attribute__((noreturn,used)) riscv64_sigreturn_continue( struct syscall_frame *frame )
{
    struct thread_data *data = get_thread_data();
    sigset_t set, oldmask;
    struct riscv64_continuation_data *continuation;

    /* The dispatcher may be reached before Unix TLS is installed, or
     * after a broken nonlocal context transition.  Never dereference a
     * missing thread_data: doing so recursively faults in the handler. */
    if (!data || !frame)
    {
        ERR( "RISC-V64 continuation without %s: tid=%lu key=%lu data=%p frame=%p tp=%p\n",
             !data ? "Unix thread data" : "syscall frame",
             (unsigned long)syscall( 178 /* __NR_gettid on Linux RISC-V */, 0 ),
             (unsigned long)thread_data_key, data, frame, __builtin_thread_pointer() );
        abort();
    }


    sigemptyset( &set );
    sigaddset( &set, SIGUSR2 );
    if (pthread_sigmask( SIG_UNBLOCK, &set, &oldmask )) abort();
    /* A nonlocal continuation can bypass all ordinary dispatcher epilogues.
     * If the target is outside the Unix kernel stack, discard nested frame
     * links before rt_sigreturn resumes the caller's stack.  Keep the
     * supplied frame itself alive until the SIGUSR2 handler has consumed it. */
    if (data->teb)
    {
        ULONG_PTR target_sp = frame->sp;
        ULONG_PTR base = (ULONG_PTR)get_kernel_stack( data );
        if (target_sp < base || target_sp >= base + kernel_stack_size)
        {
            struct syscall_frame *root = get_syscall_frame( data );
            unsigned int depth = 0;
            while (root && root->prev_frame && depth++ < 64) root = root->prev_frame;
            if (root && !root->prev_frame) get_teb_data( data )->syscall_frame = root;
            else WARN( "invalid RISC-V64 nested syscall-frame chain during continuation\n" );
        }
    }
    /* Validate the supplied frame against Wine's dedicated Unix stack
     * before publishing it to the asynchronous signal handler. */
    {
        ULONG_PTR stack_begin = (ULONG_PTR)get_kernel_stack( data );
        ULONG_PTR stack_end = stack_begin + kernel_stack_size;
        ULONG_PTR frame_addr = (ULONG_PTR)frame;
        if (frame_addr < stack_begin || frame_addr > stack_end ||
            stack_end - frame_addr < sizeof(*frame) ||
            (frame_addr & 15))
        {
            ERR( "RISC-V64 invalid continuation frame=%p Unix stack=[%p,%p) size=%lu\n",
                 frame, (void *)stack_begin, (void *)stack_end, (unsigned long)sizeof(*frame) );
            abort();
        }
    }
    if (riscv64_transition_diag_enabled())
    {
        WARN( "RV64-CONTEXT flags=%#x pc=%p sp=%p ra=%p x1=%p x2=%p gp=%p tp=%p fcsr=%#llx\n",
              frame->restore_flags, (void *)(ULONG_PTR)frame->pc,
              (void *)(ULONG_PTR)frame->sp, (void *)(ULONG_PTR)frame->ra,
              (void *)(ULONG_PTR)frame->x[1], (void *)(ULONG_PTR)frame->x[2],
              (void *)(ULONG_PTR)frame->x[3], (void *)(ULONG_PTR)frame->x[4],
              (unsigned long long)frame->fcsr );
        if (frame->x[1] != frame->ra || frame->x[2] != frame->sp)
            WARN( "RV64-CONTEXT inconsistent mirrored ra/sp registers in continuation frame\n" );
    }
    if (!frame->pc || !frame->sp || (frame->sp & 15))
    {
        ERR( "RV64-CONTEXT refusing invalid target pc=%p sp=%p\n",
             (void *)(ULONG_PTR)frame->pc, (void *)(ULONG_PTR)frame->sp );
        abort();
    }
    continuation = riscv64_continuation_data( data );
    if (riscv64_transition_diag_enabled())
    {
        struct syscall_frame *active = data->teb ? get_syscall_frame( data ) : NULL;
        char buf[512], *p = buf;
        p = riscv64_diag_text( p, "RV64-FLOW continue REQUEST frame=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame );
        p = riscv64_diag_text( p, " active=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)active );
        p = riscv64_diag_text( p, " prev=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame->prev_frame );
        p = riscv64_diag_text( p, " cfa=" );
        p = riscv64_diag_hex( p, (ULONG_PTR)frame->syscall_cfa );
        p = riscv64_diag_text( p, " flags=" );
        p = riscv64_diag_hex( p, frame->restore_flags );
        p = riscv64_diag_text( p, " pc=" );
        p = riscv64_diag_hex( p, frame->pc );
        p = riscv64_diag_text( p, " sp=" );
        p = riscv64_diag_hex( p, frame->sp );
        p = riscv64_diag_text( p, " ra=" );
        p = riscv64_diag_hex( p, frame->ra );
        p = riscv64_diag_text( p, " x2=" );
        p = riscv64_diag_hex( p, frame->x[2] );
        *p++ = '\n';
        write( 2, buf, p - buf );
    }
    continuation->ready = 0;
    frame->continuation_mask = oldmask;
    continuation->frame = frame;
    __atomic_store_n( &continuation->ready, 1, __ATOMIC_RELEASE );
    if (raise( SIGUSR2 ))
    {
        RV64_CHECKPOINT( "continuation raise FAILED" );
        abort();
    }
    RV64_CHECKPOINT( "continuation raise RETURNED unexpectedly" );
    /* If the signal was not delivered synchronously, do not run with
     * partially restored registers or return to the wrong stack. */
    abort();
}

void signal_init_process( TEB *teb )
{
    struct sigaction action;
    const char *diag = getenv( "WINE_RISCV_DIAG" );
    riscv64_transition_diag = diag && *diag && strcmp( diag, "0" );
    diag = getenv( "WINE_RISCV_ABORT_RECURSION" );
    riscv64_abort_recursion = diag && !strcmp( diag, "1" );

    alloc_syscall_frame( sizeof(struct syscall_frame) );
    memset( &action, 0, sizeof(action) );
    action.sa_mask = server_block_set;
    action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    action.sa_sigaction = usr1_handler;
    if (sigaction( SIGUSR1, &action, NULL ) == -1)
    {
        perror( "sigaction(SIGUSR1)" );
        exit( 1 );
    }
    action.sa_sigaction = riscv64_sigreturn_handler;
    if (sigaction( SIGUSR2, &action, NULL ) == -1)
    {
        perror( "sigaction(SIGUSR2)" );
        exit( 1 );
    }
    action.sa_sigaction = riscv64_fault_handler;
    if (sigaction( SIGSEGV, &action, NULL ) == -1 ||
        sigaction( SIGBUS, &action, NULL ) == -1 ||
        sigaction( SIGILL, &action, NULL ) == -1 ||
        sigaction( SIGTRAP, &action, NULL ) == -1 ||
        sigaction( SIGFPE, &action, NULL ) == -1)
    {
        perror( "sigaction" );
        exit( 1 );
    }
}


void DECLSPEC_NORETURN signal_start_thread( PRTL_THREAD_START_ROUTINE entry,
                                            void *arg, TEB *teb )
{
    struct syscall_frame *frame;

    frame = init_syscall_frame( entry, arg, teb );
    if (riscv64_transition_diag_enabled())
        WARN( "RV64-DIAG startup TEB expected=%p pthread_data=%p pthread_teb=%p self=%p frame=%p native_tp=%p\n",
              teb, get_thread_data(),
              get_thread_data() ? get_thread_data()->teb : NULL,
              teb ? teb->Tib.Self : NULL, frame, __builtin_thread_pointer() );
    if (riscv64_transition_diag_enabled())
        WARN( "RV64-DIAG thread BOOTSTRAP entry=%p teb=%p frame=%p loader_pc=%016llx stack=%016llx\n",
              entry, teb, frame, (unsigned long long)frame->pc, (unsigned long long)frame->sp );
    pthread_sigmask( SIG_UNBLOCK, &server_block_set, NULL );

    /*
     * Enter the RV64 dispatcher-return path with the syscall
     * frame pointer in a0.
     *
     * The indirect register form avoids an R_RISCV_JAL relocation
     * against an externally-bound symbol when building ntdll.so.
     */
    __asm__ volatile (
        "mv a0, %0\n"
        "jr %[dispatcher]\n"
        :
        : "r"(frame),
          [dispatcher] "r"(__wine_syscall_dispatcher_return)
        : "a0", "memory"
    );

    __builtin_unreachable();
}

/* Keep the frame argument intact while tail-calling the continuation helper. */
/* Entry receives the syscall frame in a0 and never returns.  The
 * synchronous SIGUSR2 handler edits the kernel-created signal frame;
 * rt_sigreturn then restores all GPRs and the target PC. */
void __attribute__((naked)) __wine_syscall_dispatcher_return( void )
{
    __asm__ volatile ( "tail " __ASM_NAME("riscv64_sigreturn_continue") "\n" );
}

/* Typed adapters for the NT services used by process initialization,
 * virtual memory, named pipes and asynchronous I/O. The spec's argument
 * slot counts cannot distinguish pointers, narrow scalars and enums.
 * Use the actual Unix prototypes, including the LP64D NTSTATUS return
 * convention. Unconverted services retain the existing generic bridge. */
static BOOL riscv64_call_typed_service( ULONG_PTR service, unsigned int argc,
                                        const ULONG_PTR *args, ULONG_PTR *result )
{
    if (service == (ULONG_PTR)NtAllocateVirtualMemory)
    {
        if (argc != 6) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtAllocateVirtualMemory( (HANDLE)args[0], (PVOID*)args[1],
            (ULONG_PTR)args[2], (SIZE_T*)args[3], (ULONG)args[4], (ULONG)args[5] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtAllocateVirtualMemoryEx)
    {
        if (argc != 7) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtAllocateVirtualMemoryEx( (HANDLE)args[0], (PVOID*)args[1],
            (SIZE_T*)args[2], (ULONG)args[3], (ULONG)args[4], (MEM_EXTENDED_PARAMETER*)args[5],
            (ULONG)args[6] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtFreeVirtualMemory)
    {
        if (argc != 4) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtFreeVirtualMemory( (HANDLE)args[0], (PVOID*)args[1],
            (SIZE_T*)args[2], (ULONG)args[3] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtQueryVirtualMemory)
    {
        if (argc != 6) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtQueryVirtualMemory( (HANDLE)args[0], (LPCVOID)args[1],
            (MEMORY_INFORMATION_CLASS)args[2], (PVOID)args[3], (SIZE_T)args[4], (SIZE_T*)args[5] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtMapViewOfSection)
    {
        if (argc != 10) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtMapViewOfSection( (HANDLE)args[0], (HANDLE)args[1], (PVOID*)args[2],
            (ULONG_PTR)args[3], (SIZE_T)args[4], (const LARGE_INTEGER*)args[5], (SIZE_T*)args[6],
            (SECTION_INHERIT)args[7], (ULONG)args[8], (ULONG)args[9] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtMapViewOfSectionEx)
    {
        if (argc != 9) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtMapViewOfSectionEx( (HANDLE)args[0], (HANDLE)args[1],
            (PVOID*)args[2], (const LARGE_INTEGER*)args[3], (SIZE_T*)args[4], (ULONG)args[5], (ULONG)args[6],
            (MEM_EXTENDED_PARAMETER*)args[7], (ULONG)args[8] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtUnmapViewOfSection)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtUnmapViewOfSection( (HANDLE)args[0], (PVOID)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtCreateFile)
    {
        if (argc != 11) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtCreateFile( (PHANDLE)args[0], (ACCESS_MASK)args[1],
            (POBJECT_ATTRIBUTES)args[2], (PIO_STATUS_BLOCK)args[3], (PLARGE_INTEGER)args[4], (ULONG)args[5],
            (ULONG)args[6], (ULONG)args[7], (ULONG)args[8], (PVOID)args[9], (ULONG)args[10] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtOpenFile)
    {
        if (argc != 6) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtOpenFile( (PHANDLE)args[0], (ACCESS_MASK)args[1],
            (POBJECT_ATTRIBUTES)args[2], (PIO_STATUS_BLOCK)args[3], (ULONG)args[4], (ULONG)args[5] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtCreateNamedPipeFile)
    {
        if (argc != 14) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtCreateNamedPipeFile( (PHANDLE)args[0], (ULONG)args[1],
            (POBJECT_ATTRIBUTES)args[2], (PIO_STATUS_BLOCK)args[3], (ULONG)args[4], (ULONG)args[5],
            (ULONG)args[6], (ULONG)args[7], (ULONG)args[8], (ULONG)args[9], (ULONG)args[10], (ULONG)args[11],
            (ULONG)args[12], (PLARGE_INTEGER)args[13] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtReadFile)
    {
        if (argc != 9) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtReadFile( (HANDLE)args[0], (HANDLE)args[1],
            (PIO_APC_ROUTINE)args[2], (PVOID)args[3], (PIO_STATUS_BLOCK)args[4], (PVOID)args[5],
            (ULONG)args[6], (PLARGE_INTEGER)args[7], (PULONG)args[8] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtWriteFile)
    {
        if (argc != 9) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtWriteFile( (HANDLE)args[0], (HANDLE)args[1],
            (PIO_APC_ROUTINE)args[2], (PVOID)args[3], (PIO_STATUS_BLOCK)args[4], (const void*)args[5],
            (ULONG)args[6], (PLARGE_INTEGER)args[7], (PULONG)args[8] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtFsControlFile)
    {
        if (argc != 10) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtFsControlFile( (HANDLE)args[0], (HANDLE)args[1],
            (PIO_APC_ROUTINE)args[2], (PVOID)args[3], (PIO_STATUS_BLOCK)args[4], (ULONG)args[5],
            (PVOID)args[6], (ULONG)args[7], (PVOID)args[8], (ULONG)args[9] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtDeviceIoControlFile)
    {
        if (argc != 10) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtDeviceIoControlFile( (HANDLE)args[0], (HANDLE)args[1],
            (PIO_APC_ROUTINE)args[2], (PVOID)args[3], (PIO_STATUS_BLOCK)args[4], (ULONG)args[5],
            (PVOID)args[6], (ULONG)args[7], (PVOID)args[8], (ULONG)args[9] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtQueryInformationFile)
    {
        if (argc != 5) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtQueryInformationFile( (HANDLE)args[0], (PIO_STATUS_BLOCK)args[1],
            (PVOID)args[2], (ULONG)args[3], (FILE_INFORMATION_CLASS)args[4] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtSetInformationFile)
    {
        if (argc != 5) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtSetInformationFile( (HANDLE)args[0], (PIO_STATUS_BLOCK)args[1],
            (PVOID)args[2], (ULONG)args[3], (FILE_INFORMATION_CLASS)args[4] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtCancelIoFile)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtCancelIoFile( (HANDLE)args[0], (PIO_STATUS_BLOCK)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtCancelIoFileEx)
    {
        if (argc != 3) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtCancelIoFileEx( (HANDLE)args[0], (PIO_STATUS_BLOCK)args[1],
            (PIO_STATUS_BLOCK)args[2] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtCancelSynchronousIoFile)
    {
        if (argc != 3) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtCancelSynchronousIoFile( (HANDLE)args[0], (PIO_STATUS_BLOCK)args[1],
            (PIO_STATUS_BLOCK)args[2] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtClose)
    {
        if (argc != 1) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtClose( (HANDLE)args[0] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtWaitForSingleObject)
    {
        if (argc != 3) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtWaitForSingleObject( (HANDLE)args[0], (BOOLEAN)args[1],
            (const LARGE_INTEGER*)args[2] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtWaitForMultipleObjects)
    {
        if (argc != 5) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtWaitForMultipleObjects( (ULONG)args[0], (const HANDLE*)args[1],
            (WAIT_TYPE)args[2], (BOOLEAN)args[3], (const LARGE_INTEGER*)args[4] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtDelayExecution)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtDelayExecution( (BOOLEAN)args[0], (const LARGE_INTEGER*)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtContinue)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtContinue( (PCONTEXT)args[0], (BOOLEAN)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtContinueEx)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtContinueEx( (CONTEXT*)args[0], (KCONTINUE_ARGUMENT*)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtGetContextThread)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtGetContextThread( (HANDLE)args[0], (CONTEXT*)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtSetContextThread)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtSetContextThread( (HANDLE)args[0], (const CONTEXT*)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtQueryDefaultLocale)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtQueryDefaultLocale( (BOOLEAN)args[0], (LCID*)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtSetDefaultLocale)
    {
        if (argc != 2) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtSetDefaultLocale( (BOOLEAN)args[0], (LCID)args[1] );
        return TRUE;
    }
    if (service == (ULONG_PTR)NtSetDefaultUILanguage)
    {
        if (argc != 1) goto invalid_count;
        *result = (ULONG_PTR)(LONG_PTR)NtSetDefaultUILanguage( (LANGID)args[0] );
        return TRUE;
    }
    return FALSE;

invalid_count:
    ERR( "RV64-SVC invalid typed argument count %u for service %p\n", argc, (void *)service );
    *result = (ULONG_PTR)(LONG_PTR)STATUS_INVALID_SYSTEM_SERVICE;
    return TRUE;
}

/* Preserve the full native integer return register (a0).  Most NTDLL
 * services return 32-bit NTSTATUS but Win32u also returns 64-bit handles,
 * pointers and LRESULT values.  Do not truncate the service's return to
 * NTSTATUS in the common RV64 bridge. */
/* RV64 NT-service bridge. The first eight arguments arrive in a0-a7;
 * additional arguments are read from the original caller stack before
 * the service is invoked on the Unix stack. */
static ULONG_PTR __attribute__((used)) riscv64_dispatch_syscall( ULONG id, const ULONG64 *args, const ULONG64 *stack_args )
{
    struct thread_data *data = get_thread_data();
    SYSTEM_SERVICE_TABLE *tables;
    SYSTEM_SERVICE_TABLE *table;
    ULONG index = id & 0xfff;
    ULONG table_id = (id >> 12) & 3;
    ULONG arg_size;
    ULONG_PTR argv[20] = {0}, result;
    struct syscall_frame *entry_frame;
    unsigned int argc, i;
    /* RV64 uses a0-a7 followed by eight-byte stack slots.  Some
     * win32u services have 17 arguments; allow up to 20 in total. */
    typedef ULONG_PTR (*service_t)(ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR,
                                  ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR,
                                  ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR,
                                  ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR,
                                  ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR);
    service_t service;

    if (!data || !data->teb) return STATUS_INVALID_SYSTEM_SERVICE;
    tables = get_teb_data(data)->syscall_table;
    if (!tables) return STATUS_INVALID_SYSTEM_SERVICE;
    table = &tables[table_id];
    if (!table->ServiceTable || !table->ArgumentTable || index >= table->ServiceLimit)
        return STATUS_INVALID_SYSTEM_SERVICE;
    arg_size = table->ArgumentTable[index];
    /* The service argument table records a byte count, while the RV64 ABI
     * passes arguments in eight-byte slots.  Reject malformed entries
     * before reading any of the original caller's stack arguments. */
    if (arg_size % sizeof(ULONG_PTR))
    {
        ERR( "RISCV64 syscall %04x has misaligned argument size %u\n", id, arg_size );
        return STATUS_INVALID_SYSTEM_SERVICE;
    }
    if (arg_size > 20 * sizeof(ULONG_PTR))
    {
        ERR( "RISCV64 syscall %04x requires %u bytes of arguments (maximum %u)\n",
             id, arg_size, (unsigned int)(20 * sizeof(ULONG_PTR)) );
        return STATUS_NOT_IMPLEMENTED;
    }
    service = (service_t)table->ServiceTable[index];
    if (!service) return STATUS_INVALID_SYSTEM_SERVICE;
    argc = arg_size / sizeof(ULONG_PTR);
    /* The stub saves a0..a7 in the syscall frame.  Arguments beyond a7
     * begin at the caller's original SP, with no x86-style shadow space.
     * Snapshot only the slots declared by ArgumentTable, before calling
     * into the service (which may itself reenter Wine). */
    if (!args || ((ULONG_PTR)args & 7) || (argc > 8 && (!stack_args || ((ULONG_PTR)stack_args & 7))))
    {
        ERR( "RV64-SVC invalid argument vector id=%#x argc=%u regs=%p stack=%p\n",
             id, argc, args, stack_args );
        return STATUS_INVALID_PARAMETER;
    }
    if (argc > 8 && (ULONG_PTR)stack_args > ~(ULONG_PTR)0 - (argc - 8) * sizeof(ULONG_PTR))
        return STATUS_INVALID_PARAMETER;
    for (i = 0; i < argc && i < 8; ++i) argv[i] = args[i];
    for (; i < argc; ++i) argv[i] = stack_args[i - 8];

    /* LP64D uses eight argument registers followed by consecutive stack
     * slots. Preserve the full pointer-sized result for every service. */
    entry_frame = get_syscall_frame( data );
    TRACE( "RV64-SVC enter id=%04x argc=%u frame=%p a0=%#lx a1=%#lx\n", id, argc, entry_frame,
           (unsigned long)argv[0], (unsigned long)argv[1] );
    if (table_id || !riscv64_call_typed_service( (ULONG_PTR)service, argc, argv, &result ))
        result = service( argv[0], argv[1], argv[2], argv[3],
                          argv[4], argv[5], argv[6], argv[7],
                          argv[8], argv[9], argv[10], argv[11],
                          argv[12], argv[13], argv[14], argv[15],
                          argv[16], argv[17], argv[18], argv[19] );
    TRACE( "RV64-SVC leave id=%04x result=%#lx frame=%p active=%p\n", id, (unsigned long)result,
           entry_frame, get_syscall_frame( data ) );
    if (entry_frame && entry_frame == get_syscall_frame( data ))
    {
        BOOL restore_integer = !!(entry_frame->restore_flags & (CONTEXT_INTEGER & ~CONTEXT_RISCV64));

        TRACE( "RV64-RETURN id=%04x frame=%p original_a0=%#lx service_result=%#lx saved_a0=%#lx flags=%#x mode=%s selected_a0=%#lx\n",
               id, entry_frame, (unsigned long)argv[0], (unsigned long)result,
               (unsigned long)entry_frame->x[10], entry_frame->restore_flags,
               restore_integer ? "integer-context" : "service-result",
               (unsigned long)(restore_integer ? entry_frame->x[10] : result) );
    }
    return result;
}

/* a0 points to 32 double registers followed by the floating-point CSR. */
__ASM_GLOBAL_FUNC( riscv64_save_fpu,
                   "fsd f0, 0(a0)\n\t"
                   "fsd f1, 8(a0)\n\t"
                   "fsd f2, 16(a0)\n\t"
                   "fsd f3, 24(a0)\n\t"
                   "fsd f4, 32(a0)\n\t"
                   "fsd f5, 40(a0)\n\t"
                   "fsd f6, 48(a0)\n\t"
                   "fsd f7, 56(a0)\n\t"
                   "fsd f8, 64(a0)\n\t"
                   "fsd f9, 72(a0)\n\t"
                   "fsd f10, 80(a0)\n\t"
                   "fsd f11, 88(a0)\n\t"
                   "fsd f12, 96(a0)\n\t"
                   "fsd f13, 104(a0)\n\t"
                   "fsd f14, 112(a0)\n\t"
                   "fsd f15, 120(a0)\n\t"
                   "fsd f16, 128(a0)\n\t"
                   "fsd f17, 136(a0)\n\t"
                   "fsd f18, 144(a0)\n\t"
                   "fsd f19, 152(a0)\n\t"
                   "fsd f20, 160(a0)\n\t"
                   "fsd f21, 168(a0)\n\t"
                   "fsd f22, 176(a0)\n\t"
                   "fsd f23, 184(a0)\n\t"
                   "fsd f24, 192(a0)\n\t"
                   "fsd f25, 200(a0)\n\t"
                   "fsd f26, 208(a0)\n\t"
                   "fsd f27, 216(a0)\n\t"
                   "fsd f28, 224(a0)\n\t"
                   "fsd f29, 232(a0)\n\t"
                   "fsd f30, 240(a0)\n\t"
                   "fsd f31, 248(a0)\n\t"
                   "frcsr t0\n\t"
                   "sd t0, 256(a0)\n\t"
                   "ret" )

/* The Windows stub tail-jumps here with t2 = NT service id, ra = caller.
 * Save arguments on the original stack before using the C ABI to locate
 * the per-thread syscall frame.  The syscall frame is at the high end of
 * Wine's Unix kernel stack; C calls grow downwards from it. */
__ASM_GLOBAL_FUNC( __wine_syscall_dispatcher,
                   "addi sp, sp, -368\n\t"
                   "sd ra, 0(sp)\n\t"
                   "sd s0, 8(sp)\n\t"
                   "sd s1, 16(sp)\n\t"
                   "sd a0, 24(sp)\n\t"
                   "sd a1, 32(sp)\n\t"
                   "sd a2, 40(sp)\n\t"
                   "sd a3, 48(sp)\n\t"
                   "sd a4, 56(sp)\n\t"
                   "sd a5, 64(sp)\n\t"
                   "sd a6, 72(sp)\n\t"
                   "sd t2, 80(sp)\n\t" /* syscall id */
                   "sd a7, 88(sp)\n\t" /* eighth argument */
                   "addi a0, sp, 96\n\t"
                   "call " __ASM_NAME("riscv64_save_fpu") "\n\t"
                   "mv a0, sp\n\t"
                   "call " __ASM_NAME("riscv64_prepare_syscall") "\n\t"
                   "beqz a0, 2f\n\t"
                   "mv t0, a0\n\t"        /* frame */
                   "addi t1, sp, 96\n\t"
                   "addi t2, t0, 280\n\t"
                   "li a3, 33\n\t"
                   "3: ld a4, 0(t1)\n\t"
                   "sd a4, 0(t2)\n\t"
                   "addi t1, t1, 8\n\t"
                   "addi t2, t2, 8\n\t"
                   "addi a3, a3, -1\n\t"
                   "bnez a3, 3b\n\t"
                   "sd gp, 24(t0)\n\t"
                   "sd tp, 32(t0)\n\t"
                   "ld t1, 80(sp)\n\t"    /* service id */
                   "sw t1, 568(t0)\n\t"
                   "sw zero, 544(t0)\n\t" /* clear stale restore flags */
                   "ld t1, 0(sp)\n\t"     /* return address */
                   "sd t1, 8(t0)\n\t"    /* x1 mirrors ra */
                   "sd t1, 272(t0)\n\t"
                   "sd t1, 256(t0)\n\t"
                   "addi t1, sp, 368\n\t"
                   "sd t1, 16(t0)\n\t"   /* x2 mirrors sp */
                   "sd t1, 264(t0)\n\t"
                   "ld t1, 8(sp)\n\t"
                   "sd t1, 64(t0)\n\t"
                   "ld t1, 16(sp)\n\t"
                   "sd t1, 72(t0)\n\t"
                   "sd s2, 144(t0)\n\t"
                   "sd s3, 152(t0)\n\t"
                   "sd s4, 160(t0)\n\t"
                   "sd s5, 168(t0)\n\t"
                   "sd s6, 176(t0)\n\t"
                   "sd s7, 184(t0)\n\t"
                   "sd s8, 192(t0)\n\t"
                   "sd s9, 200(t0)\n\t"
                   "sd s10, 208(t0)\n\t"
                   "sd s11, 216(t0)\n\t"
                   "ld t1, 24(sp)\n\t"
                   "sd t1, 80(t0)\n\t"
                   "ld t1, 32(sp)\n\t"
                   "sd t1, 88(t0)\n\t"
                   "ld t1, 40(sp)\n\t"
                   "sd t1, 96(t0)\n\t"
                   "ld t1, 48(sp)\n\t"
                   "sd t1, 104(t0)\n\t"
                   "ld t1, 56(sp)\n\t"
                   "sd t1, 112(t0)\n\t"
                   "ld t1, 64(sp)\n\t"
                   "sd t1, 120(t0)\n\t"
                   "ld t1, 72(sp)\n\t"
                   "sd t1, 128(t0)\n\t"
                   "ld t1, 88(sp)\n\t"
                   "sd t1, 136(t0)\n\t"
                   "mv sp, t0\n\t"
                   "lw a0, 568(sp)\n\t"
                   "addi a1, sp, 80\n\t"
                   "ld a2, 264(sp)\n\t" /* original Windows stack args */
                   "call " __ASM_NAME("riscv64_dispatch_syscall") "\n\t"
                   /* Honor context requests even when the service returns a
                    * nonzero status (for example, an interrupted wait). */
                   "lw t1, 544(sp)\n\t"
                   "andi t1, t1, 7\n\t"
                   "beqz t1, 1f\n\t"
                   "lw t1, 544(sp)\n\t"
                   "andi t1, t1, 2\n\t"
                   "bnez t1, 5f\n\t"
                   "sd a0, 80(sp)\n\t"
                   "5:\n\t"
                   "mv t0, sp\n\t"
                   "addi sp, sp, -16\n\t"
                   "sd t0, 0(sp)\n\t"
                   "mv a1, a0\n\t" /* raw service result, before context restoration */
                   "mv a0, t0\n\t"
                   "call " __ASM_NAME("riscv64_finish_syscall") "\n\t"
                   "ld a0, 0(sp)\n\t"
                   "la t1, " __ASM_NAME("__wine_syscall_dispatcher_return") "\n\t"
                   "jr t1\n\t"
                   "1:\t mv t0, sp\n\t"
                   "addi sp, sp, -16\n\t"
                   "sd a0, 0(sp)\n\t"
                   "mv a1, a0\n\t" /* raw service result, before context restoration */
                   "mv a0, t0\n\t"
                   "call " __ASM_NAME("riscv64_finish_syscall") "\n\t"
                   "ld a0, 0(sp)\n\t"
                   "addi sp, sp, 16\n\t"
                   "mv t0, sp\n\t"
                   "li t2, 0\n\t"
                   "ld t1, 64(t0)\n\t"
                   "beq s0, t1, 8f\n\t"
                   "li t3, 1\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 72(t0)\n\t"
                   "beq s1, t1, 8f\n\t"
                   "li t3, 2\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 144(t0)\n\t"
                   "beq s2, t1, 8f\n\t"
                   "li t3, 4\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 152(t0)\n\t"
                   "beq s3, t1, 8f\n\t"
                   "li t3, 8\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 160(t0)\n\t"
                   "beq s4, t1, 8f\n\t"
                   "li t3, 16\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 168(t0)\n\t"
                   "beq s5, t1, 8f\n\t"
                   "li t3, 32\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 176(t0)\n\t"
                   "beq s6, t1, 8f\n\t"
                   "li t3, 64\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 184(t0)\n\t"
                   "beq s7, t1, 8f\n\t"
                   "li t3, 128\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 192(t0)\n\t"
                   "beq s8, t1, 8f\n\t"
                   "li t3, 256\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 200(t0)\n\t"
                   "beq s9, t1, 8f\n\t"
                   "li t3, 512\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 208(t0)\n\t"
                   "beq s10, t1, 8f\n\t"
                   "li t3, 1024\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 216(t0)\n\t"
                   "beq s11, t1, 8f\n\t"
                   "li t3, 2048\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 344(t0)\n\t"
                   "fmv.x.d t3, f8\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 4096\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 352(t0)\n\t"
                   "fmv.x.d t3, f9\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 8192\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 424(t0)\n\t"
                   "fmv.x.d t3, f18\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 16384\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 432(t0)\n\t"
                   "fmv.x.d t3, f19\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 32768\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 440(t0)\n\t"
                   "fmv.x.d t3, f20\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 65536\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 448(t0)\n\t"
                   "fmv.x.d t3, f21\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 131072\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 456(t0)\n\t"
                   "fmv.x.d t3, f22\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 262144\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 464(t0)\n\t"
                   "fmv.x.d t3, f23\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 524288\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 472(t0)\n\t"
                   "fmv.x.d t3, f24\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 1048576\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 480(t0)\n\t"
                   "fmv.x.d t3, f25\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 2097152\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 488(t0)\n\t"
                   "fmv.x.d t3, f26\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 4194304\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 496(t0)\n\t"
                   "fmv.x.d t3, f27\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 8388608\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 24(t0)\n\t"
                   "beq gp, t1, 8f\n\t"
                   "li t3, 16777216\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 32(t0)\n\t"
                   "beq tp, t1, 8f\n\t"
                   "li t3, 33554432\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld gp, 24(t0)\n\t"
                   "ld tp, 32(t0)\n\t"
                   "ld t1, 264(t0)\n\t"
                   "andi t1, t1, 15\n\t"
                   "beqz t1, 8f\n\t"
                   "li t3, 67108864\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 272(t0)\n\t"
                   "beqz t1, 7f\n\t"
                   "andi t1, t1, 1\n\t"
                   "beqz t1, 8f\n\t"
                   "7: li t3, 134217728\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "beqz t2, 9f\n\t"
                   "addi sp, sp, -16\n\t"
                   "sd a0, 0(sp)\n\t"
                   "mv a0, t0\n\t"
                   "mv a1, t2\n\t"
                   "call " __ASM_NAME("riscv64_report_syscall_nonvolatiles") "\n\t"
                   "ld a0, 0(sp)\n\t"
                   "addi sp, sp, 16\n\t"
                   "9:\n\t"
                   "mv t0, sp\n\t"
                   "ld s0, 64(t0)\n\t"
                   "ld s1, 72(t0)\n\t"
                   "ld s2, 144(t0)\n\t"
                   "ld s3, 152(t0)\n\t"
                   "ld s4, 160(t0)\n\t"
                   "ld s5, 168(t0)\n\t"
                   "ld s6, 176(t0)\n\t"
                   "ld s7, 184(t0)\n\t"
                   "ld s8, 192(t0)\n\t"
                   "ld s9, 200(t0)\n\t"
                   "ld s10, 208(t0)\n\t"
                   "ld s11, 216(t0)\n\t"
                   "fld f8, 344(t0)\n\t"
                   "fld f9, 352(t0)\n\t"
                   "fld f18, 424(t0)\n\t"
                   "fld f19, 432(t0)\n\t"
                   "fld f20, 440(t0)\n\t"
                   "fld f21, 448(t0)\n\t"
                   "fld f22, 456(t0)\n\t"
                   "fld f23, 464(t0)\n\t"
                   "fld f24, 472(t0)\n\t"
                   "fld f25, 480(t0)\n\t"
                   "fld f26, 488(t0)\n\t"
                   "fld f27, 496(t0)\n\t"
                   "ld t1, 536(t0)\n\t"
                   "fscsr t1\n\t"
                   "ld gp, 24(t0)\n\t"
                   "ld tp, 32(t0)\n\t"
                   "ld ra, 272(t0)\n\t"
                   "ld sp, 264(t0)\n\t"
                   "ret\n"
                   "2:\tld ra, 0(sp)\n\t"
                   "ld s0, 8(sp)\n\t"
                   "ld s1, 16(sp)\n\t"
                   "fld f8, 160(sp)\n\t"
                   "fld f9, 168(sp)\n\t"
                   "fld f18, 240(sp)\n\t"
                   "fld f19, 248(sp)\n\t"
                   "fld f20, 256(sp)\n\t"
                   "fld f21, 264(sp)\n\t"
                   "fld f22, 272(sp)\n\t"
                   "fld f23, 280(sp)\n\t"
                   "fld f24, 288(sp)\n\t"
                   "fld f25, 296(sp)\n\t"
                   "fld f26, 304(sp)\n\t"
                   "fld f27, 312(sp)\n\t"
                   "ld t1, 352(sp)\n\t"
                   "fscsr t1\n\t"
                   "addi sp, sp, 368\n\t"
                   "li a0, 0xc000001c\n\t" /* STATUS_INVALID_SYSTEM_SERVICE */
                   "ret" )

/* Called only after the assembly boundary detects a nonvolatile mismatch.
 * The checker itself must never snapshot registers in a C stack frame. */
static void __attribute__((used,noinline)) riscv64_report_syscall_nonvolatiles(
    struct syscall_frame *frame, ULONG mask )
{
    static unsigned int reports;
    if (reports++ < 32)
        ERR( "RV64-ABI syscall=%#x frame=%p nonvolatile mismatch mask=%#lx (0..11=s0..s11, 12..23=fs0..fs11, 24=gp, 25=tp, 26=sp, 27=ra)\n",
             frame->syscall_id, frame, (unsigned long)mask );
}

/* The top-of-kernel-stack frame belongs to the thread.  Nested entries
 * allocate a temporary frame below the interrupted Unix stack pointer,
 * leaving the outer frame and its live C stack untouched.  The entry
 * assembly saves its arguments before calling this helper. */
static struct syscall_frame *__attribute__((used)) riscv64_prepare_syscall( void *entry_sp )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame, *nested;
    ULONG_PTR sp = (ULONG_PTR)entry_sp;
    ULONG_PTR stack_base, stack_end, frame_addr;

    if (!data || !data->teb) return NULL;
    frame = get_syscall_frame( data );
    if (!frame) return NULL;

    stack_base = (ULONG_PTR)get_kernel_stack( data );
    stack_end = stack_base + kernel_stack_size;
    if ((ULONG_PTR)frame < stack_base ||
        (ULONG_PTR)frame > stack_end ||
        stack_end - (ULONG_PTR)frame < sizeof(*frame) ||
        ((ULONG_PTR)frame & 15))
    {
        ERR( "RV64-FRAME invalid active frame=%p stack=[%p,%p)\n",
             frame, (void *)stack_base, (void *)stack_end );
        return NULL;
    }
    if (sp < stack_base || sp >= stack_end)
    {
        /* A callback on a different stack cannot be nested safely without
         * tracking the suspended Unix SP.  In particular, do not reuse the
         * base frame while an outer Unix transition is still active. */
        if (frame->prev_frame && !frame->syscall_cfa)
        {
            WARN( "rejecting cross-stack RISC-V64 callback at %p (active frame %p)\n",
                  entry_sp, frame );
            return NULL;
        }
        /* The root frame is reusable only when no nested frame owns the
         * syscall-frame pointer.  Do not modify its linkage on entry. */
        if (riscv64_transition_diag_enabled())
            WARN( "RV64-FRAME prepare ROOT tid=%lu entry_sp=%p frame=%p prev=%p cfa=%p target_sp=%p\n",
                  (unsigned long)syscall( 178 ), entry_sp, frame, frame->prev_frame,
                  frame->syscall_cfa, (void *)(ULONG_PTR)frame->sp );
        return frame;
    }

    /* Keep room for the C helper and a guard against kernel-stack exhaustion.
     * All RISC-V LP64 stack pointers and frame allocations are 16-aligned. */
    /* Reserve a scratch gap for this C helper and its callees; placing the
     * frame immediately below entry_sp would overwrite the helper's own
     * stack while memset() initializes the nested frame. */
    if (sp < stack_base + 8192 + 2048 + sizeof(*nested)) return NULL;
    frame_addr = (sp - 2048 - sizeof(*nested)) & ~(ULONG_PTR)15;
    nested = (struct syscall_frame *)frame_addr;
    if (frame_addr < stack_base + 8192 ||
        frame_addr + sizeof(*nested) > sp - 2048 ||
        (frame_addr < (ULONG_PTR)frame + sizeof(*frame) &&
         frame_addr + sizeof(*nested) > (ULONG_PTR)frame))
    {
        ERR( "RV64-FRAME overlap or guard failure nested=%p active=%p entry_sp=%p\n",
             nested, frame, entry_sp );
        return NULL;
    }
    memset( nested, 0, sizeof(*nested) );
    nested->prev_frame = frame;
    get_teb_data( data )->syscall_frame = nested;
    if (riscv64_transition_diag_enabled())
        WARN( "RV64-FRAME prepare NESTED tid=%lu entry_sp=%p frame=%p prev=%p cfa=%p\n",
              (unsigned long)syscall( 178 ), entry_sp, nested, frame, nested->syscall_cfa );
    return nested;
}

/* Called while sp still points to the completed frame.  The caller must
 * preserve the service return value across this C call. */
static void __attribute__((used)) riscv64_finish_syscall( struct syscall_frame *frame, ULONG_PTR result )
{
    struct thread_data *data = get_thread_data();

    if (!data || !data->teb || !frame) return;
    TRACE( "RV64-SVC finish frame=%p active=%p result=%#lx flags=%#x saved_a0=%#lx\n",
           frame, get_syscall_frame( data ), (unsigned long)result, frame->restore_flags,
           (unsigned long)frame->x[10] );
    TRACE( "RV64-RETURN finish frame=%p path=%s selected_a0=%#lx\n", frame,
           frame->restore_flags & (CONTEXT_INTEGER & ~CONTEXT_RISCV64) ? "integer-context" :
           frame->restore_flags & (CONTEXT_FULL & ~CONTEXT_RISCV64) ? "control-continuation" : "normal-return",
           (unsigned long)(frame->restore_flags & (CONTEXT_INTEGER & ~CONTEXT_RISCV64) ? frame->x[10] : result) );
    if (get_syscall_frame( data ) != frame)
    {
        ERR( "RV64-FRAME finish ownership mismatch completed=%p active=%p\n",
             frame, get_syscall_frame( data ) );
        /* Never install a stale previous-frame pointer over another
         * active transition.  Leave the chain intact for diagnosis. */
        return;
    }
    if (frame->prev_frame && !frame->syscall_cfa)
    {
        ULONG_PTR base = (ULONG_PTR)get_kernel_stack( data );
        ULONG_PTR end = base + kernel_stack_size;
        ULONG_PTR prev = (ULONG_PTR)frame->prev_frame;
        if (prev < base || prev > end || end - prev < sizeof(*frame) || (prev & 15))
        {
            ERR( "RV64-FRAME invalid previous=%p completed=%p\n", frame->prev_frame, frame );
            return;
        }
        get_teb_data( data )->syscall_frame = frame->prev_frame;
        if (riscv64_transition_diag_enabled())
            WARN( "RV64-FRAME finish POP tid=%lu frame=%p restored=%p\n",
                  (unsigned long)syscall( 178 ), frame, frame->prev_frame );
    }
    else if (riscv64_transition_diag_enabled())
        WARN( "RV64-FRAME finish RETAIN tid=%lu frame=%p prev=%p cfa=%p\n",
              (unsigned long)syscall( 178 ), frame, frame->prev_frame, frame->syscall_cfa );
}

/* Called after the Unix callback returns, before the saved callee-saved
 * registers are restored.  Both Windows and Unix code use the same RV64
 * integer and floating-point callee-saved register convention. */
static void __attribute__((used,noinline))
riscv64_report_unix_nonvolatiles( struct syscall_frame *frame, ULONG mask )
{
    static unsigned int reports;
    if (__atomic_fetch_add( &reports, 1, __ATOMIC_RELAXED ) < 32)
        ERR( "RV64-ABI Unix-call frame=%p mismatch mask=%#lx (0..11=s0..s11, 12..23=fs0..fs11, 24=gp, 25=tp, 26=sp, 27=ra)\n",
             frame, (unsigned long)mask );
}

/* Unix-call entry: a0 = function table, a1 = function index,
 * a2 = argument block.  The entry runs on the Windows stack and the
 * selected Unix function must execute on Wine's kernel stack.
 *
 * This first implementation supports the normal (non-nested) call path.
 * Context-changing callbacks and signal unwinding still need integration.
 */
static ULONG_PTR __attribute__((used)) riscv64_dispatch_unix_call( const ULONG_PTR *table,
                                                                    ULONG index, void *args )
 {
    typedef ULONG_PTR (*unix_call_t)(void *);
    unix_call_t func;

    if (!table) return STATUS_INVALID_PARAMETER;
    func = (unix_call_t)table[index];
    if (!func) return STATUS_INVALID_PARAMETER;
    return func( args );
}

__ASM_GLOBAL_FUNC( __wine_unix_call_dispatcher,
                   "addi sp, sp, -400\n\t"
                   "sd ra, 0(sp)\n\t"
                   "sd s0, 8(sp)\n\t"
                   "sd s1, 16(sp)\n\t"
                   "sd a0, 24(sp)\n\t"
                   "sd a1, 32(sp)\n\t"
                   "sd a2, 40(sp)\n\t"
                   "sd s2, 48(sp)\n\t"
                   "sd s3, 56(sp)\n\t"
                   "sd s4, 64(sp)\n\t"
                   "sd s5, 72(sp)\n\t"
                   "sd s6, 80(sp)\n\t"
                   "sd s7, 88(sp)\n\t"
                   "sd s8, 96(sp)\n\t"
                   "sd s9, 104(sp)\n\t"
                   "sd s10, 112(sp)\n\t"
                   "sd s11, 120(sp)\n\t"
                   "addi a0, sp, 128\n\t"
                   "call " __ASM_NAME("riscv64_save_fpu") "\n\t"
                   "mv a0, sp\n\t"
                   "call " __ASM_NAME("riscv64_prepare_syscall") "\n\t"
                   "beqz a0, 1f\n\t"
                   "mv t0, a0\n\t"
                   "addi t1, sp, 128\n\t"
                   "addi t2, t0, 280\n\t"
                   "li a3, 33\n\t"
                   "3: ld a4, 0(t1)\n\t"
                   "sd a4, 0(t2)\n\t"
                   "addi t1, t1, 8\n\t"
                   "addi t2, t2, 8\n\t"
                   "addi a3, a3, -1\n\t"
                   "bnez a3, 3b\n\t"
                   "sd gp, 24(t0)\n\t"
                   "sd tp, 32(t0)\n\t"
                   /* Keep Unix-call frame bookkeeping consistent with the
                    * NT syscall entry path.  The same frame is reused for
                    * successive non-nested transitions; without clearing
                    * restore_flags a previous NtContinue can leave a stale
                    * context request behind. */
                   "sw zero, 544(t0)\n\t"
                   "ld t1, 0(sp)\n\t"
                   "sd t1, 8(t0)\n\t"    /* x1 mirrors ra */
                   "sd t1, 272(t0)\n\t"
                   "sd t1, 256(t0)\n\t"
                   "addi t1, sp, 400\n\t"
                   "sd t1, 16(t0)\n\t"   /* x2 mirrors sp */
                   "sd t1, 264(t0)\n\t"
                   "ld t1, 8(sp)\n\t"
                   "sd t1, 64(t0)\n\t"
                   "ld t1, 16(sp)\n\t"
                   "sd t1, 72(t0)\n\t"
                   "ld t1, 48(sp)\n\t"
                   "sd t1, 144(t0)\n\t"
                   "ld t1, 56(sp)\n\t"
                   "sd t1, 152(t0)\n\t"
                   "ld t1, 64(sp)\n\t"
                   "sd t1, 160(t0)\n\t"
                   "ld t1, 72(sp)\n\t"
                   "sd t1, 168(t0)\n\t"
                   "ld t1, 80(sp)\n\t"
                   "sd t1, 176(t0)\n\t"
                   "ld t1, 88(sp)\n\t"
                   "sd t1, 184(t0)\n\t"
                   "ld t1, 96(sp)\n\t"
                   "sd t1, 192(t0)\n\t"
                   "ld t1, 104(sp)\n\t"
                   "sd t1, 200(t0)\n\t"
                   "ld t1, 112(sp)\n\t"
                   "sd t1, 208(t0)\n\t"
                   "ld t1, 120(sp)\n\t"
                   "sd t1, 216(t0)\n\t"
                   "ld a0, 24(sp)\n\t"
                   "ld a1, 32(sp)\n\t"
                   "ld a2, 40(sp)\n\t"
                   "mv sp, t0\n\t"
                   "call " __ASM_NAME("riscv64_dispatch_unix_call") "\n\t"
                   "lw t1, 544(sp)\n\t"
                   "andi t1, t1, 7\n\t"
                   "beqz t1, 4f\n\t"
                   "lw t1, 544(sp)\n\t"
                   "andi t1, t1, 2\n\t"
                   "bnez t1, 5f\n\t"
                   "sd a0, 80(sp)\n\t"
                   "5:\n\t"
                   "mv t0, sp\n\t"
                   "addi sp, sp, -16\n\t"
                   "sd t0, 0(sp)\n\t"
                   "mv a1, a0\n\t" /* raw service result, before context restoration */
                   "mv a0, t0\n\t"
                   "call " __ASM_NAME("riscv64_finish_syscall") "\n\t"
                   "ld a0, 0(sp)\n\t"
                   "la t1, " __ASM_NAME("__wine_syscall_dispatcher_return") "\n\t"
                   "jr t1\n\t"
                   "4:\n\t"
                   "mv t0, sp\n\t"
                   "addi sp, sp, -16\n\t"
                   "sd a0, 0(sp)\n\t"
                   "mv a1, a0\n\t" /* raw service result, before context restoration */
                   "mv a0, t0\n\t"
                   "call " __ASM_NAME("riscv64_finish_syscall") "\n\t"
                   "ld a0, 0(sp)\n\t"
                   "addi sp, sp, 16\n\t"
                   "mv t0, sp\n\t"
                   "li t2, 0\n\t"
                   "ld t1, 64(t0)\n\t"
                   "beq s0, t1, 8f\n\t"
                   "li t3, 1\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 72(t0)\n\t"
                   "beq s1, t1, 8f\n\t"
                   "li t3, 2\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 144(t0)\n\t"
                   "beq s2, t1, 8f\n\t"
                   "li t3, 4\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 152(t0)\n\t"
                   "beq s3, t1, 8f\n\t"
                   "li t3, 8\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 160(t0)\n\t"
                   "beq s4, t1, 8f\n\t"
                   "li t3, 16\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 168(t0)\n\t"
                   "beq s5, t1, 8f\n\t"
                   "li t3, 32\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 176(t0)\n\t"
                   "beq s6, t1, 8f\n\t"
                   "li t3, 64\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 184(t0)\n\t"
                   "beq s7, t1, 8f\n\t"
                   "li t3, 128\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 192(t0)\n\t"
                   "beq s8, t1, 8f\n\t"
                   "li t3, 256\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 200(t0)\n\t"
                   "beq s9, t1, 8f\n\t"
                   "li t3, 512\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 208(t0)\n\t"
                   "beq s10, t1, 8f\n\t"
                   "li t3, 1024\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 216(t0)\n\t"
                   "beq s11, t1, 8f\n\t"
                   "li t3, 2048\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 344(t0)\n\t"
                   "fmv.x.d t3, f8\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 4096\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 352(t0)\n\t"
                   "fmv.x.d t3, f9\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 8192\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 424(t0)\n\t"
                   "fmv.x.d t3, f18\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 16384\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 432(t0)\n\t"
                   "fmv.x.d t3, f19\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 32768\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 440(t0)\n\t"
                   "fmv.x.d t3, f20\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 65536\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 448(t0)\n\t"
                   "fmv.x.d t3, f21\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 131072\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 456(t0)\n\t"
                   "fmv.x.d t3, f22\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 262144\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 464(t0)\n\t"
                   "fmv.x.d t3, f23\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 524288\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 472(t0)\n\t"
                   "fmv.x.d t3, f24\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 1048576\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 480(t0)\n\t"
                   "fmv.x.d t3, f25\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 2097152\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 488(t0)\n\t"
                   "fmv.x.d t3, f26\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 4194304\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 496(t0)\n\t"
                   "fmv.x.d t3, f27\n\t"
                   "beq t3, t1, 8f\n\t"
                   "li t3, 8388608\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 24(t0)\n\t"
                   "beq gp, t1, 8f\n\t"
                   "li t3, 16777216\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 32(t0)\n\t"
                   "beq tp, t1, 8f\n\t"
                   "li t3, 33554432\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld gp, 24(t0)\n\t"
                   "ld tp, 32(t0)\n\t"
                   "ld t1, 264(t0)\n\t"
                   "andi t1, t1, 15\n\t"
                   "beqz t1, 8f\n\t"
                   "li t3, 67108864\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "ld t1, 272(t0)\n\t"
                   "beqz t1, 7f\n\t"
                   "andi t1, t1, 1\n\t"
                   "beqz t1, 8f\n\t"
                   "7: li t3, 134217728\n\t"
                   "or t2, t2, t3\n\t"
                   "8:\n\t"
                   "beqz t2, 9f\n\t"
                   "addi sp, sp, -16\n\t"
                   "sd a0, 0(sp)\n\t"
                   "mv a0, t0\n\t"
                   "mv a1, t2\n\t"
                   "call " __ASM_NAME("riscv64_report_unix_nonvolatiles") "\n\t"
                   "ld a0, 0(sp)\n\t"
                   "addi sp, sp, 16\n\t"
                   "9:\n\t"
                   "mv t0, sp\n\t"
                   "ld s0, 64(t0)\n\t"
                   "ld s1, 72(t0)\n\t"
                   "ld s2, 144(t0)\n\t"
                   "ld s3, 152(t0)\n\t"
                   "ld s4, 160(t0)\n\t"
                   "ld s5, 168(t0)\n\t"
                   "ld s6, 176(t0)\n\t"
                   "ld s7, 184(t0)\n\t"
                   "ld s8, 192(t0)\n\t"
                   "ld s9, 200(t0)\n\t"
                   "ld s10, 208(t0)\n\t"
                   "ld s11, 216(t0)\n\t"
                   "fld f8, 344(t0)\n\t"
                   "fld f9, 352(t0)\n\t"
                   "fld f18, 424(t0)\n\t"
                   "fld f19, 432(t0)\n\t"
                   "fld f20, 440(t0)\n\t"
                   "fld f21, 448(t0)\n\t"
                   "fld f22, 456(t0)\n\t"
                   "fld f23, 464(t0)\n\t"
                   "fld f24, 472(t0)\n\t"
                   "fld f25, 480(t0)\n\t"
                   "fld f26, 488(t0)\n\t"
                   "fld f27, 496(t0)\n\t"
                   "ld t1, 536(t0)\n\t"
                   "fscsr t1\n\t"
                   "ld gp, 24(t0)\n\t"
                   "ld tp, 32(t0)\n\t"
                   "ld ra, 272(t0)\n\t"
                   "ld sp, 264(t0)\n\t"
                   "ret\n"
                   "1:\tld ra, 0(sp)\n\t"
                   "ld s0, 8(sp)\n\t"
                   "ld s1, 16(sp)\n\t"
                   "ld s2, 48(sp)\n\t"
                   "ld s3, 56(sp)\n\t"
                   "ld s4, 64(sp)\n\t"
                   "ld s5, 72(sp)\n\t"
                   "ld s6, 80(sp)\n\t"
                   "ld s7, 88(sp)\n\t"
                   "ld s8, 96(sp)\n\t"
                   "ld s9, 104(sp)\n\t"
                   "ld s10, 112(sp)\n\t"
                   "ld s11, 120(sp)\n\t"
                   "fld f8, 192(sp)\n\t"
                   "fld f9, 200(sp)\n\t"
                   "fld f18, 272(sp)\n\t"
                   "fld f19, 280(sp)\n\t"
                   "fld f20, 288(sp)\n\t"
                   "fld f21, 296(sp)\n\t"
                   "fld f22, 304(sp)\n\t"
                   "fld f23, 312(sp)\n\t"
                   "fld f24, 320(sp)\n\t"
                   "fld f25, 328(sp)\n\t"
                   "fld f26, 336(sp)\n\t"
                   "fld f27, 344(sp)\n\t"
                   "ld t1, 384(sp)\n\t"
                   "fscsr t1\n\t"
                   "addi sp, sp, 400\n\t"
                   "li a0, 0xc000000d\n\t" /* STATUS_INVALID_PARAMETER */
                   "ret" )

/***********************************************************************
 *           unwind_builtin_dll
 *
 * Locate and evaluate the native ELF FDE for a Winelib call site.
 */
/* Virtual unwind a native RISC-V64 ELF frame using the common DWARF
 * instruction interpreter.  This does not mutate the live syscall stack. */
static NTSTATUS riscv64_dwarf_virtual_unwind( CONTEXT *context, DISPATCHER_CONTEXT *dispatch,
                                               const struct dwarf_fde *fde,
                                               const struct dwarf_eh_bases *bases )
{
    const struct dwarf_cie *cie;
    const unsigned char *ptr, *augmentation, *end;
    struct frame_info info;
    struct frame_state *saved_states;
    CONTEXT next = *context;
    ULONG_PTR length, code_end, old_pc = context->Pc, old_sp = context->Gpr.X[2];
    ULONG_PTR control_pc = old_pc - !!(context->ContextFlags & CONTEXT_UNWOUND_TO_CALL);
    unsigned char lsda_encoding = DW_EH_PE_omit;
    int has_z = 0, signal_frame = 0;

    memset( &info, 0, sizeof(info) );
    info.signal_frame = !(context->ContextFlags & CONTEXT_UNWOUND_TO_CALL);
    info.ip = (ULONG_PTR)bases->func;
    cie = (const struct dwarf_cie *)((const char *)&fde->cie_offset - fde->cie_offset);
    if (cie->version != 1 && cie->version != 3 && cie->version != 4)
        return STATUS_INVALID_DISPOSITION;
    ptr = cie->augmentation + strlen((const char *)cie->augmentation) + 1;
    if (cie->version == 4)
    {
        if (ptr[0] != sizeof(ULONG_PTR) || ptr[1]) return STATUS_INVALID_DISPOSITION;
        ptr += 2;
    }
    info.code_align = dwarf_get_uleb128( &ptr );
    info.data_align = dwarf_get_sleb128( &ptr );
    info.retaddr_reg = cie->version == 1 ? *ptr++ : dwarf_get_uleb128( &ptr );
    if (info.retaddr_reg != 1) return STATUS_INVALID_DISPOSITION;
    info.state.cfa_rule = RULE_CFA_OFFSET;

    end = NULL;
    for (augmentation = cie->augmentation; *augmentation; ++augmentation)
    {
        switch (*augmentation)
        {
        case 'z':
            length = dwarf_get_uleb128( &ptr );
            end = ptr + length;
            has_z = 1;
            break;
        case 'L': lsda_encoding = *ptr++; break;
        case 'P':
        {
            unsigned char encoding = *ptr++;
            /* This is a native DWARF personality, not a Windows SEH handler. */
            (void)dwarf_get_ptr( &ptr, encoding, bases );
            break;
        }
        case 'R': info.fde_encoding = *ptr++; break;
        case 'S': info.signal_frame = signal_frame = 1; break;
        default:
            WARN( "unknown RISC-V64 CIE augmentation '%c'\n", *augmentation );
            return STATUS_INVALID_DISPOSITION;
        }
    }
    if (end) ptr = end;
    end = (const unsigned char *)(&cie->length + 1) + cie->length;
    /* Keep the large DWARF remember-state stack off the exception stack. */
    if (!(saved_states = malloc( MAX_SAVED_STATES * sizeof(*saved_states) )))
        return STATUS_NO_MEMORY;
    info.state_stack = saved_states;
    execute_cfa_instructions( ptr, end, control_pc, &info, bases );

    ptr = (const unsigned char *)(fde + 1);
    info.ip = dwarf_get_ptr( &ptr, info.fde_encoding, bases );
    code_end = info.ip + dwarf_get_ptr( &ptr, info.fde_encoding & 0x0f, bases );
    if (control_pc < info.ip || control_pc >= code_end)
    {
        free( saved_states );
        return STATUS_INVALID_DISPOSITION;
    }
    end = NULL;
    if (has_z)
    {
        length = dwarf_get_uleb128( &ptr );
        end = ptr + length;
    }
    if (lsda_encoding != DW_EH_PE_omit)
        dispatch->HandlerData = (void *)dwarf_get_ptr( &ptr, lsda_encoding, bases );
    else dispatch->HandlerData = NULL;
    if (end) ptr = end;
    end = (const unsigned char *)(&fde->length + 1) + fde->length;
    execute_cfa_instructions( ptr, end, control_pc, &info, bases );

    TRACE( "RV64 DWARF CFA pc=%p control_pc=%p sp=%p ra=%p fp=%p cfa_reg=%u cfa_offset=%ld ra_rule=%u ra_offset=%lld\n",
           (void *)old_pc, (void *)control_pc, (void *)old_sp, (void *)(ULONG_PTR)context->Gpr.X[1],
           (void *)(ULONG_PTR)context->Gpr.X[8], info.state.cfa_reg,
           (long)info.state.cfa_offset, info.state.rules[1],
           (long long)info.state.regs[1] );
    TRACE( "RV64 DWARF FDE=[%p,%p) control=%p ra_rule=%u sp_rule=%u saved_ra=%p\n",
           (void *)(ULONG_PTR)info.ip, (void *)code_end, (void *)control_pc,
           info.state.rules[1], info.state.rules[2], (void *)(ULONG_PTR)context->Gpr.X[1] );
    free( saved_states );
    apply_frame_state( &next, &info.state, bases );
    TRACE( "RV64 DWARF RESULT old_pc=%p old_sp=%p old_ra=%p new_ra=%p new_sp=%p ra_rule=%u\n",
           (void *)old_pc, (void *)old_sp, (void *)(ULONG_PTR)context->Gpr.X[1],
           (void *)(ULONG_PTR)next.Gpr.X[1], (void *)(ULONG_PTR)next.Gpr.X[2],
           info.state.rules[1] );
    next.Pc = next.Gpr.X[1];
    next.Gpr.X[0] = 0;
    if (info.state.rules[info.retaddr_reg] == RULE_UNDEFINED) next.Pc = 0;
    if (!next.Gpr.X[2] || (next.Gpr.X[2] & 15) ||
        next.Gpr.X[2] < old_sp || (next.Gpr.X[2] == old_sp && next.Pc == old_pc))
    {
        WARN( "RV64 DWARF invalid caller pc=%p sp=%p ra=%p fp=%p from pc=%p sp=%p\n",
              (void *)(ULONG_PTR)next.Pc, (void *)(ULONG_PTR)next.Gpr.X[2],
              (void *)(ULONG_PTR)next.Gpr.X[1], (void *)(ULONG_PTR)next.Gpr.X[8],
              (void *)old_pc, (void *)old_sp );
        return STATUS_BAD_STACK;
    }
    if (signal_frame) next.ContextFlags &= ~CONTEXT_UNWOUND_TO_CALL;
    else next.ContextFlags |= CONTEXT_UNWOUND_TO_CALL;
    dispatch->LanguageHandler = NULL;
    dispatch->EstablisherFrame = old_sp;
    *context = next;
    TRACE( "RISC-V64 ELF unwind %p/%p -> %p/%p\n",
           (void *)old_pc, (void *)old_sp,
           (void *)(ULONG_PTR)context->Pc, (void *)(ULONG_PTR)context->Gpr.X[2] );
    return STATUS_SUCCESS;
}

NTSTATUS unwind_builtin_dll( void *args )
{
    struct unwind_builtin_dll_params *params = args;
    struct dwarf_eh_bases bases;
    const struct dwarf_fde *fde;
    ULONG_PTR control_pc;

    if (!params || !params->context || !params->dispatch)
        return STATUS_INVALID_PARAMETER;

    if (!params->context->Pc) return STATUS_UNSUCCESSFUL;
    control_pc = params->context->Pc -
                 !!(params->context->ContextFlags & CONTEXT_UNWOUND_TO_CALL);
    if (riscv64_transition_diag_enabled())
        WARN( "RV64-DWARF lookup pc=%p control_pc=%p sp=%p ra=%p s0=%p flags=%#x\n",
              (void *)(ULONG_PTR)params->context->Pc, (void *)control_pc,
              (void *)(ULONG_PTR)params->context->Gpr.X[2],
              (void *)(ULONG_PTR)params->context->Gpr.X[1],
              (void *)(ULONG_PTR)params->context->Gpr.X[8], params->context->ContextFlags );
    fde = _Unwind_Find_FDE( (void *)control_pc, &bases );
    if (!fde)
    {
        if (riscv64_transition_diag_enabled()) WARN( "RV64-DWARF no FDE for %p\n", (void *)control_pc );
        return STATUS_UNSUCCESSFUL;
    }
    {
        ULONG_PTR old_pc = params->context->Pc;
        ULONG_PTR old_sp = params->context->Gpr.X[2];
        ULONG_PTR old_ra = params->context->Gpr.X[1];
        ULONG_PTR old_s0 = params->context->Gpr.X[8];
        NTSTATUS status = riscv64_dwarf_virtual_unwind( params->context,
                                         (DISPATCHER_CONTEXT *)params->dispatch, fde, &bases );
        if (riscv64_transition_diag_enabled())
            WARN( "RV64-DWARF result status=%#lx fde=%p old_pc=%p new_pc=%p old_sp=%p new_sp=%p old_ra=%p new_ra=%p old_s0=%p new_s0=%p\n",
                  (unsigned long)status, fde, (void *)old_pc,
                  (void *)(ULONG_PTR)params->context->Pc, (void *)old_sp,
                  (void *)(ULONG_PTR)params->context->Gpr.X[2], (void *)old_ra,
                  (void *)(ULONG_PTR)params->context->Gpr.X[1], (void *)old_s0,
                  (void *)(ULONG_PTR)params->context->Gpr.X[8] );
        return status;
    }
}

void *get_native_context( CONTEXT *context )
{
    return context;
}


void *get_wow_context( CONTEXT *context )
{
    return NULL;
}


/* ARM64 and x86-64 use an architecture-specific stack switch here.  RV64
 * keeps the suspended host call in a fixed-size LP64D save area, with a
 * separate syscall frame for Windows-side re-entry.  Never use setjmp here:
 * its saved SP belongs to a different stack and it does not preserve the
 * complete callback lifecycle. */
struct riscv64_callback_stack
{
    void *args;
    ULONG len;
    ULONG id;
    ULONG64 ra;
    ULONG64 sp;
    ULONG64 pc;
    BYTE args_data[0];
};

#define RV64_CALLBACK_SAVE_SIZE 256
#define RV64_CALLBACK_FRAME_SIZE 768
/* Keep the assembly save/restore offsets tied to the host layout.
 * syscall_cfa points to host_save, not the allocation base. */
struct riscv64_callback_host_save
{
    ULONG64 s[12], fs[12], ra;
    void **ret_ptr;
    ULONG *ret_len;
    ULONG_PTR user_sp;
    void *dispatcher;
    ULONG64 padding[3];
};

C_ASSERT( sizeof(struct riscv64_callback_host_save) == RV64_CALLBACK_SAVE_SIZE );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE == 768 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + RV64_CALLBACK_SAVE_SIZE == 1024 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + offsetof(struct riscv64_callback_host_save, s) == 768 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + offsetof(struct riscv64_callback_host_save, fs) == 864 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + offsetof(struct riscv64_callback_host_save, ra) == 960 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + offsetof(struct riscv64_callback_host_save, ret_ptr) == 968 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + offsetof(struct riscv64_callback_host_save, ret_len) == 976 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + offsetof(struct riscv64_callback_host_save, user_sp) == 984 );
C_ASSERT( RV64_CALLBACK_FRAME_SIZE + offsetof(struct riscv64_callback_host_save, dispatcher) == 992 );
C_ASSERT( sizeof(struct syscall_frame) <= RV64_CALLBACK_FRAME_SIZE );
C_ASSERT( offsetof(struct riscv64_callback_stack, args_data) == 40 );

static void __attribute__((used)) riscv64_callback_enter( struct syscall_frame *callback,
                                                           void *host_save )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *previous = get_syscall_frame( data );

    memset( callback, 0, sizeof(*callback) );
    callback->prev_frame = previous;
    callback->syscall_cfa = host_save; /* Non-NULL marks a live callback. */
    get_teb_data( data )->syscall_frame = callback;
}

extern NTSTATUS riscv64_call_user_mode_callback( ULONG_PTR sp, void **ret_ptr,
                                                 ULONG *ret_len, void *dispatcher );
__ASM_GLOBAL_FUNC( riscv64_call_user_mode_callback,
                   "addi sp, sp, -1024\n\t"
                   "sd s0, 768(sp)\n\t"
                   "sd s1, 776(sp)\n\t"
                   "sd s2, 784(sp)\n\t"
                   "sd s3, 792(sp)\n\t"
                   "sd s4, 800(sp)\n\t"
                   "sd s5, 808(sp)\n\t"
                   "sd s6, 816(sp)\n\t"
                   "sd s7, 824(sp)\n\t"
                   "sd s8, 832(sp)\n\t"
                   "sd s9, 840(sp)\n\t"
                   "sd s10, 848(sp)\n\t"
                   "sd s11, 856(sp)\n\t"
                   "fsd fs0, 864(sp)\n\t"
                   "fsd fs1, 872(sp)\n\t"
                   "fsd fs2, 880(sp)\n\t"
                   "fsd fs3, 888(sp)\n\t"
                   "fsd fs4, 896(sp)\n\t"
                   "fsd fs5, 904(sp)\n\t"
                   "fsd fs6, 912(sp)\n\t"
                   "fsd fs7, 920(sp)\n\t"
                   "fsd fs8, 928(sp)\n\t"
                   "fsd fs9, 936(sp)\n\t"
                   "fsd fs10, 944(sp)\n\t"
                   "fsd fs11, 952(sp)\n\t"
                   "sd ra, 960(sp)\n\t"
                   "sd a1, 968(sp)\n\t" /* ret_ptr */
                   "sd a2, 976(sp)\n\t" /* ret_len */
                   "sd a0, 984(sp)\n\t" /* Windows stack */
                   "sd a3, 992(sp)\n\t" /* dispatcher */
                   "mv a0, sp\n\t"
                   "addi a1, sp, 768\n\t"
                   "call " __ASM_NAME("riscv64_callback_enter") "\n\t"
                   "ld t0, 984(sp)\n\t"
                   "ld t1, 992(sp)\n\t"
                   "mv sp, t0\n\t"
                   "jr t1\n\t" )

/* Called from NtCallbackReturn on the kernel stack.  This never returns to
 * the callback's syscall entry; it resumes the suspended Unix C caller. */
extern void DECLSPEC_NORETURN riscv64_user_mode_callback_return( void *ret_ptr,
                                                                 ULONG ret_len,
                                                                 NTSTATUS status,
                                                                 struct syscall_frame *frame );
__ASM_GLOBAL_FUNC( riscv64_user_mode_callback_return,
                   "ld t0, 560(a3)\n\t" /* frame->syscall_cfa points at host save area */
                   "addi t0, t0, -768\n\t" /* recover base of the 1024-byte allocation */
                   "mv sp, t0\n\t"
                   "ld t1, 968(sp)\n\t"
                   "sd a0, 0(t1)\n\t"
                   "ld t1, 976(sp)\n\t"
                   "sw a1, 0(t1)\n\t"
                   "mv a0, a2\n\t"
                   "ld s0, 768(sp)\n\t"
                   "ld s1, 776(sp)\n\t"
                   "ld s2, 784(sp)\n\t"
                   "ld s3, 792(sp)\n\t"
                   "ld s4, 800(sp)\n\t"
                   "ld s5, 808(sp)\n\t"
                   "ld s6, 816(sp)\n\t"
                   "ld s7, 824(sp)\n\t"
                   "ld s8, 832(sp)\n\t"
                   "ld s9, 840(sp)\n\t"
                   "ld s10, 848(sp)\n\t"
                   "ld s11, 856(sp)\n\t"
                   "fld fs0, 864(sp)\n\t"
                   "fld fs1, 872(sp)\n\t"
                   "fld fs2, 880(sp)\n\t"
                   "fld fs3, 888(sp)\n\t"
                   "fld fs4, 896(sp)\n\t"
                   "fld fs5, 904(sp)\n\t"
                   "fld fs6, 912(sp)\n\t"
                   "fld fs7, 920(sp)\n\t"
                   "fld fs8, 928(sp)\n\t"
                   "fld fs9, 936(sp)\n\t"
                   "fld fs10, 944(sp)\n\t"
                   "fld fs11, 952(sp)\n\t"
                   "ld ra, 960(sp)\n\t"
                   "addi sp, sp, 1024\n\t"
                   "ret\n\t" )

NTSTATUS DECLSPEC_EXPORT KeUserModeCallback( ULONG id, const void *args, ULONG len,
                                               void **ret_ptr, ULONG *ret_len )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame = data ? get_syscall_frame( data ) : NULL;
    struct riscv64_callback_stack *stack;
    ULONG_PTR sp, limit, base;
    SIZE_T bytes;

    if (!frame || !ret_ptr || !ret_len || (len && !args)) return STATUS_INVALID_PARAMETER;
    if (!pKiUserCallbackDispatcher) return STATUS_NOT_IMPLEMENTED;
    bytes = sizeof(*stack) + (SIZE_T)len;
    if (bytes < len || frame->sp < bytes + 16) return STATUS_STACK_OVERFLOW;
    sp = (frame->sp - bytes - 16) & ~(ULONG_PTR)15;
    limit = (ULONG_PTR)data->teb->Tib.StackLimit;
    base = (ULONG_PTR)data->teb->Tib.StackBase;
    if (sp < limit || sp >= base || frame->sp > base) return STATUS_STACK_OVERFLOW;
    if ((ULONG_PTR)get_kernel_stack( data ) + min_kernel_stack > (ULONG_PTR)&frame)
        return STATUS_STACK_OVERFLOW;

    stack = (struct riscv64_callback_stack *)sp;
    stack->args = stack->args_data;
    stack->len = len;
    stack->id = id;
    stack->ra = frame->ra;
    stack->sp = frame->sp;
    stack->pc = frame->pc;
    if (len) memcpy( stack->args_data, args, len );
    return riscv64_call_user_mode_callback( sp, ret_ptr, ret_len, pKiUserCallbackDispatcher );
}

NTSTATUS WINAPI NtCallbackReturn( void *ret_ptr, ULONG ret_len, NTSTATUS status )
{
    struct thread_data *data = get_thread_data();
    struct syscall_frame *frame = data ? get_syscall_frame( data ) : NULL;

    if (!frame || !frame->syscall_cfa || !frame->prev_frame)
        return STATUS_NO_CALLBACK_ACTIVE;
    get_teb_data( data )->syscall_frame = frame->prev_frame;
    riscv64_user_mode_callback_return( ret_ptr, ret_len, status, frame );
}

#endif /* defined(__riscv) && (__riscv_xlen == 64) */

