// SPDX-License-Identifier: GPL-2.0
/*
 * isa_emu_tremont.c — Kernel #UD instruction emulator for non-AVX x86-64 CPUs
 * (specifically Intel Jasper Lake / Tremont: SSE4.2 + AES-NI + PCLMULQDQ +
 * SHA-NI + SSE-GFNI, lacking AVX, AVX2, FMA3, F16C, BMI1, BMI2, VEX-GFNI,
 * AVX-VNNI, AVX-IFMA, 256-bit VAES/VPCLMULQDQ, ADX).
 *
 * Key architectural features:
 *   1. Split hardware XMM0..15 (FXSAVE/XSAVE) + per-task software YMMH0..15
 *      (current->thread.gbos_ymm_hi[16][16]) when hardware lacks XFEATURE_YMM.
 *   2. Exact VEX.128 zeroing of upper 128 bits and preservation on legacy SSE.
 *   3. BMI1 + BMI2 + ADX integer emulation without FPU save/restore.
 *   4. Comprehensive AVX / AVX2 / FMA3 / F16C / GFNI / AVX-VNNI / AVX-IFMA /
 *      VAES / VPCLMULQDQ / SHA-NI emulation (using hardware SSE4.2 inline asm
 *      under fpregs_lock() for exact IEEE-754 floating-point semantics).
 *   5. Basic-block VEX/BMI run-ahead (up to 64 consecutive trapping ops per
 *      #UD) using non-faulting user copies.
 *   6. Detailed ratelimited logging of any unhandled #UD with VMA path + hex bytes.
 */

#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/printk.h>
#include <linux/uaccess.h>
#include <linux/init.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/percpu.h>
#include <linux/fs.h>
#include <linux/path.h>
#include <linux/dcache.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/ratelimit.h>
#include <linux/stddef.h>
#include <asm/insn.h>
#include <asm/insn-eval.h>
#include <asm/ptrace.h>
#include <asm/traps.h>
#include <asm/fpu/api.h>
#include <asm/fpu/types.h>
#include <asm/fpu/xstate.h>
#include "isa_emu_core.h"
#include "isa_emu.h"

#define RUNAHEAD_MAX_INSNS 64

static bool isa_emu_enabled __ro_after_init = true;
static bool isa_emu_runahead __ro_after_init = true;

static int __init isa_emu_setup(char *s)
{
	isa_emu_enabled = false;
	return 1;
}
__setup("noisaemu", isa_emu_setup);

static int __init isa_emu_nora_setup(char *s)
{
	isa_emu_runahead = false;
	return 1;
}
__setup("noisaemu_ra", isa_emu_nora_setup);

static int __init isa_emu_boot_init(void)
{
	isa_emu_core_init();
	pr_info("isa_emu_tremont: initialized (hw_avx=%d hw_xsave=%d runahead=%d)\n",
		boot_cpu_has(X86_FEATURE_AVX), boot_cpu_has(X86_FEATURE_XSAVE),
		isa_emu_runahead);
	return 0;
}
early_initcall(isa_emu_boot_init);

static DEFINE_RATELIMIT_STATE(unhandled_rs, 5 * HZ, 20);
static atomic64_t stat_traps;
static atomic64_t stat_insns;
static atomic64_t stat_runahead;

/* ---- GPR access ---- */

static const unsigned short gpr_off[16] = {
	offsetof(struct pt_regs, ax), offsetof(struct pt_regs, cx),
	offsetof(struct pt_regs, dx), offsetof(struct pt_regs, bx),
	offsetof(struct pt_regs, sp), offsetof(struct pt_regs, bp),
	offsetof(struct pt_regs, si), offsetof(struct pt_regs, di),
	offsetof(struct pt_regs, r8), offsetof(struct pt_regs, r9),
	offsetof(struct pt_regs, r10), offsetof(struct pt_regs, r11),
	offsetof(struct pt_regs, r12), offsetof(struct pt_regs, r13),
	offsetof(struct pt_regs, r14), offsetof(struct pt_regs, r15),
};

static inline unsigned long *gpr_ptr(struct pt_regs *regs, int n)
{
	return (unsigned long *)((char *)regs + gpr_off[n & 15]);
}

/* ---- Split hardware XMM + software YMMH register file ---- */

static inline u8 *sw_ymm_hi(int n)
{
	return current->thread.gbos_ymm_hi[n & 15];
}

static void vreg_load(struct xregs_state *xs, int n, int len, u8 *out)
{
	n &= 15;
	if (!boot_cpu_has(X86_FEATURE_XSAVE) || (xs->header.xfeatures & XFEATURE_MASK_SSE))
		memcpy(out, &xs->i387.xmm_space[4 * n], 16);
	else
		memset(out, 0, 16);

	if (len == 32) {
		if (boot_cpu_has(X86_FEATURE_AVX)) {
			u8 *hi = get_xsave_addr(xs, XFEATURE_YMM);

			if (hi)
				memcpy(out + 16, hi + 16 * n, 16);
			else
				memset(out + 16, 0, 16);
		} else {
			memcpy(out + 16, sw_ymm_hi(n), 16);
		}
	}
}

static void vreg_store(struct xregs_state *xs, int n, int len, const u8 *in, bool vex)
{
	n &= 15;
	if (boot_cpu_has(X86_FEATURE_XSAVE) && !(xs->header.xfeatures & XFEATURE_MASK_SSE)) {
		memset(xs->i387.xmm_space, 0, sizeof(xs->i387.xmm_space));
		xs->header.xfeatures |= XFEATURE_MASK_SSE;
	}
	memcpy(&xs->i387.xmm_space[4 * n], in, 16);
	if (vex) {
		if (boot_cpu_has(X86_FEATURE_AVX)) {
			u8 *hi = xstate_addr_for_write(xs, XFEATURE_YMM);

			if (hi) {
				if (len == 32)
					memcpy(hi + 16 * n, in + 16, 16);
				else
					memset(hi + 16 * n, 0, 16);
			}
		} else {
			if (len == 32)
				memcpy(sw_ymm_hi(n), in + 16, 16);
			else
				memset(sw_ymm_hi(n), 0, 16);
		}
	}
}

static void vreg_zeroupper(struct xregs_state *xs)
{
	if (boot_cpu_has(X86_FEATURE_AVX)) {
		u8 *hi = get_xsave_addr(xs, XFEATURE_YMM);

		if (hi)
			memset(hi, 0, 256);
	} else {
		memset(current->thread.gbos_ymm_hi, 0, sizeof(current->thread.gbos_ymm_hi));
	}
}

static void vreg_zeroall(struct xregs_state *xs)
{
	if (boot_cpu_has(X86_FEATURE_XSAVE))
		xs->header.xfeatures |= XFEATURE_MASK_SSE;
	memset(xs->i387.xmm_space, 0, sizeof(xs->i387.xmm_space));
	vreg_zeroupper(xs);
}

/* ---- User memory access (atomic-safe for run-ahead / under fpregs_lock) ---- */

struct emu_fault_ctx {
	void __user *addr;
	size_t len;
	bool is_write;
};

static DEFINE_PER_CPU(struct emu_fault_ctx, emu_last_fault);

static inline int uread(void *dst, const void __user *src, size_t n, bool atomic)
{
	unsigned long rem;

	if (atomic) {
		pagefault_disable();
		rem = __copy_from_user_inatomic(dst, src, n);
		pagefault_enable();
		if (rem) {
			struct emu_fault_ctx *fc = this_cpu_ptr(&emu_last_fault);

			fc->addr = (void __user *)src;
			fc->len = n;
			fc->is_write = false;
		}
	} else {
		rem = copy_from_user(dst, src, n);
	}
	return rem ? -EFAULT : 0;
}

static inline int uwrite(void __user *dst, const void *src, size_t n, bool atomic)
{
	unsigned long rem;

	if (atomic) {
		pagefault_disable();
		rem = __copy_to_user_inatomic(dst, src, n);
		pagefault_enable();
		if (rem) {
			struct emu_fault_ctx *fc = this_cpu_ptr(&emu_last_fault);

			fc->addr = dst;
			fc->len = n;
			fc->is_write = true;
		}
	} else {
		rem = copy_to_user(dst, src, n);
	}
	return rem ? -EFAULT : 0;
}

static void __user *vex_ea(struct insn *insn, struct pt_regs *regs)
{
	u8 saved_val = insn->rex_prefix.value;
	u8 saved_n = insn->rex_prefix.nbytes;
	void __user *ea;

	if (insn->vex_prefix.nbytes) {
		u8 *vp = insn->vex_prefix.bytes;
		u8 rex = 0x40;

		if (insn->vex_prefix.nbytes == 3) {
			if (!X86_VEX_X(vp[1]))
				rex |= 2;
			if (!X86_VEX_B(vp[1]))
				rex |= 1;
		}
		insn->rex_prefix.value = rex;
		insn->rex_prefix.nbytes = 1;
	}
	ea = insn_get_addr_ref(insn, regs);
	insn->rex_prefix.value = saved_val;
	insn->rex_prefix.nbytes = saved_n;
	return ea;
}

/* ---- Diagnostic logging for unhandled #UD ---- */

static void log_unhandled_ud(unsigned long ip, const u8 *buf, int nbuf)
{
	char pathbuf[128] = "?";
	unsigned long off = 0;

	if (!__ratelimit(&unhandled_rs))
		return;

	if (current->mm && mmap_read_trylock(current->mm)) {
		struct vm_area_struct *vma = find_vma(current->mm, ip);

		if (vma && vma->vm_start <= ip && vma->vm_file) {
			char *tmp = kmalloc(PATH_MAX, GFP_ATOMIC);

			if (tmp) {
				char *p = d_path(&vma->vm_file->f_path, tmp, PATH_MAX);

				if (!IS_ERR(p))
					strscpy(pathbuf, p, sizeof(pathbuf));
				kfree(tmp);
			}
			off = ((unsigned long)vma->vm_pgoff << PAGE_SHIFT) + (ip - vma->vm_start);
		}
		mmap_read_unlock(current->mm);
	}
	pr_emerg("isa_emu_tremont: UNHANDLED #UD %s[%d] @ %s+0x%lx ip=%#lx bytes=%*ph\n",
		current->comm, task_pid_nr(current), pathbuf, off, ip,
		min(nbuf, 15), buf);
}

/* ---- Hardware SSE4.2 inline-ASM helpers (safe inside fpregs_lock) ---- */

static inline u32 sse_load_mxcsr(const struct xregs_state *xs)
{
	/* Mask all 6 SIMD FP exceptions (bits 7..12 = 0x1f80) so ring-0 never takes #XM */
	return (xs->i387.mxcsr | 0x1f80U) & 0xffffU;
}

static inline void sse_store_mxcsr(struct xregs_state *xs, u32 m)
{
	/* Propagate accrued exception flags (bits 0..5) back to user's MXCSR */
	xs->i387.mxcsr = (xs->i387.mxcsr & ~0x3fU) | (m & 0x3fU);
}

#define DEFINE_SSE_BINOP(name, mnem) \
static void sse_##name(u8 *d, const u8 *a, const u8 *b, struct xregs_state *xs) \
{ \
	u32 mx = sse_load_mxcsr(xs), mx_out; \
	asm volatile( \
		"ldmxcsr %2\n\t" \
		"movdqu %3, %%xmm0\n\t" \
		"movdqu %4, %%xmm1\n\t" \
		mnem " %%xmm1, %%xmm0\n\t" \
		"movdqu %%xmm0, %0\n\t" \
		"stmxcsr %1\n\t" \
		: "=m"(*(u8 (*)[16])d), "=m"(mx_out) \
		: "m"(mx), "m"(*(const u8 (*)[16])a), "m"(*(const u8 (*)[16])b) \
		: "memory"); \
	sse_store_mxcsr(xs, mx_out); \
}

#define DEFINE_SSE_UNOP(name, mnem) \
static void sse_##name(u8 *d, const u8 *b, struct xregs_state *xs) \
{ \
	u32 mx = sse_load_mxcsr(xs), mx_out; \
	asm volatile( \
		"ldmxcsr %2\n\t" \
		"movdqu %3, %%xmm1\n\t" \
		mnem " %%xmm1, %%xmm0\n\t" \
		"movdqu %%xmm0, %0\n\t" \
		"stmxcsr %1\n\t" \
		: "=m"(*(u8 (*)[16])d), "=m"(mx_out) \
		: "m"(mx), "m"(*(const u8 (*)[16])b) \
		: "memory"); \
	sse_store_mxcsr(xs, mx_out); \
}

DEFINE_SSE_BINOP(addps, "addps")
DEFINE_SSE_BINOP(addpd, "addpd")
DEFINE_SSE_BINOP(addss, "addss")
DEFINE_SSE_BINOP(addsd, "addsd")
DEFINE_SSE_BINOP(subps, "subps")
DEFINE_SSE_BINOP(subpd, "subpd")
DEFINE_SSE_BINOP(subss, "subss")
DEFINE_SSE_BINOP(subsd, "subsd")
DEFINE_SSE_BINOP(mulps, "mulps")
DEFINE_SSE_BINOP(mulpd, "mulpd")
DEFINE_SSE_BINOP(mulss, "mulss")
DEFINE_SSE_BINOP(mulsd, "mulsd")
DEFINE_SSE_BINOP(divps, "divps")
DEFINE_SSE_BINOP(divpd, "divpd")
DEFINE_SSE_BINOP(divss, "divss")
DEFINE_SSE_BINOP(divsd, "divsd")
DEFINE_SSE_BINOP(minps, "minps")
DEFINE_SSE_BINOP(minpd, "minpd")
DEFINE_SSE_BINOP(minss, "minss")
DEFINE_SSE_BINOP(minsd, "minsd")
DEFINE_SSE_BINOP(maxps, "maxps")
DEFINE_SSE_BINOP(maxpd, "maxpd")
DEFINE_SSE_BINOP(maxss, "maxss")
DEFINE_SSE_BINOP(maxsd, "maxsd")
DEFINE_SSE_BINOP(haddps, "haddps")
DEFINE_SSE_BINOP(haddpd, "haddpd")
DEFINE_SSE_BINOP(hsubps, "hsubps")
DEFINE_SSE_BINOP(hsubpd, "hsubpd")
DEFINE_SSE_BINOP(addsubps, "addsubps")
DEFINE_SSE_BINOP(addsubpd, "addsubpd")
DEFINE_SSE_BINOP(sqrtss, "sqrtss")
DEFINE_SSE_BINOP(sqrtsd, "sqrtsd")
DEFINE_SSE_BINOP(rcpss, "rcpss")
DEFINE_SSE_BINOP(rsqrtss, "rsqrtss")
DEFINE_SSE_BINOP(cvtss2sd, "cvtss2sd")
DEFINE_SSE_BINOP(cvtsd2ss, "cvtsd2ss")

