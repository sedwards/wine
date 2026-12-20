/*
 * Debugger RISC-V64 specific functions
 *
 * Copyright 2010-2013 André Hentschel
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "debugger.h"

#if defined(__riscv) && __riscv_xlen == 64

static BOOL rv_get_addr(HANDLE thread, const dbg_ctx_t *ctx, enum be_cpu_addr kind, ADDRESS64 *addr)
{
    switch (kind)
    {
    case be_cpu_addr_pc: return be_cpu_build_addr(thread, ctx, addr, 0, ctx->ctx.Pc);
    case be_cpu_addr_stack: return be_cpu_build_addr(thread, ctx, addr, 0, ctx->ctx.Gpr.X[2]);
    case be_cpu_addr_frame: return be_cpu_build_addr(thread, ctx, addr, 0, ctx->ctx.Gpr.X[8]);
    }
    return FALSE;
}

static BOOL rv_reg_info(int reg, enum be_cpu_addr *kind)
{
    switch (reg)
    {
    case 0x1080: *kind = be_cpu_addr_pc; return TRUE;
    case 0x1002: *kind = be_cpu_addr_stack; return TRUE;
    case 0x1008: *kind = be_cpu_addr_frame; return TRUE;
    }
    return FALSE;
}

static void rv_step(dbg_ctx_t *ctx, BOOL enable)
{
    if (enable) dbg_printf("RISC-V64 single stepping is not supported\n");
}

static void rv_print(HANDLE thread, const dbg_ctx_t *ctx, int all)
{
    unsigned i;
    dbg_printf("PC: %016I64x\n", ctx->ctx.Pc);
    for (i = 0; i < 32; i++)
        dbg_printf("x%-2u: %016I64x%s", i, ctx->ctx.Gpr.X[i], i % 4 == 3 ? "\n" : " ");
}

static void rv_segments(HANDLE thread, const dbg_ctx_t *ctx) {}
static struct dbg_internal_var rv_vars[] =
{
    {0x1000, "x0", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[0]), dbg_itype_unsigned_int64},
    {0x1001, "x1", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[1]), dbg_itype_unsigned_int64},
    {0x1002, "x2", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[2]), dbg_itype_unsigned_int64},
    {0x1003, "x3", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[3]), dbg_itype_unsigned_int64},
    {0x1004, "x4", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[4]), dbg_itype_unsigned_int64},
    {0x1005, "x5", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[5]), dbg_itype_unsigned_int64},
    {0x1006, "x6", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[6]), dbg_itype_unsigned_int64},
    {0x1007, "x7", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[7]), dbg_itype_unsigned_int64},
    {0x1008, "x8", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[8]), dbg_itype_unsigned_int64},
    {0x1009, "x9", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[9]), dbg_itype_unsigned_int64},
    {0x100a, "x10", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[10]), dbg_itype_unsigned_int64},
    {0x100b, "x11", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[11]), dbg_itype_unsigned_int64},
    {0x100c, "x12", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[12]), dbg_itype_unsigned_int64},
    {0x100d, "x13", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[13]), dbg_itype_unsigned_int64},
    {0x100e, "x14", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[14]), dbg_itype_unsigned_int64},
    {0x100f, "x15", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[15]), dbg_itype_unsigned_int64},
    {0x1010, "x16", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[16]), dbg_itype_unsigned_int64},
    {0x1011, "x17", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[17]), dbg_itype_unsigned_int64},
    {0x1012, "x18", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[18]), dbg_itype_unsigned_int64},
    {0x1013, "x19", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[19]), dbg_itype_unsigned_int64},
    {0x1014, "x20", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[20]), dbg_itype_unsigned_int64},
    {0x1015, "x21", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[21]), dbg_itype_unsigned_int64},
    {0x1016, "x22", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[22]), dbg_itype_unsigned_int64},
    {0x1017, "x23", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[23]), dbg_itype_unsigned_int64},
    {0x1018, "x24", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[24]), dbg_itype_unsigned_int64},
    {0x1019, "x25", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[25]), dbg_itype_unsigned_int64},
    {0x101a, "x26", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[26]), dbg_itype_unsigned_int64},
    {0x101b, "x27", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[27]), dbg_itype_unsigned_int64},
    {0x101c, "x28", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[28]), dbg_itype_unsigned_int64},
    {0x101d, "x29", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[29]), dbg_itype_unsigned_int64},
    {0x101e, "x30", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[30]), dbg_itype_unsigned_int64},
    {0x101f, "x31", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[31]), dbg_itype_unsigned_int64},
    {0x1001, "ra", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[1]), dbg_itype_unsigned_int64},
    {0x1002, "sp", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[2]), dbg_itype_unsigned_int64},
    {0x1008, "fp", (void *)FIELD_OFFSET(CONTEXT, Gpr.X[8]), dbg_itype_unsigned_int64},
    {0x1080, "pc", (void *)FIELD_OFFSET(CONTEXT, Pc), dbg_itype_unsigned_int64},
    {0, NULL, 0, dbg_itype_none}
};

static BOOL rv_no_insn(const void *insn) { return FALSE; }
static BOOL rv_no_target(const void *insn, ADDRESS64 *target) { return FALSE; }
static BOOL rv_break(const void *insn)
{
    WORD half;
    DWORD word;
    memcpy(&half, insn, sizeof(half));
    if (half == 0x9002) return TRUE;
    if ((half & 3) != 3) return FALSE;
    memcpy(&word, insn, sizeof(word));
    return word == 0x00100073;
}

static BOOL rv_insert(HANDLE process, const struct be_process_io *pio, dbg_ctx_t *ctx,
                      enum be_xpoint_type type, void *addr, unsigned *val, unsigned size)
{
    WORD trap = 0x9002;
    SIZE_T count;
    if (type != be_xpoint_break || !size || ((ULONG_PTR)addr & 1)) return FALSE;
    *val = 0;
    if (!pio->read(process, addr, val, sizeof(trap), &count) || count != sizeof(trap)) return FALSE;
    if (!pio->write(process, addr, &trap, sizeof(trap), &count) || count != sizeof(trap)) return FALSE;
    FlushInstructionCache(process, addr, sizeof(trap));
    return TRUE;
}

static BOOL rv_remove(HANDLE process, const struct be_process_io *pio, dbg_ctx_t *ctx,
                      enum be_xpoint_type type, void *addr, unsigned val, unsigned size)
{
    SIZE_T count;
    WORD original = val;
    if (type != be_xpoint_break || !size) return FALSE;
    if (!pio->write(process, addr, &original, sizeof(original), &count) || count != sizeof(original)) return FALSE;
    FlushInstructionCache(process, addr, sizeof(original));
    return TRUE;
}

static BOOL rv_watch(const dbg_ctx_t *ctx, unsigned idx) { return FALSE; }
static void rv_clear(dbg_ctx_t *ctx, unsigned idx) {}
/* Linux reports the address of the trapping instruction, not its successor. */
static int rv_adjust(dbg_ctx_t *ctx, BOOL way) { return 0; }

