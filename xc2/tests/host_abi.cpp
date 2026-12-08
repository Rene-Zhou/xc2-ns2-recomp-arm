// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the lifted-code header on native hosts: the vector layout, 128-bit exclusives on an aligned synthetic cell,
// and the bit-exact floating-point helpers of fpexact.h / neon.h. On AArch64 hosts every helper result is compared bit
// for bit (NaN sign, quiet bit and payload, signed zeros) with the instruction it stands for, run on the host CPU through
// inline assembly. Everywhere, hand-checked edge values and digests of the full sweeps (taken on Apple M5 hardware;
// every conforming Armv8.0 FP unit with FPCR = 0 gives the same) pin the results down.
#include <nxrecomp/ctx.h>

#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

static_assert(sizeof(void *) == 8);
static_assert(sizeof(V128) == 16 && alignof(V128) == 16);
static_assert(offsetof(Ctx, x) == 0 && offsetof(Ctx, v) == 32 * 8 && offsetof(Ctx, N) == 32 * 8 + 32 * 16);

namespace {

int g_failures = 0;
long g_checks = 0;

#define EXPECT(cond, ...)                                       \
    do {                                                        \
        ++g_checks;                                             \
        if (!(cond)) {                                          \
            if (++g_failures <= 60) {                           \
                std::fprintf(stderr, "FAIL line %d: ", __LINE__); \
                std::fprintf(stderr, __VA_ARGS__);              \
                std::fputc('\n', stderr);                       \
            }                                                   \
        }                                                       \
    } while (0)

using u64 = unsigned long long;

bool check_exclusives() {
    Ctx ctx{};
    alignas(16) unsigned __int128 cell = (static_cast<unsigned __int128>(2) << 64) | 1;
    const auto addr = reinterpret_cast<uintptr_t>(&cell);
    uint64_t lo, hi;
    ldxp128(&ctx, addr, &lo, &hi);
    if (lo != 1 || hi != 2 || stxp64(&ctx, addr, 3, 4) != 0) {
        std::fputs("128-bit exclusive load/store failed\n", stderr);
        return false;
    }
    ldxp128(&ctx, addr, &lo, &hi);
    if (lo != 3 || hi != 4) {
        std::fputs("128-bit store changed the wrong lanes\n", stderr);
        return false;
    }
    cell = 5;  // A write between the exclusive load and store must make the store fail.
    if (stxp64(&ctx, addr, 6, 7) == 0 || cell != 5) {
        std::fputs("exclusive store overwrote a changed value\n", stderr);
        return false;
    }
    return true;
}

// ---- inputs (volatile, so no FP expression is folded at compile time with the compiler's own NaN rules) -------------
volatile uint32_t kF32[] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x3fc00000, 0x40000000, 0x3f000000, 0x40400000,
    0x7f7fffff, 0xff7fffff, 0x00800000, 0x00000001, 0x807fffff, 0x00400000, 0x7f800000, 0xff800000,
    0x7fc00000, 0x7fc12345, 0xffc00001, 0x7f800001, 0x7fa00000, 0xff812345, 0x3dcccccd, 0xc0700000,
    0x4b800001, 0x40200000, 0x40600000, 0xbf000000, 0x477fe000, 0x477ff000, 0x33800000, 0x387fc000,
};
volatile uint64_t kF64[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
    0x3ff8000000000000ull, 0x4000000000000000ull, 0x7fefffffffffffffull, 0xffefffffffffffffull,
    0x0010000000000000ull, 0x0000000000000001ull, 0x800fffffffffffffull, 0x7ff0000000000000ull,
    0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff8000012345678ull, 0xfff8000000000001ull,
    0x7ff0000000000001ull, 0x7ff4000000000000ull, 0xfff0000000abcdefull, 0x3fb999999999999aull,
    0xc00e000000000000ull, 0x4004000000000000ull, 0x400c000000000000ull, 0xbfe0000000000000ull,
    0x7e37e43c8800759cull, 0x01a56e1fc2f8f359ull, 0x40effe0000000000ull, 0x47efffffe0000000ull,
    0x47efffffefffffffull, 0x36a0000000000000ull, 0x3690000000000000ull, 0x00000000000007e8ull,
};
constexpr int kN = 32;
static_assert(std::size(kF32) == kN && std::size(kF64) == kN);

uint64_t g_rng = 0x2545f4914f6cdd1dull;
uint64_t rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}
// A random value with a random exponent: the regions near zero, one and the extremes all get hit.
uint32_t rnd32() {
    const uint64_t r = rnd();
    switch (r & 7) {
    case 0: return kF32[(r >> 3) % kN];
    case 1: return uint32_t(r >> 32) & 0x807fffffu;                      // subnormal
    case 2: return (uint32_t(r >> 32) & 0x807fffffu) | 0x7f800000u;      // infinity / NaN
    default: return uint32_t(r >> 32);
    }
}
uint64_t rnd64() {
    const uint64_t r = rnd();
    switch (r & 7) {
    case 0: return kF64[(r >> 3) % kN];
    case 1: return rnd() & 0x800fffffffffffffull;
    case 2: return (rnd() & 0x800fffffffffffffull) | 0x7ff0000000000000ull;
    default: return rnd();
    }
}