DEFINE_SSE_UNOP(sqrtps, "sqrtps")
DEFINE_SSE_UNOP(sqrtpd, "sqrtpd")
DEFINE_SSE_UNOP(rcpps, "rcpps")
DEFINE_SSE_UNOP(rsqrtps, "rsqrtps")
DEFINE_SSE_UNOP(cvtps2pd, "cvtps2pd")
DEFINE_SSE_UNOP(cvtpd2ps, "cvtpd2ps")
DEFINE_SSE_UNOP(cvtdq2ps, "cvtdq2ps")
DEFINE_SSE_UNOP(cvtps2dq, "cvtps2dq")
DEFINE_SSE_UNOP(cvttps2dq, "cvttps2dq")
DEFINE_SSE_UNOP(cvtdq2pd, "cvtdq2pd")
DEFINE_SSE_UNOP(cvtpd2dq, "cvtpd2dq")
DEFINE_SSE_UNOP(cvttpd2dq, "cvttpd2dq")

static void sse_comi(const u8 *a, const u8 *b, bool is_sd, bool ordered,
		     unsigned long *rflags, struct xregs_state *xs)
{
	u32 mx = sse_load_mxcsr(xs), mx_out;
	unsigned long f = 0;

	if (is_sd) {
		if (ordered)
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tmovdqu %4, %%xmm1\n\t"
				     "comisd %%xmm1, %%xmm0\n\tpushfq\n\tpopq %0\n\tstmxcsr %1"
				     : "=r"(f), "=m"(mx_out)
				     : "m"(mx), "m"(*(const u8 (*)[16])a), "m"(*(const u8 (*)[16])b)
				     : "memory", "cc");
		else
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tmovdqu %4, %%xmm1\n\t"
				     "ucomisd %%xmm1, %%xmm0\n\tpushfq\n\tpopq %0\n\tstmxcsr %1"
				     : "=r"(f), "=m"(mx_out)
				     : "m"(mx), "m"(*(const u8 (*)[16])a), "m"(*(const u8 (*)[16])b)
				     : "memory", "cc");
	} else {
		if (ordered)
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tmovdqu %4, %%xmm1\n\t"
				     "comiss %%xmm1, %%xmm0\n\tpushfq\n\tpopq %0\n\tstmxcsr %1"
				     : "=r"(f), "=m"(mx_out)
				     : "m"(mx), "m"(*(const u8 (*)[16])a), "m"(*(const u8 (*)[16])b)
				     : "memory", "cc");
		else
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tmovdqu %4, %%xmm1\n\t"
				     "ucomiss %%xmm1, %%xmm0\n\tpushfq\n\tpopq %0\n\tstmxcsr %1"
				     : "=r"(f), "=m"(mx_out)
				     : "m"(mx), "m"(*(const u8 (*)[16])a), "m"(*(const u8 (*)[16])b)
				     : "memory", "cc");
	}
	sse_store_mxcsr(xs, mx_out);
	*rflags = (*rflags & ~(X86_EFLAGS_ZF | X86_EFLAGS_PF | X86_EFLAGS_CF |
			       X86_EFLAGS_OF | X86_EFLAGS_SF | X86_EFLAGS_AF)) |
		  (f & (X86_EFLAGS_ZF | X86_EFLAGS_PF | X86_EFLAGS_CF));
}

static bool eval_avx_cmp_pred(u8 pred, bool eq, bool lt, bool unord)
{
	switch (pred & 0x1f) {
	case 0x00: case 0x10: return !unord && eq;          /* EQ_OQ / EQ_OS */
	case 0x01: case 0x11: return !unord && lt;          /* LT_OS / LT_OQ */
	case 0x02: case 0x12: return !unord && (lt || eq);  /* LE_OS / LE_OQ */
	case 0x03: case 0x13: return unord;                 /* UNORD */
	case 0x04: case 0x14: return unord || !eq;          /* NEQ_UQ / NEQ_US */
	case 0x05: case 0x15: return unord || !lt;          /* NLT */
	case 0x06: case 0x16: return unord || !(lt || eq);  /* NLE */
	case 0x07: case 0x17: return !unord;                /* ORD */
	case 0x08: case 0x18: return unord || eq;           /* EQ_UQ / EQ_US */
	case 0x09: case 0x19: return unord || lt;           /* NGE */
	case 0x0a: case 0x1a: return unord || lt || eq;     /* NGT */
	case 0x0b: case 0x1b: return false;                 /* FALSE */
	case 0x0c: case 0x1c: return !unord && !eq;         /* NEQ_OQ / NEQ_OS */
	case 0x0d: case 0x1d: return !unord && !lt;         /* GE */
	case 0x0e: case 0x1e: return !unord && !(lt || eq); /* GT */
	case 0x0f: case 0x1f: return true;                  /* TRUE */
	}
	return false;
}

static void sse_cmp_lane(u8 *d, const u8 *a, const u8 *b, u8 pred,
			 bool is_sd, bool scalar, struct xregs_state *xs)
{
	int step = is_sd ? 8 : 4;
	int count = scalar ? 1 : (16 / step);
	int i;

	if (scalar)
		memcpy(d, a, 16);
	for (i = 0; i < count; i++) {
		u8 ta[16] = {0}, tb[16] = {0};
		unsigned long fl = 0;
		bool unord, eq, lt, r;

		memcpy(ta, a + i * step, step);
		memcpy(tb, b + i * step, step);
		sse_comi(ta, tb, is_sd, false, &fl, xs);
		unord = !!(fl & X86_EFLAGS_PF);
		eq = !unord && !!(fl & X86_EFLAGS_ZF);
		lt = !unord && !!(fl & X86_EFLAGS_CF);
		r = eval_avx_cmp_pred(pred, eq, lt, unord);
		memset(d + i * step, r ? 0xff : 0x00, step);
	}
}

static void sse_round_lane(u8 *d, const u8 *a, const u8 *b, u8 imm,
			   bool is_sd, bool scalar, struct xregs_state *xs)
{
	/* Use SSE4.1 round* with runtime dispatch over imm & 0xf */
	u32 mx = sse_load_mxcsr(xs), mx_out = mx;
	u8 mode = imm & 0xf;

	if (scalar)
		memcpy(d, a, 16);

#define DO_ROUND_CASE(N) \
	case N: \
		if (is_sd && scalar) \
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tmovdqu %4, %%xmm1\n\t" \
				     "roundsd $" #N ", %%xmm1, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1" \
				     : "=m"(*(u8 (*)[16])d), "=m"(mx_out) \
				     : "m"(mx), "m"(*(const u8 (*)[16])a), "m"(*(const u8 (*)[16])b) \
				     : "memory"); \
		else if (!is_sd && scalar) \
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tmovdqu %4, %%xmm1\n\t" \
				     "roundss $" #N ", %%xmm1, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1" \
				     : "=m"(*(u8 (*)[16])d), "=m"(mx_out) \
				     : "m"(mx), "m"(*(const u8 (*)[16])a), "m"(*(const u8 (*)[16])b) \
				     : "memory"); \
		else if (is_sd) \
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm1\n\t" \
				     "roundpd $" #N ", %%xmm1, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1" \
				     : "=m"(*(u8 (*)[16])d), "=m"(mx_out) \
				     : "m"(mx), "m"(*(const u8 (*)[16])b) \
				     : "memory"); \
		else \
			asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm1\n\t" \
				     "roundps $" #N ", %%xmm1, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1" \
				     : "=m"(*(u8 (*)[16])d), "=m"(mx_out) \
				     : "m"(mx), "m"(*(const u8 (*)[16])b) \
				     : "memory"); \
		break

	switch (mode) {
	DO_ROUND_CASE(0);  DO_ROUND_CASE(1);  DO_ROUND_CASE(2);  DO_ROUND_CASE(3);
	DO_ROUND_CASE(4);  DO_ROUND_CASE(5);  DO_ROUND_CASE(6);  DO_ROUND_CASE(7);
	DO_ROUND_CASE(8);  DO_ROUND_CASE(9);  DO_ROUND_CASE(10); DO_ROUND_CASE(11);
	DO_ROUND_CASE(12); DO_ROUND_CASE(13); DO_ROUND_CASE(14); DO_ROUND_CASE(15);
	}
#undef DO_ROUND_CASE
	sse_store_mxcsr(xs, mx_out);
}

static void sse_cvtsi2fp(u8 *d, const u8 *a, u64 val, bool is_sd, bool w64, struct xregs_state *xs)
{
	u32 mx = sse_load_mxcsr(xs), mx_out;

	if (is_sd && w64)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtsi2sdq %4, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1"
			     : "=m"(*(u8 (*)[16])d), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])a), "r"(val) : "memory");
	else if (is_sd)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtsi2sdl %k4, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1"
			     : "=m"(*(u8 (*)[16])d), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])a), "r"(val) : "memory");
	else if (w64)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtsi2ssq %4, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1"
			     : "=m"(*(u8 (*)[16])d), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])a), "r"(val) : "memory");
	else
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtsi2ssl %k4, %%xmm0\n\tmovdqu %%xmm0, %0\n\tstmxcsr %1"
			     : "=m"(*(u8 (*)[16])d), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])a), "r"(val) : "memory");
	sse_store_mxcsr(xs, mx_out);
}

static u64 sse_cvtfp2si(const u8 *b, bool is_sd, bool trunc, bool w64, struct xregs_state *xs)
{
	u32 mx = sse_load_mxcsr(xs), mx_out;
	u64 out = 0;

	if (is_sd && trunc && w64)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvttsd2siq %%xmm0, %0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	else if (is_sd && trunc)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvttsd2sil %%xmm0, %k0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	else if (is_sd && w64)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtsd2siq %%xmm0, %0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	else if (is_sd)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtsd2sil %%xmm0, %k0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	else if (trunc && w64)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvttss2siq %%xmm0, %0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	else if (trunc)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvttss2sil %%xmm0, %k0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	else if (w64)
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtss2siq %%xmm0, %0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	else
		asm volatile("ldmxcsr %2\n\tmovdqu %3, %%xmm0\n\tcvtss2sil %%xmm0, %k0\n\tstmxcsr %1"
			     : "=r"(out), "=m"(mx_out)
			     : "m"(mx), "m"(*(const u8 (*)[16])b) : "memory");
	sse_store_mxcsr(xs, mx_out);
	return w64 ? out : (u64)(u32)out;
}

/* FMA3 lane helper: d = (+/-)a * b (+/-) c using SSE mul + add/sub (sign bit flips exact) */
static void sse_fma_lane(u8 *d, const u8 *a, const u8 *b, const u8 *c,
			 bool is_sd, bool scalar, bool neg_prod, bool sub_c,
			 bool alt_addsub, bool alt_subadd, struct xregs_state *xs)
{
	u8 prod[16], c_adj[16];
	int step = is_sd ? 8 : 4;
	int count = scalar ? 1 : (16 / step);
	int i;

	if (is_sd) {
		if (scalar) sse_mulsd(prod, a, b, xs);
		else sse_mulpd(prod, a, b, xs);
	} else {
		if (scalar) sse_mulss(prod, a, b, xs);
		else sse_mulps(prod, a, b, xs);
	}
	if (neg_prod) {
		for (i = 0; i < count; i++)
			prod[i * step + step - 1] ^= 0x80;
	}
	memcpy(c_adj, c, 16);
	if (alt_addsub || alt_subadd) {
		for (i = 0; i < count; i++) {
			bool do_sub = alt_addsub ? ((i & 1) == 0) : ((i & 1) == 1);

			if (do_sub)
				c_adj[i * step + step - 1] ^= 0x80;
		}
		if (is_sd) sse_addpd(d, prod, c_adj, xs);
		else sse_addps(d, prod, c_adj, xs);
	} else if (sub_c) {
		if (is_sd) {
			if (scalar) sse_subsd(d, prod, c_adj, xs);
			else sse_subpd(d, prod, c_adj, xs);
		} else {
			if (scalar) sse_subss(d, prod, c_adj, xs);
			else sse_subps(d, prod, c_adj, xs);
		}
	} else {
		if (is_sd) {
			if (scalar) sse_addsd(d, prod, c_adj, xs);
			else sse_addpd(d, prod, c_adj, xs);
		} else {
			if (scalar) sse_addss(d, prod, c_adj, xs);
			else sse_addps(d, prod, c_adj, xs);
		}
	}
}

/* F16C IEEE-754 half <-> single conversion (pure integer C) */
static u32 f16_to_f32(u16 h)
{
	u32 sign = (u32)(h & 0x8000U) << 16;
	u32 exp = (h >> 10) & 0x1fU;
	u32 mant = h & 0x03ffU;

	if (exp == 0) {
		if (mant == 0)
			return sign;
		exp = 1;
		while ((mant & 0x0400U) == 0) {
			mant <<= 1;
			exp--;
		}
		mant &= 0x03ffU;
		return sign | ((exp + 127 - 15) << 23) | (mant << 13);
	}
	if (exp == 31)
		return sign | 0x7f800000U | (mant << 13) | (mant ? 0x00400000U : 0);
	return sign | ((exp + 127 - 15) << 23) | (mant << 13);
}

static u16 f32_to_f16(u32 f)
{
	u16 sign = (u16)((f >> 16) & 0x8000U);
	int exp = (int)((f >> 23) & 0xffU) - 127 + 15;
	u32 mant = f & 0x007fffffU;

	if (((f >> 23) & 0xffU) == 0xffU) {
		if (mant == 0)
			return sign | 0x7c00U;
		return sign | 0x7e00U | (u16)(mant >> 13);
	}
	if (exp >= 31)
		return sign | 0x7c00U;
	if (exp <= 0) {
		if (exp < -10)
			return sign;
		mant |= 0x00800000U;
		{
			int shift = 14 - exp;
			u32 round = 1U << (shift - 1);
			u32 res = (mant + round - 1 + ((mant >> shift) & 1U)) >> shift;
			return sign | (u16)res;
		}
	}
	{
		u32 round = mant + 0x00000fffU + ((mant >> 13) & 1U);
		if (round & 0x00800000U) {
			round = 0;
			exp++;
			if (exp >= 31)
				return sign | 0x7c00U;
		}
		return sign | (u16)(exp << 10) | (u16)(round >> 13);
	}
}

/* ---- Integer helpers: ADX + BMI1 + BMI2 ---- */

