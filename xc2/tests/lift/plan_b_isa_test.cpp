// SPDX-License-Identifier: GPL-3.0-or-later
// Plan B hardware-oracle suite. Lifts plan_b_isa.S, runs every guest function through the runtime's dispatch, and
// checks the results three ways:
//   1. against exact expectations: a reference model written from the Arm pseudocode (flags, carry chains, loops,
//      stack, hooks, dispatch), hand-checked FP edge lanes, and digests of every FP / NEON sweep taken on hardware;
//   2. on AArch64 hosts (PLANB_NATIVE_ORACLE), against the same assembly linked natively and run on the host CPU,
//      compared byte for byte;
//   3. for the runtime contract: callee-saved registers, SP and LR around every call, hook registers in and out, and
//      every target range of an indirect BLR (main, hot-replaced main, sdk, subsdk, HLE thunks, an unnamed HLE stub).
// Usage: plan_b_isa_test <plan_b_isa.elf> <plan_b_sites.txt>
#include <nxrecomp/ctx.h>

#include <bit>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "nxrt/dispatch.h"
#include "nxrt/flat_dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"

extern "C" const NxModule nxmod_planb;
extern "C" const uint32_t nxmod_planb_abi;

#ifdef PLANB_NATIVE_ORACLE
extern "C" {
void pb_hook_entry_caller(const void*, void*);
void pb_hook_mid(const void*, void*);
void pb_hook_flags(const void*, void*);
void pb_hook_inline(const void*, void*);
void pb_hook_inline_flags(const void*, void*);
void pb_neon_f32(const void*, void*);
void pb_neon_f64(const void*, void*);
void pb_scalar_fp(const void*, void*);
void pb_neon_int(const void*, void*);
void pb_flags_int(const void*, void*);
void pb_flags_fused(const void*, void*);
void pb_flags_fp(const void*, void*);
void pb_flags_chain(const void*, void*);
void pb_flags_loops(const void*, void*);
void pb_stack_frame(const void*, void*);
uint64_t pb_dispatch_loop(const void*, uint64_t, void*);
void pb_disp_main();
void pb_disp_replace();
void pb_disp_tail();
}
using NativeFn = void (*)(const void*, void*);
#define NATIVE(fn) fn
constexpr bool kNative = true;
#else
using NativeFn = void (*)(const void*, void*);
#define NATIVE(fn) nullptr
constexpr bool kNative = false;
#endif

namespace {

// ---- reporting ------------------------------------------------------------------------------------------------------
int g_failures = 0;
long g_checks = 0;

#define EXPECT(cond, ...)                                                                    \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            if (++g_failures <= 80) {                                                        \
                std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                    \
                std::fprintf(stderr, __VA_ARGS__);                                           \
                std::fputc('\n', stderr);                                                    \
            }                                                                                \
        }                                                                                    \
    } while (0)

using u64 = unsigned long long;

// ---- the guest image's symbols ----------------------------------------------------------------------------------------
std::map<std::string, uint64_t> g_sym;
size_t g_func_syms = 0;

template <class T> T rd(const std::vector<uint8_t>& d, size_t off) {
    T v{};
    if (off + sizeof(T) <= d.size()) std::memcpy(&v, d.data() + off, sizeof(T));
    return v;
}

bool read_elf_symbols(const std::vector<uint8_t>& d) {
    if (d.size() < 64 || std::memcmp(d.data(), "\x7f" "ELF", 4) != 0 || d[4] != 2) return false;
    const uint64_t shoff = rd<uint64_t>(d, 0x28);
    const uint16_t shentsize = rd<uint16_t>(d, 0x3a), shnum = rd<uint16_t>(d, 0x3c);
    for (uint16_t i = 0; i < shnum; ++i) {
        const size_t sh = shoff + size_t(i) * shentsize;
        if (rd<uint32_t>(d, sh + 4) != 2) continue;  // SHT_SYMTAB
        const uint64_t off = rd<uint64_t>(d, sh + 0x18), size = rd<uint64_t>(d, sh + 0x20);
        const uint32_t link = rd<uint32_t>(d, sh + 0x28);
        const size_t strsh = shoff + size_t(link) * shentsize;
        const uint64_t stroff = rd<uint64_t>(d, strsh + 0x18), strsize = rd<uint64_t>(d, strsh + 0x20);
        for (uint64_t s = off; s + 24 <= off + size; s += 24) {
            const uint32_t name = rd<uint32_t>(d, s);
            const uint8_t info = d[s + 4];
            const uint16_t shndx = rd<uint16_t>(d, s + 6);
            if (!name || name >= strsize || !shndx || (info >> 4) != 1) continue;  // named, defined, STB_GLOBAL
            const char* str = reinterpret_cast<const char*>(d.data() + stroff + name);
            g_sym[std::string(str, strnlen(str, strsize - name))] = rd<uint64_t>(d, s + 8);
            if ((info & 0xf) == 2) ++g_func_syms;  // STT_FUNC
        }
        return !g_sym.empty();
    }
    return false;
}

uint64_t sym(const char* name) {
    const auto it = g_sym.find(name);
    if (it == g_sym.end()) {
        EXPECT(false, "guest symbol %s missing", name);
        return 0;
    }
    return it->second;
}

// Every site of plan_b_sites.txt must sit on the symbol its comment names. Returns the number of midhooks.
int check_sites(const char* path) {
    std::ifstream f(path);
    EXPECT(f.good(), "cannot read %s", path);
    std::string line;
    int sites = 0, mids = 0;
    while (std::getline(f, line)) {
        const auto hash = line.find('#');
        std::istringstream code(line.substr(0, hash));
        std::string kind, addr;
        if (!(code >> kind >> addr)) continue;
        std::istringstream note(hash == std::string::npos ? std::string() : line.substr(hash + 1));
        std::string name;
        note >> name;
        const uint64_t want = std::strtoull(addr.c_str(), nullptr, 16);
        EXPECT(!name.empty() && sym(name.c_str()) == want,
               "plan_b_sites.txt: %s %s is not at %s (0x%llx): plan_b_isa.S moved, update the site list",
               kind.c_str(), addr.c_str(), name.c_str(), (u64)(name.empty() ? 0 : sym(name.c_str())));
        ++sites;
        mids += kind == "midhook";
    }
    EXPECT(sites == 5 && mids == 2, "plan_b_sites.txt: expected 5 sites (2 midhooks), got %d (%d)", sites, mids);
    return mids;
}

// ---- running guest code ---------------------------------------------------------------------------------------------
alignas(16) uint8_t g_stack[256 * 1024];
uint64_t stack_top() { return reinterpret_cast<uintptr_t>(g_stack + sizeof g_stack); }
constexpr uint64_t kLrSentinel = 0x7100dead0030ull;

void init_ctx(Ctx& c) {
    std::memset(&c, 0, sizeof c);
    for (int i = 0; i <= 28; ++i) c.x[i] = 0xc0de000000000000ull | (uint64_t(i) << 8) | uint64_t(i);
    c.x[29] = 0xf00df00df00d0029ull;
    c.x[30] = kLrSentinel;
    c.x[31] = stack_top();
    for (int i = 0; i < 32; ++i) {
        c.v[i].d[0] = 0x0123456789abcdefull ^ (uint64_t(i) * 0x0101010101010101ull);
        c.v[i].d[1] = 0xfedcba9876543210ull ^ (uint64_t(i) * 0x1111111111111111ull);
    }
    c.N = 1;
    c.Z = 0;
    c.C = 1;
    c.V = 0;
}

// Calls the lifted function at `fn` with x0 = in, x1 = out (x2 = extra) and checks the AAPCS64 contract the guest code
// promises: x19..x30, SP and the low halves of v8..v15 come back unchanged.
Ctx call_lifted(const char* fn, const void* in, void* out, uint64_t x2 = 0) {
    Ctx c;
    init_ctx(c);
    const Ctx before = c;
    c.x[0] = reinterpret_cast<uintptr_t>(in);
    c.x[1] = reinterpret_cast<uintptr_t>(out);
    c.x[2] = x2;
    nxrt::dispatch_call(&c, sym(fn));
    for (int i = 19; i <= 31; ++i)
        EXPECT(c.x[i] == before.x[i], "%s: x%d is 0x%llx after the call, was 0x%llx", fn, i, (u64)c.x[i], (u64)before.x[i]);
    for (int i = 8; i < 16; ++i)
        EXPECT(c.v[i].d[0] == before.v[i].d[0], "%s: d%d changed", fn, i);
    return c;
}

constexpr size_t kGuard = 64;
constexpr uint8_t kFill = 0xa5;

