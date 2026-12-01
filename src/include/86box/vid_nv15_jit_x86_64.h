/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          NVIDIA NV15 GeForce2: x86-64 span JIT emitter, included by vid_nv15.c only.
 *
 * Authors: xp5-org
 *
 *          Copyright 2026 xp5-org
 */
#ifndef VIDEO_NV15_JIT_X86_64_H
#define VIDEO_NV15_JIT_X86_64_H

#define NV_JIT_BLOCK_SIZE 16384

#if defined(_WIN32)
#    define NV_JIT_ABI_WIN 1
#else
#    define NV_JIT_ABI_WIN 0
#endif

/* Byte buffer the emitter writes into; a write past cap sets over, and the block is refused. */
typedef struct {
    uint8_t *p;
    int      len, cap, over;
} nv_x64_buf_t;

static void
nv_x64_b(nv_x64_buf_t *b, uint8_t v)
{
    if (b->len >= b->cap) {
        b->over = 1;
        return;
    }
    b->p[b->len++] = v;
}

/* ---- encoders ----

   Registers are numbered as the hardware numbers them, rax 0 to r15 15. w selects a 64-bit operation, else 32. A
   memory operand is base + disp32; rsp and r12 as base need a SIB byte, rbp and r13 always take the disp32 form. */
enum { X_AX, X_CX, X_DX, X_BX, X_SP, X_BP, X_SI, X_DI, X_R8, X_R9, X_R10, X_R11, X_R12, X_R13, X_R14, X_R15 };

static void
nv_x64_rex(nv_x64_buf_t *b, int w, int reg, int base, int force)
{
    uint8_t rex = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((base & 8) ? 1 : 0);

    if (rex != 0x40 || force)
        nv_x64_b(b, rex);
}

static void
nv_x64_u32(nv_x64_buf_t *b, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        nv_x64_b(b, (uint8_t) (v >> (8 * i)));
}

/* ModRM for register reg against register rm */
static void
nv_x64_rr(nv_x64_buf_t *b, int reg, int rm)
{
    nv_x64_b(b, (uint8_t) (0xc0 | ((reg & 7) << 3) | (rm & 7)));
}

/* ModRM, SIB and disp32 for register reg against [base + disp] */
static void
nv_x64_rm(nv_x64_buf_t *b, int reg, int base, int32_t disp)
{
    nv_x64_b(b, (uint8_t) (0x80 | ((reg & 7) << 3) | (base & 7)));
    if ((base & 7) == X_SP)
        nv_x64_b(b, 0x24);
    nv_x64_u32(b, (uint32_t) disp);
}

/* op reg, rm and op rm, reg for the two-operand ALU and move opcodes */
static void
nv_x64_op_rr(nv_x64_buf_t *b, uint8_t op, int w, int dst, int src)
{
    nv_x64_rex(b, w, src, dst, 0);
    nv_x64_b(b, op);
    nv_x64_rr(b, src, dst);
}

static void
nv_x64_op_load(nv_x64_buf_t *b, uint8_t op, int w, int reg, int base, int32_t disp)
{
    nv_x64_rex(b, w, reg, base, 0);
    nv_x64_b(b, op);
    nv_x64_rm(b, reg, base, disp);
}

#define nv_x64_mov_rr(b, w, d, s)        nv_x64_op_rr((b), 0x89, (w), (d), (s))
#define nv_x64_add_rr(b, w, d, s)        nv_x64_op_rr((b), 0x01, (w), (d), (s))
#define nv_x64_sub_rr(b, w, d, s)        nv_x64_op_rr((b), 0x29, (w), (d), (s))
#define nv_x64_cmp_rr(b, w, d, s)        nv_x64_op_rr((b), 0x39, (w), (d), (s))
#define nv_x64_and_rr(b, w, d, s)        nv_x64_op_rr((b), 0x21, (w), (d), (s))
#define nv_x64_or_rr(b, w, d, s)         nv_x64_op_rr((b), 0x09, (w), (d), (s))
#define nv_x64_xor_rr(b, w, d, s)        nv_x64_op_rr((b), 0x31, (w), (d), (s))
#define nv_x64_load(b, w, r, base, disp) nv_x64_op_load((b), 0x8b, (w), (r), (base), (disp))
#define nv_x64_store(b, w, r, base, disp) nv_x64_op_load((b), 0x89, (w), (r), (base), (disp))
#define nv_x64_add_load(b, w, r, base, disp) nv_x64_op_load((b), 0x03, (w), (r), (base), (disp))
#define nv_x64_lea(b, r, base, disp)     nv_x64_op_load((b), 0x8d, 1, (r), (base), (disp))

/* movzx r32, byte [base + disp] and word [base + disp]; byte and word stores */
static void
nv_x64_movzx8_load(nv_x64_buf_t *b, int r, int base, int32_t disp)
{
    nv_x64_rex(b, 0, r, base, 0);
    nv_x64_b(b, 0x0f);
    nv_x64_b(b, 0xb6);
    nv_x64_rm(b, r, base, disp);
}

