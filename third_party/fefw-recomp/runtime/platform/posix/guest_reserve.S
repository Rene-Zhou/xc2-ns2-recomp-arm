// SPDX-License-Identifier: GPL-3.0-or-later
// The linker anchors this anonymous zero-fill segment before libmalloc starts.
.globl _nxrt_guest_reserve
.zerofill __NXRT_GUEST,__reserve,_nxrt_guest_reserve,0x1000000000,14