struct Out {
    std::vector<uint8_t> b;
    explicit Out(size_t n) : b(n + kGuard, kFill) {}
    uint8_t* data() { return b.data(); }
    uint64_t word(size_t i) const {
        uint64_t v;
        std::memcpy(&v, b.data() + 8 * i, 8);
        return v;
    }
};

uint64_t fnv(uint64_t h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}
constexpr uint64_t kFnvBasis = 0xcbf29ce484222325ull;

// First differing 64-bit word, or the guard. Returns true when identical.
bool same_bytes(const char* what, int run, const uint8_t* got, const uint8_t* want, size_t n, const char* got_name,
                const char* want_name) {
    for (size_t i = 0; i < n; i += 8) {
        uint64_t g = 0, w = 0;
        const size_t k = n - i < 8 ? n - i : 8;
        std::memcpy(&g, got + i, k);
        std::memcpy(&w, want + i, k);
        if (g != w) {
            EXPECT(false, "%s run %d: %s differs from %s at byte %zu (q%zu lane d%zu): 0x%016llx vs 0x%016llx", what, run,
                   got_name, want_name, i, i / 16, (i / 8) % 2, (u64)g, (u64)w);
            return false;
        }
    }
    ++g_checks;
    return true;
}

bool guard_intact(const char* what, int run, const Out& o, size_t n) {
    for (size_t i = n; i < n + kGuard; ++i)
        if (o.b[i] != kFill) {
            EXPECT(false, "%s run %d: wrote past its %zu-byte output (byte %zu)", what, run, n, i);
            return false;
        }
    return true;
}

// Runs `fn` lifted (and natively when available) on `in`; `want` (optional) is the exact expected output. Returns the
// lifted output.
Out run_compare(const char* fn, NativeFn native, int run, const void* in, size_t n, const std::vector<uint8_t>* want,
                uint64_t* digest = nullptr) {
    Out lifted(n);
    call_lifted(fn, in, lifted.data());
    guard_intact(fn, run, lifted, n);
    if (want) same_bytes(fn, run, lifted.data(), want->data(), n, "lifted", "reference");
    if (native) {
        Out hw(n);
        native(in, hw.data());
        guard_intact(fn, run, hw, n);
        same_bytes(fn, run, lifted.data(), hw.data(), n, "lifted", "native");
        if (want) same_bytes(fn, run, hw.data(), want->data(), n, "native", "reference");
    }
    if (digest) *digest = fnv(*digest, lifted.data(), n);
    return lifted;
}

std::vector<uint8_t> as_bytes(const std::vector<uint64_t>& w) {
    std::vector<uint8_t> b(w.size() * 8);
    std::memcpy(b.data(), w.data(), b.size());
    return b;
}

// ---- inputs ---------------------------------------------------------------------------------------------------------
// Single precision: signed zeros, normals, extremes, subnormals, infinities, quiet / signalling NaNs of both signs with
// payloads, rounding ties, half-precision boundaries.
const uint32_t kF32[] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x3fc00000, 0x40000000, 0x3f000000, 0x40400000,
    0x7f7fffff, 0xff7fffff, 0x00800000, 0x00000001, 0x807fffff, 0x00400000, 0x7f800000, 0xff800000,
    0x7fc00000, 0x7fc12345, 0xffc00001, 0x7f800001, 0x7fa00000, 0xff812345, 0x3dcccccd, 0xc0700000,
    0x4b800001, 0x40200000, 0x40600000, 0xbf000000, 0x477fe000, 0x477ff000, 0x33800000, 0x387fc000,
};
const uint64_t kF64[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
    0x3ff8000000000000ull, 0x4000000000000000ull, 0x7fefffffffffffffull, 0xffefffffffffffffull,
    0x0010000000000000ull, 0x0000000000000001ull, 0x800fffffffffffffull, 0x7ff0000000000000ull,
    0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff8000012345678ull, 0xfff8000000000001ull,
    0x7ff0000000000001ull, 0x7ff4000000000000ull, 0xfff0000000abcdefull, 0x3fb999999999999aull,
    0xc00e000000000000ull, 0x4004000000000000ull, 0x400c000000000000ull, 0xbfe0000000000000ull,
    0x7e37e43c8800759cull, 0x01a56e1fc2f8f359ull, 0x40effe0000000000ull, 0x47efffffe0000000ull,
    0x47efffffefffffffull, 0x36a0000000000000ull, 0x3690000000000000ull, 0x00000000000007e8ull,
};
const uint16_t kF16[] = {0x0000, 0x8000, 0x3c00, 0xbc00, 0x7bff, 0x0001, 0x03ff, 0x0400,
                         0x7c00, 0xfc00, 0x7e00, 0x7d01, 0xfe55, 0xfc01, 0x3555, 0xc8d2};
constexpr int kNF = int(std::size(kF32));
static_assert(std::size(kF32) == std::size(kF64));

struct Q8 {
    V128 q[8];
    uint64_t x[4];
};

const V128 kGarbage = [] {
    V128 v;
    v.d[0] = 0xdeadbeefcafebabeull;
    v.d[1] = 0x7ff00000ffc00001ull;
    return v;
}();

uint64_t g_rng = 0x9e3779b97f4a7c15ull;
uint64_t rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}

// ---- golden digests (taken on Apple M5 hardware; every conforming Armv8.0 FP unit with FPCR = 0 gives the same) -----
struct Golden {
    const char* name;
    uint64_t digest;
};
const Golden kGolden[] = {
    {"pb_neon_f32", 0x022da3e73a2f6641ull},
    {"pb_neon_f64", 0xc8983046d4613209ull},
    {"pb_scalar_fp", 0x0963f0748ceada11ull},
    {"pb_neon_int", 0xc1c0e82c1822e397ull},
};

void check_digest(const char* name, uint64_t got) {
    if (std::getenv("PLANB_PRINT_DIGESTS")) std::printf("    {\"%s\", 0x%016llxull},\n", name, (u64)got);
    for (const Golden& g : kGolden)
        if (!std::strcmp(g.name, name)) {
            EXPECT(got == g.digest, "%s: sweep digest 0x%016llx, hardware gave 0x%016llx", name, (u64)got, (u64)g.digest);
            return;
        }
    EXPECT(false, "no golden digest for %s", name);
}

uint32_t lane32(const Out& o, int q, int lane) {
    uint32_t v;
    std::memcpy(&v, o.b.data() + 16 * q + 4 * lane, 4);
    return v;
}
uint64_t lane64(const Out& o, int q, int lane) {
    uint64_t v;
    std::memcpy(&v, o.b.data() + 16 * q + 8 * lane, 8);
    return v;
}

void expect_q32(const Out& o, int q, const char* what, uint32_t l0, uint32_t l1, uint32_t l2, uint32_t l3) {
    const uint32_t want[4] = {l0, l1, l2, l3};
    for (int i = 0; i < 4; ++i)
        EXPECT(lane32(o, q, i) == want[i], "pb_neon_f32 spot %s lane %d: 0x%08x, want 0x%08x", what, i, lane32(o, q, i),
               want[i]);
}

// ======================================================================================================================
// FP and NEON
// ======================================================================================================================
constexpr size_t kNeonF32Out = 41 * 16, kNeonF64Out = 24 * 16, kScalarOut = 40 * 16, kNeonIntOut = 19 * 16 + 12 * 8;