static void
nv_x64_movzx16_load(nv_x64_buf_t *b, int r, int base, int32_t disp)
{
    nv_x64_rex(b, 0, r, base, 0);
    nv_x64_b(b, 0x0f);
    nv_x64_b(b, 0xb7);
    nv_x64_rm(b, r, base, disp);
}

static void
nv_x64_store8(nv_x64_buf_t *b, int r, int base, int32_t disp)
{
    nv_x64_rex(b, 0, r, base, r >= 4);
    nv_x64_b(b, 0x88);
    nv_x64_rm(b, r, base, disp);
}

static void
nv_x64_store16(nv_x64_buf_t *b, int r, int base, int32_t disp)
{
    nv_x64_b(b, 0x66);
    nv_x64_op_load(b, 0x89, 0, r, base, disp);
}

static void
nv_x64_mov_imm64(nv_x64_buf_t *b, int r, uint64_t v)
{
    nv_x64_rex(b, 1, 0, r, 0);
    nv_x64_b(b, (uint8_t) (0xb8 | (r & 7)));
    nv_x64_u32(b, (uint32_t) v);
    nv_x64_u32(b, (uint32_t) (v >> 32));
}

static void
nv_x64_mov_imm32(nv_x64_buf_t *b, int r, uint32_t v)
{
    nv_x64_rex(b, 0, 0, r, 0);
    nv_x64_b(b, (uint8_t) (0xb8 | (r & 7)));
    nv_x64_u32(b, v);
}

/* ALU op with a sign-extended imm32: ext is the ModRM reg field, 0 add, 4 and, 5 sub, 7 cmp */
static void
nv_x64_alu_imm(nv_x64_buf_t *b, int ext, int w, int r, int32_t v)
{
    nv_x64_rex(b, w, 0, r, 0);
    nv_x64_b(b, 0x81);
    nv_x64_rr(b, ext, r);
    nv_x64_u32(b, (uint32_t) v);
}

#define nv_x64_add_imm(b, w, r, v) nv_x64_alu_imm((b), 0, (w), (r), (v))
#define nv_x64_and_imm(b, w, r, v) nv_x64_alu_imm((b), 4, (w), (r), (v))
#define nv_x64_sub_imm(b, w, r, v) nv_x64_alu_imm((b), 5, (w), (r), (v))
#define nv_x64_cmp_imm(b, w, r, v) nv_x64_alu_imm((b), 7, (w), (r), (v))

/* imul dst, src; imul dst, src, imm32 */
static void
nv_x64_imul_rr(nv_x64_buf_t *b, int w, int dst, int src)
{
    nv_x64_rex(b, w, dst, src, 0);
    nv_x64_b(b, 0x0f);
    nv_x64_b(b, 0xaf);
    nv_x64_rr(b, dst, src);
}

static void
nv_x64_imul_imm(nv_x64_buf_t *b, int w, int dst, int src, int32_t v)
{
    nv_x64_rex(b, w, dst, src, 0);
    nv_x64_b(b, 0x69);
    nv_x64_rr(b, dst, src);
    nv_x64_u32(b, (uint32_t) v);
}

/* shifts by an immediate: ext 4 shl, 5 shr, 7 sar */
static void
nv_x64_shift(nv_x64_buf_t *b, int ext, int w, int r, int n)
{
    nv_x64_rex(b, w, 0, r, 0);
    nv_x64_b(b, 0xc1);
    nv_x64_rr(b, ext, r);
    nv_x64_b(b, (uint8_t) n);
}

#define nv_x64_shl(b, w, r, n) nv_x64_shift((b), 4, (w), (r), (n))
#define nv_x64_shr(b, w, r, n) nv_x64_shift((b), 5, (w), (r), (n))
#define nv_x64_sar(b, w, r, n) nv_x64_shift((b), 7, (w), (r), (n))

/* cmovcc dst, src, with cc the low nibble of the Jcc opcode: 2 b, 3 ae, 4 e, 5 ne, 6 be, 7 a, c l, d ge, e le, f g */
static void
nv_x64_cmov(nv_x64_buf_t *b, int cc, int w, int dst, int src)
{
    nv_x64_rex(b, w, dst, src, 0);
    nv_x64_b(b, 0x0f);
    nv_x64_b(b, (uint8_t) (0x40 | cc));
    nv_x64_rr(b, dst, src);
}

static void
nv_x64_push(nv_x64_buf_t *b, int r)
{
    if (r & 8)
        nv_x64_b(b, 0x41);
    nv_x64_b(b, (uint8_t) (0x50 | (r & 7)));
}

static void
nv_x64_pop(nv_x64_buf_t *b, int r)
{
    if (r & 8)
        nv_x64_b(b, 0x41);
    nv_x64_b(b, (uint8_t) (0x58 | (r & 7)));
}

/* jcc rel32 with a placeholder; returns the offset of the rel32 to patch */
static int
nv_x64_jcc(nv_x64_buf_t *b, int cc)
{
    nv_x64_b(b, 0x0f);
    nv_x64_b(b, (uint8_t) (0x80 | cc));
    nv_x64_u32(b, 0);
    return b->len - 4;
}

