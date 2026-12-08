// SPDX-License-Identifier: GPL-3.0-or-later
// Plan B hardware-oracle guest. The same source is linked twice: as a static AArch64 ELF that nxrecomp lifts (the
// guest), and, on AArch64 hosts, straight into plan_b_isa_test (the native oracle). Every pb_* test function takes
// x0 = input block and x1 = output block, so the lifted and the native run can be compared byte for byte.
//
// Native-call rules for every function here: AAPCS64 (x19..x29 and d8..d15 preserved, 16-byte SP alignment), never
// x18 (the Apple platform register), no data sections, and ADR only to assembler-local L* labels (Mach-O has no ADR
// relocation for a global symbol).
//
// The hook functions come first and their addresses are listed in plan_b_sites.txt: keep them at the start of
// .text and do not insert instructions before or inside them without updating that file (the test checks both).

#if defined(__APPLE__)
#define SYM(n) _##n
#else
#define SYM(n) n
#endif

.arch_extension crc

.macro BEGIN name
    .globl \name
    .p2align 4
#if !defined(__APPLE__)
    .type \name, %function
#endif
\name:
.endm

.macro END name
#if !defined(__APPLE__)
    .size \name, . - \name
#endif
.endm

// A global label inside a function: a hook site or a return address the host looks up.
.macro MARK name
    .globl \name
\name:
.endm

// ---- flag matrix helpers -------------------------------------------------------------------------------------------
// One condition: B.cond (x10 collects the NOT-taken bits), CSET (x13 collects the true bits), then CSEL, CSINC,
// CSINV (32-bit) and CSNEG on x4 / x5, each stored with post-index writeback through x1. None of these write NZCV, so
// all 14 conditions consume the flags of the same flag-setting instruction.
.macro COND_ONE c, bit
    b.\c 1f
    orr x10, x10, #(1 << \bit)
1:
    cset w12, \c
    orr x13, x13, x12, lsl #\bit
    csel x11, x4, x5, \c
    str x11, [x1], #8
    csinc x11, x4, x5, \c
    str x11, [x1], #8
    csinv w11, w4, w5, \c
    str x11, [x1], #8
    csneg x11, x4, x5, \c
    str x11, [x1], #8
.endm

.macro COND_ALL
    COND_ONE eq, 0
    COND_ONE ne, 1
    COND_ONE cs, 2
    COND_ONE cc, 3
    COND_ONE mi, 4
    COND_ONE pl, 5
    COND_ONE vs, 6
    COND_ONE vc, 7
    COND_ONE hi, 8
    COND_ONE ls, 9
    COND_ONE ge, 10
    COND_ONE lt, 11
    COND_ONE gt, 12
    COND_ONE le, 13
    stp x10, x13, [x1], #16
    mrs x11, nzcv
    str x11, [x1], #8
.endm

// 472 bytes: 14 x (csel, csinc, csinv, csneg), not-taken mask, cset mask, NZCV.
.macro FLAGS_CASE op:vararg
    mov x10, #0
    mov x13, #0
    \op
    COND_ALL
.endm

// The same, plus the 64-bit destination x6 of a non-ZR flag-setting instruction (480 bytes).
.macro FLAGS_CASE_R op:vararg
    mov x10, #0
    mov x13, #0
    \op
    COND_ALL
    str x6, [x1], #8
.endm

// Compare immediately followed by its single consumer, re-done per condition (the fusion shape): 14 csel + mask.
.macro FUSED_ONE c, bit, op:vararg
    \op
    b.\c 1f
    orr x10, x10, #(1 << \bit)
1:
    \op
    csel x11, x4, x5, \c
    str x11, [x1], #8
.endm

.macro FUSED_ALL op:vararg
    mov x10, #0
    FUSED_ONE eq, 0, \op
    FUSED_ONE ne, 1, \op
    FUSED_ONE cs, 2, \op
    FUSED_ONE cc, 3, \op
    FUSED_ONE mi, 4, \op
    FUSED_ONE pl, 5, \op
    FUSED_ONE vs, 6, \op
    FUSED_ONE vc, 7, \op
    FUSED_ONE hi, 8, \op
    FUSED_ONE ls, 9, \op
    FUSED_ONE ge, 10, \op
    FUSED_ONE lt, 11, \op
    FUSED_ONE gt, 12, \op
    FUSED_ONE le, 13, \op
    str x10, [x1], #8