void test_fp_neon() {
    // Spot lanes, checked by hand against the Arm pseudocode: +0 / -0 ordering, quiet and signalling NaN priority and
    // quietening, the NM forms, NaN sign handling of FNEG / FABS / FABD / FRECPS, the reciprocal estimates of 1.0.
    {
        Q8 in{};
        const uint32_t a[4] = {0x00000000, 0x3f800000, 0x7fc12345, 0xffc00001};
        const uint32_t b[4] = {0x80000000, 0x7f800001, 0x3f800000, 0x40000000};
        const uint32_t acc[4] = {0x3f800000, 0x3f800000, 0x3f800000, 0x7fc0beef};
        for (int i = 0; i < 4; ++i) {
            in.q[0].w[i] = a[i];
            in.q[1].w[i] = b[i];
            in.q[2].w[i] = acc[i];
            for (int k = 3; k < 7; ++k) in.q[k].w[i] = 0x3f800000;
        }
        in.q[7] = kGarbage;
        const Out o = run_compare("pb_neon_f32", NATIVE(pb_neon_f32), -1, &in, kNeonF32Out, nullptr);
        expect_q32(o, 0, "fmul", 0x80000000, 0x7fc00001, 0x7fc12345, 0xffc00001);
        expect_q32(o, 1, "fmla", 0x3f800000, 0x7fc00001, 0x7fc12345, 0x7fc0beef);
        expect_q32(o, 6, "fadd", 0x00000000, 0x7fc00001, 0x7fc12345, 0xffc00001);
        expect_q32(o, 9, "fabd", 0x00000000, 0x7fc00001, 0x7fc12345, 0x7fc00001);
        expect_q32(o, 10, "faddp", 0x3f800000, 0x7fc12345, 0x7fc00001, 0x40400000);
        expect_q32(o, 11, "fmax", 0x00000000, 0x7fc00001, 0x7fc12345, 0xffc00001);
        expect_q32(o, 12, "fmin", 0x80000000, 0x7fc00001, 0x7fc12345, 0xffc00001);
        expect_q32(o, 13, "fmaxnm", 0x00000000, 0x7fc00001, 0x3f800000, 0x40000000);
        expect_q32(o, 14, "fminnm", 0x80000000, 0x7fc00001, 0x3f800000, 0x40000000);
        expect_q32(o, 15, "fcmeq", 0xffffffff, 0, 0, 0);
        expect_q32(o, 16, "fcmge", 0xffffffff, 0, 0, 0);
        expect_q32(o, 17, "fcmgt", 0, 0, 0, 0);
        expect_q32(o, 18, "frecps", 0x40000000, 0x7fc00001, 0xffc12345, 0x7fc00001);
        expect_q32(o, 20, "frecpe", 0x7f800000, 0x3f7f8000, 0x7fc12345, 0xffc00001);
        expect_q32(o, 21, "frsqrte", 0x7f800000, 0x3f7f8000, 0x7fc12345, 0xffc00001);
        expect_q32(o, 22, "fsqrt", 0x00000000, 0x3f800000, 0x7fc12345, 0xffc00001);
        expect_q32(o, 28, "fneg", 0x80000000, 0xbf800000, 0xffc12345, 0x7fc00001);
        expect_q32(o, 29, "fabs", 0x00000000, 0x7f800001, 0x3f800000, 0x40000000);
        expect_q32(o, 30, "fmul.2s", 0x80000000, 0x7fc00001, 0, 0);
        expect_q32(o, 33, "faddp.2s", 0x3f800000, 0x7fc00001, 0, 0);
    }
    // Rounding: ties to even / away, directed modes and the sign of a zero result.
    {
        Q8 in{};
        const uint32_t a[4] = {0x40200000, 0x40600000, 0xbf000000, 0xc0700000};  // 2.5, 3.5, -0.5, -3.75
        for (int i = 0; i < 4; ++i) in.q[0].w[i] = a[i], in.q[1].w[i] = 0x3f800000;
        in.q[7] = kGarbage;
        const Out o = run_compare("pb_neon_f32", NATIVE(pb_neon_f32), -2, &in, kNeonF32Out, nullptr);
        expect_q32(o, 23, "frintn", 0x40000000, 0x40800000, 0x80000000, 0xc0800000);
        expect_q32(o, 24, "frintp", 0x40400000, 0x40800000, 0x80000000, 0xc0400000);
        expect_q32(o, 25, "frintm", 0x40000000, 0x40400000, 0xbf800000, 0xc0800000);
        expect_q32(o, 26, "frintz", 0x40000000, 0x40400000, 0x80000000, 0xc0400000);
        expect_q32(o, 27, "frinta", 0x40400000, 0x40800000, 0xbf800000, 0xc0800000);
    }

    uint64_t digest = kFnvBasis;
    for (int r = 0; r < kNF * kNF / 4; ++r) {
        Q8 in{};
        for (int k = 0; k < 4; ++k) {
            const int p = 4 * r + k;
            in.q[0].w[k] = kF32[p / kNF];
            in.q[1].w[k] = kF32[p % kNF];
            in.q[2].w[k] = kF32[(p * 7 + 3) % kNF];
            in.q[3].w[k] = kF32[(p * 5 + 1) % kNF];
            in.q[4].w[k] = kF32[(p * 11 + 2) % kNF];
            in.q[5].w[k] = kF32[(p * 13 + 5) % kNF];
            in.q[6].w[k] = kF32[(p * 3 + 7) % kNF];
        }
        in.q[7] = kGarbage;
        run_compare("pb_neon_f32", NATIVE(pb_neon_f32), r, &in, kNeonF32Out, nullptr, &digest);
    }
    check_digest("pb_neon_f32", digest);

    digest = kFnvBasis;
    for (int r = 0; r < kNF * kNF / 2; ++r) {
        Q8 in{};
        for (int k = 0; k < 2; ++k) {
            const int p = 2 * r + k;
            in.q[0].d[k] = kF64[p / kNF];
            in.q[1].d[k] = kF64[p % kNF];
            in.q[2].d[k] = kF64[(p * 7 + 3) % kNF];
            for (int q = 3; q < 7; ++q) in.q[q].d[k] = kF64[(p * (2 * q + 1) + q) % kNF];
        }
        in.q[7] = kGarbage;
        run_compare("pb_neon_f64", NATIVE(pb_neon_f64), r, &in, kNeonF64Out, nullptr, &digest);
    }
    check_digest("pb_neon_f64", digest);

    // Scalar forms: only element 0 is an operand; the other lanes hold values that must not leak into the result.
    digest = kFnvBasis;
    for (int p = 0; p < kNF * kNF; ++p) {
        Q8 in{};
        for (int k = 0; k < 4; ++k) {
            in.q[0].w[k] = kF32[(p / kNF + k * 9) % kNF];
            in.q[1].w[k] = kF32[(p % kNF + k * 5) % kNF];
            in.q[6].w[k] = kF32[(p * 7 + 3 + k) % kNF];
        }
        for (int k = 0; k < 2; ++k) {
            in.q[2].d[k] = kF64[(p / kNF + k * 3) % kNF];
            in.q[3].d[k] = kF64[(p % kNF + k * 7) % kNF];
            in.q[4].d[k] = kF64[(p * 7 + 3 + k) % kNF];
        }
        for (int k = 0; k < 8; ++k) in.q[5].h[k] = kF16[(p + k * 3) % std::size(kF16)];
        in.q[7] = kGarbage;
        run_compare("pb_scalar_fp", NATIVE(pb_scalar_fp), p, &in, kScalarOut, nullptr, &digest);
    }
    check_digest("pb_scalar_fp", digest);

    // Scalar spot values: FCVT to half (rounding to the infinity boundary, NaN payload and quietening) and back.
    {
        Q8 in{};
        in.q[0].w[0] = 0x477ff000;  // 65520: the half-way point to infinity rounds up
        in.q[1].w[0] = 0x3f800000;
        in.q[2].d[0] = 0x7ff4000000000000ull;  // signalling NaN: becomes quiet in half and single
        in.q[3].d[0] = 0x3ff0000000000000ull;
        in.q[5].h[0] = 0x7d01;  // signalling half NaN with payload 0x101
        in.q[7] = kGarbage;
        const Out o = run_compare("pb_scalar_fp", NATIVE(pb_scalar_fp), -1, &in, kScalarOut, nullptr);
        EXPECT(lane64(o, 18, 0) == 0x7c00 && lane64(o, 18, 1) == 0, "fcvt h, s (65520): 0x%llx", (u64)lane64(o, 18, 0));
        EXPECT(lane64(o, 19, 0) == 0x40effe0000000000ull, "fcvt d, s: 0x%llx", (u64)lane64(o, 19, 0));
        EXPECT(lane64(o, 20, 0) == 0x7f00, "fcvt h, d (sNaN): 0x%llx", (u64)lane64(o, 20, 0));
        EXPECT(lane64(o, 21, 0) == 0x7fe00000, "fcvt s, d (sNaN): 0x%llx", (u64)lane64(o, 21, 0));
        EXPECT(lane64(o, 22, 0) == 0x7fe02000, "fcvt s, h (sNaN): 0x%llx", (u64)lane64(o, 22, 0));
        EXPECT(lane64(o, 23, 0) == 0x7ffc040000000000ull, "fcvt d, h (sNaN): 0x%llx", (u64)lane64(o, 23, 0));
    }

    // Integer / permute / CRC: deterministic random bytes, table indices partly out of range.
    digest = kFnvBasis;
    for (int r = 0; r < 64; ++r) {
        Q8 in{};
        for (int q = 0; q < 8; ++q) in.q[q].d[0] = rnd(), in.q[q].d[1] = rnd();
        for (int i = 0; i < 16; ++i) {
            in.q[2].b[i] = uint8_t(in.q[2].b[i] % 48);
            in.q[3].b[i] = uint8_t(in.q[3].b[i] % 64);
        }
        for (int i = 0; i < 4; ++i) in.x[i] = rnd();
        if (r == 0) in.x[0] = 0x80000001, in.x[1] = 1, in.x[2] = 0xffffffff, in.x[3] = 0;
        run_compare("pb_neon_int", NATIVE(pb_neon_int), r, &in, kNeonIntOut, nullptr, &digest);
        if (r == 0) {
            const Out o = run_compare("pb_neon_int", nullptr, r, &in, kNeonIntOut, nullptr);
            const size_t x = 19 * 2;  // first x-word after the vector results
            EXPECT(o.word(x) == 0x80000001u, "rbit w(0x80000001) = 0x%llx", (u64)o.word(x));
            EXPECT(o.word(x + 1) == 0x8000000000000000ull, "rbit x(1) = 0x%llx", (u64)o.word(x + 1));
        }
    }
    check_digest("pb_neon_int", digest);
}