static int
nv_x64_jmp(nv_x64_buf_t *b)
{
    nv_x64_b(b, 0xe9);
    nv_x64_u32(b, 0);
    return b->len - 4;
}

/* points the rel32 at at the current position, or at target */
static void
nv_x64_patch(nv_x64_buf_t *b, int at, int target)
{
    int32_t rel = target - (at + 4);

    if (at + 4 > b->cap || b->over)
        return;
    for (int i = 0; i < 4; i++)
        b->p[at + i] = (uint8_t) ((uint32_t) rel >> (8 * i));
}

#define nv_x64_here(b, at) nv_x64_patch((b), (at), (b)->len)

/* call a C function through rax; the caller keeps rsp 16-byte aligned and, under Win64, 32 bytes of shadow space */
static void
nv_x64_call(nv_x64_buf_t *b, const void *fn)
{
    nv_x64_mov_imm64(b, X_AX, (uint64_t) (uintptr_t) fn);
    nv_x64_b(b, 0xff);
    nv_x64_rr(b, 2, X_AX);
}

/* The callee-saved registers a block uses, pushed in this order; with the return address that is 7 pushes plus
   the frame below, which keeps rsp 16-byte aligned at every call. */
static const int nv_x64_saved[6] = { X_BX, X_BP, X_R12, X_R13, X_R14, X_R15 };
#define NV_X64_FRAME 0x48 /* locals plus the Win64 shadow space; 6 pushes + 8 + 0x48 = 0x80 */

static void
nv_x64_prologue(nv_x64_buf_t *b)
{
    for (int i = 0; i < 6; i++)
        nv_x64_push(b, nv_x64_saved[i]);
    nv_x64_sub_imm(b, 1, X_SP, NV_X64_FRAME);
    nv_x64_mov_rr(b, 1, X_BX, NV_JIT_ABI_WIN ? X_CX : X_DI);
}

static void
nv_x64_epilogue(nv_x64_buf_t *b)
{
    nv_x64_add_imm(b, 1, X_SP, NV_X64_FRAME);
    for (int i = 5; i >= 0; i--)
        nv_x64_pop(b, nv_x64_saved[i]);
    nv_x64_b(b, 0xc3);
}

/* ---- the span emitter ----

   Handled: any general and final combiner program whose variables use the unsigned identity or unsigned invert
   mapping, read any register but spare0 plus secondary, and whose stages write their AB, CD and sum outputs to
   spare0, spare1, texture 2 or texture 3 or discard them, with no dot product, mux, bias or scale; units 0 and 1
   with any format and filter; fog; any alpha test; any depth function with Z16 or Z24 and depth writes on or off;
   no blend, DST_COLOR by ZERO, SRC_ALPHA by ONE_MINUS_SRC_ALPHA or ONE by ONE, all with FUNC_ADD; every channel
   written; X8R8G8B8 or A8R8G8B8.

   Under those mappings every register value stays in 0..255, so a mapping is the value or 255 minus it, a stage's
   sum saturates at 255, and the final combiner's A * B + (1 - A) * C + D is three products and one saturation. A
   product rounded over 255, (a * b + 127) / 255 for a, b in 0..255, is (a * b + 127) * 0x8081 >> 23, exact over
   that range; a constant 0 or 255 operand folds away. The fragment's register file is rc in the row: setup
   fills the constant colours and the fog colour, the block stores the interpolated colours, nv15_jit_tex samples
   both units and nv15_jit_fog computes the fog factor with the interpreter's own expressions, so every format,
   filter and the float fog are exact by construction. A stage computes all its outputs into st before writing
   any, so both portions read the registers as the stage found them, and a spare register read before this
   pixel writes it reads as the zero the interpreter starts each fragment with. With the alpha test on, the
   combiners run before the depth test, so a fragment the alpha test kills writes no depth. The colour and depth
   interpolants step their quotient and remainder, prepared by nv15_jit_row_setup, so the block never divides.
   Registers: rbx the row, r12 VRAM, r13 the VRAM mask, r14 the pixels left, r15 the changed-page marks, r8-r11
   the fragment colour; rsi, rdi and xmm6-15 are left alone, which Win64 needs. */

static void nv15_jit_tex(nv_jit_row_t *r);
static void nv15_jit_fog(nv_jit_row_t *r);

/* What a combiner program reads, from nv15_jit_x64_plan: registers 4 primary, 5 secondary, 8 and 9 the texels and
   3 alpha the fog factor, each a bit of reads; ef says the final combiner reads E times F. */
typedef struct {
    int reads, fog, ef;
} nv_rcplan_t;

static int
nv15_jit_x64_sel_ok(uint8_t sel, nv_rcplan_t *p)
{
    int in = sel & 15, c = (sel & 0x10) ? 3 : 0;

    if ((sel >> 5) > 1 || in == 14)
        return 0;
    p->reads |= 1 << in;
    if (in == 3 && c == 3)
        p->fog = 1;
    return 1;
}

