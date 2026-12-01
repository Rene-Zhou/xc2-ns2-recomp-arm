// SPDX-License-Identifier: GPL-3.0-or-later
#include <nxrecomp/ctx.h>
#include <cstdio>

extern "C" const NxModule nxmod_sample;
extern "C" const uint32_t nxmod_sample_abi;

int main() {
    if (nxmod_sample_abi != NXRECOMP_ABI_VERSION || nxmod_sample.nfns != 1) {
        std::fputs("Expected one lifted function with the runtime ABI\n", stderr);
        return 1;
    }
    alignas(16) uint64_t pair[] = {17, 7};
    Ctx ctx{};
    ctx.x[0] = reinterpret_cast<uintptr_t>(pair);
    const float left[] = {1.75f, -2.25f, 4.0f, 0.5f};
    const float right[] = {2.0f, 4.0f, 0.5f, -2.0f};
    memcpy(ctx.v[0].f, left, sizeof(left));
    memcpy(ctx.v[1].f, right, sizeof(right));
    nxmod_sample.fns[0].fn(&ctx);
    // Truncated lane products sum to -5. The guest stores (12, 7 ^ 12).
    if (pair[0] != 12 || pair[1] != 11 || ctx.x[0] != 23) {
        std::fprintf(stderr, "Got pair (%llu, %llu) and return %llu; expected (12, 11) and 23\n",
                     (unsigned long long)pair[0], (unsigned long long)pair[1], (unsigned long long)ctx.x[0]);
        return 1;
    }
    return 0;
}
