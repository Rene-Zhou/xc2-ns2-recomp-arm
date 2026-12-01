// SPDX-License-Identifier: GPL-3.0-or-later
// Generated code reaches the loader, dispatch table and guest diagnostics through these calls.
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/nxmodule.h"

#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#endif

extern "C" {

void call_indirect(Ctx* c, uint64_t addr) { nxrt::dispatch_call(c, addr); }

// A call to a symbol another module provides: the lifted PLT stub passes NX_IMPORT_ID(module index, symbol index) of its own
// module. The registry (nxmodule.cpp) names the import and finds its target: a function another lifted module defines, else the HLE
// handler or logging stub of that name.
void host_import(Ctx* c, uint32_t import_id) {
    const uint64_t target = nxrt::import_resolve(import_id);
    if (!target) {
        char what[96];
        snprintf(what, sizeof what, "host_import with an unknown import id (module %u, symbol %u)", NX_IMPORT_MODULE(import_id), NX_IMPORT_SYM(import_id));
        nxrt::trap(what, import_id);
    }
    nxrt::detail::count_import();
    const char* saved_name = c->in_import;
    const uint64_t saved_from = c->import_from;
    c->in_import = nxrt::import_name(import_id);
    c->import_from = c->x[30] - 4;
    nxrt::dispatch_call(c, target);
    c->in_import = saved_name;
    c->import_from = saved_from;
}

void guest_trap(const char* what, uint64_t addr) { nxrt::trap(what, addr); }

void guest_unimpl(uint64_t pc, uint32_t insn, const char* what) {
    NXLOG_E("guest", "UNTRANSLATED INSTRUCTION at 0x%llx: %08x (%s)", static_cast<unsigned long long>(pc), insn, what);
    nxrt::log_flush();
#ifdef _WIN32
    RaiseException(0xE0000002, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    TerminateProcess(GetCurrentProcess(), 3);
#else
    std::abort();
#endif
}

// Called on every failed exclusive store; reports a loop that never succeeds.
void stx_diag(Ctx* c, uint64_t a, uint64_t expected, uint64_t seen, uint64_t v, int bits) {
    uint64_t n = ++c->ex_fail;
    if (n == 1000 || n == 100000)
        NXLOG_W("guest", "STXR failing %llu times in f_%llx: addr=%llx expected=%llx seen=%llx new=%llx (%s%d)", static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(c->fn), static_cast<unsigned long long>(a), static_cast<unsigned long long>(expected),
                static_cast<unsigned long long>(seen), static_cast<unsigned long long>(v), bits < 0 ? "monitor lost, " : "", bits < 0 ? -bits : bits);
}

}  // extern "C"