// ======================================================================================================================
// NZCV reference model (Arm pseudocode: AddWithCarry, ConditionHolds)
// ======================================================================================================================
struct Nzcv {
    unsigned n = 0, z = 0, c = 0, v = 0;
    uint64_t bits() const { return uint64_t(n) << 31 | uint64_t(z) << 30 | uint64_t(c) << 29 | uint64_t(v) << 28; }
};

Nzcv nzcv_of(uint64_t b) { return {unsigned(b >> 31 & 1), unsigned(b >> 30 & 1), unsigned(b >> 29 & 1), unsigned(b >> 28 & 1)}; }

uint64_t awc(uint64_t x, uint64_t y, unsigned carry, int bits, Nzcv& f) {
    const uint64_t m = bits == 64 ? ~0ull : 0xffffffffull;
    x &= m;
    y &= m;
    auto sx = [bits](uint64_t v) -> __int128 { return bits == 64 ? __int128(int64_t(v)) : __int128(int32_t(uint32_t(v))); };
    const unsigned __int128 us = (unsigned __int128)x + y + carry;
    const __int128 ss = sx(x) + sx(y) + carry;
    const uint64_t r = uint64_t(us) & m;
    f.n = unsigned(r >> (bits - 1) & 1);
    f.z = r == 0;
    f.c = (unsigned __int128)r != us;
    f.v = sx(r) != ss;
    return r;
}
uint64_t sub_flags(uint64_t a, uint64_t b, int bits, Nzcv& f) { return awc(a, ~b, 1, bits, f); }
uint64_t logic(uint64_t r, int bits, Nzcv& f) {
    if (bits == 32) r &= 0xffffffffull;
    f = {unsigned(r >> (bits - 1) & 1), r == 0, 0, 0};
    return r;
}

bool holds(const Nzcv& f, int cc) {
    bool r = false;
    switch (cc >> 1) {
    case 0: r = f.z; break;
    case 1: r = f.c; break;
    case 2: r = f.n; break;
    case 3: r = f.v; break;
    case 4: r = f.c && !f.z; break;
    case 5: r = f.n == f.v; break;
    case 6: r = f.n == f.v && !f.z; break;
    default: return true;
    }
    return (cc & 1) ? !r : r;
}
enum { EQ, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE };

void ref_cond_all(std::vector<uint64_t>& w, const Nzcv& f, uint64_t p, uint64_t q) {
    uint64_t not_taken = 0, set = 0;
    for (int cc = 0; cc < 14; ++cc) {
        const bool t = holds(f, cc);
        (t ? set : not_taken) |= 1ull << cc;
        w.push_back(t ? p : q);
        w.push_back(t ? p : q + 1);
        w.push_back(t ? uint32_t(p) : uint32_t(~q));
        w.push_back(t ? p : 0 - q);
    }
    w.push_back(not_taken);
    w.push_back(set);
    w.push_back(f.bits());
}

Nzcv fcmp32(uint32_t a, uint32_t b) {
    float x, y;
    std::memcpy(&x, &a, 4);
    std::memcpy(&y, &b, 4);
    if (std::isnan(x) || std::isnan(y)) return {0, 0, 1, 1};
    if (x == y) return {0, 1, 1, 0};
    if (x < y) return {1, 0, 0, 0};
    return {0, 0, 1, 0};
}
Nzcv fcmp64(uint64_t a, uint64_t b) {
    double x, y;
    std::memcpy(&x, &a, 8);
    std::memcpy(&y, &b, 8);
    if (std::isnan(x) || std::isnan(y)) return {0, 0, 1, 1};
    if (x == y) return {0, 1, 1, 0};
    if (x < y) return {1, 0, 0, 0};
    return {0, 0, 1, 0};
}

// Boundary values: zero, one, the 32-bit and 64-bit signed / unsigned extremes and their neighbours, sign-extended
// INT32_MIN, and values with garbage above bit 31.
const uint64_t kVals[] = {
    0, 1, 2, 0x7fffffff, 0x80000000, 0x80000001, 0xfffffffe, 0xffffffff, 0x100000000ull, 0x7fffffffffffffffull,
    0x8000000000000000ull, 0x8000000000000001ull, 0xffffffffffffffffull, 0xfffffffffffffffeull, 0x123456789abcdef0ull,
    0xffffffff80000000ull, 0x1000, 0xfffffffffffff000ull,
};
constexpr int kNV = int(std::size(kVals));

constexpr size_t kFlagsIntOut = 13 * 472 + 8 * 480, kFusedOut = 6 * 120, kFlagsFpOut = 4 * 472 + 32, kChainOut = 34 * 8,
                 kLoopsOut = 10 * 8;

std::vector<uint64_t> ref_flags_int(uint64_t a, uint64_t b, uint64_t p, uint64_t q) {
    std::vector<uint64_t> w;
    Nzcv f;
    auto plain = [&](auto&& op) { op(); ref_cond_all(w, f, p, q); };
    plain([&] { sub_flags(a, b, 64, f); });
    plain([&] { sub_flags(a, b, 32, f); });
    plain([&] { awc(a, b, 0, 64, f); });
    plain([&] { awc(a, b, 0, 32, f); });
    plain([&] { logic(a & b, 64, f); });
    plain([&] { logic(a & b, 32, f); });
    plain([&] { sub_flags(a, 0, 64, f); });
    plain([&] { sub_flags(a, 1, 32, f); });
    plain([&] { awc(a, 1, 0, 32, f); });
    plain([&] { awc(a, 4096, 0, 64, f); });
    plain([&] { sub_flags(a, uint64_t(int64_t(int32_t(uint32_t(b)))), 64, f); });
    plain([&] { sub_flags(a, b << 31, 32, f); });
    plain([&] { logic(a & 0x80000001u, 32, f); });
    auto with_result = [&](auto&& op) {
        const uint64_t r = op();
        ref_cond_all(w, f, p, q);
        w.push_back(r);
    };
    with_result([&] { return sub_flags(a, b, 64, f); });
    with_result([&] { return sub_flags(a, b, 32, f); });
    with_result([&] { return awc(a, b, 0, 64, f); });
    with_result([&] { return awc(a, b, 0, 32, f); });
    with_result([&] { return logic(a & b, 64, f); });
    with_result([&] { return logic(a & b, 32, f); });
    with_result([&] { return sub_flags(0, b, 64, f); });
    with_result([&] { return logic(a & ~b, 32, f); });
    return w;
}

std::vector<uint64_t> ref_flags_fused(uint64_t a, uint64_t b, uint64_t p, uint64_t q) {
    std::vector<uint64_t> w;
    Nzcv fs[6];
    sub_flags(a, b, 64, fs[0]);
    sub_flags(a, b, 32, fs[1]);
    awc(a, b, 0, 32, fs[2]);
    awc(a, b, 0, 64, fs[3]);
    logic(a & b, 64, fs[4]);
    sub_flags(a, 1, 32, fs[5]);
    for (const Nzcv& f : fs) {
        uint64_t not_taken = 0;
        for (int cc = 0; cc < 14; ++cc) {
            const bool t = holds(f, cc);
            if (!t) not_taken |= 1ull << cc;
            w.push_back(t ? p : q);
        }
        w.push_back(not_taken);
    }
    return w;
}

std::vector<uint64_t> ref_flags_fp(uint64_t p, uint64_t q, uint32_t s0, uint32_t s1, uint64_t d2, uint64_t d3) {
    std::vector<uint64_t> w;
    const Nzcv fs = fcmp32(s0, s1), fd = fcmp64(d2, d3);
    ref_cond_all(w, fs, p, q);
    ref_cond_all(w, fd, p, q);
    ref_cond_all(w, fcmp32(s0, 0), p, q);
    ref_cond_all(w, fd, p, q);
    w.push_back(holds(fs, GT) ? s0 : s1);
    w.push_back(holds(fs, VS) ? s0 : s1);
    w.push_back(holds(fd, MI) ? d2 : d3);
    w.push_back(holds(fd, LS) ? d2 : d3);
    return w;
}

