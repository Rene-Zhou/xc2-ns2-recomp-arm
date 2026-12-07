// SPDX-License-Identifier: GPL-3.0-or-later
// x0 points to an aligned pair. Add the sum of the truncated lane products to
// its low word, XOR the high word with the new low word, and return their sum.
.text
.global update_pair
.type update_pair, %function
update_pair:
    fmul    v2.4s, v0.4s, v1.4s
    fcvtzs  v2.4s, v2.4s
    addv    s2, v2.4s
    smov    x5, v2.s[0]
1:
    ldaxp   x1, x2, [x0]
    add     x1, x1, x5
    eor     x2, x2, x1
    stlxp   w3, x1, x2, [x0]
    cbnz    w3, 1b
    add     x0, x1, x2
    ret
.size update_pair, . - update_pair

.global route
.type route, %function
route:
    cbnz    x10, .Lcall_target
    mrs     x7, tpidrro_el0
    ldr     w8, [x7, #0x110]
    ldr     x9, [x7, #0x1f0]
    adr     x6, update_pair
    br      x6
.Lcall_target:
    stp     x29, x30, [sp, #-16]!
    blr     x10
    add     x0, x0, #1
    ldp     x29, x30, [sp], #16
    ret
.size route, . - route