static bool try_adx(struct insn *insn, struct pt_regs *regs, bool atomic, bool *faulted)
{
	insn_byte_t p;
	u8 modrm, rex = 0;
	int i, pfx = 0, wide, reg, cout;
	unsigned long flag, *dst;
	u64 src = 0;

	if (insn->vex_prefix.nbytes || insn->opcode.nbytes != 3 || insn->opcode.bytes[0] != 0x0f ||
	    insn->opcode.bytes[1] != 0x38 || insn->opcode.bytes[2] != 0xf6)
		return false;
	for_each_insn_prefix(insn, i, p) {
		if (p == 0x66)
			pfx |= 1;
		else if (p == 0xf3)
			pfx |= 2;
		else if (p == 0xf2 || p == 0xf0)
			return false;
	}
	if (pfx != 1 && pfx != 2)
		return false;
	if (insn->rex_prefix.nbytes) {
		if (insn->rex_prefix.nbytes != 1)
			return false;
		rex = insn->rex_prefix.value;
	}
	modrm = insn->modrm.value;
	wide = !!X86_REX_W(rex);
	reg = X86_MODRM_REG(modrm) + (X86_REX_R(rex) ? 8 : 0);
	if (X86_MODRM_MOD(modrm) == 3) {
		src = *gpr_ptr(regs, X86_MODRM_RM(modrm) + (X86_REX_B(rex) ? 8 : 0));
	} else {
		void __user *addr = insn_get_addr_ref(insn, regs);

		if (addr == (void __user *)-1L)
			return false;
		if (uread(&src, addr, wide ? 8 : 4, atomic)) {
			if (!atomic)
				force_sig_fault(SIGSEGV, SEGV_MAPERR, addr);
			*faulted = true;
			return !atomic;
		}
	}
	flag = (pfx == 1) ? X86_EFLAGS_CF : X86_EFLAGS_OF;
	dst = gpr_ptr(regs, reg);
	*dst = emu_adx(*dst, src, !!(regs->flags & flag), wide, &cout);
	if (cout)
		regs->flags |= flag;
	else
		regs->flags &= ~flag;
	regs->ip += insn->length;
	return true;
}

static bool try_bmi(struct insn *insn, struct pt_regs *regs, bool atomic, bool *faulted)
{
	u8 *vp;
	u8 m, pp, opc, modrm;
	int w, l, reg, rm, vv;
	u64 src_rm = 0, src_vv, res = 0;
	unsigned long *dst;

	if (insn->vex_prefix.nbytes != 3 || insn->opcode.nbytes != 1)
		return false;
	vp = insn->vex_prefix.bytes;
	if (vp[0] != 0xc4)
		return false;
	m = insn_vex_m_bits(insn);
	pp = insn_vex_p_bits(insn);
	w = !!X86_VEX_W(vp[2]);
	l = !!X86_VEX_L(vp[2]);
	if (l)
		return false;
	opc = insn->opcode.bytes[0];

	/* Quick reject non-BMI opcodes */
	if (!((m == 2 && (opc == 0xf2 || opc == 0xf3 || opc == 0xf5 || opc == 0xf6 || opc == 0xf7)) ||
	      (m == 3 && opc == 0xf0 && pp == 3)))
		return false;

	modrm = insn->modrm.value;
	reg = X86_MODRM_REG(modrm) + (!X86_VEX_R(vp[1]) ? 8 : 0);
	rm = X86_MODRM_RM(modrm) + (!X86_VEX_B(vp[1]) ? 8 : 0);
	vv = (~X86_VEX_V(vp[2])) & 0xf;

	if (X86_MODRM_MOD(modrm) == 3) {
		src_rm = *gpr_ptr(regs, rm);
	} else {
		void __user *ea = vex_ea(insn, regs);

		if (ea == (void __user *)-1L)
			return false;
		if (uread(&src_rm, ea, w ? 8 : 4, atomic)) {
			if (!atomic)
				force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
			*faulted = true;
			return !atomic;
		}
	}
	if (!w)
		src_rm = (u32)src_rm;
	src_vv = w ? *gpr_ptr(regs, vv) : (u64)(u32)*gpr_ptr(regs, vv);

	if (m == 3 && opc == 0xf0 && pp == 3) {
		/* RORX r, r/m, imm8 */
		u8 cnt = insn->immediate.value & (w ? 63 : 31);

		if (w)
			res = cnt ? ((src_rm >> cnt) | (src_rm << (64 - cnt))) : src_rm;
		else
			res = cnt ? (((u32)src_rm >> cnt) | ((u32)src_rm << (32 - cnt))) : (u32)src_rm;
		*gpr_ptr(regs, reg) = w ? res : (u64)(u32)res;
		regs->ip += insn->length;
		return true;
	}

	if (m == 2 && opc == 0xf2 && pp == 0) {
		/* ANDN r, vvvv, r/m */
		res = (~src_vv) & src_rm;
		if (!w)
			res = (u32)res;
		*gpr_ptr(regs, reg) = res;
		regs->flags &= ~(X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_OF | X86_EFLAGS_CF);
		if (res == 0)
			regs->flags |= X86_EFLAGS_ZF;
		if (res & (w ? (1ULL << 63) : (1ULL << 31)))
			regs->flags |= X86_EFLAGS_SF;
		regs->ip += insn->length;
		return true;
	}

	if (m == 2 && opc == 0xf3 && pp == 0) {
		/* BLSR (/1), BLSMSK (/2), BLSI (/3) -> dest is vvvv */
		int sub = X86_MODRM_REG(modrm);

		if (sub == 1) {
			res = (src_rm - 1) & src_rm;
			if (!w) res = (u32)res;
			regs->flags &= ~(X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_OF | X86_EFLAGS_CF);
			if (res == 0) regs->flags |= X86_EFLAGS_ZF;
			if (res & (w ? (1ULL << 63) : (1ULL << 31))) regs->flags |= X86_EFLAGS_SF;
			if (src_rm == 0) regs->flags |= X86_EFLAGS_CF;
		} else if (sub == 2) {
			res = (src_rm - 1) ^ src_rm;
			if (!w) res = (u32)res;
			regs->flags &= ~(X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_OF | X86_EFLAGS_CF);
			if (res & (w ? (1ULL << 63) : (1ULL << 31))) regs->flags |= X86_EFLAGS_SF;
			if (src_rm == 0) regs->flags |= X86_EFLAGS_CF;
		} else if (sub == 3) {
			res = (0ULL - src_rm) & src_rm;
			if (!w) res = (u32)res;
			regs->flags &= ~(X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_OF | X86_EFLAGS_CF);
			if (res == 0) regs->flags |= X86_EFLAGS_ZF;
			if (res & (w ? (1ULL << 63) : (1ULL << 31))) regs->flags |= X86_EFLAGS_SF;
			if (src_rm != 0) regs->flags |= X86_EFLAGS_CF;
		} else {
			return false;
		}
		*gpr_ptr(regs, vv) = res;
		regs->ip += insn->length;
		return true;
	}

	if (m == 2 && opc == 0xf5) {
		if (pp == 0) {
			/* BZHI r, r/m, vvvv */
			unsigned int idx = src_vv & 0xffU;
			unsigned int bits = w ? 64 : 32;

			regs->flags &= ~(X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_OF | X86_EFLAGS_CF);
			if (idx >= bits) {
				res = src_rm;
				regs->flags |= X86_EFLAGS_CF;
			} else {
				res = idx ? (src_rm & ((1ULL << idx) - 1)) : 0;
			}
			if (!w) res = (u32)res;
			if (res == 0) regs->flags |= X86_EFLAGS_ZF;
			if (res & (w ? (1ULL << 63) : (1ULL << 31))) regs->flags |= X86_EFLAGS_SF;
			*gpr_ptr(regs, reg) = res;
			regs->ip += insn->length;
			return true;
		}
		if (pp == 2 || pp == 3) {
			/* PEXT (pp=2) / PDEP (pp=3): r, vvvv(src), r/m(mask) */
			u64 mask = src_rm, src = src_vv, out = 0;
			int bits = w ? 64 : 32;
			int i, k = 0;

			for (i = 0; i < bits; i++) {
				if (mask & (1ULL << i)) {
					if (pp == 2) {
						if (src & (1ULL << i))
							out |= (1ULL << k);
					} else {
						if (src & (1ULL << k))
							out |= (1ULL << i);
					}
					k++;
				}
			}
			*gpr_ptr(regs, reg) = w ? out : (u64)(u32)out;
			regs->ip += insn->length;
			return true;
		}
		return false;
	}

	if (m == 2 && opc == 0xf6 && pp == 3) {
		/* MULX r_hi, vvvv_lo, r/m (implicit RDX/EDX) */
		if (w) {
			unsigned __int128 prod = (unsigned __int128)regs->dx * (unsigned __int128)src_rm;
			u64 lo = (u64)prod, hi = (u64)(prod >> 64);

			*gpr_ptr(regs, vv) = lo;
			*gpr_ptr(regs, reg) = hi; /* reg wins if reg == vv */
		} else {
			u64 prod = (u64)(u32)regs->dx * (u64)(u32)src_rm;

			*gpr_ptr(regs, vv) = (u32)prod;
			*gpr_ptr(regs, reg) = (u32)(prod >> 32);
		}
		regs->ip += insn->length;
		return true;
	}

	if (m == 2 && opc == 0xf7) {
		dst = gpr_ptr(regs, reg);
		if (pp == 0) {
			/* BEXTR r, r/m, vvvv */
			unsigned int start = src_vv & 0xffU;
			unsigned int len = (src_vv >> 8) & 0xffU;
			unsigned int bits = w ? 64 : 32;

			if (start >= bits || len == 0) {
				res = 0;
			} else {
				u64 shifted = src_rm >> start;
				if (len >= bits)
					res = shifted;
				else
					res = shifted & ((1ULL << len) - 1);
			}
			if (!w) res = (u32)res;
			*dst = res;
			regs->flags &= ~(X86_EFLAGS_ZF | X86_EFLAGS_OF | X86_EFLAGS_CF);
			if (res == 0) regs->flags |= X86_EFLAGS_ZF;
			regs->ip += insn->length;
			return true;
		}
		if (pp == 1) {
			/* SHLX r, r/m, vvvv */
			unsigned int cnt = src_vv & (w ? 63 : 31);

			res = w ? (src_rm << cnt) : (u64)((u32)src_rm << cnt);
			*dst = res;
			regs->ip += insn->length;
			return true;
		}
		if (pp == 2) {
			/* SARX r, r/m, vvvv */
			unsigned int cnt = src_vv & (w ? 63 : 31);

			res = w ? (u64)((s64)src_rm >> cnt) : (u64)(u32)((s32)(u32)src_rm >> cnt);
			*dst = res;
			regs->ip += insn->length;
			return true;
		}
		if (pp == 3) {
			/* SHRX r, r/m, vvvv */
			unsigned int cnt = src_vv & (w ? 63 : 31);

			res = w ? (src_rm >> cnt) : (u64)((u32)src_rm >> cnt);
			*dst = res;
			regs->ip += insn->length;
			return true;
		}
	}

	return false;
}

/* ---- Integer SIMD helpers ---- */

static inline s8 sat_s8(int v) { return v > 127 ? 127 : (v < -128 ? -128 : (s8)v); }
static inline u8 sat_u8(int v) { return v > 255 ? 255 : (v < 0 ? 0 : (u8)v); }
static inline s16 sat_s16(int v) { return v > 32767 ? 32767 : (v < -32768 ? -32768 : (s16)v); }
static inline u16 sat_u16(int v) { return v > 65535 ? 65535 : (v < 0 ? 0 : (u16)v); }

static void vec_shift_imm(u8 *d, const u8 *a, u8 cnt, int len, int elem_bytes, int mode)
{
	/* mode: 0=srl, 1=sra, 2=sll */
	int i;

	memset(d, 0, len);
	if (elem_bytes == 2) {
		for (i = 0; i < len / 2; i++) {
			u16 v;
			memcpy(&v, a + 2 * i, 2);
			if (mode == 0) v = (cnt >= 16) ? 0 : (v >> cnt);
			else if (mode == 1) v = (u16)((s16)v >> (cnt >= 16 ? 15 : cnt));
			else v = (cnt >= 16) ? 0 : (v << cnt);
			memcpy(d + 2 * i, &v, 2);
		}
	} else if (elem_bytes == 4) {
		for (i = 0; i < len / 4; i++) {
			u32 v;
			memcpy(&v, a + 4 * i, 4);
			if (mode == 0) v = (cnt >= 32) ? 0 : (v >> cnt);
			else if (mode == 1) v = (u32)((s32)v >> (cnt >= 32 ? 31 : cnt));
			else v = (cnt >= 32) ? 0 : (v << cnt);
			memcpy(d + 4 * i, &v, 4);
		}
	} else {
		for (i = 0; i < len / 8; i++) {
			u64 v;
			memcpy(&v, a + 8 * i, 8);
			if (mode == 0) v = (cnt >= 64) ? 0 : (v >> cnt);
			else v = (cnt >= 64) ? 0 : (v << cnt);
			memcpy(d + 8 * i, &v, 8);
		}
	}
}

/* ---- Legacy SHA-NI / SSE-GFNI emulation (only fires if CPU lacks them) ---- */

static bool try_legacy_simd(struct insn *insn, struct pt_regs *regs,
			    struct xregs_state *xs, bool atomic, bool *faulted)
{
	u8 modrm, opc, m, pp = 0, rex = 0;
	int i, reg, rm;
	u8 a[16], b[16], d[16], x0[16];

	if (insn->vex_prefix.nbytes || insn->opcode.nbytes != 3 || insn->opcode.bytes[0] != 0x0f)
		return false;
	m = insn->opcode.bytes[1] == 0x38 ? 2 : insn->opcode.bytes[1] == 0x3a ? 3 : 0;
	if (!m)
		return false;
	opc = insn->opcode.bytes[2];
	for (i = 0; i < insn->prefixes.nbytes; i++) {
		if (insn->prefixes.bytes[i] == 0x66) pp = 1;
		else if (insn->prefixes.bytes[i] == 0xf3) pp = 2;
		else if (insn->prefixes.bytes[i] == 0xf2) pp = 3;
	}
	if (insn->rex_prefix.nbytes)
		rex = insn->rex_prefix.value;
	modrm = insn->modrm.value;
	reg = X86_MODRM_REG(modrm) + (X86_REX_R(rex) ? 8 : 0);
	rm = X86_MODRM_RM(modrm) + (X86_REX_B(rex) ? 8 : 0);