struct ChainIn {
    uint64_t x2, x3, x4, x5, nzcv;
    uint32_t s0, s1;
    uint64_t pad;
};

std::vector<uint64_t> ref_flags_chain(const ChainIn& in) {
    std::vector<uint64_t> w;
    const uint64_t x2 = in.x2, x3 = in.x3, x4 = in.x4, x5 = in.x5;
    Nzcv f, g, h;
    uint64_t r6 = awc(x2, x4, 0, 64, f), r7 = awc(x3, x5, f.c, 64, g);
    w.insert(w.end(), {r6, r7, g.bits(), g.c});
    r6 = awc(x2, ~x4, 1, 64, f);
    r7 = awc(x3, ~x5, f.c, 64, g);
    w.insert(w.end(), {r6, r7, g.bits(), uint64_t(!g.c)});
    r6 = awc(x2, x4, 0, 32, f);
    r7 = awc(x3, x5, f.c, 32, g);
    uint64_t r8 = awc(x2, ~x3, g.c, 32, h);
    w.insert(w.end(), {r6, r7, r8, h.bits()});
    r6 = awc(x2, x4, 0, 64, f);
    r7 = awc(x3, x5, f.c, 64, g);
    r8 = awc(x2, x5, g.c, 64, h);
    w.insert(w.end(), {r6, r7, r8, x3 + x4 + h.c});
    // ccmp x3, x5, #4, eq after cmp x2, x4
    sub_flags(x2, x4, 64, f);
    if (holds(f, EQ)) sub_flags(x3, x5, 64, f);
    else f = nzcv_of(4ull << 28);
    w.insert(w.end(), {uint64_t(holds(f, EQ)), uint64_t(holds(f, LT)), holds(f, HI) ? x2 : x3, f.bits()});
    // ccmn w3, #5, #9, lt after cmp w2, w4; then ccmp x4, #31, #2, hs after cmp x2, x3
    sub_flags(x2, x4, 32, f);
    if (holds(f, LT)) awc(x3, 5, 0, 32, f);
    else f = nzcv_of(9ull << 28);
    sub_flags(x2, x3, 64, g);
    if (holds(g, CS)) sub_flags(x4, 31, 64, g);
    else g = nzcv_of(2ull << 28);
    w.insert(w.end(), {holds(f, MI) ? x4 : x5, uint64_t(holds(f, VS)), f.bits(), g.bits()});
    // one compare, two branches
    sub_flags(x2, x4, 64, f);
    sub_flags(x3, x5, 32, g);
    w.insert(w.end(), {holds(f, EQ) ? 1ull : holds(f, GT) ? 2ull : 3ull, holds(g, CC) ? 4ull : holds(g, HI) ? 5ull : 6ull});
    // MSR NZCV
    f = nzcv_of(in.nzcv & 0xf0000000u);
    const int conds[] = {EQ, CS, MI, VS, HI, GE, GT};
    uint64_t mask = 0;
    for (int i = 0; i < 7; ++i) mask |= uint64_t(holds(f, conds[i])) << i;
    w.insert(w.end(), {mask, f.bits()});
    // CMP, flip Z
    sub_flags(x2, x4, 64, f);
    f.z ^= 1;
    uint64_t r = holds(f, EQ) ? x2 : x4;
    if (holds(f, EQ)) ++r;
    w.insert(w.end(), {r, f.bits()});
    // FCCMP s0, s1, #8, ne after cmp x2, x4; FCMP + B.VS / B.GT
    sub_flags(x2, x4, 64, f);
    f = holds(f, NE) ? fcmp32(in.s0, in.s1) : nzcv_of(8ull << 28);
    g = fcmp32(in.s0, in.s1);
    w.insert(w.end(), {f.bits(), holds(f, LE) ? x2 : x4, holds(g, VS) ? 2ull : holds(g, GT) ? 3ull : 1ull, g.bits()});
    return w;
}

// Each loop of pb_flags_loops also stops after kLoopBound iterations through a SUB + CBZ that leaves NZCV alone. The
// inputs never get there; a wrong latch does, and then fails here instead of spinning until the CTest timeout.
constexpr uint64_t kLoopBound = 2048;

std::vector<uint64_t> ref_flags_loops(uint64_t n, uint64_t s, uint64_t limit) {
    std::vector<uint64_t> w;
    Nzcv f;
    uint64_t acc = 0, x2 = n, count = 0;
    sub_flags(n, 0, 64, f);
    if (n)
        for (;;) {
            acc += x2;
            if (++count == kLoopBound) break;
            x2 = sub_flags(x2, 1, 64, f);
            if (!holds(f, NE)) break;
        }
    w.insert(w.end(), {acc, f.bits()});
    uint64_t w3 = s;
    count = 0;
    for (;;) {
        if (++count == kLoopBound) break;
        w3 = sub_flags(w3, 3, 32, f);
        if (!holds(f, GT)) break;
    }
    w.insert(w.end(), {w3, count, holds(f, LT) ? count : w3, uint64_t(holds(f, EQ)), f.bits()});
    uint64_t hits = 0;
    x2 = 0;
    count = 0;
    for (;;) {
        x2 += 7;
        if (++count == kLoopBound) break;
        sub_flags(x2, limit, 64, f);
        if (holds(f, HI)) ++hits;
        if (!holds(f, CC)) break;
    }
    w.insert(w.end(), {x2, hits, uint64_t(holds(f, EQ))});
    return w;
}

void test_flags() {
    struct IntIn {
        uint64_t a, b, p, q;
    };
    for (int i = 0; i < kNV; ++i)
        for (int j = 0; j < kNV; ++j) {
            const int run = i * kNV + j;
            const IntIn in{kVals[i], kVals[j], 0xa5a5a5a55a5a5a5aull ^ (uint64_t(i) * 0x0101010101ull),
                           0x0123456789abcdefull + uint64_t(j) * 0x100000001ull};
            const auto want = as_bytes(ref_flags_int(in.a, in.b, in.p, in.q));
            EXPECT(want.size() == kFlagsIntOut, "flags reference size %zu", want.size());
            run_compare("pb_flags_int", NATIVE(pb_flags_int), run, &in, kFlagsIntOut, &want);
            const auto fused = as_bytes(ref_flags_fused(in.a, in.b, in.p, in.q));
            run_compare("pb_flags_fused", NATIVE(pb_flags_fused), run, &in, kFusedOut, &fused);
        }

    // FCMP / FCMPE / FCSEL over the NaN, zero, infinity and subnormal tables.
    struct FpIn {
        uint64_t a, b, p, q;
        uint32_t s0, s1;
        uint64_t d2, d3;
    };
    static_assert(sizeof(FpIn) == 56);
    for (int i = 0; i < kNF; ++i)
        for (int j = 0; j < kNF; ++j) {
            const FpIn in{0, 0, 0x1111111111111111ull * uint64_t(i % 15 + 1), 0xfedcba9800000000ull | uint64_t(j), kF32[i],
                          kF32[j], kF64[i], kF64[j]};
            const auto want = as_bytes(ref_flags_fp(in.p, in.q, in.s0, in.s1, in.d2, in.d3));
            run_compare("pb_flags_fp", NATIVE(pb_flags_fp), i * kNF + j, &in, kFlagsFpOut, &want);
        }

    // Carry / borrow chains, CCMP / CCMN / FCCMP, two branches on one compare, MSR / MRS NZCV.
    static_assert(sizeof(ChainIn) == 56);
    for (int i = 0; i < kNV; ++i)
        for (int j = 0; j < kNV; ++j) {
            const ChainIn in{kVals[i], kVals[j], kVals[(i + j) % kNV], kVals[(3 * i + j) % kNV],
                             uint64_t((i * kNV + j) & 15) << 28 | 0x0fffffffull, kF32[(i + 2 * j) % kNF], kF32[(5 * i + j) % kNF],
                             0};
            const auto want = as_bytes(ref_flags_chain(in));
            EXPECT(want.size() == kChainOut, "chain reference size %zu", want.size());
            run_compare("pb_flags_chain", NATIVE(pb_flags_chain), i * kNV + j, &in, kChainOut, &want);
        }

    // Loop latches (SUBS with a non-ZR destination, B.NE / B.GT / B.LO) whose flags are read after the loop.
    const uint64_t ns[] = {0, 1, 2, 3, 7, 100, 1000};
    const int32_t ss[] = {0, 1, 2, 3, 4, 5, 6, 7, 100, 3000, -1, -2, -3, -4, -100, INT32_MIN, INT32_MIN + 1, INT32_MIN + 2,
                          INT32_MIN + 3, INT32_MIN + 4};
    const uint64_t limits[] = {0, 1, 6, 7, 8, 13, 14, 15, 700, 701};
    int run = 0;
    for (uint64_t n : ns)
        for (int32_t s : ss)
            for (uint64_t limit : limits) {
                const uint64_t in[3] = {n, 0xdead000000000000ull | uint32_t(s), limit};
                const auto want = as_bytes(ref_flags_loops(n, uint32_t(s), limit));
                run_compare("pb_flags_loops", NATIVE(pb_flags_loops), run++, in, kLoopsOut, &want);
            }
}