/* Whether stage words in and out are of the handled form; the selectors of a stage that writes nothing are not
   read. */
static int
nv15_jit_x64_stage_ok(uint32_t in, uint32_t out, nv_rcplan_t *p)
{
    if (out & ~0x38000fffu)
        return 0;
    for (int n = 0; n < 3; n++) {
        int o = (out >> (4 * n)) & 15;

        if (o && (o < 10 || o > 13))
            return 0;
    }
    if (!(out & 0xfff))
        return 1;
    for (int v = 0; v < 4; v++) {
        uint8_t sel = (uint8_t) (in >> (24 - 8 * v));

        if (!nv15_jit_x64_sel_ok(sel, p))
            return 0;
    }
    return 1;
}

/* Fills p for key k and returns 1, or returns 0 when the combiners are not of the handled form. */
static int
nv15_jit_x64_plan(const nv_dkey_t *k, nv_rcplan_t *p)
{
    uint32_t f0 = k->rc_final[0], f1 = k->rc_final[1];

    memset(p, 0, sizeof(*p));
    for (int s = 0; s < 2; s++)
        if (!nv15_jit_x64_stage_ok(k->rc_in[2 + s], k->rc_out[2 + s], p)
            || !nv15_jit_x64_stage_ok(k->rc_in[s], k->rc_out[s], p))
            return 0;
    for (int v = 0; v < 4; v++)
        if (!nv15_jit_x64_sel_ok((uint8_t) (f0 >> (24 - 8 * v)), p))
            return 0;
    if (!nv15_jit_x64_sel_ok((uint8_t) (f1 >> 8), p))
        return 0;
    if (p->reads & (1 << 15)) {
        p->ef = 1;
        if (!nv15_jit_x64_sel_ok((uint8_t) (f1 >> 24), p) || !nv15_jit_x64_sel_ok((uint8_t) (f1 >> 16), p))
            return 0;
    }
    p->fog = p->fog && k->fog;
    return 1;
}

static int
nv15_jit_x64_blend(const nv_dkey_t *k)
{
    if (!k->blend)
        return 1;
    if (k->beq != 0x8006)
        return 0;
    return (k->bsrc == 0x0306 && k->bdst == 0) || (k->bsrc == 0x0302 && k->bdst == 0x0303)
        || (k->bsrc == 1 && k->bdst == 1);
}

static int
nv15_jit_x64_can(const nv_dkey_t *k)
{
    nv_rcplan_t p;

    return nv15_jit_x64_plan(k, &p) && nv15_jit_x64_blend(k) && k->mask == 0x01010101 && (k->cfmt == 4 || k->cfmt == 8)
        && (!k->ztest || k->zbpp == 2 || k->zbpp == 4);
}

#define NV_ROW(f) ((int32_t) offsetof(nv_jit_row_t, f))
#define NV_RC(reg, c) (NV_ROW(rc[0][0]) + 16 * (reg) + 4 * (c))
#define NV_ST(j, c) (NV_ROW(st[0][0]) + 16 * (j) + 4 * (c))

/* dst = (dst * src + 127) / 255, both 0..255; clobbers nothing else */
static void
nv_x64_mul255(nv_x64_buf_t *b, int dst, int src)
{
    nv_x64_imul_rr(b, 0, dst, src);
    nv_x64_add_imm(b, 0, dst, 127);
    nv_x64_imul_imm(b, 0, dst, dst, 0x8081);
    nv_x64_shr(b, 0, dst, 23);
}

/* r = min(r, 255) through tmp */
static void
nv_x64_min255(nv_x64_buf_t *b, int r, int tmp)
{
    nv_x64_mov_imm32(b, tmp, 255);
    nv_x64_cmp_imm(b, 0, r, 255);
    nv_x64_cmov(b, 0xf, 0, r, tmp); /* cmovg */
}

/* rdx = (rax >> shift) & 255 */
static void
nv_x64_chan(nv_x64_buf_t *b, int dst, int src, int shift)
{
    nv_x64_mov_rr(b, 0, dst, src);
    if (shift)
        nv_x64_shr(b, 0, dst, shift);
    nv_x64_and_imm(b, 0, dst, 255);
}

/* mov dword [base + disp], imm32 */
static void
nv_x64_store_imm(nv_x64_buf_t *b, int base, int32_t disp, uint32_t v)
{
    nv_x64_rex(b, 0, 0, base, 0);
    nv_x64_b(b, 0xc7);
    nv_x64_rm(b, 0, base, disp);
    nv_x64_u32(b, v);
}

/* changed[addr >> 12] = cf, addr in eax, which is consumed */
static void
nv_x64_mark(nv_x64_buf_t *b)
{
    nv_x64_shr(b, 0, X_AX, 12);
    nv_x64_add_rr(b, 1, X_AX, X_R15);
    nv_x64_load(b, 0, X_DX, X_BX, NV_ROW(cf));
    nv_x64_store8(b, X_DX, X_AX, 0);
}