	if (m == 2 && !((opc >= 0xc8 && opc <= 0xcd && pp == 0) || (opc == 0xcf && pp == 1)))
		return false;
	if (m == 3 && !((opc == 0xcc && pp == 0) || ((opc == 0xce || opc == 0xcf) && pp == 1)))
		return false;

	vreg_load(xs, reg, 16, d);
	memcpy(a, d, 16);
	if (X86_MODRM_MOD(modrm) == 3) {
		vreg_load(xs, rm, 16, b);
	} else {
		void __user *ea = insn_get_addr_ref(insn, regs);

		if (ea == (void __user *)-1L)
			return false;
		if (uread(b, ea, 16, atomic)) {
			if (!atomic)
				force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
			*faulted = true;
			return !atomic;
		}
	}

	if (m == 2) {
		switch (opc) {
		case 0xc8: emu_sha1nexte(d, b); break;
		case 0xc9: emu_sha1msg1(d, b); break;
		case 0xca: emu_sha1msg2(d, b); break;
		case 0xcb: vreg_load(xs, 0, 16, x0); emu_sha256rnds2(d, b, x0); break;
		case 0xcc: emu_sha256msg1(d, b); break;
		case 0xcd: emu_sha256msg2(d, b); break;
		case 0xcf: emu_gf2p8mulb(d, a, b, 16); break;
		default: return false;
		}
	} else {
		u8 imm = insn->immediate.value & 0xff;
		if (opc == 0xcc) emu_sha1rnds4(d, b, imm);
		else if (opc == 0xce) emu_gf2p8affineqb(d, a, b, imm, 16);
		else if (opc == 0xcf) emu_gf2p8affineinvqb(d, a, b, imm, 16);
		else return false;
	}
	vreg_store(xs, reg, 16, d, false);
	regs->ip += insn->length;
	return true;
}

/* ---- Helper: load rm operand of given byte size ---- */

static bool load_rm_bytes(struct insn *insn, struct pt_regs *regs, struct xregs_state *xs,
			  int mod, int rm, int sz, u8 *out, bool atomic, bool *faulted)
{
	if (mod == 3) {
		u8 tmp[32];

		vreg_load(xs, rm, sz > 16 ? 32 : 16, tmp);
		memcpy(out, tmp, sz);
		return true;
	}
	{
		void __user *ea = vex_ea(insn, regs);

		if (ea == (void __user *)-1L)
			return false;
		if (uread(out, ea, sz, atomic)) {
			if (!atomic)
				force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
			*faulted = true;
			return false;
		}
		return true;
	}
}

/* ---- Main VEX2 / VEX3 vector & scalar SIMD emulator ---- */

static bool emulate_vex_simd(struct insn *insn, struct pt_regs *regs,
			     struct xregs_state *xs, bool atomic, bool *faulted)
{
	u8 *vp = insn->vex_prefix.bytes;
	u8 m, pp, opc, modrm, imm = 0;
	int w, l, len, reg, rm, vv, mod, i, lane;
	u8 a[32], b[32], d[32];

	if (!insn->vex_prefix.nbytes || insn->opcode.nbytes != 1)
		return false;
	if (vp[0] == 0xc5) {
		m = 1;
		pp = vp[1] & 3;
		w = 0;
		l = !!(vp[1] & 4);
		vv = (~(vp[1] >> 3)) & 0xf;
		reg = X86_MODRM_REG(insn->modrm.value) + (!(vp[1] & 0x80) ? 8 : 0);
		rm = X86_MODRM_RM(insn->modrm.value);
	} else if (vp[0] == 0xc4) {
		m = insn_vex_m_bits(insn);
		pp = insn_vex_p_bits(insn);
		w = !!X86_VEX_W(vp[2]);
		l = !!X86_VEX_L(vp[2]);
		vv = (~X86_VEX_V(vp[2])) & 0xf;
		reg = X86_MODRM_REG(insn->modrm.value) + (!X86_VEX_R(vp[1]) ? 8 : 0);
		rm = X86_MODRM_RM(insn->modrm.value) + (!X86_VEX_B(vp[1]) ? 8 : 0);
	} else {
		return false;
	}

	opc = insn->opcode.bytes[0];
	len = l ? 32 : 16;

	/* vzeroupper / vzeroall: 0F 77 (no ModRM) */
	if (m == 1 && pp == 0 && opc == 0x77) {
		if (l)
			vreg_zeroall(xs);
		else
			vreg_zeroupper(xs);
		regs->ip += insn->length;
		return true;
	}

	modrm = insn->modrm.value;
	mod = X86_MODRM_MOD(modrm);
	imm = insn->immediate.value & 0xff;

