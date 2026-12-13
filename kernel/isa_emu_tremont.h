/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __X86_KERNEL_FPU_ISA_EMU_TREMONT_H
#define __X86_KERNEL_FPU_ISA_EMU_TREMONT_H

#include <linux/types.h>

struct pt_regs;
struct xregs_state;

/*
 * Handle user-mode #UD on non-AVX (Jasper Lake / Tremont) and gap CPUs.
 * Supports:
 *   - Per-task software YMMH (upper 128 bits of YMM0..15) when XFEATURE_YMM is absent
 *   - BMI1 / BMI2 / ADX
 *   - AVX / AVX2 / FMA3 / F16C (128-bit & 256-bit VEX2/VEX3)
 *   - GFNI / AVX-VNNI(-INT8) / AVX-IFMA / VAES / VPCLMULQDQ / SHA-NI (via isa_emu_core)
 *   - Basic-block VEX/BMI run-ahead inside a single #UD trap
 */
bool isa_emu_handle_ud(struct pt_regs *regs);

struct xregs_state *fpu_emu_begin(void);
void fpu_emu_end(void);
void *xstate_addr_for_write(struct xregs_state *xsave, int xfeature_nr);

#endif