/* one interpolant: r += dr, q += dq, and a carry when r reaches area */
static void
nv_x64_dda(nv_x64_buf_t *b, int j)
{
    int skip;

    nv_x64_load(b, 1, X_AX, X_BX, NV_ROW(r[0]) + 8 * j);
    nv_x64_add_load(b, 1, X_AX, X_BX, NV_ROW(dr[0]) + 8 * j);
    nv_x64_load(b, 1, X_CX, X_BX, NV_ROW(q[0]) + 8 * j);
    nv_x64_add_load(b, 1, X_CX, X_BX, NV_ROW(dq[0]) + 8 * j);
    nv_x64_op_load(b, 0x3b, 1, X_AX, X_BX, NV_ROW(area)); /* cmp rax, area */
    skip = nv_x64_jcc(b, 0xc);                            /* jl */
    nv_x64_op_load(b, 0x2b, 1, X_AX, X_BX, NV_ROW(area)); /* sub rax, area */
    nv_x64_add_imm(b, 1, X_CX, 1);
    nv_x64_here(b, skip);
    nv_x64_store(b, 1, X_AX, X_BX, NV_ROW(r[0]) + 8 * j);
    nv_x64_store(b, 1, X_CX, X_BX, NV_ROW(q[0]) + 8 * j);
}

/* A combiner value while emitting: the constant c when c >= 0, else held in register r. */
typedef struct {
    int c, r;
} nv_val_t;

static nv_val_t
nv_val_const(int c)
{
    nv_val_t v = { c, -1 };

    return v;
}

static nv_val_t
nv_val_reg(int r)
{
    nv_val_t v = { -1, r };

    return v;
}

/* v into register r */
static void
nv_val_to(nv_x64_buf_t *b, nv_val_t v, int r)
{
    if (v.c >= 0)
        nv_x64_mov_imm32(b, r, (uint32_t) v.c);
    else if (v.r != r)
        nv_x64_mov_rr(b, 0, r, v.r);
}

static void
nv_val_store(nv_x64_buf_t *b, nv_val_t v, int32_t disp)
{
    if (v.c >= 0)
        nv_x64_store_imm(b, X_BX, disp, (uint32_t) v.c);
    else
        nv_x64_store(b, 0, v.r, X_BX, disp);
}

/* Variable sel of a portion for channel ch: rgb selects the RGB portion's view. wr has bit c of entry reg set once
   this fragment has written that register's channel c; a spare register not yet written reads 0. */
static nv_val_t
nv15_jit_x64_var(nv_x64_buf_t *b, const uint8_t *wr, uint8_t sel, int rgb, int ch, int dst)
{
    int in = sel & 15, inv = sel >> 5, c = (sel & 0x10) ? 3 : rgb ? ch : 2;
    int spare = in == 6 || in == 7 || in >= 10;

    if (in == 0 || (spare && !(wr[in] & (1 << c))))
        return nv_val_const(inv ? 255 : 0);
    nv_x64_load(b, 0, dst, X_BX, NV_RC(in, c));
    if (inv)
        nv_x64_alu_imm(b, 6, 0, dst, 255); /* xor: 255 - v for v in 0..255 */
    return nv_val_reg(dst);
}

/* x * y rounded over 255, into dst unless constant; dst may be x's or y's register */
static nv_val_t
nv15_jit_x64_mul(nv_x64_buf_t *b, nv_val_t x, nv_val_t y, int dst)
{
    if (x.c >= 0 && y.c >= 0)
        return nv_val_const((x.c * y.c + 127) / 255);
    if (x.c == 0 || y.c == 0)
        return nv_val_const(0);
    if (x.c == 255 || y.c == 255) {
        nv_val_to(b, (x.c == 255) ? y : x, dst);
        return nv_val_reg(dst);
    }
    if (x.c >= 0 || y.c >= 0) {
        nv_val_t v = (x.c >= 0) ? y : x;
        int      k = (x.c >= 0) ? x.c : y.c;

        nv_x64_imul_imm(b, 0, dst, v.r, k);
        nv_x64_add_imm(b, 0, dst, 127);
        nv_x64_imul_imm(b, 0, dst, dst, 0x8081);
        nv_x64_shr(b, 0, dst, 23);
        return nv_val_reg(dst);
    }
    if (y.r == dst)
        nv_x64_mul255(b, dst, x.r);
    else {
        nv_val_to(b, x, dst);
        nv_x64_mul255(b, dst, y.r);
    }
    return nv_val_reg(dst);
}

/* min(x + y, 255) into dst unless constant, through tmp; dst may be x's or y's register */
static nv_val_t
nv15_jit_x64_addsat(nv_x64_buf_t *b, nv_val_t x, nv_val_t y, int dst, int tmp)
{
    if (x.c >= 0 && y.c >= 0)
        return nv_val_const((x.c + y.c > 255) ? 255 : x.c + y.c);
    if (x.c == 0 || y.c == 0) {
        nv_val_to(b, (x.c == 0) ? y : x, dst);
        return nv_val_reg(dst);
    }
    if (y.c < 0 && y.r == dst) {
        nv_val_t t = x;
        x          = y;
        y          = t;
    }
    nv_val_to(b, x, dst);
    if (y.c >= 0)
        nv_x64_add_imm(b, 0, dst, y.c);
    else
        nv_x64_add_rr(b, 0, dst, y.r);
    nv_x64_min255(b, dst, tmp);
    return nv_val_reg(dst);
}