// ======================================================================================================================
// Stack aliasing, BL, BLR X30
// ======================================================================================================================
void test_stack() {
    constexpr size_t kOut = 23 * 8;
    const uint64_t seeds[][8] = {
        {1, 2, 3, 4, 5, 6, 7, 8},
        {0xffffffffffffffffull, 0x8000000000000000ull, 0x7fffffffffffffffull, 0, 0x123456789abcdef0ull, 42, 0xdeadbeef,
         0xfffffffffffffff9ull},
        {0x7100011000ull, 0x7500001000ull, 0x7e80000000ull, 0x7c00000000ull, 31, 0x5555555555555555ull, 0xaaaaaaaaaaaaaaaaull,
         0x0101010101010101ull},
    };
    for (int r = 0; r < int(std::size(seeds)); ++r) {
        const uint64_t* s = seeds[r];
        const uint64_t sum = 6 * s[0] + 19 + s[1];
        const uint64_t want_w[23] = {s[0] + 3, s[0] + 5, s[1], s[0] + 3, s[2], s[3], s[1], sum, sum, uint64_t(-64),
                                     s[0] * 31 + s[1], 0, s[2] * 31 + s[3], 0, uint64_t(-64), s[0], s[1], s[2], s[3], s[4],
                                     s[5], s[6], s[7]};
        const auto want = as_bytes(std::vector<uint64_t>(std::begin(want_w), std::end(want_w)));
        run_compare("pb_stack_frame", NATIVE(pb_stack_frame), r, s, kOut, &want);
    }
}

// ======================================================================================================================
// Hooks: registers flushed before the hook, mutations seen after it, handled returns, NZCV at the site
// ======================================================================================================================
struct HookState {
    int mode = 0;  // 0: inspect and mutate, then continue; 1: handled (entry / mid)
    uint64_t a = 0, b = 0;
    uint64_t expect_sp = 0, expect_lr = 0;
    int calls = 0;
    std::vector<uint64_t> seen;  // inline loop: x2, x3, x6 per call
};

HookState g_hs;

int entry_hook(Ctx* c, uint64_t addr, void*) {
    ++g_hs.calls;
    EXPECT(addr == sym("pb_hook_entry_target"), "entry hook at 0x%llx", (u64)addr);
    EXPECT(c->x[0] == g_hs.a + 1 && c->x[1] == (g_hs.b ^ 0xff) && c->x[7] == 0x77,
           "entry hook: caller registers not flushed (x0 0x%llx x1 0x%llx x7 0x%llx)", (u64)c->x[0], (u64)c->x[1], (u64)c->x[7]);
    EXPECT(c->x[31] == g_hs.expect_sp && c->x[30] == g_hs.expect_lr, "entry hook: sp 0x%llx lr 0x%llx, want 0x%llx 0x%llx",
           (u64)c->x[31], (u64)c->x[30], (u64)g_hs.expect_sp, (u64)g_hs.expect_lr);
    if (g_hs.mode == 1) {
        c->x[0] = 0xabcdef;
        c->x[1] = 0x4321;
        c->x[7] = 0x99;
        return 1;
    }
    c->x[1] = 1000;
    return 0;
}

int mid_hook(Ctx* c, uint64_t addr, void*) {
    ++g_hs.calls;
    EXPECT(addr == sym("pb_hook_mid_site"), "mid hook at 0x%llx", (u64)addr);
    EXPECT(c->x[4] == g_hs.a + g_hs.b && c->x[5] == g_hs.a * g_hs.b, "mid hook: x4 0x%llx x5 0x%llx not flushed", (u64)c->x[4],
           (u64)c->x[5]);
    EXPECT(c->x[31] == g_hs.expect_sp, "mid hook: sp 0x%llx", (u64)c->x[31]);
    if (g_hs.mode == 1) {
        wr64(c->x[1], 0x600d600d600dull);
        return 1;
    }
    c->x[4] += 0x100;
    c->x[5] = ~c->x[5];
    return 0;
}

int flags_hook(Ctx* c, uint64_t addr, void*) {
    ++g_hs.calls;
    EXPECT(addr == sym("pb_hook_flags_site"), "flags hook at 0x%llx", (u64)addr);
    Nzcv f;
    sub_flags(g_hs.a, g_hs.b, 64, f);
    EXPECT(c->N == f.n && c->Z == f.z && c->C == f.c && c->V == f.v, "flags hook: NZCV %u%u%u%u, CMP gives %u%u%u%u", c->N, c->Z,
           c->C, c->V, f.n, f.z, f.c, f.v);
    if (g_hs.mode == 1) return 1;
    c->N ^= 1;
    c->Z ^= 1;
    return 0;
}

void inline_hook(Ctx* c, uint64_t addr, void*) {
    ++g_hs.calls;
    EXPECT(addr == sym("pb_hook_inline_site"), "inline hook at 0x%llx", (u64)addr);
    g_hs.seen.insert(g_hs.seen.end(), {c->x[2], c->x[3], c->x[6]});
    c->x[6] += 5;
}

void inline_flags_hook(Ctx* c, uint64_t addr, void*) {
    ++g_hs.calls;
    EXPECT(addr == sym("pb_hook_inline_flags_site"), "inline flags hook at 0x%llx", (u64)addr);
    Nzcv f;
    sub_flags(g_hs.a, g_hs.b, 64, f);
    EXPECT(c->N == f.n && c->Z == f.z && c->C == f.c && c->V == f.v, "inline hook: NZCV %u%u%u%u, CMP gives %u%u%u%u", c->N,
           c->Z, c->C, c->V, f.n, f.z, f.c, f.v);
    EXPECT(c->x[4] == 1 && c->x[5] == 2, "inline hook: x4 0x%llx x5 0x%llx not flushed", (u64)c->x[4], (u64)c->x[5]);
    c->x[4] = 0x44;
    c->x[5] = 0x55;
}