struct Digest {
    uint64_t h = 0xcbf29ce484222325ull;
    void add(uint64_t v) {
        for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    }
};

float f32(uint32_t b) { return std::bit_cast<float>(b); }
double f64(uint64_t b) { return std::bit_cast<double>(b); }
uint32_t b32(float f) { return std::bit_cast<uint32_t>(f); }
uint64_t b64(double d) { return std::bit_cast<uint64_t>(d); }

// ---- scalar helpers and their instructions --------------------------------------------------------------------------
enum Op2 { ADD, SUB, MUL, DIV, MAX, MIN, MAXNM, MINNM, RECPS, RSQRTS, kOp2 };
const char* const kOp2Names[] = {"fadd", "fsub", "fmul", "fdiv", "fmax", "fmin", "fmaxnm", "fminnm", "frecps", "frsqrts"};

uint32_t helper2_32(int op, uint32_t a, uint32_t b) {
    const float x = f32(a), y = f32(b);
    switch (op) {
    case ADD: return b32(fp_add32(x, y));
    case SUB: return b32(fp_sub32(x, y));
    case MUL: return b32(fp_mul32(x, y));
    case DIV: return b32(fp_div32(x, y));
    case MAX: return b32(fp_maxmin32(x, y, 0, 0));
    case MIN: return b32(fp_maxmin32(x, y, 1, 0));
    case MAXNM: return b32(fp_maxmin32(x, y, 0, 1));
    case MINNM: return b32(fp_maxmin32(x, y, 1, 1));
    case RECPS: return b32(fp_recps32(x, y));
    default: return b32(fp_rsqrts32(x, y));
    }
}
uint64_t helper2_64(int op, uint64_t a, uint64_t b) {
    const double x = f64(a), y = f64(b);
    switch (op) {
    case ADD: return b64(fp_add64(x, y));
    case SUB: return b64(fp_sub64(x, y));
    case MUL: return b64(fp_mul64(x, y));
    case DIV: return b64(fp_div64(x, y));
    case MAX: return b64(fp_maxmin64(x, y, 0, 0));
    case MIN: return b64(fp_maxmin64(x, y, 1, 0));
    case MAXNM: return b64(fp_maxmin64(x, y, 0, 1));
    case MINNM: return b64(fp_maxmin64(x, y, 1, 1));
    case RECPS: return b64(fp_recps64(x, y));
    default: return b64(fp_rsqrts64(x, y));
    }
}

#if defined(__aarch64__)
constexpr bool kHardware = true;
#define HW2(insn, mod, T)                                                                         \
    do {                                                                                          \
        asm volatile(insn " %" mod "0, %" mod "1, %" mod "2" : "=w"(r) : "w"(x), "w"(y));          \
    } while (0)
