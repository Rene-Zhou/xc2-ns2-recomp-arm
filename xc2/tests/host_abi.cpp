// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the lifted-code header on native hosts using an aligned, synthetic memory cell.
#include <nxrecomp/ctx.h>

#include <cstdio>

static_assert(sizeof(void *) == 8);
static_assert(sizeof(V128) == 16 && alignof(V128) == 16);

int main() {
    Ctx ctx{};
    alignas(16) unsigned __int128 cell = (static_cast<unsigned __int128>(2) << 64) | 1;
    const auto addr = reinterpret_cast<uintptr_t>(&cell);
    uint64_t lo, hi;
    ldxp128(&ctx, addr, &lo, &hi);
    if (lo != 1 || hi != 2 || stxp64(&ctx, addr, 3, 4) != 0) {
        std::fputs("128-bit exclusive load/store failed\n", stderr);
        return 1;
    }
    ldxp128(&ctx, addr, &lo, &hi);
    if (lo != 3 || hi != 4) {
        std::fputs("128-bit store changed the wrong lanes\n", stderr);
        return 1;
    }
    cell = 5;  // A write between the exclusive load and store must make the store fail.
    if (stxp64(&ctx, addr, 6, 7) == 0 || cell != 5) {
        std::fputs("exclusive store overwrote a changed value\n", stderr);
        return 1;
    }
    return 0;
}