/* One general stage: both portions into st, then their outputs into rc. */
static void
nv15_jit_x64_stage(nv_x64_buf_t *b, uint8_t *wr, uint32_t ic, uint32_t oc, uint32_t ia, uint32_t oa)
{
    uint8_t got[3] = { 0 };

    for (int ch = 0; ch < 4; ch++) {
        int      rgb = ch < 3;
        uint32_t in = rgb ? ic : ia, out = rgb ? oc : oa;
        int      abo = (out >> 4) & 15, cdo = out & 15, sumo = (out >> 8) & 15;
        nv_val_t ab = nv_val_const(0), cd = nv_val_const(0);

        if (!(out & 0xfff))
            continue;
        if (abo || sumo)
            ab = nv15_jit_x64_mul(b, nv15_jit_x64_var(b, wr, (uint8_t) (in >> 24), rgb, ch, X_AX),
                                  nv15_jit_x64_var(b, wr, (uint8_t) (in >> 16), rgb, ch, X_CX), X_AX);
        if (cdo || sumo)
            cd = nv15_jit_x64_mul(b, nv15_jit_x64_var(b, wr, (uint8_t) (in >> 8), rgb, ch, X_DX),
                                  nv15_jit_x64_var(b, wr, (uint8_t) in, rgb, ch, X_BP), X_DX);
        if (abo)
            nv_val_store(b, ab, NV_ST(0, ch));
        if (cdo)
            nv_val_store(b, cd, NV_ST(1, ch));
        if (sumo)
            nv_val_store(b, nv15_jit_x64_addsat(b, ab, cd, X_CX, X_BP), NV_ST(2, ch));
        got[0] |= (abo != 0) << ch, got[1] |= (cdo != 0) << ch, got[2] |= (sumo != 0) << ch;
    }
    for (int ch = 0; ch < 4; ch++) {
        uint32_t out = (ch < 3) ? oc : oa;
        int      o[3] = { (int) ((out >> 4) & 15), (int) (out & 15), (int) ((out >> 8) & 15) };

        for (int j = 0; j < 3; j++)
            if (o[j] && (got[j] & (1 << ch))) {
                nv_x64_load(b, 0, X_AX, X_BX, NV_ST(j, ch));
                nv_x64_store(b, 0, X_AX, X_BX, NV_RC(o[j], ch));
                wr[o[j]] |= (uint8_t) (1 << ch);
            }
    }
}

/* The fragment colour into s[0..3]: the inputs into rc, the two general stages, the final combiner. */
static void
nv15_jit_x64_combine(nv_x64_buf_t *b, const nv_dkey_t *k, const nv_rcplan_t *p, const int *s)
{
    uint8_t  wr[16] = { 0 };
    uint32_t f0 = k->rc_final[0], f1 = k->rc_final[1];

    if (p->reads & 0x300) {
        nv_x64_mov_rr(b, 1, NV_JIT_ABI_WIN ? X_CX : X_DI, X_BX);
        nv_x64_call(b, (const void *) nv15_jit_tex);
    }
    if (p->fog) {
        nv_x64_mov_rr(b, 1, NV_JIT_ABI_WIN ? X_CX : X_DI, X_BX);
        nv_x64_call(b, (const void *) nv15_jit_fog);
    }
    for (int reg = 4; reg <= 5; reg++)
        if (p->reads & (1 << reg))
            for (int c = 0; c < 4; c++) {
                nv_x64_movzx8_load(b, X_AX, X_BX, NV_ROW(q[0]) + 8 * (4 * (reg - 4) + c));
                nv_x64_store(b, 0, X_AX, X_BX, NV_RC(reg, c));
            }
    for (int st = 0; st < 2; st++)
        nv15_jit_x64_stage(b, wr, k->rc_in[2 + st], k->rc_out[2 + st], k->rc_in[st], k->rc_out[st]);
    if (p->ef) {
        for (int ch = 0; ch < 3; ch++)
            nv_val_store(b,
                         nv15_jit_x64_mul(b, nv15_jit_x64_var(b, wr, (uint8_t) (f1 >> 24), 1, ch, X_AX),
                                          nv15_jit_x64_var(b, wr, (uint8_t) (f1 >> 16), 1, ch, X_CX), X_AX),
                         NV_RC(15, ch));
        wr[15] = 7;
    }
    for (int ch = 0; ch < 3; ch++) {
        nv_val_t a  = nv15_jit_x64_var(b, wr, (uint8_t) (f0 >> 24), 1, ch, X_AX);
        nv_val_t bv = nv15_jit_x64_var(b, wr, (uint8_t) (f0 >> 16), 1, ch, X_CX);
        nv_val_t ia, ab, c, t;

        if (a.c >= 0)
            ia = nv_val_const(255 - a.c);
        else {
            nv_x64_mov_rr(b, 0, s[ch], a.r);
            nv_x64_alu_imm(b, 6, 0, s[ch], 255);
            ia = nv_val_reg(s[ch]);
        }
        ab = nv15_jit_x64_mul(b, a, bv, X_AX);
        c  = nv15_jit_x64_var(b, wr, (uint8_t) (f0 >> 8), 1, ch, X_CX);
        t  = nv15_jit_x64_mul(b, ia, c, (ia.c >= 0) ? X_CX : s[ch]);
        ab = nv15_jit_x64_addsat(b, ab, t, X_AX, X_DX);
        ab = nv15_jit_x64_addsat(b, ab, nv15_jit_x64_var(b, wr, (uint8_t) f0, 1, ch, X_CX), X_AX, X_DX);
        nv_val_to(b, ab, s[ch]);
    }
    nv_val_to(b, nv15_jit_x64_var(b, wr, (uint8_t) (f1 >> 8), 0, 0, X_AX), s[3]);
}