// mode -1: no hooks registered (lifted == native == plain reference).
void run_hook_cases(int mode) {
    const uint64_t pairs[][2] = {{0, 0}, {1, 2}, {5, 3}, {0x7fffffffffffffffull, 0xffffffffffffffffull},
                                 {0x8000000000000000ull, 1}, {0xfffffffffffffff0ull, 0x10}, {123456789, 987654321}};
    const bool hooked = mode >= 0;
    g_hs.mode = mode;
    for (int r = 0; r < int(std::size(pairs)); ++r) {
        const uint64_t a = pairs[r][0], b = pairs[r][1];
        const uint64_t in[2] = {a, b};
        g_hs.a = a;
        g_hs.b = b;
        NativeFn nat = nullptr;

        // entry hook: caller frame is 32 bytes, LR is the address after the BL
        g_hs.calls = 0;
        g_hs.expect_sp = stack_top() - 32;
        g_hs.expect_lr = sym("pb_hook_entry_ret");
        {
            const uint64_t x1 = b ^ 0xff;
            std::vector<uint64_t> w;
            if (!hooked) w = {(a + 1) + 2 * x1, x1 ^ 0x77, 0x77};
            else if (mode == 0) w = {(a + 1) + 2000, 1000 ^ 0x77, 0x77};
            else w = {0xabcdef, 0x4321, 0x99};
            const auto want = as_bytes(w);
            nat = hooked ? nullptr : NATIVE(pb_hook_entry_caller);
            run_compare("pb_hook_entry_caller", nat, r, in, 24, &want);
            EXPECT(g_hs.calls == (hooked ? 1 : 0), "entry hook ran %d times", g_hs.calls);
        }
        // midhook: leaf, no frame
        g_hs.calls = 0;
        g_hs.expect_sp = stack_top();
        {
            uint64_t x4 = a + b, x5 = a * b;
            std::vector<uint8_t> want;
            if (mode == 1) {
                want.assign(24, kFill);
                const uint64_t marker = 0x600d600d600dull;
                std::memcpy(want.data(), &marker, 8);
            } else {
                if (mode == 0) x4 += 0x100, x5 = ~x5;
                want = as_bytes({(x4 ^ x5) + x4, x4, x5});
            }
            nat = hooked ? nullptr : NATIVE(pb_hook_mid);
            run_compare("pb_hook_mid", nat, r, in, 24, &want);
            EXPECT(g_hs.calls == (hooked ? 1 : 0), "mid hook ran %d times", g_hs.calls);
        }
        // midhook between CMP and its consumers
        g_hs.calls = 0;
        {
            Nzcv f;
            sub_flags(a, b, 64, f);
            if (mode == 0) f.n ^= 1, f.z ^= 1;
            std::vector<uint8_t> want(24, kFill);
            if (mode != 1)
                want = as_bytes({uint64_t(holds(f, LT)), holds(f, HI) ? a : b, holds(f, EQ) ? 2ull : 1ull});
            nat = hooked ? nullptr : NATIVE(pb_hook_flags);
            run_compare("pb_hook_flags", nat, r, in, 24, &want);
            EXPECT(g_hs.calls == (hooked ? 1 : 0), "flags hook ran %d times", g_hs.calls);
        }
        // inline hook in a loop of n = a % 9 iterations
        g_hs.calls = 0;
        g_hs.seen.clear();
        {
            const uint64_t n = a % 9;
            const uint64_t lin[1] = {n};
            uint64_t x3 = 0, x6 = 0;
            std::vector<uint64_t> seen;
            for (uint64_t x2 = n; x2; --x2) {
                x3 += x2;
                seen.insert(seen.end(), {x2, x3, x6});
                if (hooked) x6 += 5;
                x3 ^= x6;
            }
            const auto want = as_bytes({x3, x6});
            nat = hooked ? nullptr : NATIVE(pb_hook_inline);
            run_compare("pb_hook_inline", nat, r, lin, 16, &want);
            EXPECT(g_hs.calls == (hooked ? int(n) : 0), "inline hook ran %d times for n = %llu", g_hs.calls, (u64)n);
            if (hooked) EXPECT(g_hs.seen == seen, "inline hook saw stale loop registers (n = %llu)", (u64)n);
        }
        // inline hook between CMP and CSEL (no handled form for inline sites)
        if (mode != 1) {
            g_hs.calls = 0;
            Nzcv f;
            sub_flags(a, b, 64, f);
            const uint64_t p = hooked ? 0x44 : 1, q = hooked ? 0x55 : 2;
            const auto want = as_bytes({holds(f, LT) ? p : q, uint64_t(holds(f, HI))});
            nat = hooked ? nullptr : NATIVE(pb_hook_inline_flags);
            run_compare("pb_hook_inline_flags", nat, r, in, 16, &want);
            EXPECT(g_hs.calls == (hooked ? 1 : 0), "inline flags hook ran %d times", g_hs.calls);
        }
    }
}

void test_hooks() {
    const uint64_t entry_calls = nxrt::hook_site_calls(nxrt::HookKind::Entry);
    run_hook_cases(-1);
    EXPECT(nxrt::hook_site_calls(nxrt::HookKind::Entry) - entry_calls == 7, "nx_hook_entry ran %llu times without hooks",
           (u64)(nxrt::hook_site_calls(nxrt::HookKind::Entry) - entry_calls));
    const uint32_t ids[] = {
        nxrt::hook_add_entry(sym("pb_hook_entry_target"), entry_hook),
        nxrt::hook_add_mid(sym("pb_hook_mid_site"), mid_hook),
        nxrt::hook_add_mid(sym("pb_hook_flags_site"), flags_hook),
        nxrt::hook_add_inline(sym("pb_hook_inline_site"), inline_hook),
        nxrt::hook_add_inline(sym("pb_hook_inline_flags_site"), inline_flags_hook),
    };
    for (uint32_t id : ids) EXPECT(id != 0, "hook registration failed");
    EXPECT(nxrt::hook_count_at(sym("pb_hook_entry_target"), nxrt::HookKind::Entry) == 1, "entry hook not registered");
    run_hook_cases(0);
    run_hook_cases(1);
    EXPECT(nxrt::hook_calls(ids[0]) == 14, "entry hook called %llu times", (u64)nxrt::hook_calls(ids[0]));
    for (uint32_t id : ids) EXPECT(nxrt::hook_remove(id), "hook %u not removed", id);
    run_hook_cases(-1);
}

// ======================================================================================================================
// Multi-range BLR dispatch
// ======================================================================================================================
constexpr uint64_t kSdkTarget = 0x7500001000ull, kSubsdkTarget = 0x7600000080ull, kSentinel = 0x123456789abcdef0ull;
uint64_t g_disp_sp = 0;
int g_disp_calls = 0;

void check_caller(Ctx* c, const char* who) {
    ++g_disp_calls;
    EXPECT(c->x[31] == g_disp_sp && c->x[24] == kSentinel && c->x[22] == c->x[1] && c->x[30] == sym("pb_dispatch_ret"),
           "%s: caller state not flushed before BLR (sp 0x%llx x24 0x%llx x22 %llu x1 %llu lr 0x%llx)", who, (u64)c->x[31],
           (u64)c->x[24], (u64)c->x[22], (u64)c->x[1], (u64)c->x[30]);
    for (int i = 9; i <= 17; ++i) c->x[i] = 0xbad0000000000000ull | uint64_t(i);  // caller-saved: the guest must not rely on them
}
void h_sdk(Ctx* c) { check_caller(c, "sdk"); c->x[0] = (c->x[0] ^ 0x5a5a) + c->x[1]; c->x[1] = 0x75; }
void h_subsdk(Ctx* c) { check_caller(c, "subsdk"); c->x[0] = c->x[0] * 3 + c->x[1]; c->x[1] = 0x76; }
void h_hle_a(Ctx* c) { check_caller(c, "hle_a"); c->x[0] = c->x[0] + 0x1000 + c->x[1]; c->x[1] = 0xa; }
void h_hle_b(Ctx* c) { check_caller(c, "hle_b"); c->x[0] = ~c->x[0]; c->x[1] = 0xb; }
void h_hle_b2(Ctx* c) { check_caller(c, "hle_b2"); c->x[0] = c->x[0] << 1; c->x[1] = 0xb2; }
void h_hle_c(Ctx* c) { check_caller(c, "hle_c"); c->x[0] = std::rotr(c->x[0], 8) ^ c->x[1]; c->x[1] = 0xc; }
void h_replace(Ctx* c) { check_caller(c, "replacement"); c->x[0] = c->x[0] * 5; c->x[1] = 0x99; }

enum Target { kMain, kReplace, kTail, kSdk, kSubsdk, kHleA, kHleB, kHleC, kStub };