	/* ==================== MAP 1: 0F ==================== */
	if (m == 1) {
		/* Moves: vmovups/upd/aps/apd/dqu/dqa/lddqu/ntdq/ntps/ntpd */
		if (opc == 0x10 || opc == 0x28 || opc == 0x6f || opc == 0xf0) {
			/* scalar vmovss/sd when opc==0x10 and pp==2/3 */
			if (opc == 0x10 && (pp == 2 || pp == 3)) {
				int esz = (pp == 3) ? 8 : 4;

				if (mod == 3) {
					vreg_load(xs, vv, 16, d);
					vreg_load(xs, rm, 16, b);
					memcpy(d, b, esz);
				} else {
					memset(d, 0, 16);
					if (!load_rm_bytes(insn, regs, xs, mod, rm, esz, d, atomic, faulted))
						return *faulted && !atomic;
				}
				vreg_store(xs, reg, 16, d, true);
				regs->ip += insn->length;
				return true;
			}
			/* vlddqu is F2 0F F0 */
			if (opc == 0xf0 && pp != 3)
				return false;
			/* vmovdqa (66 6F), vmovdqu (F3 6F), vmovaps/ups (NP/66 28/10) */
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, d, atomic, faulted))
				return *faulted && !atomic;
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x11 || opc == 0x29 || opc == 0x2b || opc == 0x7f || opc == 0xe7) {
			if (opc == 0x11 && (pp == 2 || pp == 3)) {
				int esz = (pp == 3) ? 8 : 4;

				vreg_load(xs, reg, 16, a);
				if (mod == 3) {
					vreg_load(xs, vv, 16, d);
					memcpy(d, a, esz);
					vreg_store(xs, rm, 16, d, true);
				} else {
					void __user *ea = vex_ea(insn, regs);

					if (ea == (void __user *)-1L) return false;
					if (uwrite(ea, a, esz, atomic)) {
						if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
						*faulted = true;
						return !atomic;
					}
				}
				regs->ip += insn->length;
				return true;
			}
			vreg_load(xs, reg, len, a);
			if (mod == 3) {
				vreg_store(xs, rm, len, a, true);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uwrite(ea, a, len, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			regs->ip += insn->length;
			return true;
		}

		/* vmovlps/vmovlpd/vmovhlps (12), vmovhps/vmovhpd/vmovlhps (16), stores (13, 17), vmovddup/sldup/shdup */
		if (opc == 0x12) {
			if (pp == 0 || pp == 1) {
				vreg_load(xs, vv, 16, d);
				if (mod == 3) {
					/* vmovhlps */
					vreg_load(xs, rm, 16, b);
					memcpy(d, b + 8, 8);
				} else {
					if (!load_rm_bytes(insn, regs, xs, mod, rm, 8, d, atomic, faulted))
						return *faulted && !atomic;
				}
				vreg_store(xs, reg, 16, d, true);
				regs->ip += insn->length;
				return true;
			}
			if (pp == 2) {
				/* vmovsldup */
				if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
					return *faulted && !atomic;
				for (i = 0; i < len; i += 8) {
					memcpy(d + i, b + i, 4);
					memcpy(d + i + 4, b + i, 4);
				}
				vreg_store(xs, reg, len, d, true);
				regs->ip += insn->length;
				return true;
			}
			if (pp == 3) {
				/* vmovddup */
				int rsz = l ? 32 : 8;

				if (!load_rm_bytes(insn, regs, xs, mod, rm, rsz, b, atomic, faulted))
					return *faulted && !atomic;
				for (lane = 0; lane < len; lane += 16) {
					memcpy(d + lane, b + lane, 8);
					memcpy(d + lane + 8, b + lane, 8);
				}
				vreg_store(xs, reg, len, d, true);
				regs->ip += insn->length;
				return true;
			}
		}
		if (opc == 0x13 || opc == 0x17) {
			/* vmovlps/lpd (13), vmovhps/hpd (17) store */
			void __user *ea;

			if (mod == 3) return false;
			vreg_load(xs, reg, 16, a);
			ea = vex_ea(insn, regs);
			if (ea == (void __user *)-1L) return false;
			if (uwrite(ea, opc == 0x13 ? a : a + 8, 8, atomic)) {
				if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
				*faulted = true;
				return !atomic;
			}
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x16) {
			if (pp == 2) {
				/* vmovshdup */
				if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
					return *faulted && !atomic;
				for (i = 0; i < len; i += 8) {
					memcpy(d + i, b + i + 4, 4);
					memcpy(d + i + 4, b + i + 4, 4);
				}
				vreg_store(xs, reg, len, d, true);
				regs->ip += insn->length;
				return true;
			}
			/* vmovhps/hpd/lhps */
			vreg_load(xs, vv, 16, d);
			if (mod == 3) {
				vreg_load(xs, rm, 16, b);
				memcpy(d + 8, b, 8);
			} else {
				if (!load_rm_bytes(insn, regs, xs, mod, rm, 8, d + 8, atomic, faulted))
					return *faulted && !atomic;
			}
			vreg_store(xs, reg, 16, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vmovd / vmovq: 66 0F 6E (gpr/mem -> xmm), 66 0F 7E (xmm -> gpr/mem), F3 0F 7E (xmm/m64 -> xmm), 66 0F D6 (xmm -> xmm/m64) */
		if (opc == 0x6e && pp == 1) {
			u64 val = 0;

			if (mod == 3) {
				val = *gpr_ptr(regs, rm);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uread(&val, ea, w ? 8 : 4, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			memset(d, 0, 16);
			memcpy(d, &val, w ? 8 : 4);
			vreg_store(xs, reg, 16, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x7e && pp == 1) {
			u64 val = 0;

			vreg_load(xs, reg, 16, a);
			memcpy(&val, a, w ? 8 : 4);
			if (mod == 3) {
				*gpr_ptr(regs, rm) = w ? val : (u64)(u32)val;
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uwrite(ea, &val, w ? 8 : 4, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x7e && pp == 2) {
			/* vmovq xmm, xmm/m64 */
			memset(d, 0, 16);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, 8, d, atomic, faulted))
				return *faulted && !atomic;
			vreg_store(xs, reg, 16, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0xd6 && pp == 1) {
			/* vmovq xmm/m64, xmm */
			vreg_load(xs, reg, 16, a);
			if (mod == 3) {
				memset(d, 0, 16);
				memcpy(d, a, 8);
				vreg_store(xs, rm, 16, d, true);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uwrite(ea, a, 8, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			regs->ip += insn->length;
			return true;
		}

		/* vmovmskps (NP 50), vmovmskpd (66 50), vpmovmskb (66 D7) */
		if ((opc == 0x50 && (pp == 0 || pp == 1)) || (opc == 0xd7 && pp == 1)) {
			u32 mask = 0;

			vreg_load(xs, rm, len, b);
			if (opc == 0xd7) {
				for (i = 0; i < len; i++)
					if (b[i] & 0x80) mask |= (1U << i);
			} else if (pp == 0) {
				for (i = 0; i < len / 4; i++)
					if (b[4 * i + 3] & 0x80) mask |= (1U << i);
			} else {
				for (i = 0; i < len / 8; i++)
					if (b[8 * i + 7] & 0x80) mask |= (1U << i);
			}
			*gpr_ptr(regs, reg) = mask;
			regs->ip += insn->length;
			return true;
		}

		/* Bitwise: vandps/pd (54), vandnps/pd (55), vorps/pd (56), vxorps/pd (57), vpand (DB), vpandn (DF), vpor (EB), vpxor (EF) */
		if (opc == 0x54 || opc == 0x55 || opc == 0x56 || opc == 0x57 ||
		    (pp == 1 && (opc == 0xdb || opc == 0xdf || opc == 0xeb || opc == 0xef))) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (i = 0; i < len; i++) {
				if (opc == 0x54 || opc == 0xdb) d[i] = a[i] & b[i];
				else if (opc == 0x55 || opc == 0xdf) d[i] = (~a[i]) & b[i];
				else if (opc == 0x56 || opc == 0xeb) d[i] = a[i] | b[i];
				else d[i] = a[i] ^ b[i];
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vcomiss/sd (2F), vucomiss/sd (2E) */
		if ((opc == 0x2e || opc == 0x2f) && (pp == 0 || pp == 1)) {
			int esz = (pp == 1) ? 8 : 4;

			vreg_load(xs, reg, 16, a);
			memset(b, 0, 16);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, esz, b, atomic, faulted))
				return *faulted && !atomic;
			sse_comi(a, b, pp == 1, opc == 0x2f, &regs->flags, xs);
			regs->ip += insn->length;
			return true;
		}

		/* FP binary & unary: add(58), mul(59), sub(5C), min(5D), div(5E), max(5F), sqrt(51), rsqrt(52), rcp(53), hadd(7C), hsub(7D), addsub(D0) */
		if (opc == 0x58 || opc == 0x59 || opc == 0x5c || opc == 0x5d || opc == 0x5e || opc == 0x5f ||
		    opc == 0x51 || opc == 0x52 || opc == 0x53 ||
		    ((opc == 0x7c || opc == 0x7d || opc == 0xd0) && (pp == 1 || pp == 3))) {
			bool scalar = (pp == 2 || pp == 3) && (opc < 0x7c);
			int rsz = scalar ? (pp == 3 ? 8 : 4) : len;

			vreg_load(xs, vv, scalar ? 16 : len, a);
			memset(b, 0, sizeof(b));
			if (!load_rm_bytes(insn, regs, xs, mod, rm, rsz, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < (scalar ? 16 : len); lane += 16) {
				u8 *dl = d + lane, *al = a + lane, *bl = b + lane;

				switch (opc) {
				case 0x58:
					if (pp == 0) sse_addps(dl, al, bl, xs);
					else if (pp == 1) sse_addpd(dl, al, bl, xs);
					else if (pp == 2) sse_addss(dl, al, bl, xs);
					else sse_addsd(dl, al, bl, xs);
					break;
				case 0x59:
					if (pp == 0) sse_mulps(dl, al, bl, xs);
					else if (pp == 1) sse_mulpd(dl, al, bl, xs);
					else if (pp == 2) sse_mulss(dl, al, bl, xs);
					else sse_mulsd(dl, al, bl, xs);
					break;
				case 0x5c:
					if (pp == 0) sse_subps(dl, al, bl, xs);
					else if (pp == 1) sse_subpd(dl, al, bl, xs);
					else if (pp == 2) sse_subss(dl, al, bl, xs);
					else sse_subsd(dl, al, bl, xs);
					break;
				case 0x5d:
					if (pp == 0) sse_minps(dl, al, bl, xs);
					else if (pp == 1) sse_minpd(dl, al, bl, xs);
					else if (pp == 2) sse_minss(dl, al, bl, xs);
					else sse_minsd(dl, al, bl, xs);
					break;
				case 0x5e:
					if (pp == 0) sse_divps(dl, al, bl, xs);
					else if (pp == 1) sse_divpd(dl, al, bl, xs);
					else if (pp == 2) sse_divss(dl, al, bl, xs);
					else sse_divsd(dl, al, bl, xs);
					break;
				case 0x5f:
					if (pp == 0) sse_maxps(dl, al, bl, xs);
					else if (pp == 1) sse_maxpd(dl, al, bl, xs);
					else if (pp == 2) sse_maxss(dl, al, bl, xs);
					else sse_maxsd(dl, al, bl, xs);
					break;
				case 0x51:
					if (pp == 0) sse_sqrtps(dl, bl, xs);
					else if (pp == 1) sse_sqrtpd(dl, bl, xs);
					else if (pp == 2) sse_sqrtss(dl, al, bl, xs);
					else sse_sqrtsd(dl, al, bl, xs);
					break;
				case 0x52:
					if (pp == 0) sse_rsqrtps(dl, bl, xs);
					else if (pp == 2) sse_rsqrtss(dl, al, bl, xs);
					else return false;
					break;
				case 0x53:
					if (pp == 0) sse_rcpps(dl, bl, xs);
					else if (pp == 2) sse_rcpss(dl, al, bl, xs);
					else return false;
					break;
				case 0x7c:
					if (pp == 1) sse_haddpd(dl, al, bl, xs);
					else sse_haddps(dl, al, bl, xs);
					break;
				case 0x7d:
					if (pp == 1) sse_hsubpd(dl, al, bl, xs);
					else sse_hsubps(dl, al, bl, xs);
					break;
				case 0xd0:
					if (pp == 1) sse_addsubpd(dl, al, bl, xs);
					else sse_addsubps(dl, al, bl, xs);
					break;
				}
			}
			vreg_store(xs, reg, scalar ? 16 : len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vcmp{ps,pd,ss,sd}: 0F C2 /r ib */
		if (opc == 0xc2) {
			bool scalar = (pp == 2 || pp == 3);
			bool is_sd = (pp == 1 || pp == 3);
			int rsz = scalar ? (is_sd ? 8 : 4) : len;

			vreg_load(xs, vv, scalar ? 16 : len, a);
			memset(b, 0, sizeof(b));
			if (!load_rm_bytes(insn, regs, xs, mod, rm, rsz, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < (scalar ? 16 : len); lane += 16)
				sse_cmp_lane(d + lane, a + lane, b + lane, imm, is_sd, scalar, xs);
			vreg_store(xs, reg, scalar ? 16 : len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* FP conversions: 2A (cvtsi2ss/sd), 2C/2D (cvt[t]ss/sd2si), 5A (cvtps2pd/pd2ps/ss2sd/sd2ss), 5B (cvtdq2ps/ps2dq/tps2dq), E6 (cvtdq2pd/pd2dq/tpd2dq) */
		if (opc == 0x2a && (pp == 2 || pp == 3)) {
			u64 val = 0;

			vreg_load(xs, vv, 16, a);
			if (mod == 3) {
				val = *gpr_ptr(regs, rm);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uread(&val, ea, w ? 8 : 4, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			sse_cvtsi2fp(d, a, val, pp == 3, w, xs);
			vreg_store(xs, reg, 16, d, true);
			regs->ip += insn->length;
			return true;
		}
		if ((opc == 0x2c || opc == 0x2d) && (pp == 2 || pp == 3)) {
			int esz = (pp == 3) ? 8 : 4;

			memset(b, 0, 16);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, esz, b, atomic, faulted))
				return *faulted && !atomic;
			*gpr_ptr(regs, reg) = sse_cvtfp2si(b, pp == 3, opc == 0x2c, w, xs);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x5a) {
			if (pp == 2 || pp == 3) {
				vreg_load(xs, vv, 16, a);
				memset(b, 0, 16);
				if (!load_rm_bytes(insn, regs, xs, mod, rm, pp == 3 ? 8 : 4, b, atomic, faulted))
					return *faulted && !atomic;
				if (pp == 2) sse_cvtss2sd(d, a, b, xs);
				else sse_cvtsd2ss(d, a, b, xs);
				vreg_store(xs, reg, 16, d, true);
			} else if (pp == 0) {
				/* vcvtps2pd: 8B -> 16B (L=0) or 16B -> 32B (L=1) */
				memset(b, 0, sizeof(b));
				if (!load_rm_bytes(insn, regs, xs, mod, rm, l ? 16 : 8, b, atomic, faulted))
					return *faulted && !atomic;
				sse_cvtps2pd(d, b, xs);
				if (l) sse_cvtps2pd(d + 16, b + 8, xs);
				vreg_store(xs, reg, len, d, true);
			} else {
				/* vcvtpd2ps: 16B -> 8B (L=0) or 32B -> 16B (L=1), always writes 128-bit XMM */
				u8 t0[16], t1[16];

				if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
					return *faulted && !atomic;
				memset(d, 0, 16);
				sse_cvtpd2ps(t0, b, xs);
				memcpy(d, t0, 8);
				if (l) {
					sse_cvtpd2ps(t1, b + 16, xs);
					memcpy(d + 8, t1, 8);
				}
				vreg_store(xs, reg, 16, d, true);
			}
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x5b && pp != 3) {
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				if (pp == 0) sse_cvtdq2ps(d + lane, b + lane, xs);
				else if (pp == 1) sse_cvtps2dq(d + lane, b + lane, xs);
				else sse_cvttps2dq(d + lane, b + lane, xs);
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0xe6 && pp != 0) {
			if (pp == 2) {
				/* vcvtdq2pd */
				memset(b, 0, sizeof(b));
				if (!load_rm_bytes(insn, regs, xs, mod, rm, l ? 16 : 8, b, atomic, faulted))
					return *faulted && !atomic;
				sse_cvtdq2pd(d, b, xs);
				if (l) sse_cvtdq2pd(d + 16, b + 8, xs);
				vreg_store(xs, reg, len, d, true);
			} else {
				/* vcvt[t]pd2dq -> always 128-bit XMM */
				u8 t0[16], t1[16];

				if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
					return *faulted && !atomic;
				memset(d, 0, 16);
				if (pp == 1) sse_cvttpd2dq(t0, b, xs);
				else sse_cvtpd2dq(t0, b, xs);
				memcpy(d, t0, 8);
				if (l) {
					if (pp == 1) sse_cvttpd2dq(t1, b + 16, xs);
					else sse_cvtpd2dq(t1, b + 16, xs);
					memcpy(d + 8, t1, 8);
				}
				vreg_store(xs, reg, 16, d, true);
			}
			regs->ip += insn->length;
			return true;
		}

		/* Unpacks & shuffles: vunpckl/hps/pd (14,15), vpunpck* (60..62,68..6A,6C,6D), vpshufd/hw/lw (70), vshufps/pd (C6) */
		if (opc == 0x14 || opc == 0x15) {
			int esz = (pp == 1) ? 8 : 4;
			int hi = (opc == 0x15) ? 8 : 0;

			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				for (i = 0; i < 8 / esz; i++) {
					memcpy(d + lane + 2 * i * esz, a + lane + hi + i * esz, esz);
					memcpy(d + lane + (2 * i + 1) * esz, b + lane + hi + i * esz, esz);
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (pp == 1 && (opc == 0x60 || opc == 0x61 || opc == 0x62 || opc == 0x6c ||
				opc == 0x68 || opc == 0x69 || opc == 0x6a || opc == 0x6d)) {
			int esz = (opc == 0x60 || opc == 0x68) ? 1 :
				  (opc == 0x61 || opc == 0x69) ? 2 :
				  (opc == 0x62 || opc == 0x6a) ? 4 : 8;
			int hi = (opc == 0x68 || opc == 0x69 || opc == 0x6a || opc == 0x6d) ? 8 : 0;

			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				for (i = 0; i < 8 / esz; i++) {
					memcpy(d + lane + 2 * i * esz, a + lane + hi + i * esz, esz);
					memcpy(d + lane + (2 * i + 1) * esz, b + lane + hi + i * esz, esz);
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x70 && pp != 0) {
			/* vpshufd (66), vpshufhw (F3), vpshuflw (F2) */
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				if (pp == 1) {
					for (i = 0; i < 4; i++)
						memcpy(d + lane + 4 * i, b + lane + 4 * ((imm >> (2 * i)) & 3), 4);
				} else if (pp == 2) {
					memcpy(d + lane, b + lane, 8);
					for (i = 0; i < 4; i++)
						memcpy(d + lane + 8 + 2 * i, b + lane + 8 + 2 * ((imm >> (2 * i)) & 3), 2);
				} else {
					for (i = 0; i < 4; i++)
						memcpy(d + lane + 2 * i, b + lane + 2 * ((imm >> (2 * i)) & 3), 2);
					memcpy(d + lane + 8, b + lane + 8, 8);
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0xc6 && (pp == 0 || pp == 1)) {
			/* vshufps / vshufpd */
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				if (pp == 0) {
					memcpy(d + lane + 0, a + lane + 4 * ((imm >> 0) & 3), 4);
					memcpy(d + lane + 4, a + lane + 4 * ((imm >> 2) & 3), 4);
					memcpy(d + lane + 8, b + lane + 4 * ((imm >> 4) & 3), 4);
					memcpy(d + lane + 12, b + lane + 4 * ((imm >> 6) & 3), 4);
				} else {
					int sh = (lane == 0) ? 0 : 2;
					memcpy(d + lane + 0, a + lane + 8 * ((imm >> (sh + 0)) & 1), 8);
					memcpy(d + lane + 8, b + lane + 8 * ((imm >> (sh + 1)) & 1), 8);
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Packs: vpacksswb (63), vpackuswb (67), vpackssdw (6B) */
		if (pp == 1 && (opc == 0x63 || opc == 0x67 || opc == 0x6b)) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				if (opc == 0x63 || opc == 0x67) {
					for (i = 0; i < 8; i++) {
						s16 va, vb;
						memcpy(&va, a + lane + 2 * i, 2);
						memcpy(&vb, b + lane + 2 * i, 2);
						if (opc == 0x63) {
							d[lane + i] = (u8)sat_s8(va);
							d[lane + 8 + i] = (u8)sat_s8(vb);
						} else {
							d[lane + i] = sat_u8(va);
							d[lane + 8 + i] = sat_u8(vb);
						}
					}
				} else {
					for (i = 0; i < 4; i++) {
						s32 va, vb;
						s16 ra, rb;
						memcpy(&va, a + lane + 4 * i, 4);
						memcpy(&vb, b + lane + 4 * i, 4);
						ra = sat_s16(va);
						rb = sat_s16(vb);
						memcpy(d + lane + 2 * i, &ra, 2);
						memcpy(d + lane + 8 + 2 * i, &rb, 2);
					}
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Immediate shifts: 66 0F 71/72/73 /2(srl) /4(sra) /6(sll) /3(psrldq) /7(pslldq) */
		if (pp == 1 && (opc == 0x71 || opc == 0x72 || opc == 0x73)) {
			int sub = X86_MODRM_REG(modrm);

			vreg_load(xs, rm, len, a);
			if (opc == 0x73 && (sub == 3 || sub == 7)) {
				int sh = imm > 16 ? 16 : imm;

				memset(d, 0, len);
				for (lane = 0; lane < len; lane += 16) {
					if (sub == 3)
						memcpy(d + lane, a + lane + sh, 16 - sh);
					else
						memcpy(d + lane + sh, a + lane, 16 - sh);
				}
			} else if (sub == 2 || sub == 4 || sub == 6) {
				int esz = (opc == 0x71) ? 2 : (opc == 0x72) ? 4 : 8;
				int mode = (sub == 2) ? 0 : (sub == 4) ? 1 : 2;

				vec_shift_imm(d, a, imm, len, esz, mode);
			} else {
				return false;
			}
			vreg_store(xs, vv, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Register-count shifts: D1/D2/D3 (srl w/d/q), E1/E2 (sra w/d), F1/F2/F3 (sll w/d/q) */
		if (pp == 1 && (opc == 0xd1 || opc == 0xd2 || opc == 0xd3 ||
				opc == 0xe1 || opc == 0xe2 ||
				opc == 0xf1 || opc == 0xf2 || opc == 0xf3)) {
			u64 cnt = 0;
			int esz = ((opc & 0xf) == 1) ? 2 : ((opc & 0xf) == 2) ? 4 : 8;
			int mode = (opc < 0xe0) ? 0 : (opc < 0xf0) ? 1 : 2;

			vreg_load(xs, vv, len, a);
			memset(b, 0, 16);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, 16, b, atomic, faulted))
				return *faulted && !atomic;
			memcpy(&cnt, b, 8);
			vec_shift_imm(d, a, cnt > 64 ? 64 : (u8)cnt, len, esz, mode);
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vpextrw (66 C5), vpinsrw (66 C4) */
		if (pp == 1 && opc == 0xc5) {
			u16 v;
			vreg_load(xs, rm, 16, b);
			memcpy(&v, b + 2 * (imm & 7), 2);
			*gpr_ptr(regs, reg) = v;
			regs->ip += insn->length;
			return true;
		}
		if (pp == 1 && opc == 0xc4) {
			u16 v = 0;

			vreg_load(xs, vv, 16, d);
			if (mod == 3) {
				v = (u16)*gpr_ptr(regs, rm);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uread(&v, ea, 2, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			memcpy(d + 2 * (imm & 7), &v, 2);
			vreg_store(xs, reg, 16, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Integer ALU on 0F map (pp==1): cmp, add, sub, mul, avg, min, max, sad, maddwd */
		if (pp == 1 && (opc == 0x64 || opc == 0x65 || opc == 0x66 ||
				opc == 0x74 || opc == 0x75 || opc == 0x76 ||
				opc == 0xd4 || opc == 0xd5 || opc == 0xd8 || opc == 0xd9 ||
				opc == 0xda || opc == 0xdc || opc == 0xdd || opc == 0xde ||
				opc == 0xe0 || opc == 0xe3 || opc == 0xe4 || opc == 0xe5 ||
				opc == 0xe8 || opc == 0xe9 || opc == 0xea || opc == 0xec ||
				opc == 0xed || opc == 0xee || opc == 0xf4 || opc == 0xf5 ||
				opc == 0xf6 || opc == 0xf8 || opc == 0xf9 || opc == 0xfa ||
				opc == 0xfb || opc == 0xfc || opc == 0xfd || opc == 0xfe)) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			switch (opc) {
			case 0x64: for (i = 0; i < len; i++) d[i] = ((s8)a[i] > (s8)b[i]) ? 0xff : 0; break;
			case 0x65: for (i = 0; i < len; i += 2) { s16 x, y; u16 r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x > y ? 0xffff : 0; memcpy(d+i, &r, 2); } break;
			case 0x66: for (i = 0; i < len; i += 4) { s32 x, y; u32 r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x > y ? 0xffffffffU : 0; memcpy(d+i, &r, 4); } break;
			case 0x74: for (i = 0; i < len; i++) d[i] = (a[i] == b[i]) ? 0xff : 0; break;
			case 0x75: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x == y ? 0xffff : 0; memcpy(d+i, &r, 2); } break;
			case 0x76: for (i = 0; i < len; i += 4) { u32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x == y ? 0xffffffffU : 0; memcpy(d+i, &r, 4); } break;
			case 0xd4: for (i = 0; i < len; i += 8) { u64 x, y, r; memcpy(&x, a+i, 8); memcpy(&y, b+i, 8); r = x + y; memcpy(d+i, &r, 8); } break;
			case 0xd5: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = (u16)(x * y); memcpy(d+i, &r, 2); } break;
			case 0xd8: for (i = 0; i < len; i++) d[i] = sat_u8((int)a[i] - (int)b[i]); break;
			case 0xd9: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = sat_u16((int)x - (int)y); memcpy(d+i, &r, 2); } break;
			case 0xda: for (i = 0; i < len; i++) d[i] = a[i] < b[i] ? a[i] : b[i]; break;
			case 0xdc: for (i = 0; i < len; i++) d[i] = sat_u8((int)a[i] + (int)b[i]); break;
			case 0xdd: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = sat_u16((int)x + (int)y); memcpy(d+i, &r, 2); } break;
			case 0xde: for (i = 0; i < len; i++) d[i] = a[i] > b[i] ? a[i] : b[i]; break;
			case 0xe0: for (i = 0; i < len; i++) d[i] = (u8)(((u32)a[i] + b[i] + 1) >> 1); break;
			case 0xe3: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = (u16)(((u32)x + y + 1) >> 1); memcpy(d+i, &r, 2); } break;
			case 0xe4: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = (u16)(((u32)x * y) >> 16); memcpy(d+i, &r, 2); } break;
			case 0xe5: for (i = 0; i < len; i += 2) { s16 x, y; u16 r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = (u16)(((s32)x * y) >> 16); memcpy(d+i, &r, 2); } break;
			case 0xe8: for (i = 0; i < len; i++) d[i] = (u8)sat_s8((int)(s8)a[i] - (int)(s8)b[i]); break;
			case 0xe9: for (i = 0; i < len; i += 2) { s16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = sat_s16((int)x - (int)y); memcpy(d+i, &r, 2); } break;
			case 0xea: for (i = 0; i < len; i += 2) { s16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x < y ? x : y; memcpy(d+i, &r, 2); } break;
			case 0xec: for (i = 0; i < len; i++) d[i] = (u8)sat_s8((int)(s8)a[i] + (int)(s8)b[i]); break;
			case 0xed: for (i = 0; i < len; i += 2) { s16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = sat_s16((int)x + (int)y); memcpy(d+i, &r, 2); } break;
			case 0xee: for (i = 0; i < len; i += 2) { s16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x > y ? x : y; memcpy(d+i, &r, 2); } break;
			case 0xf4: for (i = 0; i < len; i += 8) { u32 x, y; u64 r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = (u64)x * y; memcpy(d+i, &r, 8); } break;
			case 0xf5: for (i = 0; i < len; i += 4) { s16 x0, x1, y0, y1; s32 r; memcpy(&x0, a+i, 2); memcpy(&x1, a+i+2, 2); memcpy(&y0, b+i, 2); memcpy(&y1, b+i+2, 2); r = (s32)x0*y0 + (s32)x1*y1; memcpy(d+i, &r, 4); } break;
			case 0xf6: for (i = 0; i < len; i += 8) { u64 s = 0; int k; for (k = 0; k < 8; k++) s += a[i+k] > b[i+k] ? a[i+k] - b[i+k] : b[i+k] - a[i+k]; memcpy(d+i, &s, 8); } break;
			case 0xf8: for (i = 0; i < len; i++) d[i] = (u8)(a[i] - b[i]); break;
			case 0xf9: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x - y; memcpy(d+i, &r, 2); } break;
			case 0xfa: for (i = 0; i < len; i += 4) { u32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x - y; memcpy(d+i, &r, 4); } break;
			case 0xfb: for (i = 0; i < len; i += 8) { u64 x, y, r; memcpy(&x, a+i, 8); memcpy(&y, b+i, 8); r = x - y; memcpy(d+i, &r, 8); } break;
			case 0xfc: for (i = 0; i < len; i++) d[i] = (u8)(a[i] + b[i]); break;
			case 0xfd: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x + y; memcpy(d+i, &r, 2); } break;
			case 0xfe: for (i = 0; i < len; i += 4) { u32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x + y; memcpy(d+i, &r, 4); } break;
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		return false;
	}

	/* ==================== MAP 2: 0F 38 ==================== */
	if (m == 2) {
		/* AVX-VNNI & AVX-VNNI-INT8 (50, 51, 52, 53) */
		if (!w && (opc == 0x50 || opc == 0x51 || opc == 0x52 || opc == 0x53)) {
			vreg_load(xs, vv, len, a);
			vreg_load(xs, reg, len, d);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			if (pp == 1 && (opc == 0x50 || opc == 0x51))
				emu_vpdpbusd(d, a, b, len, opc & 1);
			else if (pp == 1)
				emu_vpdpwssd(d, a, b, len, opc & 1);
			else if (opc == 0x50 || opc == 0x51)
				emu_vpdp8(d, a, b, len, opc & 1, pp == 3 || pp == 2, pp == 3);
			else
				return false;
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		if (pp != 1)
			return false;

		/* AVX-IFMA (B4, B5 W=1), GFNI (CF W=0), VAES (DC..DF) */
		if ((w && (opc == 0xb4 || opc == 0xb5)) || (!w && opc == 0xcf) ||
		    (opc >= 0xdc && opc <= 0xdf)) {
			vreg_load(xs, vv, len, a);
			vreg_load(xs, reg, len, d);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			if (opc == 0xb4 || opc == 0xb5) emu_vpmadd52(d, a, b, len, opc == 0xb5);
			else if (opc == 0xcf) emu_gf2p8mulb(d, a, b, len);
			else emu_vaes(d, a, b, len, opc - 0xdc);
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* F16C vcvtph2ps (13) */
		if (opc == 0x13 && !w) {
			int rsz = l ? 16 : 8;

			memset(b, 0, sizeof(b));
			if (!load_rm_bytes(insn, regs, xs, mod, rm, rsz, b, atomic, faulted))
				return *faulted && !atomic;
			for (i = 0; i < len / 4; i++) {
				u16 h;
				u32 f;
				memcpy(&h, b + 2 * i, 2);
				f = f16_to_f32(h);
				memcpy(d + 4 * i, &f, 4);
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Broadcasts: vbroadcastss(18), vbroadcastsd(19), vbroadcastf128(1A), vbroadcasti128(5A), vpbroadcastb/w/d/q (78,79,58,59) */
		if (opc == 0x18 || opc == 0x19 || opc == 0x1a || opc == 0x5a ||
		    opc == 0x58 || opc == 0x59 || opc == 0x78 || opc == 0x79) {
			int esz = (opc == 0x78) ? 1 : (opc == 0x79) ? 2 :
				  (opc == 0x18 || opc == 0x58) ? 4 :
				  (opc == 0x19 || opc == 0x59) ? 8 : 16;

			memset(b, 0, sizeof(b));
			if (!load_rm_bytes(insn, regs, xs, mod, rm, esz, b, atomic, faulted))
				return *faulted && !atomic;
			for (i = 0; i < len; i += esz)
				memcpy(d + i, b, esz);
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vpshufb (00) */
		if (opc == 0x00) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16)
				for (i = 0; i < 16; i++)
					d[lane + i] = (b[lane + i] & 0x80) ? 0 : a[lane + (b[lane + i] & 0xf)];
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vpermilps (0C), vpermilpd (0D), vpermd (36), vpermps (16) */
		if (opc == 0x0c || opc == 0x0d || opc == 0x36 || opc == 0x16) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			if (opc == 0x0c) {
				for (lane = 0; lane < len; lane += 16)
					for (i = 0; i < 4; i++) {
						u32 idx;
						memcpy(&idx, b + lane + 4 * i, 4);
						memcpy(d + lane + 4 * i, a + lane + 4 * (idx & 3), 4);
					}
			} else if (opc == 0x0d) {
				for (lane = 0; lane < len; lane += 16)
					for (i = 0; i < 2; i++) {
						u64 idx;
						memcpy(&idx, b + lane + 8 * i, 8);
						memcpy(d + lane + 8 * i, a + lane + 8 * ((idx >> 1) & 1), 8);
					}
			} else {
				/* vpermd / vpermps: indices in vvvv (a), data in rm (b) */
				for (i = 0; i < 8; i++) {
					u32 idx;
					memcpy(&idx, a + 4 * i, 4);
					memcpy(d + 4 * i, b + 4 * (idx & 7), 4);
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vtestps (0E), vtestpd (0F), vptest (17) */
		if (opc == 0x0e || opc == 0x0f || opc == 0x17) {
			bool zf = true, cf = true;

			vreg_load(xs, reg, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			if (opc == 0x17) {
				for (i = 0; i < len; i++) {
					if (a[i] & b[i]) zf = false;
					if ((~a[i]) & b[i]) cf = false;
				}
			} else {
				int step = (opc == 0x0f) ? 8 : 4;
				for (i = step - 1; i < len; i += step) {
					if ((a[i] & b[i]) & 0x80) zf = false;
					if (((~a[i]) & b[i]) & 0x80) cf = false;
				}
			}
			regs->flags &= ~(X86_EFLAGS_ZF | X86_EFLAGS_CF | X86_EFLAGS_OF | X86_EFLAGS_SF | X86_EFLAGS_PF | X86_EFLAGS_AF);
			if (zf) regs->flags |= X86_EFLAGS_ZF;
			if (cf) regs->flags |= X86_EFLAGS_CF;
			regs->ip += insn->length;
			return true;
		}

		/* Sign/zero extensions: vpmovsx (20..25), vpmovzx (30..35) */
		if ((opc >= 0x20 && opc <= 0x25) || (opc >= 0x30 && opc <= 0x35)) {
			bool is_sx = (opc < 0x30);
			int sub = opc & 0xf;
			int src_sz = (sub <= 2) ? 1 : (sub <= 4) ? 2 : 4;
			int dst_sz = (sub == 0) ? 2 : (sub == 1 || sub == 3) ? 4 : 8;
			int count = len / dst_sz;
			int rsz = count * src_sz;

			memset(b, 0, sizeof(b));
			if (!load_rm_bytes(insn, regs, xs, mod, rm, rsz, b, atomic, faulted))
				return *faulted && !atomic;
			for (i = 0; i < count; i++) {
				s64 sv = 0;
				u64 uv = 0;

				if (src_sz == 1) { sv = (s8)b[i]; uv = b[i]; }
				else if (src_sz == 2) { s16 t; u16 u; memcpy(&t, b+2*i, 2); memcpy(&u, b+2*i, 2); sv = t; uv = u; }
				else { s32 t; u32 u; memcpy(&t, b+4*i, 4); memcpy(&u, b+4*i, 4); sv = t; uv = u; }
				{
					u64 out = is_sx ? (u64)sv : uv;
					memcpy(d + i * dst_sz, &out, dst_sz);
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Variable shifts: vpsrlvd/vq (45), vpsravd (46), vpsllvd/vq (47) */
		if (opc == 0x45 || opc == 0x46 || opc == 0x47) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			if (!w) {
				for (i = 0; i < len; i += 4) {
					u32 v, c, r;
					memcpy(&v, a+i, 4); memcpy(&c, b+i, 4);
					if (opc == 0x45) r = c >= 32 ? 0 : (v >> c);
					else if (opc == 0x46) r = (u32)((s32)v >> (c >= 32 ? 31 : c));
					else r = c >= 32 ? 0 : (v << c);
					memcpy(d+i, &r, 4);
				}
			} else if (opc != 0x46) {
				for (i = 0; i < len; i += 8) {
					u64 v, c, r;
					memcpy(&v, a+i, 8); memcpy(&c, b+i, 8);
					if (opc == 0x45) r = c >= 64 ? 0 : (v >> c);
					else r = c >= 64 ? 0 : (v << c);
					memcpy(d+i, &r, 8);
				}
			} else {
				return false;
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Masked loads/stores: vmaskmovps/pd (2C/2D load, 2E/2F store), vpmaskmovd/q (8C load, 8E store) */
		if (opc == 0x2c || opc == 0x2d || opc == 0x8c || opc == 0x2e || opc == 0x2f || opc == 0x8e) {
			bool is_store = (opc == 0x2e || opc == 0x2f || opc == 0x8e);
			int esz = (opc == 0x2d || opc == 0x2f || ((opc == 0x8c || opc == 0x8e) && w)) ? 8 : 4;
			void __user *ea;

			if (mod == 3) return false;
			ea = vex_ea(insn, regs);
			if (ea == (void __user *)-1L) return false;
			vreg_load(xs, vv, len, a); /* mask */
			if (is_store) {
				vreg_load(xs, reg, len, b);
				for (i = 0; i < len; i += esz) {
					if (a[i + esz - 1] & 0x80) {
						if (uwrite(ea + i, b + i, esz, atomic)) {
							if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea + i);
							*faulted = true;
							return !atomic;
						}
					}
				}
			} else {
				memset(d, 0, len);
				for (i = 0; i < len; i += esz) {
					if (a[i + esz - 1] & 0x80) {
						if (uread(d + i, ea + i, esz, atomic)) {
							if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea + i);
							*faulted = true;
							return !atomic;
						}
					}
				}
				vreg_store(xs, reg, len, d, true);
			}
			regs->ip += insn->length;
			return true;
		}

		/* AVX2 Gather (VSIB): vpgatherdd/dq (90), vpgatherqd/qq (91), vgatherdps/dpd (92), vgatherqps/qpd (93) */
		if (pp == 1 && opc >= 0x90 && opc <= 0x93) {
			bool idx64 = (opc == 0x91 || opc == 0x93);
			bool data64 = !!w;
			int esz = data64 ? 8 : 4;
			int count = (!idx64 && !data64) ? (len / 4) : ((len == 32) ? 4 : 2);
			int dst_len = (idx64 && !data64) ? 16 : len;
			int idx_len = (!idx64 && data64) ? 16 : len;
			u8 sib, vdst[32], vidx[32], vmsk[32];
			int scale, idx_reg, base_rm, base_reg, k;
			u64 base;
			s64 disp = 0;

			if (mod == 3 || !insn->sib.nbytes)
				return false;
			sib = insn->sib.value;
			scale = 1 << ((sib >> 6) & 3);
			idx_reg = ((sib >> 3) & 7) +
				((insn->vex_prefix.nbytes == 3 && !X86_VEX_X(insn->vex_prefix.bytes[1])) ? 8 : 0);
			base_rm = sib & 7;
			base_reg = base_rm +
				((insn->vex_prefix.nbytes == 3 && !X86_VEX_B(insn->vex_prefix.bytes[1])) ? 8 : 0);
			base = (mod == 0 && base_rm == 5) ? 0 : *gpr_ptr(regs, base_reg);
			if (insn->displacement.nbytes == 1)
				disp = (s64)(s8)insn->displacement.bytes[0];
			else if (insn->displacement.nbytes == 4)
				disp = (s64)(s32)insn->displacement.value;

			memset(vdst, 0, sizeof(vdst));
			memset(vidx, 0, sizeof(vidx));
			memset(vmsk, 0, sizeof(vmsk));
			vreg_load(xs, reg, dst_len, vdst);
			vreg_load(xs, vv, dst_len, vmsk);
			vreg_load(xs, idx_reg, idx_len, vidx);
			if (count * esz < 32)
				memset(vdst + count * esz, 0, 32 - count * esz);

			for (k = 0; k < count; k++) {
				if (vmsk[k * esz + esz - 1] & 0x80) {
					s64 iv;
					void __user *ea;

					if (idx64) {
						memcpy(&iv, vidx + k * 8, 8);
					} else {
						s32 iv32;
						memcpy(&iv32, vidx + k * 4, 4);
						iv = iv32;
					}
					ea = (void __user *)(unsigned long)(base + (u64)(iv * scale) + (u64)disp);
					if (uread(vdst + k * esz, ea, esz, atomic)) {
						if (!atomic)
							force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
						*faulted = true;
						return !atomic;
					}
				}
			}
			vreg_store(xs, reg, dst_len, vdst, true);
			memset(vmsk, 0, sizeof(vmsk));
			vreg_store(xs, vv, 32, vmsk, true);
			regs->ip += insn->length;
			return true;
		}

		/* FMA3: opcodes 96..9F, A6..AF, B6..BF */
		if ((opc >= 0x96 && opc <= 0x9f) || (opc >= 0xa6 && opc <= 0xaf) || (opc >= 0xb6 && opc <= 0xbf)) {
			u8 lo = opc & 0x0f;
			int order = (opc < 0xa0) ? 132 : (opc < 0xb0) ? 213 : 231;
			bool scalar = (lo == 0x9 || lo == 0xb || lo == 0xd || lo == 0xf);
			bool is_sd = !!w;
			bool neg_prod = (lo == 0xc || lo == 0xd || lo == 0xe || lo == 0xf);
			bool sub_c = (lo == 0xa || lo == 0xb || lo == 0xe || lo == 0xf);
			bool alt_as = (lo == 0x6);
			bool alt_sa = (lo == 0x7);
			u8 op1[32], op2[32], op3[32];
			int rsz = scalar ? (is_sd ? 8 : 4) : len;

			if (lo < 0x6) return false;
			vreg_load(xs, reg, scalar ? 16 : len, op1); /* reg = op1 */
			vreg_load(xs, vv, scalar ? 16 : len, op2);  /* vvvv = op2 */
			memset(op3, 0, sizeof(op3));
			if (!load_rm_bytes(insn, regs, xs, mod, rm, rsz, op3, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < (scalar ? 16 : len); lane += 16) {
				const u8 *fa, *fb, *fc;

				if (order == 132) { fa = op1 + lane; fb = op3 + lane; fc = op2 + lane; }
				else if (order == 213) { fa = op2 + lane; fb = op1 + lane; fc = op3 + lane; }
				else { fa = op2 + lane; fb = op3 + lane; fc = op1 + lane; }
				sse_fma_lane(d + lane, fa, fb, fc, is_sd, scalar, neg_prod, sub_c, alt_as, alt_sa, xs);
				if (scalar)
					memcpy(d + lane + (is_sd ? 8 : 4), op1 + lane + (is_sd ? 8 : 4), 16 - (is_sd ? 8 : 4));
			}
			vreg_store(xs, reg, scalar ? 16 : len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Remaining 0F38 integer ALU: hadd/hsub (01..03, 05..07), pmaddubsw(04), psign(08..0A), pmulhrsw(0B), pabs(1C..1E), pmuldq(28), pcmpeqq(29), packusdw(2B), pcmpgtq(37), pmin/max(38..3F), pmulld(40) */
		if (opc == 0x01 || opc == 0x02 || opc == 0x03 || opc == 0x04 ||
		    opc == 0x05 || opc == 0x06 || opc == 0x07 || opc == 0x08 ||
		    opc == 0x09 || opc == 0x0a || opc == 0x0b || opc == 0x1c ||
		    opc == 0x1d || opc == 0x1e || opc == 0x28 || opc == 0x29 ||
		    opc == 0x2b || opc == 0x37 || (opc >= 0x38 && opc <= 0x40)) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			switch (opc) {
			case 0x04: /* vpmaddubsw */
				for (i = 0; i < len; i += 2) {
					s16 r = sat_s16((int)(u8)a[i] * (int)(s8)b[i] + (int)(u8)a[i+1] * (int)(s8)b[i+1]);
					memcpy(d + i, &r, 2);
				}
				break;
			case 0x0b: /* vpmulhrsw */
				for (i = 0; i < len; i += 2) {
					s16 x, y, r;
					memcpy(&x, a+i, 2); memcpy(&y, b+i, 2);
					r = (s16)(((((s32)x * y) >> 14) + 1) >> 1);
					memcpy(d + i, &r, 2);
				}
				break;
			case 0x08: for (i = 0; i < len; i++) d[i] = (s8)b[i] < 0 ? (u8)(-(s8)a[i]) : ((s8)b[i] == 0 ? 0 : a[i]); break;
			case 0x09: for (i = 0; i < len; i += 2) { s16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = y < 0 ? -x : (y == 0 ? 0 : x); memcpy(d+i, &r, 2); } break;
			case 0x0a: for (i = 0; i < len; i += 4) { s32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = y < 0 ? -x : (y == 0 ? 0 : x); memcpy(d+i, &r, 4); } break;
			case 0x1c: for (i = 0; i < len; i++) d[i] = (u8)((s8)b[i] < 0 ? -(s8)b[i] : (s8)b[i]); break;
			case 0x1d: for (i = 0; i < len; i += 2) { s16 x; u16 r; memcpy(&x, b+i, 2); r = (u16)(x < 0 ? -(s32)x : x); memcpy(d+i, &r, 2); } break;
			case 0x1e: for (i = 0; i < len; i += 4) { s32 x; u32 r; memcpy(&x, b+i, 4); r = (u32)(x < 0 ? -(s64)x : x); memcpy(d+i, &r, 4); } break;
			case 0x28: for (i = 0; i < len; i += 8) { s32 x, y; s64 r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = (s64)x * y; memcpy(d+i, &r, 8); } break;
			case 0x29: for (i = 0; i < len; i += 8) { u64 x, y, r; memcpy(&x, a+i, 8); memcpy(&y, b+i, 8); r = x == y ? ~0ULL : 0; memcpy(d+i, &r, 8); } break;
			case 0x2b: /* vpackusdw */
				for (lane = 0; lane < len; lane += 16)
					for (i = 0; i < 4; i++) {
						s32 x, y; u16 rx, ry;
						memcpy(&x, a+lane+4*i, 4); memcpy(&y, b+lane+4*i, 4);
						rx = sat_u16(x); ry = sat_u16(y);
						memcpy(d+lane+2*i, &rx, 2); memcpy(d+lane+8+2*i, &ry, 2);
					}
				break;
			case 0x37: for (i = 0; i < len; i += 8) { s64 x, y; u64 r; memcpy(&x, a+i, 8); memcpy(&y, b+i, 8); r = x > y ? ~0ULL : 0; memcpy(d+i, &r, 8); } break;
			case 0x38: for (i = 0; i < len; i++) d[i] = (u8)((s8)a[i] < (s8)b[i] ? (s8)a[i] : (s8)b[i]); break;
			case 0x39: for (i = 0; i < len; i += 4) { s32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x < y ? x : y; memcpy(d+i, &r, 4); } break;
			case 0x3a: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x < y ? x : y; memcpy(d+i, &r, 2); } break;
			case 0x3b: for (i = 0; i < len; i += 4) { u32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x < y ? x : y; memcpy(d+i, &r, 4); } break;
			case 0x3c: for (i = 0; i < len; i++) d[i] = (u8)((s8)a[i] > (s8)b[i] ? (s8)a[i] : (s8)b[i]); break;
			case 0x3d: for (i = 0; i < len; i += 4) { s32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x > y ? x : y; memcpy(d+i, &r, 4); } break;
			case 0x3e: for (i = 0; i < len; i += 2) { u16 x, y, r; memcpy(&x, a+i, 2); memcpy(&y, b+i, 2); r = x > y ? x : y; memcpy(d+i, &r, 2); } break;
			case 0x3f: for (i = 0; i < len; i += 4) { u32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x > y ? x : y; memcpy(d+i, &r, 4); } break;
			case 0x40: for (i = 0; i < len; i += 4) { u32 x, y, r; memcpy(&x, a+i, 4); memcpy(&y, b+i, 4); r = x * y; memcpy(d+i, &r, 4); } break;
			case 0x01: case 0x03: case 0x05: case 0x07: /* vphaddw/sw, vphsubw/sw */
				for (lane = 0; lane < len; lane += 16)
					for (i = 0; i < 4; i++) {
						s16 a0, a1, b0, b1, ra, rb;
						memcpy(&a0, a+lane+4*i, 2); memcpy(&a1, a+lane+4*i+2, 2);
						memcpy(&b0, b+lane+4*i, 2); memcpy(&b1, b+lane+4*i+2, 2);
						if (opc == 0x01) { ra = a0 + a1; rb = b0 + b1; }
						else if (opc == 0x03) { ra = sat_s16((int)a0 + a1); rb = sat_s16((int)b0 + b1); }
						else if (opc == 0x05) { ra = a0 - a1; rb = b0 - b1; }
						else { ra = sat_s16((int)a0 - a1); rb = sat_s16((int)b0 - b1); }
						memcpy(d+lane+2*i, &ra, 2); memcpy(d+lane+8+2*i, &rb, 2);
					}
				break;
			case 0x02: case 0x06: /* vphaddd, vphsubd */
				for (lane = 0; lane < len; lane += 16)
					for (i = 0; i < 2; i++) {
						s32 a0, a1, b0, b1, ra, rb;
						memcpy(&a0, a+lane+8*i, 4); memcpy(&a1, a+lane+8*i+4, 4);
						memcpy(&b0, b+lane+8*i, 4); memcpy(&b1, b+lane+8*i+4, 4);
						ra = (opc == 0x02) ? (a0 + a1) : (a0 - a1);
						rb = (opc == 0x02) ? (b0 + b1) : (b0 - b1);
						memcpy(d+lane+4*i, &ra, 4); memcpy(d+lane+8+4*i, &rb, 4);
					}
				break;
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		return false;
	}

	/* ==================== MAP 3: 0F 3A ==================== */
	if (m == 3 && pp == 1) {
		/* GFNI (CE, CF W=1) and VPCLMULQDQ (44) */
		if (opc == 0xce || opc == 0xcf || opc == 0x44) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			if (opc == 0xce) emu_gf2p8affineqb(d, a, b, imm, len);
			else if (opc == 0xcf) emu_gf2p8affineinvqb(d, a, b, imm, len);
			else emu_vpclmulqdq(d, a, b, imm, len);
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vpermq (00), vpermpd (01), vpblendd (02), vpermilps imm (04), vpermilpd imm (05), vperm2f128 (06), vperm2i128 (46) */
		if (opc == 0x00 || opc == 0x01) {
			if (!load_rm_bytes(insn, regs, xs, mod, rm, 32, b, atomic, faulted))
				return *faulted && !atomic;
			for (i = 0; i < 4; i++)
				memcpy(d + 8 * i, b + 8 * ((imm >> (2 * i)) & 3), 8);
			vreg_store(xs, reg, 32, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x02 || opc == 0x0c || opc == 0x0d || opc == 0x0e) {
			/* vpblendd (02), vblendps (0C), vblendpd (0D), vpblendw (0E) */
			int esz = (opc == 0x0e) ? 2 : (opc == 0x0d) ? 8 : 4;

			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			if (opc == 0x0e) {
				for (lane = 0; lane < len; lane += 16)
					for (i = 0; i < 8; i++)
						memcpy(d + lane + 2 * i, ((imm >> i) & 1) ? (b + lane + 2 * i) : (a + lane + 2 * i), 2);
			} else {
				for (i = 0; i < len / esz; i++)
					memcpy(d + i * esz, ((imm >> i) & 1) ? (b + i * esz) : (a + i * esz), esz);
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x04 || opc == 0x05) {
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				if (opc == 0x04) {
					for (i = 0; i < 4; i++)
						memcpy(d + lane + 4 * i, b + lane + 4 * ((imm >> (2 * i)) & 3), 4);
				} else {
					int sh = (lane == 0) ? 0 : 2;
					memcpy(d + lane, b + lane + 8 * ((imm >> sh) & 1), 8);
					memcpy(d + lane + 8, b + lane + 8 * ((imm >> (sh + 1)) & 1), 8);
				}
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x06 || opc == 0x46) {
			/* vperm2f128 / vperm2i128 */
			int k;

			vreg_load(xs, vv, 32, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, 32, b, atomic, faulted))
				return *faulted && !atomic;
			for (k = 0; k < 2; k++) {
				u8 sel = (imm >> (4 * k)) & 0xf;
				u8 *dst16 = d + 16 * k;

				if (sel & 8) memset(dst16, 0, 16);
				else if ((sel & 3) == 0) memcpy(dst16, a, 16);
				else if ((sel & 3) == 1) memcpy(dst16, a + 16, 16);
				else if ((sel & 3) == 2) memcpy(dst16, b, 16);
				else memcpy(dst16, b + 16, 16);
			}
			vreg_store(xs, reg, 32, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vroundps(08), vroundpd(09), vroundss(0A), vroundsd(0B) */
		if (opc >= 0x08 && opc <= 0x0b) {
			bool is_sd = (opc == 0x09 || opc == 0x0b);
			bool scalar = (opc == 0x0a || opc == 0x0b);
			int rsz = scalar ? (is_sd ? 8 : 4) : len;

			vreg_load(xs, vv, scalar ? 16 : len, a);
			memset(b, 0, sizeof(b));
			if (!load_rm_bytes(insn, regs, xs, mod, rm, rsz, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < (scalar ? 16 : len); lane += 16)
				sse_round_lane(d + lane, a + lane, b + lane, imm, is_sd, scalar, xs);
			vreg_store(xs, reg, scalar ? 16 : len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vpalignr (0F) */
		if (opc == 0x0f) {
			vreg_load(xs, vv, len, a);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (lane = 0; lane < len; lane += 16) {
				u8 cat[32];
				memcpy(cat, b + lane, 16);
				memcpy(cat + 16, a + lane, 16);
				for (i = 0; i < 16; i++)
					d[lane + i] = (imm + i < 32) ? cat[imm + i] : 0;
			}
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* vpextrb(14), vpextrw(15), vpextrd/q(16), vextractps(17) */
		if (opc >= 0x14 && opc <= 0x17) {
			int esz = (opc == 0x14) ? 1 : (opc == 0x15) ? 2 : ((opc == 0x16 && w) ? 8 : 4);
			int idx = imm & ((16 / esz) - 1);
			u64 val = 0;

			vreg_load(xs, reg, 16, a);
			memcpy(&val, a + idx * esz, esz);
			if (mod == 3) {
				*gpr_ptr(regs, rm) = val;
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uwrite(ea, &val, esz, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			regs->ip += insn->length;
			return true;
		}

		/* vinsertf128(18), vinserti128(38), vextractf128(19), vextracti128(39) */
		if (opc == 0x18 || opc == 0x38) {
			vreg_load(xs, vv, 32, d);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, 16, b, atomic, faulted))
				return *faulted && !atomic;
			memcpy(d + ((imm & 1) ? 16 : 0), b, 16);
			vreg_store(xs, reg, 32, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x19 || opc == 0x39) {
			vreg_load(xs, reg, 32, a);
			if (mod == 3) {
				vreg_store(xs, rm, 16, a + ((imm & 1) ? 16 : 0), true);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uwrite(ea, a + ((imm & 1) ? 16 : 0), 16, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			regs->ip += insn->length;
			return true;
		}

		/* vcvtps2ph (1D) */
		if (opc == 0x1d) {
			u8 out16[16] = {0};
			int count = len / 4;

			vreg_load(xs, reg, len, a);
			for (i = 0; i < count; i++) {
				u32 f;
				u16 h;
				memcpy(&f, a + 4 * i, 4);
				h = f32_to_f16(f);
				memcpy(out16 + 2 * i, &h, 2);
			}
			if (mod == 3) {
				vreg_store(xs, rm, 16, out16, true);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uwrite(ea, out16, count * 2, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			regs->ip += insn->length;
			return true;
		}

		/* vpinsrb(20), vinsertps(21), vpinsrd/q(22) */
		if (opc == 0x20 || opc == 0x22) {
			int esz = (opc == 0x20) ? 1 : (w ? 8 : 4);
			int idx = imm & ((16 / esz) - 1);
			u64 val = 0;

			vreg_load(xs, vv, 16, d);
			if (mod == 3) {
				val = *gpr_ptr(regs, rm);
			} else {
				void __user *ea = vex_ea(insn, regs);

				if (ea == (void __user *)-1L) return false;
				if (uread(&val, ea, esz, atomic)) {
					if (!atomic) force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
					*faulted = true;
					return !atomic;
				}
			}
			memcpy(d + idx * esz, &val, esz);
			vreg_store(xs, reg, 16, d, true);
			regs->ip += insn->length;
			return true;
		}
		if (opc == 0x21) {
			u8 src4[4] = {0};

			vreg_load(xs, vv, 16, d);
			if (mod == 3) {
				vreg_load(xs, rm, 16, b);
				memcpy(src4, b + 4 * ((imm >> 6) & 3), 4);
			} else {
				if (!load_rm_bytes(insn, regs, xs, mod, rm, 4, src4, atomic, faulted))
					return *faulted && !atomic;
			}
			memcpy(d + 4 * ((imm >> 4) & 3), src4, 4);
			for (i = 0; i < 4; i++)
				if (imm & (1U << i))
					memset(d + 4 * i, 0, 4);
			vreg_store(xs, reg, 16, d, true);
			regs->ip += insn->length;
			return true;
		}

		/* Variable blends: vblendvps(4A), vblendvpd(4B), vpblendvb(4C) */
		if (opc == 0x4a || opc == 0x4b || opc == 0x4c) {
			int mreg = (imm >> 4) & 0xf;
			int esz = (opc == 0x4c) ? 1 : (opc == 0x4b) ? 8 : 4;
			u8 mask[32];

			vreg_load(xs, vv, len, a);
			vreg_load(xs, mreg, len, mask);
			if (!load_rm_bytes(insn, regs, xs, mod, rm, len, b, atomic, faulted))
				return *faulted && !atomic;
			for (i = 0; i < len; i += esz)
				memcpy(d + i, (mask[i + esz - 1] & 0x80) ? (b + i) : (a + i), esz);
			vreg_store(xs, reg, len, d, true);
			regs->ip += insn->length;
			return true;
		}
	}

	return false;
}

/* ---- Patched TZCNT (0x06) / LZCNT (0x07) #UD trap emulator ---- */

static bool try_patched_cnt(unsigned char *buf, int nbuf, struct pt_regs *regs)
{
	unsigned char orig[MAX_INSN_SIZE];
	struct insn insn;
	bool is_lz, has_66 = false, wide;
	int pfx_idx = -1, bits;
	u8 rex = 0, modrm;
	int reg, rm;
	u64 src = 0, res;

	if (nbuf < 4)
		return false;
	if (buf[0] == 0x06 || buf[0] == 0x07) {
		pfx_idx = 0;
		is_lz = (buf[0] == 0x07);
	} else if (buf[0] == 0x66 && (buf[1] == 0x06 || buf[1] == 0x07)) {
		pfx_idx = 1;
		has_66 = true;
		is_lz = (buf[1] == 0x07);
	} else {
		return false;
	}

	memcpy(orig, buf, nbuf);
	orig[pfx_idx] = 0xf3;
	if (!insn_decode_from_regs(&insn, regs, orig, nbuf))
		return false;
	if (insn.opcode.nbytes != 2 || insn.opcode.bytes[0] != 0x0f ||
	    insn.opcode.bytes[1] != (is_lz ? 0xbd : 0xbc))
		return false;

	if (insn.rex_prefix.nbytes)
		rex = insn.rex_prefix.value;
	for (int pi = 0; pi < insn.prefixes.nbytes; pi++) {
		if (insn.prefixes.bytes[pi] == 0x66)
			has_66 = true;
	}
	wide = !!X86_REX_W(rex);
	bits = wide ? 64 : (has_66 ? 16 : 32);
	modrm = insn.modrm.value;
	reg = X86_MODRM_REG(modrm) + (X86_REX_R(rex) ? 8 : 0);
	rm = X86_MODRM_RM(modrm) + (X86_REX_B(rex) ? 8 : 0);

	if (X86_MODRM_MOD(modrm) == 3) {
		src = *gpr_ptr(regs, rm);
	} else {
		void __user *ea = insn_get_addr_ref(&insn, regs);

		if (ea == (void __user *)-1L)
			return false;
		if (uread(&src, ea, bits / 8, false)) {
			force_sig_fault(SIGSEGV, SEGV_MAPERR, ea);
			return true;
		}
	}
	if (bits == 16)
		src &= 0xffffULL;
	else if (bits == 32)
		src = (u32)src;

	if (src == 0) {
		res = bits;
	} else if (is_lz) {
		res = (bits == 64) ? (u64)__builtin_clzll(src) :
		      (bits == 32) ? (u64)__builtin_clz((u32)src) :
		                     (u64)(__builtin_clz((u32)src) - 16);
	} else {
		res = (bits == 64) ? (u64)__builtin_ctzll(src) :
		                     (u64)__builtin_ctz((u32)src);
	}

	if (bits == 16) {
		unsigned long *dp = gpr_ptr(regs, reg);
		*dp = (*dp & ~0xffffUL) | (res & 0xffffUL);
	} else if (bits == 32) {
		*gpr_ptr(regs, reg) = (u64)(u32)res;
	} else {
		*gpr_ptr(regs, reg) = res;
	}
	regs->flags &= ~(X86_EFLAGS_CF | X86_EFLAGS_ZF);
	if (src == 0)
		regs->flags |= X86_EFLAGS_CF;
	if (res == 0)
		regs->flags |= X86_EFLAGS_ZF;
	regs->ip += insn.length;
	return true;
}

/* ---- Entry point from arch/x86/kernel/traps.c handle_invalid_op() ---- */

bool isa_emu_handle_ud(struct pt_regs *regs)
{
	unsigned char buf[MAX_INSN_SIZE];
	struct insn insn;
	struct xregs_state *xs;
	bool faulted = false;
	int nbuf, ran = 0;
	unsigned long ip = regs->ip;

	if (!isa_emu_enabled || !user_mode(regs))
		return false;

	nbuf = insn_fetch_from_user(regs, buf);
	if (nbuf <= 0) {
		log_unhandled_ud(ip, buf, 0);
		return false;
	}

	/* Fast path for binary-patched TZCNT (0x06) / LZCNT (0x07) traps */
	if (try_patched_cnt(buf, nbuf, regs)) {
		atomic64_inc(&stat_traps);
		atomic64_inc(&stat_insns);
		return true;
	}

	if (!insn_decode_from_regs(&insn, regs, buf, nbuf)) {
		log_unhandled_ud(ip, buf, nbuf);
		return false;
	}

	/* Fast integer-only path (no FPU lock needed when initial trap is ADX or BMI1/BMI2) */
	if (try_adx(&insn, regs, false, &faulted) || try_bmi(&insn, regs, false, &faulted)) {
		atomic64_inc(&stat_traps);
		atomic64_inc(&stat_insns);
		return true;
	}

	/* Vector/SIMD path under fpregs_lock() with sleepable demand-paging retry outside lock */
	{
		int attempt;
		bool ok = false;

		for (attempt = 0; attempt < 9; attempt++) {
			struct emu_fault_ctx fc = { NULL, 0, false };

			faulted = false;
			xs = fpu_emu_begin();
			this_cpu_write(emu_last_fault.addr, NULL);
			ok = emulate_vex_simd(&insn, regs, xs, true, &faulted) ||
			     try_legacy_simd(&insn, regs, xs, true, &faulted);
			if (ok)
				break;
			if (!faulted) {
				fpu_emu_end();
				log_unhandled_ud(ip, buf, nbuf);
				return false;
			}
			fc = *this_cpu_ptr(&emu_last_fault);
			fpu_emu_end();
			if (!fc.addr) {
				log_unhandled_ud(ip, buf, nbuf);
				return false;
			}
			/* Fault the user page(s) in outside fpregs_lock() where sleeping is legal */
			if ((fc.is_write ? fault_in_writeable(fc.addr, fc.len)
					 : fault_in_readable(fc.addr, fc.len)) != 0) {
				pr_warn("isa_emu_tremont: SIGSEGV %s[%d] ip=%#lx ea=%#lx len=%zu wr=%d bytes=%*ph\n",
					current->comm, task_pid_nr(current), ip, (unsigned long)fc.addr,
					fc.len, fc.is_write, min(nbuf, 15), buf);
				force_sig_fault(SIGSEGV, SEGV_MAPERR, fc.addr);
				return true;
			}
		}
		if (!ok) {
			/* Still failed after retries: genuine fault */
			pr_warn("isa_emu_tremont: SIGSEGV_RETRY %s[%d] ip=%#lx bytes=%*ph\n",
				current->comm, task_pid_nr(current), ip, min(nbuf, 15), buf);
			force_sig_fault(SIGSEGV, SEGV_MAPERR, (void __user *)ip);
			return true;
		}
	}

	atomic64_inc(&stat_traps);
	atomic64_inc(&stat_insns);

	/* Basic-block run-ahead: execute consecutive VEX/BMI instructions in the same #UD trap */
	if (isa_emu_runahead && !faulted && !(regs->flags & X86_EFLAGS_TF) &&
	    !boot_cpu_has(X86_FEATURE_AVX)) {
		while (ran < RUNAHEAD_MAX_INSNS) {
			unsigned char rbuf[MAX_INSN_SIZE];
			struct insn rinsn;
			bool rfault = false;
			int rlen;

			pagefault_disable();
			rlen = MAX_INSN_SIZE - __copy_from_user_inatomic(rbuf, (void __user *)regs->ip, MAX_INSN_SIZE);
			pagefault_enable();
			if (rlen < 2 || (rbuf[0] != 0xc4 && rbuf[0] != 0xc5))
				break;
			if (!insn_decode_from_regs(&rinsn, regs, rbuf, rlen))
				break;
			if (try_bmi(&rinsn, regs, true, &rfault) ||
			    emulate_vex_simd(&rinsn, regs, xs, true, &rfault)) {
				ran++;
			} else {
				break;
			}
		}
		if (ran) {
			atomic64_add(ran, &stat_insns);
			atomic64_add(ran, &stat_runahead);
		}
	}

	fpu_emu_end();

	{
		long n = atomic64_read(&stat_traps);

		if (n == 1 || (n & 0x3ffff) == 0)
			pr_info("isa_emu_tremont: traps=%ld insns=%lld runahead=%lld (last %s[%d])\n",
				n, atomic64_read(&stat_insns), atomic64_read(&stat_runahead),
				current->comm, task_pid_nr(current));
	}
	return true;
}