/* Fail jump cc after cmp a, b for a test that passes when a func b, unsigned; -1 for ALWAYS, 0x10 for NEVER. */
static int
nv15_jit_x64_failcc(int func)
{
    static const int cc[8] = { 0x10, 0x3, 0x5, 0x7, 0x6, 0x4, 0x2, -1 };

    return cc[func & 7];
}

static int
nv15_jit_x64_failjmp(nv_x64_buf_t *b, int func)
{
    int cc = nv15_jit_x64_failcc(func);

    if (cc < 0)
        return -1;
    return (cc == 0x10) ? nv_x64_jmp(b) : nv_x64_jcc(b, cc);
}

/* Writes the block for key k into code, at most cap bytes. Returns its length, or 0 when refused, and the
   key's rows then run on the interpreter. The block draws one covered run of a row and must write exactly the
   bytes nv15_3d_span writes for that run. Its one argument is a pointer to an nv_jit_row_t, in rdi under the
   System V ABI and in rcx under Win64; the prologue moves it to rbx, which the block keeps for its whole run. */
static int
nv15_jit_x64_emit(uint8_t *code, int cap, const nv_dkey_t *k)
{
    nv_x64_buf_t b  = { code, 0, cap, 0 };
    nv_rcplan_t  p;
    int          zf = k->zfunc & 7, top, fail[2] = { -1, -1 };
    int          usez = k->ztest && !(zf == 7 && !k->zwrite);
    int          s[4] = { X_R8, X_R9, X_R10, X_R11 };
    int          needw;

    if (!nv15_jit_x64_can(k))
        return 0;
    nv15_jit_x64_plan(k, &p);
    needw = (p.reads & 0x300) || p.fog;
    nv_x64_prologue(&b);
    nv_x64_load(&b, 1, X_R12, X_BX, NV_ROW(vram));
    nv_x64_load(&b, 0, X_R13, X_BX, NV_ROW(vmask));
    nv_x64_load(&b, 0, X_R14, X_BX, NV_ROW(n));
    nv_x64_load(&b, 1, X_R15, X_BX, NV_ROW(changed));
    top = b.len;

    /* the alpha test, which kills the fragment before depth */
    if (k->atest) {
        nv15_jit_x64_combine(&b, k, &p, s);
        nv_x64_load(&b, 0, X_CX, X_BX, NV_ROW(aref));
        nv_x64_cmp_rr(&b, 0, X_R11, X_CX);
        fail[0] = nv15_jit_x64_failjmp(&b, (int) k->afunc);
    }

    /* depth test and write; eax keeps the depth address for the changed mark */
    if (usez) {
        nv_x64_load(&b, 0, X_AX, X_BX, NV_ROW(za));
        nv_x64_and_rr(&b, 0, X_AX, X_R13);
        nv_x64_mov_rr(&b, 1, X_DX, X_AX);
        nv_x64_add_rr(&b, 1, X_DX, X_R12);
        if (k->zbpp == 2)
            nv_x64_movzx16_load(&b, X_CX, X_DX, 0);
        else {
            nv_x64_load(&b, 0, X_CX, X_DX, 0);
            nv_x64_shr(&b, 0, X_CX, 8);
        }
        nv_x64_load(&b, 0, X_BP, X_BX, NV_ROW(q[8]));
        nv_x64_cmp_rr(&b, 0, X_BP, X_CX); /* z against the stored zs, unsigned */
        fail[1] = nv15_jit_x64_failjmp(&b, zf);
        if (k->zwrite) {
            if (k->zbpp == 2)
                nv_x64_store16(&b, X_BP, X_DX, 0);
            else {
                nv_x64_load(&b, 0, X_CX, X_DX, 0);
                nv_x64_and_imm(&b, 0, X_CX, 255);
                nv_x64_shl(&b, 0, X_BP, 8);
                nv_x64_or_rr(&b, 0, X_BP, X_CX);
                nv_x64_store(&b, 0, X_BP, X_DX, 0);
            }
            nv_x64_mark(&b);
        }
    }

    if (!k->atest)
        nv15_jit_x64_combine(&b, k, &p, s);

    /* blend against the stored colour */
    nv_x64_load(&b, 0, X_AX, X_BX, NV_ROW(ca));
    nv_x64_and_rr(&b, 0, X_AX, X_R13);
    if (k->blend) {
        nv_x64_mov_rr(&b, 1, X_DX, X_AX);
        nv_x64_add_rr(&b, 1, X_DX, X_R12);
        nv_x64_load(&b, 0, X_BP, X_DX, 0); /* old */
        nv_x64_mov_rr(&b, 0, X_CX, X_R11); /* ecx = source alpha, unchanged by channel 3 */
        nv_x64_store(&b, 0, X_CX, X_SP, 0);
        for (int i = 0; i < 4; i++) {
            if (i < 3)
                nv_x64_chan(&b, X_DX, X_BP, 16 - 8 * i);
            else if (k->cfmt == 8)
                nv_x64_chan(&b, X_DX, X_BP, 24);
            else
                nv_x64_mov_imm32(&b, X_DX, 255);
            if (k->bsrc == 0x0306)
                nv_x64_mul255(&b, s[i], X_DX);
            else if (k->bsrc == 0x0302) {
                nv_x64_load(&b, 0, X_CX, X_SP, 0);
                nv_x64_mul255(&b, s[i], X_CX);
                nv_x64_mov_imm32(&b, X_AX, 255);
                nv_x64_sub_rr(&b, 0, X_AX, X_CX);
                nv_x64_mul255(&b, X_DX, X_AX);
                nv_x64_add_rr(&b, 0, s[i], X_DX);
                nv_x64_min255(&b, s[i], X_CX);
            } else {
                nv_x64_add_rr(&b, 0, s[i], X_DX);
                nv_x64_min255(&b, s[i], X_CX);
            }
        }
        nv_x64_load(&b, 0, X_AX, X_BX, NV_ROW(ca));
        nv_x64_and_rr(&b, 0, X_AX, X_R13);
    }

    /* pack, store, mark, count */
    nv_x64_mov_rr(&b, 0, X_CX, s[0]);
    nv_x64_shl(&b, 0, X_CX, 16);
    nv_x64_mov_rr(&b, 0, X_DX, s[1]);
    nv_x64_shl(&b, 0, X_DX, 8);
    nv_x64_or_rr(&b, 0, X_CX, X_DX);
    nv_x64_or_rr(&b, 0, X_CX, s[2]);
    if (k->cfmt == 8) {
        nv_x64_mov_rr(&b, 0, X_DX, s[3]);
        nv_x64_shl(&b, 0, X_DX, 24);
        nv_x64_or_rr(&b, 0, X_CX, X_DX);
    }
    nv_x64_mov_rr(&b, 1, X_DX, X_AX);
    nv_x64_add_rr(&b, 1, X_DX, X_R12);
    nv_x64_store(&b, 0, X_CX, X_DX, 0);
    nv_x64_mark(&b);
    nv_x64_load(&b, 0, X_AX, X_BX, NV_ROW(pixels));
    nv_x64_add_imm(&b, 0, X_AX, 1);
    nv_x64_store(&b, 0, X_AX, X_BX, NV_ROW(pixels));

    /* the next pixel */
    for (int i = 0; i < 2; i++)
        if (fail[i] >= 0)
            nv_x64_here(&b, fail[i]);
    nv_x64_load(&b, 0, X_AX, X_BX, NV_ROW(ca));
    nv_x64_add_imm(&b, 0, X_AX, 4);
    nv_x64_store(&b, 0, X_AX, X_BX, NV_ROW(ca));
    if (usez) {
        nv_x64_load(&b, 0, X_AX, X_BX, NV_ROW(za));
        nv_x64_add_imm(&b, 0, X_AX, (int32_t) k->zbpp);
        nv_x64_store(&b, 0, X_AX, X_BX, NV_ROW(za));
        nv_x64_dda(&b, 8);
    }
    if (needw) {
        nv_x64_load(&b, 1, X_DX, X_BX, NV_ROW(t));
        for (int i = 0; i < 3; i++) {
            nv_x64_load(&b, 1, X_AX, X_DX, (int32_t) (offsetof(nv_tri_t, dx) + 8 * i));
            nv_x64_op_load(&b, 0x01, 1, X_AX, X_BX, NV_ROW(w[0]) + 8 * i); /* add [w + 8i], rax */
        }
    }
    if (!k->flat)
        for (int reg = 4; reg <= 5; reg++)
            if (p.reads & (1 << reg))
                for (int c = 0; c < 4; c++)
                    nv_x64_dda(&b, 4 * (reg - 4) + c);
    nv_x64_sub_imm(&b, 1, X_R14, 1);
    nv_x64_patch(&b, nv_x64_jcc(&b, 0x5), top); /* jnz */
    nv_x64_epilogue(&b);
    return b.over ? 0 : b.len;
}

#endif