void test_dispatch() {
    const uint64_t main_fn = sym("pb_disp_main"), replace_fn = sym("pb_disp_replace"), tail_fn = sym("pb_disp_tail");
    nxrt::GuestFn original = nullptr;
    for (int i = 0; i < nxmod_planb.nfns; ++i)
        if (nxmod_planb.fns[i].addr == replace_fn) original = nxmod_planb.fns[i].fn;
    EXPECT(original && nxrt::main_flat_function(replace_fn) == original, "pb_disp_replace is not in the main flat table");
    EXPECT(nxrt::main_flat_function(main_fn) != nullptr, "pb_disp_main is not in the main flat table");

    nxrt::fn_register(kSdkTarget, h_sdk);
    nxrt::fn_register(kSubsdkTarget, h_subsdk);
    const uint64_t hle_a = nxrt::hle_register("planb_hle_a", h_hle_a);
    const uint64_t hle_b = nxrt::hle_register("planb_hle_b", h_hle_b);
    const uint64_t hle_c = nxrt::hle_register("planb_hle_c", h_hle_c);
    const uint64_t stub = nxrt::hle_address("unimpl_test_stub");
    EXPECT(!nxrt::main_flat_function(kSdkTarget) && !nxrt::main_flat_function(kSubsdkTarget) && nxrt::fn_lookup(kSdkTarget) == h_sdk &&
               nxrt::fn_lookup(kSubsdkTarget) == h_subsdk,
           "sdk / subsdk registrations");
    EXPECT(hle_a && hle_b && hle_c && stub && nxrt::hle_is_thunk(hle_a) && nxrt::hle_is_thunk(stub) && hle_a != hle_b &&
               !nxrt::main_flat_function(hle_a) && nxrt::hle_lookup("unimpl_test_stub") == nullptr &&
               nxrt::hle_name_at(hle_c) && !std::strcmp(nxrt::hle_name_at(hle_c), "planb_hle_c"),
           "HLE thunks");

    const struct { Target t; uint64_t arg; } table[] = {
        {kMain, 11}, {kSdk, 22}, {kHleA, 33}, {kSubsdk, 44}, {kHleB, 55}, {kReplace, 66}, {kStub, 77}, {kHleC, 88},
        {kTail, 99}, {kMain, ~0ull}, {kHleA, 5}, {kSdk, 6}, {kHleC, 7}, {kReplace, 8}, {kSubsdk, 9}, {kStub, 10},
        {kTail, 12}, {kHleB, 0x8000000000000000ull}, {kMain, 0}, {kHleA, 0xfffffffffffff000ull},
    };
    constexpr int n = int(std::size(table));
    auto address = [&](Target t) {
        switch (t) {
        case kMain: return main_fn;
        case kReplace: return replace_fn;
        case kTail: return tail_fn;
        case kSdk: return kSdkTarget;
        case kSubsdk: return kSubsdkTarget;
        case kHleA: return hle_a;
        case kHleB: return hle_b;
        case kHleC: return hle_c;
        case kStub: return stub;
        }
        return uint64_t(0);
    };
    // phase 0: original; 1: pb_disp_replace hot-replaced; 2: planb_hle_b re-registered; 3: original restored
    for (int phase = 0; phase < 4; ++phase) {
        if (phase == 1) {
            nxrt::fn_register(replace_fn, h_replace);
            EXPECT(nxrt::main_flat_function(replace_fn) == h_replace, "fn_register did not hot-patch the main flat table");
        }
        if (phase == 2) EXPECT(nxrt::hle_register("planb_hle_b", h_hle_b2) == hle_b, "re-registering an HLE name moved its thunk");
        if (phase == 3) {
            nxrt::fn_register(replace_fn, original);
            EXPECT(nxrt::main_flat_function(replace_fn) == original, "restoring the lifted function failed");
        }
        uint64_t entries[2 * n];
        std::vector<uint64_t> want;
        int host_calls = 0, stubs = 0;
        for (int i = 0; i < n; ++i) {
            const uint64_t x0 = table[i].arg, x1 = uint64_t(i);
            entries[2 * i] = address(table[i].t);
            entries[2 * i + 1] = x0;
            uint64_t r0 = 0, r1 = 0;
            switch (table[i].t) {
            case kMain: r0 = x0 + 3 * x1 + 7, r1 = 0x71; break;
            case kTail: r0 = x0 + 100 + 3 * x1 + 7, r1 = 0x71; break;
            case kReplace:
                if (phase == 1 || phase == 2) r0 = x0 * 5, r1 = 0x99, ++host_calls;
                else r0 = x0 ^ 0xff, r1 = 0x72;
                break;
            case kSdk: r0 = (x0 ^ 0x5a5a) + x1, r1 = 0x75, ++host_calls; break;
            case kSubsdk: r0 = x0 * 3 + x1, r1 = 0x76, ++host_calls; break;
            case kHleA: r0 = x0 + 0x1000 + x1, r1 = 0xa, ++host_calls; break;
            case kHleB:
                if (phase >= 2) r0 = x0 << 1, r1 = 0xb2;
                else r0 = ~x0, r1 = 0xb;
                ++host_calls;
                break;
            case kHleC: r0 = std::rotr(x0, 8) ^ x1, r1 = 0xc, ++host_calls; break;
            case kStub: r0 = 0, r1 = x1, ++stubs; break;
            }
            want.insert(want.end(), {r0, r1, 0, kSentinel});
        }
        g_disp_sp = stack_top() - 64;
        g_disp_calls = 0;
        const uint64_t stub_calls = nxrt::hle_calls(stub);
        Out out(n * 32);
        Ctx regs;
        init_ctx(regs);
        regs.x[0] = reinterpret_cast<uintptr_t>(entries);
        regs.x[1] = n;
        regs.x[2] = reinterpret_cast<uintptr_t>(out.data());
        nxrt::dispatch_call(&regs, sym("pb_dispatch_loop"));
        EXPECT(regs.x[0] == uint64_t(n), "phase %d: dispatch loop made %llu calls", phase, (u64)regs.x[0]);
        EXPECT(regs.x[31] == stack_top() && regs.x[19] == 0xc0de000000001313ull && regs.x[24] == 0xc0de000000001818ull &&
                   regs.x[30] == kLrSentinel,
               "phase %d: dispatch loop did not restore sp / callee-saved registers", phase);
        guard_intact("pb_dispatch_loop", phase, out, n * 32);
        same_bytes("pb_dispatch_loop", phase, out.data(), as_bytes(want).data(), n * 32, "lifted", "reference");
        EXPECT(g_disp_calls == host_calls, "phase %d: %d host handler calls, want %d", phase, g_disp_calls, host_calls);
        EXPECT(nxrt::hle_calls(stub) - stub_calls == uint64_t(stubs), "phase %d: stub counted %llu calls, want %d", phase,
               (u64)(nxrt::hle_calls(stub) - stub_calls), stubs);
    }

#ifdef PLANB_NATIVE_ORACLE
    // Main-range entries only: the same loop natively over host addresses, lifted over guest addresses.
    {
        const Target ts[] = {kMain, kTail, kReplace, kMain, kReplace, kTail};
        const uint64_t native_addr[] = {reinterpret_cast<uintptr_t>(&pb_disp_main), reinterpret_cast<uintptr_t>(&pb_disp_tail),
                                        reinterpret_cast<uintptr_t>(&pb_disp_replace)};
        uint64_t guest[12], host[12];
        for (int i = 0; i < 6; ++i) {
            const int k = ts[i] == kMain ? 0 : ts[i] == kTail ? 1 : 2;
            guest[2 * i] = address(ts[i]);
            host[2 * i] = native_addr[k];
            guest[2 * i + 1] = host[2 * i + 1] = 0x1000 * uint64_t(i) + 0xabc;
        }
        Out lifted(6 * 32), hw(6 * 32);
        Ctx regs;
        init_ctx(regs);
        regs.x[0] = reinterpret_cast<uintptr_t>(guest);
        regs.x[1] = 6;
        regs.x[2] = reinterpret_cast<uintptr_t>(lifted.data());
        nxrt::dispatch_call(&regs, sym("pb_dispatch_loop"));
        EXPECT(pb_dispatch_loop(host, 6, hw.data()) == 6, "native dispatch loop");
        same_bytes("pb_dispatch_loop", 4, lifted.data(), hw.data(), 6 * 32, "lifted", "native");
    }
#endif
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fputs("usage: plan_b_isa_test <plan_b_isa.elf> <plan_b_sites.txt>\n", stderr);
        return 2;
    }
    if (nxmod_planb_abi != NXRECOMP_ABI_VERSION) {
        std::fputs("lifted module ABI mismatch\n", stderr);
        return 1;
    }
    std::ifstream f(argv[1], std::ios::binary);
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (!read_elf_symbols(bytes)) {
        std::fprintf(stderr, "cannot read the symbols of %s\n", argv[1]);
        return 1;
    }
    const int mids = check_sites(argv[2]);
    std::string error;
    nxrt::Module* image = nxrt::module_load_memory(bytes.data(), bytes.size(), {}, &error);
    if (!image || !nxrt::module_link_all()) {
        std::fprintf(stderr, "loading %s: %s\n", argv[1], error.c_str());
        return 1;
    }
    const size_t registered = nxrt::module_register_nxmodule(image, &nxmod_planb);
    EXPECT(registered == size_t(nxmod_planb.nfns) && size_t(nxmod_planb.nfns) == g_func_syms + size_t(mids),
           "registered %zu of %d lifted functions; the ELF has %zu functions and %d midhooks", registered, nxmod_planb.nfns,
           g_func_syms, mids);
    if (g_failures) return 1;

    struct {
        const char* name;
        void (*fn)();
    } const groups[] = {
        {"fp/neon", test_fp_neon}, {"nzcv", test_flags}, {"stack", test_stack}, {"hooks", test_hooks}, {"dispatch", test_dispatch},
    };
    for (const auto& g : groups) {
        const int before = g_failures;
        const long checks = g_checks;
        g.fn();
        std::printf("plan_b_isa %-8s %7ld checks, %d failures\n", g.name, g_checks - checks, g_failures - before);
    }
    std::printf("plan_b_isa: %ld checks, %d failures (native AArch64 oracle %s)\n", g_checks, g_failures,
                kNative ? "on" : "off: exact expectations only");
    nxrt::modules_unload_all();
    nxrt::mem::shutdown();
    return g_failures ? 1 : 0;
}