static void rv_disasm(ADDRESS64 *addr, int display)
{
    WORD half;
    DWORD word;
    SIZE_T count;
    const struct be_process_io *pio = dbg_curr_process->process_io;
    HANDLE process = dbg_curr_process->handle;
    void *ptr = memory_to_linear_addr(addr);
    if (!pio->read(process, ptr, &half, sizeof(half), &count) || count != sizeof(half)) return;
    if ((half & 3) != 3)
    {
        if (display) dbg_printf(".2byte 0x%04x", half);
        addr->Offset += 2;
    }
    else if ((half & 0x1f) != 0x1f)
    {
        if (!pio->read(process, ptr, &word, sizeof(word), &count) || count != sizeof(word)) return;
        if (display) dbg_printf(".4byte 0x%08lx", word);
        addr->Offset += 4;
    }
}

static BOOL rv_get_context(HANDLE thread, dbg_ctx_t *ctx)
{
    ctx->ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT;
    return GetThreadContext(thread, &ctx->ctx);
}

static BOOL rv_set_context(HANDLE thread, const dbg_ctx_t *ctx)
{
    return SetThreadContext(thread, &ctx->ctx);
}

#define REG(f,n,t,r) {f,n,t,FIELD_OFFSET(CONTEXT,r),sizeof(((CONTEXT *)0)->r)}
static struct gdb_register rv_gdb[] =
{
    REG("core", "x0", NULL, Gpr.X[0]),
    REG(NULL, "x1", NULL, Gpr.X[1]),
    REG(NULL, "x2", NULL, Gpr.X[2]),
    REG(NULL, "x3", NULL, Gpr.X[3]),
    REG(NULL, "x4", NULL, Gpr.X[4]),
    REG(NULL, "x5", NULL, Gpr.X[5]),
    REG(NULL, "x6", NULL, Gpr.X[6]),
    REG(NULL, "x7", NULL, Gpr.X[7]),
    REG(NULL, "x8", NULL, Gpr.X[8]),
    REG(NULL, "x9", NULL, Gpr.X[9]),
    REG(NULL, "x10", NULL, Gpr.X[10]),
    REG(NULL, "x11", NULL, Gpr.X[11]),
    REG(NULL, "x12", NULL, Gpr.X[12]),
    REG(NULL, "x13", NULL, Gpr.X[13]),
    REG(NULL, "x14", NULL, Gpr.X[14]),
    REG(NULL, "x15", NULL, Gpr.X[15]),
    REG(NULL, "x16", NULL, Gpr.X[16]),
    REG(NULL, "x17", NULL, Gpr.X[17]),
    REG(NULL, "x18", NULL, Gpr.X[18]),
    REG(NULL, "x19", NULL, Gpr.X[19]),
    REG(NULL, "x20", NULL, Gpr.X[20]),
    REG(NULL, "x21", NULL, Gpr.X[21]),
    REG(NULL, "x22", NULL, Gpr.X[22]),
    REG(NULL, "x23", NULL, Gpr.X[23]),
    REG(NULL, "x24", NULL, Gpr.X[24]),
    REG(NULL, "x25", NULL, Gpr.X[25]),
    REG(NULL, "x26", NULL, Gpr.X[26]),
    REG(NULL, "x27", NULL, Gpr.X[27]),
    REG(NULL, "x28", NULL, Gpr.X[28]),
    REG(NULL, "x29", NULL, Gpr.X[29]),
    REG(NULL, "x30", NULL, Gpr.X[30]),
    REG(NULL, "x31", NULL, Gpr.X[31]),
    REG(NULL, "pc", "code_ptr", Pc),
};

struct backend_cpu be_riscv64 =
{
    IMAGE_FILE_MACHINE_RISCV64, 8,
    be_cpu_linearize, be_cpu_build_addr, rv_get_addr, rv_reg_info,
    rv_step, rv_print, rv_segments, rv_vars,
    rv_no_insn, rv_no_insn, rv_break, rv_no_target, rv_no_target,
    rv_disasm, rv_insert, rv_remove, rv_watch, rv_clear, rv_adjust,
    rv_get_context, rv_set_context, rv_gdb, ARRAY_SIZE(rv_gdb),
};
#endif