.endm

.text
// Page alignment pins the start of .text (0x7100011000 with --image-base=0x7100000000) whatever the size of the ELF
// headers in front of it, so the hook addresses below do not move when the linker writes another program header.
.p2align 12

// =====================================================================================================================
// Hook targets (addresses fixed by plan_b_sites.txt)
// =====================================================================================================================

// Entry hook target: x0 = x0 + 2 * x1, x1 = x1 ^ x7. The hook sees the caller's x0, x1, x7, SP and LR.
BEGIN SYM(pb_hook_entry_target)
    add x0, x0, x1, lsl #1
    eor x1, x1, x7
    ret
END SYM(pb_hook_entry_target)

// in: a, b. out: x0, x1 and x7 after the call to the hooked function.
BEGIN SYM(pb_hook_entry_caller)
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x19, [sp, #16]
    mov x19, x1
    ldp x2, x3, [x0]
    add x0, x2, #1
    eor x1, x3, #0xff
    mov x7, #0x77
    bl SYM(pb_hook_entry_target)
MARK SYM(pb_hook_entry_ret)
    stp x0, x1, [x19]
    str x7, [x19, #16]
    ldr x19, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
END SYM(pb_hook_entry_caller)

// Midhook between the writes of x4 / x5 and their readers. in: a, b. out: x6, x4, x5.
BEGIN SYM(pb_hook_mid)
    ldp x2, x3, [x0]
    add x4, x2, x3
    mul x5, x2, x3
MARK SYM(pb_hook_mid_site)
    eor x6, x4, x5
    add x6, x6, x4
    str x6, [x1]
    stp x4, x5, [x1, #8]
    ret
END SYM(pb_hook_mid)

// Midhook between CMP and its consumers: the hook may rewrite NZCV. in: a, b. out: cset lt, csel hi, branch eq.
BEGIN SYM(pb_hook_flags)
    ldp x2, x3, [x0]
    cmp x2, x3
MARK SYM(pb_hook_flags_site)
    cset w6, lt
    csel x7, x2, x3, hi
    b.eq 1f
    mov x8, #1
    b 2f
1:
    mov x8, #2
2:
    stp x6, x7, [x1]
    str x8, [x1, #16]
    ret
END SYM(pb_hook_flags)

// Inline hook inside a counted loop. in: n. out: acc, x6 (the hook adds to x6 every iteration).
BEGIN SYM(pb_hook_inline)
    ldr x2, [x0]
    mov x3, #0
    mov x6, #0
    cbz x2, 2f
1:
    add x3, x3, x2
MARK SYM(pb_hook_inline_site)
    eor x3, x3, x6
    subs x2, x2, #1
    b.ne 1b
2:
    stp x3, x6, [x1]
    ret
END SYM(pb_hook_inline)

// Inline hook between CMP and CSEL: the hook reads NZCV and rewrites the CSEL operands. in: a, b. out: csel lt, cset hi.
BEGIN SYM(pb_hook_inline_flags)
    ldp x2, x3, [x0]
    mov x4, #1
    mov x5, #2
    cmp x2, x3
MARK SYM(pb_hook_inline_flags_site)
    csel x6, x4, x5, lt
    cset w7, hi
    stp x6, x7, [x1]
    ret
END SYM(pb_hook_inline_flags)

// =====================================================================================================================
// NEON and scalar floating point
// =====================================================================================================================

// in: q0..q7 (128 bytes). q2 is the accumulator, q7 a garbage pattern copied into destinations before every 64-bit
// (2s) form, whose upper half must come out zero. out: 41 q registers (656 bytes).
BEGIN SYM(pb_neon_f32)
    ldp q0, q1, [x0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    fmul v16.4s, v0.4s, v1.4s
    mov v17.16b, v2.16b
    fmla v17.4s, v0.4s, v1.4s
    mov v18.16b, v2.16b
    fmls v18.4s, v0.4s, v1.4s
    fmul v19.4s, v0.4s, v1.s[2]
    mov v20.16b, v2.16b
    fmla v20.4s, v0.4s, v1.s[3]
    mov v21.16b, v2.16b
    fmls v21.4s, v0.4s, v1.s[1]
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    fadd v16.4s, v0.4s, v1.4s
    fsub v17.4s, v0.4s, v1.4s
    fdiv v18.4s, v0.4s, v1.4s
    fabd v19.4s, v0.4s, v1.4s
    faddp v20.4s, v0.4s, v1.4s
    fmax v21.4s, v0.4s, v1.4s
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    fmin v16.4s, v0.4s, v1.4s
    fmaxnm v17.4s, v0.4s, v1.4s
    fminnm v18.4s, v0.4s, v1.4s
    fcmeq v19.4s, v0.4s, v1.4s
    fcmge v20.4s, v0.4s, v1.4s
    fcmgt v21.4s, v0.4s, v1.4s
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    frecps v16.4s, v0.4s, v1.4s
    frsqrts v17.4s, v0.4s, v1.4s
    frecpe v18.4s, v0.4s
    frsqrte v19.4s, v0.4s
    fsqrt v20.4s, v0.4s
    frintn v21.4s, v0.4s
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    frintp v16.4s, v0.4s
    frintm v17.4s, v0.4s
    frintz v18.4s, v0.4s
    frinta v19.4s, v0.4s
    fneg v20.4s, v0.4s
    fabs v21.4s, v1.4s
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    // 64-bit forms: the destination starts as the q7 garbage and the upper half must be cleared
    mov v16.16b, v7.16b
    fmul v16.2s, v0.2s, v1.2s
    mov v17.16b, v7.16b
    fadd v17.2s, v0.2s, v1.2s
    mov v18.16b, v2.16b
    mov v18.d[1], v7.d[1]
    fmla v18.2s, v0.2s, v1.2s
    mov v19.16b, v7.16b
    faddp v19.2s, v0.2s, v1.2s
    mov v20.16b, v7.16b
    fmax v20.2s, v0.2s, v1.2s
    mov v21.16b, v7.16b
    fminnm v21.2s, v0.2s, v1.2s
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    mov v16.16b, v7.16b
    fmul v16.2s, v0.2s, v1.s[1]
    mov v17.16b, v7.16b
    frecpe v17.2s, v1.2s
    mov v18.16b, v7.16b
    frsqrts v18.2s, v0.2s, v1.2s
    mov v19.16b, v7.16b
    fabd v19.2s, v0.2s, v1.2s
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    // a chain that keeps the values in vector registers across several dependent operations
    fmul v16.4s, v0.4s, v3.4s
    fmla v16.4s, v1.4s, v4.s[0]
    fmls v16.4s, v5.4s, v6.4s
    fmaxnm v16.4s, v16.4s, v2.4s
    faddp v16.4s, v16.4s, v16.4s
    str q16, [x1], #16
    ret
END SYM(pb_neon_f32)

// in: q0..q7 as float64 pairs. out: 24 q registers (384 bytes).
BEGIN SYM(pb_neon_f64)
    ldp q0, q1, [x0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    fmul v16.2d, v0.2d, v1.2d
    mov v17.16b, v2.16b
    fmla v17.2d, v0.2d, v1.2d
    mov v18.16b, v2.16b
    fmls v18.2d, v0.2d, v1.2d
    fmul v19.2d, v0.2d, v1.d[1]
    mov v20.16b, v2.16b
    fmla v20.2d, v0.2d, v1.d[0]
    fadd v21.2d, v0.2d, v1.2d
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    fsub v16.2d, v0.2d, v1.2d
    fdiv v17.2d, v0.2d, v1.2d
    fabd v18.2d, v0.2d, v1.2d
    faddp v19.2d, v0.2d, v1.2d
    fmax v20.2d, v0.2d, v1.2d
    fmin v21.2d, v0.2d, v1.2d
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    fmaxnm v16.2d, v0.2d, v1.2d
    fminnm v17.2d, v0.2d, v1.2d
    fcmeq v18.2d, v0.2d, v1.2d
    fcmge v19.2d, v0.2d, v1.2d
    fcmgt v20.2d, v0.2d, v1.2d
    frecps v21.2d, v0.2d, v1.2d
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    frsqrts v16.2d, v0.2d, v1.2d
    frecpe v17.2d, v0.2d
    frsqrte v18.2d, v0.2d
    fsqrt v19.2d, v0.2d
    frintn v20.2d, v0.2d
    frintp v21.2d, v0.2d
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    ret
END SYM(pb_neon_f64)

// Scalar single / double forms and conversions. The destinations start as garbage (q7) and a scalar write must
// clear everything above the element. in: q0..q7 (operands s0 s1 s6, d2 d3 d4, half h5). out: 40 q (640 bytes).
.macro SCALAR_GARBAGE
    mov v16.16b, v7.16b
    mov v17.16b, v7.16b
    mov v18.16b, v7.16b
    mov v19.16b, v7.16b
    mov v20.16b, v7.16b
    mov v21.16b, v7.16b
    mov v22.16b, v7.16b
    mov v23.16b, v7.16b
.endm
.macro SCALAR_STORE
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    stp q22, q23, [x1], #32
.endm
BEGIN SYM(pb_scalar_fp)
    ldp q0, q1, [x0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    SCALAR_GARBAGE
    fadd s16, s0, s1
    fsub s17, s0, s1
    fmul s18, s0, s1
    fdiv s19, s0, s1
    fmadd s20, s0, s1, s6
    fmsub s21, s0, s1, s6
    fnmadd s22, s0, s1, s6
    fnmsub s23, s0, s1, s6
    SCALAR_STORE
    SCALAR_GARBAGE
    fmax s16, s0, s1
    fmin s17, s0, s1
    fmaxnm s18, s0, s1
    fminnm s19, s0, s1
    fabd s20, s0, s1
    fsqrt s21, s0
    frecpe s22, s0
    frsqrte s23, s0
    SCALAR_STORE
    SCALAR_GARBAGE
    frecps s16, s0, s1
    frsqrts s17, s0, s1
    fcvt h18, s0
    fcvt d19, s0
    fcvt h20, d2
    fcvt s21, d2
    fcvt s22, h5
    fcvt d23, h5
    SCALAR_STORE
    SCALAR_GARBAGE
    frintn s16, s0
    frintp s17, s0
    frintm s18, s0
    frintz s19, s0
    frinta s20, s0
    frintx s21, s0
    fnmul s22, s0, s1
    fneg s23, s0
    SCALAR_STORE
    SCALAR_GARBAGE
    fadd d16, d2, d3
    fmul d17, d2, d3
    fdiv d18, d2, d3
    fmadd d19, d2, d3, d4
    fmax d20, d2, d3
    fminnm d21, d2, d3
    frecpe d22, d2
    frsqrts d23, d2, d3
    SCALAR_STORE
    ret
END SYM(pb_scalar_fp)

// Integer, permute and bit operations. in: q0..q7 random bytes, x-words at +128.. out: 19 q + 12 x (400 bytes).
BEGIN SYM(pb_neon_int)
    ldp q0, q1, [x0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    ldp x2, x3, [x0, #128]
    ldp x4, x5, [x0, #144]
    // indices in q2: the host keeps some below 32 (in range of a two-register table) and some above
    tbl v16.16b, {v0.16b, v1.16b}, v2.16b
    mov v17.16b, v7.16b
    tbl v17.8b, {v0.16b}, v2.8b
    mov v18.16b, v3.16b
    tbx v18.16b, {v0.16b, v1.16b}, v2.16b
    uzp1 v19.4s, v0.4s, v1.4s
    uzp2 v20.4s, v0.4s, v1.4s
    zip1 v21.4s, v0.4s, v1.4s
    zip2 v22.4s, v0.4s, v1.4s
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    str q22, [x1], #16
    uzp1 v16.16b, v0.16b, v1.16b
    uzp2 v17.8h, v0.8h, v1.8h
    zip1 v18.16b, v0.16b, v1.16b
    zip2 v19.8h, v0.8h, v1.8h
    mov v20.16b, v7.16b
    zip1 v20.8b, v0.8b, v1.8b
    rbit v21.16b, v0.16b
    trn1 v22.4s, v0.4s, v1.4s
    trn2 v23.16b, v0.16b, v1.16b
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    stp q20, q21, [x1], #32
    stp q22, q23, [x1], #32
    ext v16.16b, v0.16b, v1.16b, #5
    cnt v17.16b, v0.16b
    rev64 v18.4s, v0.4s
    mov v19.16b, v7.16b
    tbl v19.8b, {v0.16b, v1.16b, v2.16b}, v3.8b
    stp q16, q17, [x1], #32
    stp q18, q19, [x1], #32
    // scalar bit reversal and CRC32 / CRC32C
    rbit w6, w2
    rbit x7, x3
    crc32b w8, w4, w2
    crc32h w9, w4, w3
    crc32w w10, w4, w5
    crc32x w11, w4, x5
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    stp x10, x11, [x1], #16
    crc32cb w6, w5, w2
    crc32ch w7, w5, w3
    crc32cw w8, w5, w4
    crc32cx w9, w5, x2
    // a running checksum over 8 doublewords of q0..q3 (the loop shape of a hashing helper)
    mov w10, #-1
    mov x11, #0
    mov x12, x0
1:
    ldr x13, [x12, x11, lsl #3]
    crc32cx w10, w10, x13
    add x11, x11, #1
    cmp x11, #8
    b.lo 1b
    mvn w10, w10
    rbit w11, w10
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    stp x10, x11, [x1], #16
    ret
END SYM(pb_neon_int)

// =====================================================================================================================
// NZCV: all 14 conditions
// =====================================================================================================================

// in: a, b, p, q. out: 13 FLAGS_CASE (472 bytes each) + 8 FLAGS_CASE_R (480 bytes each) = 9976 bytes.
BEGIN SYM(pb_flags_int)
    ldp x2, x3, [x0]
    ldp x4, x5, [x0, #16]
    FLAGS_CASE cmp x2, x3
    FLAGS_CASE cmp w2, w3
    FLAGS_CASE cmn x2, x3
    FLAGS_CASE cmn w2, w3
    FLAGS_CASE tst x2, x3
    FLAGS_CASE tst w2, w3
    FLAGS_CASE cmp x2, #0
    FLAGS_CASE cmp w2, #1
    FLAGS_CASE cmn w2, #1
    FLAGS_CASE cmn x2, #1, lsl #12
    FLAGS_CASE cmp x2, w3, sxtw
    FLAGS_CASE cmp w2, w3, lsl #31
    FLAGS_CASE tst w2, #0x80000001
    FLAGS_CASE_R subs x6, x2, x3
    FLAGS_CASE_R subs w6, w2, w3
    FLAGS_CASE_R adds x6, x2, x3
    FLAGS_CASE_R adds w6, w2, w3
    FLAGS_CASE_R ands x6, x2, x3
    FLAGS_CASE_R ands w6, w2, w3
    FLAGS_CASE_R negs x6, x3
    FLAGS_CASE_R bics w6, w2, w3
    ret
END SYM(pb_flags_int)

// in: a, b, p, q. out: 6 FUSED_ALL (120 bytes each) = 720 bytes.
BEGIN SYM(pb_flags_fused)
    ldp x2, x3, [x0]
    ldp x4, x5, [x0, #16]
    FUSED_ALL cmp x2, x3
    FUSED_ALL cmp w2, w3
    FUSED_ALL cmn w2, w3
    FUSED_ALL cmn x2, x3
    FUSED_ALL tst x2, x3
    FUSED_ALL cmp w2, #1
    ret
END SYM(pb_flags_fused)

// in: (a, b unused), p, q, then s0 s1 (two floats at +32) and d2 d3 (two doubles at +40). out: 4 x 472 + 32 bytes.
BEGIN SYM(pb_flags_fp)
    ldp x4, x5, [x0, #16]
    ldp s0, s1, [x0, #32]
    ldp d2, d3, [x0, #40]
    FLAGS_CASE fcmp s0, s1
    FLAGS_CASE fcmp d2, d3
    FLAGS_CASE fcmp s0, #0.0
    FLAGS_CASE fcmpe d2, d3
    fcmp s0, s1
    fcsel s16, s0, s1, gt
    fcsel s17, s0, s1, vs
    fcmp d2, d3
    fcsel d18, d2, d3, mi
    fcsel d19, d2, d3, ls
    fmov w6, s16
    fmov w7, s17
    stp x6, x7, [x1], #16
    fmov x6, d18
    fmov x7, d19
    stp x6, x7, [x1], #16
    ret
END SYM(pb_flags_fp)

// Live-flag chains. in: a_lo a_hi b_lo b_hi (x2..x5), nzcv (+32), s0 s1 (+40), out: 34 x-words.
BEGIN SYM(pb_flags_chain)
    ldp x2, x3, [x0]
    ldp x4, x5, [x0, #16]
    // 128-bit add and subtract: the carry of the low half feeds the high half
    adds x6, x2, x4
    adcs x7, x3, x5
    mrs x8, nzcv
    adc x9, xzr, xzr
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    subs x6, x2, x4
    sbcs x7, x3, x5
    mrs x8, nzcv
    cset x9, lo
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    adds w6, w2, w4
    adcs w7, w3, w5
    sbcs w8, w2, w3
    mrs x9, nzcv
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    // three limbs and a final ADC that only reads C
    adds x6, x2, x4
    adcs x7, x3, x5
    adcs x8, x2, x5
    adc x9, x3, x4
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    // CMP + CCMP / CCMN + consumers
    cmp x2, x4
    ccmp x3, x5, #4, eq
    cset w6, eq
    cset w7, lt
    csel x8, x2, x3, hi
    mrs x9, nzcv
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    cmp w2, w4
    ccmn w3, #5, #9, lt
    csel x6, x4, x5, mi
    cset w7, vs
    mrs x8, nzcv
    cmp x2, x3
    ccmp x4, #31, #2, hs
    mrs x9, nzcv
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    // one CMP, two consecutive conditional branches
    cmp x2, x4
    b.eq 1f
    b.gt 2f
    mov x6, #3
    b 3f
1:
    mov x6, #1
    b 3f
2:
    mov x6, #2
3:
    cmp w3, w5
    b.lo 4f
    b.hi 5f
    mov x7, #6
    b 6f
4:
    mov x7, #4
    b 6f
5:
    mov x7, #5
6:
    stp x6, x7, [x1], #16
    // MSR NZCV from the input, then every condition through CSET
    ldr x6, [x0, #32]
    and x6, x6, #0xf0000000
    msr nzcv, x6
    mov x13, #0
    cset w12, eq
    orr x13, x13, x12
    cset w12, cs
    orr x13, x13, x12, lsl #1
    cset w12, mi
    orr x13, x13, x12, lsl #2
    cset w12, vs
    orr x13, x13, x12, lsl #3
    cset w12, hi
    orr x13, x13, x12, lsl #4
    cset w12, ge
    orr x13, x13, x12, lsl #5
    cset w12, gt
    orr x13, x13, x12, lsl #6
    mrs x7, nzcv
    stp x13, x7, [x1], #16
    // CMP, flip Z through MRS / EOR / MSR, branch and select on the edited flags
    cmp x2, x4
    mrs x7, nzcv
    eor x7, x7, #0x40000000
    msr nzcv, x7
    csel x8, x2, x4, eq
    b.ne 7f
    add x8, x8, #1
7:
    mrs x9, nzcv
    stp x8, x9, [x1], #16
    // FCCMP after an integer compare, FCMP + B.VS / B.GT
    ldp s0, s1, [x0, #40]
    cmp x2, x4
    fccmp s0, s1, #8, ne
    mrs x6, nzcv
    csel x7, x2, x4, le
    fcmp s0, s1
    mov x8, #0
    b.vs 8f
    b.gt 9f
    mov x8, #1
    b 10f
8:
    mov x8, #2
    b 10f
9:
    mov x8, #3
10:
    mrs x9, nzcv
    stp x6, x7, [x1], #16
    stp x8, x9, [x1], #16
    ret
END SYM(pb_flags_chain)

// Loop latches whose flags stay live after the loop. in: n (u64, <= 1000), s (int32, at most 3000 or near INT_MIN),
// limit (<= 701). out: 10 x-words. Every loop also stops after 2048 iterations through SUB + CBZ, which leave NZCV
// alone: the inputs never get there, a wrong latch does (and then fails the comparison instead of spinning).
BEGIN SYM(pb_flags_loops)
    ldp x2, x3, [x0]
    ldr x4, [x0, #16]
    mov x6, #0
    mov x15, #0
    cmp x2, #0
    b.eq 2f
1:
    add x6, x6, x2
    add x15, x15, #1
    sub x14, x15, #2048
    cbz x14, 2f
    subs x2, x2, #1
    b.ne 1b
2:
    mrs x7, nzcv
    stp x6, x7, [x1], #16
    mov x8, #0
3:
    add x8, x8, #1
    sub x14, x8, #2048
    cbz x14, 5f
    subs w3, w3, #3
    b.gt 3b
5:
    csel x9, x8, x3, lt
    cset w10, eq
    mrs x11, nzcv
    stp x3, x8, [x1], #16
    stp x9, x10, [x1], #16
    str x11, [x1], #8
    mov x2, #0
    mov x12, #0
    mov x15, #0
4:
    add x2, x2, #7
    add x15, x15, #1
    sub x14, x15, #2048
    cbz x14, 6f
    cmp x2, x4
    cinc x12, x12, hi
    b.lo 4b
6:
    cset w13, eq
    stp x2, x12, [x1], #16
    str x13, [x1], #8
    ret
END SYM(pb_flags_loops)

// =====================================================================================================================
// Guest stack aliasing, BL / BLR X30, callee-saved registers
// =====================================================================================================================

// x0 = pointer to 8 slots. Sums slots 0..6, writes the sum to slot 7, clobbers caller-saved registers, and
// returns the sum. Uses (and restores) x19..x22 and its own frame.
BEGIN SYM(pb_sibling_sum)
Lpb_sibling_sum_l:
    stp x29, x30, [sp, #-48]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    mov x19, #0
    mov x20, x0
    mov x21, #0
1:
    ldr x22, [x20, x21, lsl #3]
    add x19, x19, x22
    add x21, x21, #1
    cmp x21, #7
    b.lo 1b
    str x19, [x20, #56]
    mov x0, x19
    mov x2, #-1
    mov x3, #-1
    mov x9, #-1
    mov x10, #-1
    mov x11, #-1
    mov x12, #-1
    mov x13, #-1
    mov x14, #-1
    mov x15, #-1
    ldp x21, x22, [sp, #32]
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #48
    ret
END SYM(pb_sibling_sum)

// x0 = x0 * 31 + x1; x1 = LR on entry minus x2 (the caller passes its expected return address in x2: 0 when right).
BEGIN SYM(pb_sibling_mix)
Lpb_sibling_mix_l:
    lsl x9, x0, #5
    sub x0, x9, x0
    add x0, x0, x1
    sub x1, x30, x2
    ret
END SYM(pb_sibling_mix)

// in: 8 seeds for x21..x28. out: 23 x-words (see plan_b_isa_test.cpp).
BEGIN SYM(pb_stack_frame)
    stp x29, x30, [sp, #-96]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    mov x19, x0
    mov x20, x1
    ldp x21, x22, [x19]
    ldp x23, x24, [x19, #16]
    ldp x25, x26, [x19, #32]
    ldp x27, x28, [x19, #48]
    // eight local slots below the frame record
    sub sp, sp, #64
    mov x9, sp
    mov x10, #0
1:
    add x11, x21, x10
    str x11, [x9, x10, lsl #3]
    add x10, x10, #1
    cmp x10, #8
    b.lo 1b
    ldr x12, [sp, #24]
    add x13, sp, #40
    ldr x14, [x13]
    str x22, [sp, #16]
    ldr x15, [x9, #16]
    ldur x16, [x29, #-40]
    stur x23, [x29, #-8]
    ldr x17, [x9, #56]
    stp x12, x14, [x20]
    stp x15, x16, [x20, #16]
    str x17, [x20, #32]
    // push / pop through SP writeback, and a vector pair on the stack
    str x24, [sp, #-16]!
    ldr x10, [sp], #16
    ldp q0, q1, [x19]
    stp q0, q1, [sp, #-32]!
    ldr x11, [sp, #8]
    ldp q0, q1, [sp], #32
    stp x10, x11, [x20, #40]
    // BL: the callee reads our slots through x0 and writes slot 7
    mov x0, x9
    bl SYM(pb_sibling_sum)
    ldr x11, [sp, #56]
    mov x12, sp
    sub x12, x12, x29
    stp x0, x11, [x20, #56]
    str x12, [x20, #72]
    // BLR X30: the target comes from x30 and the call writes x30
    adr x2, Lpb_stack_frame_ret
    adr x30, Lpb_sibling_mix_l
    mov x0, x21
    mov x1, x22
    blr x30
Lpb_stack_frame_ret:
    stp x0, x1, [x20, #80]
    // BLR through a register loaded from the stack
    adr x9, Lpb_sibling_mix_l
    str x9, [sp, #48]
    ldr x10, [sp, #48]
    adr x2, Lpb_stack_frame_ret2
    mov x0, x23
    mov x1, x24
    blr x10
Lpb_stack_frame_ret2:
    stp x0, x1, [x20, #96]
    mov x12, sp
    sub x12, x12, x29
    str x12, [x20, #112]
    // callee-saved registers after the calls
    stp x21, x22, [x20, #120]
    stp x23, x24, [x20, #136]
    stp x25, x26, [x20, #152]
    stp x27, x28, [x20, #168]
    add sp, sp, #64
    ldp x27, x28, [sp, #80]
    ldp x25, x26, [sp, #64]
    ldp x23, x24, [sp, #48]
    ldp x21, x22, [sp, #32]
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #96
    ret
END SYM(pb_stack_frame)

// =====================================================================================================================
// Multi-range BLR dispatch
// =====================================================================================================================

// x0 = x0 + 3 * x1 + 7, x1 = 0x71.
BEGIN SYM(pb_disp_main)
Lpb_disp_main_l:
    add x0, x0, x1, lsl #1
    add x0, x0, x1
    add x0, x0, #7
    mov x1, #0x71
    ret
END SYM(pb_disp_main)

// Replaced at run time through fn_register. Original: x0 = x0 ^ 0xff, x1 = 0x72.
BEGIN SYM(pb_disp_replace)
    eor x0, x0, #0xff
    mov x1, #0x72
    ret
END SYM(pb_disp_replace)

// Adds 100 and tail-calls pb_disp_main through BR.
BEGIN SYM(pb_disp_tail)
    add x0, x0, #100
    adr x9, Lpb_disp_main_l
    br x9
END SYM(pb_disp_tail)

// x0 = table of {target, argument} pairs, x1 = count, x2 = out (4 x-words per call: x0, x1, SP delta, sentinel).
// Returns the number of calls made.
BEGIN SYM(pb_dispatch_loop)
    stp x29, x30, [sp, #-64]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    mov x19, x0
    mov x20, x1
    mov x21, x2
    mov x22, #0
    mov x23, sp
    movz x24, #0xdef0
    movk x24, #0x9abc, lsl #16
    movk x24, #0x5678, lsl #32
    movk x24, #0x1234, lsl #48
    cbz x20, 2f
1:
    add x9, x19, x22, lsl #4
    ldp x16, x0, [x9]
    mov x1, x22
    blr x16
MARK SYM(pb_dispatch_ret)
    mov x10, sp
    sub x10, x10, x23
    add x11, x21, x22, lsl #5
    stp x0, x1, [x11]
    stp x10, x24, [x11, #16]
    add x22, x22, #1
    cmp x22, x20
    b.lo 1b
2:
    mov x0, x22
    ldp x23, x24, [sp, #48]
    ldp x21, x22, [sp, #32]
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #64
    ret
END SYM(pb_dispatch_loop)