uint32_t hw2_32(int op, uint32_t a, uint32_t b) {
    float x = f32(a), y = f32(b), r;
    switch (op) {
    case ADD: HW2("fadd", "s", float); break;
    case SUB: HW2("fsub", "s", float); break;
    case MUL: HW2("fmul", "s", float); break;
    case DIV: HW2("fdiv", "s", float); break;
    case MAX: HW2("fmax", "s", float); break;
    case MIN: HW2("fmin", "s", float); break;
    case MAXNM: HW2("fmaxnm", "s", float); break;
    case MINNM: HW2("fminnm", "s", float); break;
    case RECPS: HW2("frecps", "s", float); break;
    default: HW2("frsqrts", "s", float); break;
    }
    return b32(r);
}
uint64_t hw2_64(int op, uint64_t a, uint64_t b) {
    double x = f64(a), y = f64(b), r;
    switch (op) {
    case ADD: HW2("fadd", "d", double); break;
    case SUB: HW2("fsub", "d", double); break;
    case MUL: HW2("fmul", "d", double); break;
    case DIV: HW2("fdiv", "d", double); break;
    case MAX: HW2("fmax", "d", double); break;
    case MIN: HW2("fmin", "d", double); break;
    case MAXNM: HW2("fmaxnm", "d", double); break;
    case MINNM: HW2("fminnm", "d", double); break;
    case RECPS: HW2("frecps", "d", double); break;
    default: HW2("frsqrts", "d", double); break;
    }
    return b64(r);
}
uint32_t hw_fma32(uint32_t n, uint32_t m, uint32_t a) {
    float x = f32(n), y = f32(m), z = f32(a), r;
    asm volatile("fmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(x), "w"(y), "w"(z));
    return b32(r);
}
uint64_t hw_fma64(uint64_t n, uint64_t m, uint64_t a) {
    double x = f64(n), y = f64(m), z = f64(a), r;
    asm volatile("fmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(x), "w"(y), "w"(z));
    return b64(r);
}
uint32_t hw_recpe32(uint32_t a) { float x = f32(a), r; asm volatile("frecpe %s0, %s1" : "=w"(r) : "w"(x)); return b32(r); }
uint32_t hw_rsqrte32(uint32_t a) { float x = f32(a), r; asm volatile("frsqrte %s0, %s1" : "=w"(r) : "w"(x)); return b32(r); }
uint64_t hw_recpe64(uint64_t a) { double x = f64(a), r; asm volatile("frecpe %d0, %d1" : "=w"(r) : "w"(x)); return b64(r); }
uint64_t hw_rsqrte64(uint64_t a) { double x = f64(a), r; asm volatile("frsqrte %d0, %d1" : "=w"(r) : "w"(x)); return b64(r); }
// Conversions through H registers: the write of an H register clears the rest of the vector register, so the 32-bit
// view of the result is the half-precision bit pattern.
uint16_t hw_s2h(uint32_t a) { float x = f32(a), r; asm volatile("fcvt %h0, %s1" : "=w"(r) : "w"(x)); return uint16_t(b32(r)); }
uint16_t hw_d2h(uint64_t a) { double x = f64(a); float r; asm volatile("fcvt %h0, %d1" : "=w"(r) : "w"(x)); return uint16_t(b32(r)); }
uint32_t hw_h2s(uint16_t h) { float x = f32(h), r; asm volatile("fcvt %s0, %h1" : "=w"(r) : "w"(x)); return b32(r); }
uint64_t hw_h2d(uint16_t h) { float x = f32(h); double r; asm volatile("fcvt %d0, %h1" : "=w"(r) : "w"(x)); return b64(r); }
uint32_t hw_rbit32(uint32_t v) { uint32_t r; asm volatile("rbit %w0, %w1" : "=r"(r) : "r"(v)); return r; }
uint64_t hw_rbit64(uint64_t v) { uint64_t r; asm volatile("rbit %x0, %x1" : "=r"(r) : "r"(v)); return r; }
#else
constexpr bool kHardware = false;
#endif

void test_scalar(Digest& dg) {
    // Hand-checked against the Arm pseudocode (FPMax / FPMin / FPMaxNum / FPMinNum, FPProcessNaNs, FPMulAdd,
    // FPRecipEstimate, FPRSqrtEstimate, FPRecipStepFused, FPRSqrtStepFused, FPConvert, FPConvertNaN).
    const struct { int op; uint32_t a, b, want; } spots32[] = {
        {MAX, 0x00000000, 0x80000000, 0x00000000}, {MIN, 0x00000000, 0x80000000, 0x80000000},
        {MAX, 0x80000000, 0x00000000, 0x00000000}, {MIN, 0x80000000, 0x00000000, 0x80000000},
        {MAX, 0x7fc12345, 0x3f800000, 0x7fc12345}, {MAXNM, 0x7fc12345, 0x3f800000, 0x3f800000},
        {MINNM, 0x3f800000, 0xffc00001, 0x3f800000}, {MIN, 0xffc00001, 0x40000000, 0xffc00001},
        {MAX, 0x3f800000, 0x7f800001, 0x7fc00001}, {MAXNM, 0x3f800000, 0x7f800001, 0x7fc00001},
        {MINNM, 0x7fc00002, 0xff800003, 0xffc00003}, {MAX, 0x7fc00002, 0x7fc00003, 0x7fc00002},
        {ADD, 0x7f800000, 0xff800000, 0x7fc00000}, {MUL, 0x00000000, 0x7f800000, 0x7fc00000},
        {DIV, 0x00000000, 0x80000000, 0x7fc00000}, {SUB, 0xffc00001, 0x7fc00002, 0xffc00001},
        {ADD, 0x3f800000, 0x7fa00000, 0x7fe00000}, {MUL, 0x00000000, 0x80000000, 0x80000000},
        {ADD, 0x00000000, 0x80000000, 0x00000000}, {DIV, 0x3f800000, 0x80000000, 0xff800000},
        {RECPS, 0x7f800000, 0x00000000, 0x40000000}, {RECPS, 0x3fc00000, 0x40000000, 0xbf800000},
        {RSQRTS, 0x00000000, 0xff800000, 0x3fc00000}, {RSQRTS, 0x3f800000, 0x3f800000, 0x3f800000},
        {RECPS, 0x7fc12345, 0x3f800000, 0xffc12345},
    };
    for (const auto& s : spots32)
        EXPECT(helper2_32(s.op, s.a, s.b) == s.want, "%s(0x%08x, 0x%08x) = 0x%08x, want 0x%08x", kOp2Names[s.op], s.a, s.b,
               helper2_32(s.op, s.a, s.b), s.want);
    const struct { int op; uint64_t a, b, want; } spots64[] = {
        {MAX, 0x0000000000000000ull, 0x8000000000000000ull, 0x0000000000000000ull},
        {MIN, 0x0000000000000000ull, 0x8000000000000000ull, 0x8000000000000000ull},
        {MAXNM, 0x7ff8000012345678ull, 0x3ff0000000000000ull, 0x3ff0000000000000ull},
        {MAXNM, 0x3ff0000000000000ull, 0x7ff0000000000001ull, 0x7ff8000000000001ull},
        {MIN, 0xfff8000000000001ull, 0x4000000000000000ull, 0xfff8000000000001ull},
        {ADD, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull},
        {RECPS, 0x0000000000000000ull, 0xfff0000000000000ull, 0x4000000000000000ull},
        {RSQRTS, 0x7ff0000000000000ull, 0x8000000000000000ull, 0x3ff8000000000000ull},
    };
    for (const auto& s : spots64)
        EXPECT(helper2_64(s.op, s.a, s.b) == s.want, "%s(0x%016llx, 0x%016llx) = 0x%016llx, want 0x%016llx", kOp2Names[s.op],
               (u64)s.a, (u64)s.b, (u64)helper2_64(s.op, s.a, s.b), (u64)s.want);
    // FMA: the addend is the first NaN operand; a quiet NaN addend with inf * 0 gives the default NaN.
    EXPECT(b32(fp_fma32(f32(0x7f800000), f32(0), f32(0x7fc0beef))) == 0x7fc00000, "fma(inf, 0, qnan)");
    EXPECT(b32(fp_fma32(f32(0x7fc11111), f32(0x3f800000), f32(0x7fc22222))) == 0x7fc22222, "fma NaN order");
    EXPECT(b32(fp_fma32(f32(0x7fc11111), f32(0x3f800000), f32(0x7f800005))) == 0x7fc00005, "fma sNaN addend");
    EXPECT(b32(fp_fma32(f32(0x3f800000), f32(0x7f800001), f32(0x7fc22222))) == 0x7fc00001, "fma sNaN before qNaN");
    EXPECT(b64(fp_fma64(f64(0x0000000000000000ull), f64(0xfff0000000000000ull), f64(0x7ff8000000000123ull))) ==
               0x7ff8000000000000ull, "fma64(0, -inf, qnan)");
    // Estimates.
    EXPECT(b32(recpe_f(f32(0x3f800000))) == 0x3f7f8000 && b32(rsqrte_f(f32(0x3f800000))) == 0x3f7f8000, "estimates of 1.0f");
    EXPECT(b64(recpe_d(f64(0x3ff0000000000000ull))) == 0x3feff00000000000ull &&
               b64(rsqrte_d(f64(0x3ff0000000000000ull))) == 0x3feff00000000000ull, "estimates of 1.0");
    EXPECT(b32(recpe_f(f32(0x80000000))) == 0xff800000 && b32(recpe_f(f32(0x7f800000))) == 0, "frecpe of -0 / inf");
    EXPECT(b32(rsqrte_f(f32(0xbf800000))) == 0x7fc00000 && b32(rsqrte_f(f32(0x7f800000))) == 0, "frsqrte of -1 / inf");
    EXPECT(b32(recpe_f(f32(0x00000001))) == 0x7f800000 && b32(recpe_f(f32(0x7f800001))) == 0x7fc00001, "frecpe of tiny / sNaN");
    // Half precision.
    EXPECT(fp_to_half_bits(0x477ff000, 0) == 0x7c00 && fp_to_half_bits(0x477fe000, 0) == 0x7bff, "half overflow boundary");
    EXPECT(fp_to_half_bits(0x33800000, 0) == 0x0001 && fp_to_half_bits(0x33000000, 0) == 0x0000 &&
               fp_to_half_bits(0x33400000, 0) == 0x0001 && fp_to_half_bits(0xb3000001, 0) == 0x8001, "half subnormal rounding");
    EXPECT(fp_to_half_bits(0x7fc12345, 0) == 0x7e09 && fp_to_half_bits(0xff800001, 0) == 0xfe00, "half NaN payload / sign");
    EXPECT(fp_to_half_bits(0x7ff4000000000000ull, 1) == 0x7f00 && fp_to_half_bits(0x40effe0000000000ull, 1) == 0x7c00,
           "half from double");
    EXPECT(fp_from_half_bits(0x7d01, 0) == 0x7fe02000 && fp_from_half_bits(0x7d01, 1) == 0x7ffc040000000000ull,
           "half sNaN to single / double");
    EXPECT(fp_from_half_bits(0x0001, 0) == 0x33800000 && fp_from_half_bits(0x8400, 0) == 0xb8800000 &&
               fp_from_half_bits(0xfc00, 1) == 0xfff0000000000000ull, "half subnormal / normal / infinity");
    // RBIT.
    EXPECT(rbit32(0x80000001u) == 0x80000001u && rbit32(1) == 0x80000000u && rbit32(0x12345678u) == 0x1e6a2c48u, "rbit32");
    EXPECT(rbit64(1) == 0x8000000000000000ull && rbit64(0x0123456789abcdefull) == 0xf7b3d591e6a2c480ull, "rbit64");

    // Sweeps: every table pair (and triple for FMA), then random patterns.
    for (int op = 0; op < kOp2; ++op) {
        auto one = [&](uint32_t a, uint32_t b, uint64_t c, uint64_t d) {
            const uint32_t h32 = helper2_32(op, a, b);
            const uint64_t h64 = helper2_64(op, c, d);
            dg.add(h32);
            dg.add(h64);
#if defined(__aarch64__)
            const uint32_t w32 = hw2_32(op, a, b);
            const uint64_t w64 = hw2_64(op, c, d);
            EXPECT(h32 == w32, "%s s(0x%08x, 0x%08x): helper 0x%08x, hardware 0x%08x", kOp2Names[op], a, b, h32, w32);
            EXPECT(h64 == w64, "%s d(0x%016llx, 0x%016llx): helper 0x%016llx, hardware 0x%016llx", kOp2Names[op], (u64)c,
                   (u64)d, (u64)h64, (u64)w64);
#endif
        };
        for (int i = 0; i < kN; ++i)
            for (int j = 0; j < kN; ++j) one(kF32[i], kF32[j], kF64[i], kF64[j]);
        for (int k = 0; k < 20000; ++k) one(rnd32(), rnd32(), rnd64(), rnd64());
    }
    auto fma_one = [&](uint32_t n, uint32_t m, uint32_t a, uint64_t n2, uint64_t m2, uint64_t a2) {
        const uint32_t h32 = b32(fp_fma32(f32(n), f32(m), f32(a)));
        const uint64_t h64 = b64(fp_fma64(f64(n2), f64(m2), f64(a2)));
        dg.add(h32);
        dg.add(h64);
#if defined(__aarch64__)
        EXPECT(h32 == hw_fma32(n, m, a), "fmadd s(0x%08x, 0x%08x, 0x%08x): helper 0x%08x, hardware 0x%08x", n, m, a, h32,
               hw_fma32(n, m, a));
        EXPECT(h64 == hw_fma64(n2, m2, a2), "fmadd d(0x%016llx, 0x%016llx, 0x%016llx): helper 0x%016llx, hardware 0x%016llx",
               (u64)n2, (u64)m2, (u64)a2, (u64)h64, (u64)hw_fma64(n2, m2, a2));
#endif
    };
    for (int i = 0; i < kN; ++i)
        for (int j = 0; j < kN; ++j)
            for (int k = 0; k < kN; ++k) fma_one(kF32[i], kF32[j], kF32[k], kF64[i], kF64[j], kF64[k]);
    for (int k = 0; k < 50000; ++k) fma_one(rnd32(), rnd32(), rnd32(), rnd64(), rnd64(), rnd64());

    // Estimates: every exponent with every leading-9-bit fraction (the only bits the estimate reads), both signs.
    for (uint32_t sign = 0; sign < 2; ++sign)
        for (uint32_t e = 0; e < 256; ++e)
            for (uint32_t top = 0; top < 512; ++top) {
                const uint32_t a = sign << 31 | e << 23 | top << 14 | uint32_t(rnd() & 0x3fff);
                const uint32_t re = b32(recpe_f(f32(a))), rs = b32(rsqrte_f(f32(a)));
                dg.add(uint64_t(re) << 32 | rs);
#if defined(__aarch64__)
                EXPECT(re == hw_recpe32(a), "frecpe s(0x%08x): helper 0x%08x, hardware 0x%08x", a, re, hw_recpe32(a));
                EXPECT(rs == hw_rsqrte32(a), "frsqrte s(0x%08x): helper 0x%08x, hardware 0x%08x", a, rs, hw_rsqrte32(a));
#endif
            }
    for (uint64_t sign = 0; sign < 2; ++sign)
        for (uint64_t e = 0; e < 2048; ++e)
            for (uint64_t top = 0; top < 512; top += (e > 8 && e < 2040) ? 7 : 1) {
                const uint64_t a = sign << 63 | e << 52 | top << 43 | (rnd() & ((1ull << 43) - 1));
                const uint64_t re = b64(recpe_d(f64(a))), rs = b64(rsqrte_d(f64(a)));
                dg.add(re ^ (rs << 1));
#if defined(__aarch64__)
                EXPECT(re == hw_recpe64(a), "frecpe d(0x%016llx): helper 0x%016llx, hardware 0x%016llx", (u64)a, (u64)re,
                       (u64)hw_recpe64(a));
                EXPECT(rs == hw_rsqrte64(a), "frsqrte d(0x%016llx): helper 0x%016llx, hardware 0x%016llx", (u64)a, (u64)rs,
                       (u64)hw_rsqrte64(a));
#endif
            }

    // Half precision: every half pattern up, and every single exponent (plus the rounding-relevant fraction bits) down.
    for (uint32_t h = 0; h < 0x10000; ++h) {
        const uint32_t s = uint32_t(fp_from_half_bits(uint16_t(h), 0));
        const uint64_t d = fp_from_half_bits(uint16_t(h), 1);
        dg.add(uint64_t(s) << 32 ^ d);
#if defined(__aarch64__)
        EXPECT(s == hw_h2s(uint16_t(h)), "fcvt s, h(0x%04x): helper 0x%08x, hardware 0x%08x", h, s, hw_h2s(uint16_t(h)));
        EXPECT(d == hw_h2d(uint16_t(h)), "fcvt d, h(0x%04x): helper 0x%016llx, hardware 0x%016llx", h, (u64)d,
               (u64)hw_h2d(uint16_t(h)));
#endif
    }
    const uint32_t frac_edges[] = {0, 1, 0xfff, 0x1000, 0x1001, 0x1fff, 0x2000, 0x2001, 0x3fff, 0x7fe000, 0x7fefff,
                                   0x7ff000, 0x7ff001, 0x7fffff, 0x400000, 0x401000, 0x3fffff};
    for (uint32_t sign = 0; sign < 2; ++sign)
        for (uint32_t e = 0; e < 256; ++e)
            for (int k = 0; k < 600; ++k) {
                const uint32_t frac = k < int(std::size(frac_edges)) ? frac_edges[k] : uint32_t(rnd() & 0x7fffff);
                const uint32_t a = sign << 31 | e << 23 | frac;
                const uint16_t h = fp_to_half_bits(a, 0);
                dg.add(h);
#if defined(__aarch64__)
                EXPECT(h == hw_s2h(a), "fcvt h, s(0x%08x): helper 0x%04x, hardware 0x%04x", a, h, hw_s2h(a));
#endif
            }
    for (uint64_t sign = 0; sign < 2; ++sign)
        for (uint64_t e = 0; e < 2048; ++e)
            for (int k = 0; k < ((e > 990 && e < 1060) || e == 0 || e == 2047 ? 600 : 24); ++k) {
                const uint64_t frac = k == 0 ? 0 : k == 1 ? (1ull << 41) : k == 2 ? (1ull << 41) + 1 : k == 3 ? (1ull << 42) - 1
                                                                                                                 : (rnd() & ((1ull << 52) - 1));
                const uint64_t a = sign << 63 | e << 52 | frac;
                const uint16_t h = fp_to_half_bits(a, 1);
                dg.add(h);
#if defined(__aarch64__)
                EXPECT(h == hw_d2h(a), "fcvt h, d(0x%016llx): helper 0x%04x, hardware 0x%04x", (u64)a, h, hw_d2h(a));
#endif
            }
    for (int k = 0; k < 100000; ++k) {
        const uint64_t v = rnd();
        const uint32_t r32 = rbit32(uint32_t(v));
        const uint64_t r64 = rbit64(v);
        dg.add(r32 ^ r64);
#if defined(__aarch64__)
        EXPECT(r32 == hw_rbit32(uint32_t(v)) && r64 == hw_rbit64(v), "rbit(0x%016llx)", (u64)v);
#endif
    }
}

// ---- v_f3v / v_f3e and the vector instructions -----------------------------------------------------------------------
const int kVecOps[] = {F_ADD, F_SUB, F_MUL, F_DIV, F_MLA, F_MLS, F_MAX, F_MIN, F_MAXNM, F_MINNM, F_ABD, F_ADDP,
                       F_CMEQ, F_CMGE, F_CMGT, F_RECPS, F_RSQRTS};
const char* vec_name(int op) {
    switch (op) {
    case F_ADD: return "fadd";
    case F_SUB: return "fsub";
    case F_MUL: return "fmul";
    case F_DIV: return "fdiv";
    case F_MLA: return "fmla";
    case F_MLS: return "fmls";
    case F_MAX: return "fmax";
    case F_MIN: return "fmin";
    case F_MAXNM: return "fmaxnm";
    case F_MINNM: return "fminnm";
    case F_ABD: return "fabd";
    case F_ADDP: return "faddp";
    case F_CMEQ: return "fcmeq";
    case F_CMGE: return "fcmge";
    case F_CMGT: return "fcmgt";
    case F_RECPS: return "frecps";
    default: return "frsqrts";
    }
}

#if defined(__aarch64__)
// d is read (the accumulator of FMLA / FMLS, garbage elsewhere) and written whole: a 64-bit form must clear bits 64..127.
#define NV3(insn, arr)                                                                                   \
    asm volatile("ldr q0, [%1]\n\tldr q1, [%2]\n\tldr q2, [%0]\n\t" insn " v2." arr ", v0." arr ", v1." arr \
                 "\n\tstr q2, [%0]"                                                                      \
                 :                                                                                       \
                 : "r"(d), "r"(a), "r"(b)                                                                \
                 : "v0", "v1", "v2", "memory")
#define NV3_OPS(arr)                                  \
    switch (op) {                                     \
    case F_ADD: NV3("fadd", arr); break;              \
    case F_SUB: NV3("fsub", arr); break;              \
    case F_MUL: NV3("fmul", arr); break;              \
    case F_DIV: NV3("fdiv", arr); break;              \
    case F_MLA: NV3("fmla", arr); break;              \
    case F_MLS: NV3("fmls", arr); break;              \
    case F_MAX: NV3("fmax", arr); break;              \
    case F_MIN: NV3("fmin", arr); break;              \
    case F_MAXNM: NV3("fmaxnm", arr); break;          \
    case F_MINNM: NV3("fminnm", arr); break;          \
    case F_ABD: NV3("fabd", arr); break;              \
    case F_ADDP: NV3("faddp", arr); break;            \
    case F_CMEQ: NV3("fcmeq", arr); break;            \
    case F_CMGE: NV3("fcmge", arr); break;            \
    case F_CMGT: NV3("fcmgt", arr); break;            \
    case F_RECPS: NV3("frecps", arr); break;          \
    case F_RSQRTS: NV3("frsqrts", arr); break;        \
    }
void hw_f3v(V128* d, const V128* a, const V128* b, int op, int dbl, int n) {
    if (dbl) { NV3_OPS("2d") }
    else if (n == 4) { NV3_OPS("4s") }
    else { NV3_OPS("2s") }
}
#define NV3E(insn, arr, el)                                                                              \
    asm volatile("ldr q0, [%1]\n\tldr q1, [%2]\n\tldr q2, [%0]\n\t" insn " v2." arr ", v0." arr ", v1." el \
                 "\n\tstr q2, [%0]"                                                                      \
                 :                                                                                       \
                 : "r"(d), "r"(a), "r"(b)                                                                \
                 : "v0", "v1", "v2", "memory")
#define NV3E_IDX(insn, arr, sz)                          \
    switch (idx) {                                       \
    case 0: NV3E(insn, arr, sz "[0]"); break;            \
    case 1: NV3E(insn, arr, sz "[1]"); break;            \
    case 2: NV3E(insn, arr, sz "[2]"); break;            \
    default: NV3E(insn, arr, sz "[3]"); break;           \
    }
#define NV3E_ARR(insn)                                          \
    if (dbl) {                                                  \
        if (idx == 0) NV3E(insn, "2d", "d[0]");                 \
        else NV3E(insn, "2d", "d[1]");                          \
    } else if (n == 4) {                                        \
        NV3E_IDX(insn, "4s", "s")                               \
    } else {                                                    \
        NV3E_IDX(insn, "2s", "s")                               \
    }
// The by-element encodings (FMUL / FMLA / FMLS); every other op is the vector instruction on the broadcast element.
void hw_f3e(V128* d, const V128* a, const V128* b, int idx, int op, int dbl, int n) {
    switch (op) {
    case F_MUL: NV3E_ARR("fmul") return;
    case F_MLA: NV3E_ARR("fmla") return;
    case F_MLS: NV3E_ARR("fmls") return;
    default: {
        V128 bb;
        for (int i = 0; i < 4; ++i) {
            if (dbl) bb.d[i & 1] = b->d[idx];
            else bb.w[i] = b->w[idx];
        }
        hw_f3v(d, a, &bb, op, dbl, n);
    }
    }
}
#endif

[[maybe_unused]] bool same(const V128& x, const V128& y) { return x.d[0] == y.d[0] && x.d[1] == y.d[1]; }

void test_vector(Digest& dg) {
    const V128 garbage = [] {
        V128 v;
        v.d[0] = 0xdeadbeefcafebabeull;
        v.d[1] = 0x7ff00000ffc00001ull;
        return v;
    }();
    // The 64-bit forms clear the upper half whatever the destination held; the spot lanes are hand-checked.
    {
        V128 a{}, b{}, d = garbage;
        a.w[0] = 0x00000000; a.w[1] = 0x7fc12345; a.w[2] = 0x3f800000; a.w[3] = 0x3f800000;
        b.w[0] = 0x80000000; b.w[1] = 0x3f800000; b.w[2] = 0x7f800001; b.w[3] = 0x3f800000;
        v_f3v(&d, &a, &b, F_MAXNM, 0, 2);
        EXPECT(d.w[0] == 0 && d.w[1] == 0x3f800000 && d.d[1] == 0, "fmaxnm.2s: %08x %08x upper %016llx", d.w[0], d.w[1],
               (u64)d.d[1]);
        d = garbage;
        v_f3v(&d, &a, &b, F_MIN, 0, 4);
        EXPECT(d.w[0] == 0x80000000 && d.w[1] == 0x7fc12345 && d.w[2] == 0x7fc00001 && d.w[3] == 0x3f800000, "fmin.4s");
        d = garbage;
        v_f3v(&d, &a, &b, F_ADDP, 0, 2);
        EXPECT(d.w[0] == 0x7fc12345 && d.w[1] == 0x3f800000 && d.d[1] == 0, "faddp.2s: %08x %08x upper %016llx", d.w[0],
               d.w[1], (u64)d.d[1]);
        d = garbage;
        v_f3e(&d, &a, &b, 2, F_MUL, 0, 2);
        EXPECT(d.w[0] == 0x7fc00001 && d.w[1] == 0x7fc00001 && d.d[1] == 0, "fmul.2s by element s[2] (sNaN)");
        V128 x{}, y{};
        x.d[0] = 0x8000000000000000ull; x.d[1] = 0x7ff8000012345678ull;
        y.d[0] = 0x0000000000000000ull; y.d[1] = 0x3ff0000000000000ull;
        d = garbage;
        v_f3v(&d, &x, &y, F_MAX, 1, 2);
        EXPECT(d.d[0] == 0 && d.d[1] == 0x7ff8000012345678ull, "fmax.2d");
        d = garbage;
        v_f3v(&d, &x, &y, F_CMGE, 1, 2);
        EXPECT(d.d[0] == ~0ull && d.d[1] == 0, "fcmge.2d");
    }

    const struct { int dbl, n; const char* arr; } forms[] = {{0, 2, "2s"}, {0, 4, "4s"}, {1, 2, "2d"}};
    for (const auto& form : forms)
        for (int op : kVecOps) {
            const int lanes = form.dbl ? 2 : 4;
            const int pairs = kN * kN;
            for (int r = 0; r * lanes < pairs + 4000; ++r) {
                V128 a, b, acc;
                for (int k = 0; k < lanes; ++k) {
                    const int p = r * lanes + k;
                    const bool table = p < pairs;
                    if (form.dbl) {
                        a.d[k] = table ? kF64[p / kN] : rnd64();
                        b.d[k] = table ? kF64[p % kN] : rnd64();
                        acc.d[k] = table ? kF64[(p * 7 + 3) % kN] : rnd64();
                    } else {
                        a.w[k] = table ? kF32[p / kN] : rnd32();
                        b.w[k] = table ? kF32[p % kN] : rnd32();
                        acc.w[k] = table ? kF32[(p * 7 + 3) % kN] : rnd32();
                    }
                }
                if (form.n == 2 && !form.dbl) acc.d[1] = garbage.d[1];
                V128 d = acc;
                v_f3v(&d, &a, &b, op, form.dbl, form.n);
                dg.add(d.d[0]);
                dg.add(d.d[1]);
                if (form.n == 2 && !form.dbl)
                    EXPECT(d.d[1] == 0, "v_f3v %s.2s left 0x%016llx in the upper half", vec_name(op), (u64)d.d[1]);
                const int idx = r % lanes;
                V128 e = acc;
                v_f3e(&e, &a, &b, idx, op, form.dbl, form.n);
                dg.add(e.d[0] ^ e.d[1]);
#if defined(__aarch64__)
                V128 hw = acc, hwe = acc;
                hw_f3v(&hw, &a, &b, op, form.dbl, form.n);
                hw_f3e(&hwe, &a, &b, idx, op, form.dbl, form.n);
                EXPECT(same(d, hw), "v_f3v %s.%s run %d: helper %016llx:%016llx, hardware %016llx:%016llx", vec_name(op),
                       form.arr, r, (u64)d.d[1], (u64)d.d[0], (u64)hw.d[1], (u64)hw.d[0]);
                EXPECT(same(e, hwe), "v_f3e %s.%s [%d] run %d: helper %016llx:%016llx, hardware %016llx:%016llx",
                       vec_name(op), form.arr, idx, r, (u64)e.d[1], (u64)e.d[0], (u64)hwe.d[1], (u64)hwe.d[0]);
#endif
            }
        }
}

// Digests of the sweeps above, taken on hardware (see the file comment).
constexpr uint64_t kScalarDigest = 0x09e4bac8a17f95c4ull;
constexpr uint64_t kVectorDigest = 0x7b9f7db9a3c8b2e0ull;

}  // namespace

int main() {
    if (!check_exclusives()) return 1;
    Digest scalar, vector;
    test_scalar(scalar);
    test_vector(vector);
    if (std::getenv("HOST_ABI_PRINT_DIGESTS"))
        std::printf("scalar digest 0x%016llx, vector digest 0x%016llx\n", (u64)scalar.h, (u64)vector.h);
    EXPECT(scalar.h == kScalarDigest, "fpexact.h sweep digest 0x%016llx, hardware gave 0x%016llx", (u64)scalar.h,
           (u64)kScalarDigest);
    EXPECT(vector.h == kVectorDigest, "neon.h sweep digest 0x%016llx, hardware gave 0x%016llx", (u64)vector.h,
           (u64)kVectorDigest);
    std::printf("host_abi: %ld checks, %d failures (%s)\n", g_checks, g_failures,
                kHardware ? "helpers compared with the host CPU" : "exact expectations only");
    return g_failures ? 1 : 0;
}
