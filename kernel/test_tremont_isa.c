/*
 * test_tremont_isa.c — Minimal static Linux /init test suite run inside QEMU
 * with a strict non-AVX CPU model (Jasper Lake / Tremont ISA: SSE4.2, NO AVX,
 * NO AVX2, NO BMI1, NO BMI2, NO FMA, NO F16C, NO VEX-GFNI, NO AVX-VNNI, NO ADX).
 *
 * Compiled with: gcc -static -O2 -mno-avx -mno-avx2 -o test_tremont_isa test_tremont_isa.c
 * Uses raw .byte machine code encodings so the test harness itself never emits
 * unintended AVX instructions outside the explicit test probes.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/reboot.h>

static int g_pass = 0, g_fail = 0;

static void check(const char *name, int ok) {
    if (ok) {
        printf("PASS %s\n", name);
        g_pass++;
    } else {
        printf("FAIL %s\n", name);
        g_fail++;
    }
    fflush(stdout);
}

/* 1. AVX 256-bit load/store + vpxor + vzeroupper + legacy SSE upper-half preservation */
static void test_avx_ymm_state(void) {
    uint8_t a[32], b[32], out[32], exp[32];
    for (int i = 0; i < 32; i++) {
        a[i] = (uint8_t)(i * 3 + 1);
        b[i] = (uint8_t)(0xA5 ^ (i * 5));
        exp[i] = a[i] ^ b[i];
    }
    memset(out, 0, 32);
    /* vmovdqu ymm0, [rdi]; vmovdqu ymm1, [rsi]; vpxor ymm2, ymm0, ymm1; vmovdqu [rdx], ymm2; vzeroupper */
    __asm__ __volatile__(
        ".byte 0xc5, 0xfe, 0x6f, 0x07\n\t" /* vmovdqu ymm0, [rdi] */
        ".byte 0xc5, 0xfe, 0x6f, 0x0e\n\t" /* vmovdqu ymm1, [rsi] */
        ".byte 0xc5, 0xfd, 0xef, 0xd1\n\t" /* vpxor ymm2, ymm0, ymm1 */
        ".byte 0xc5, 0xfe, 0x7f, 0x12\n\t" /* vmovdqu [rdx], ymm2 */
        ".byte 0xc5, 0xf8, 0x77\n\t"       /* vzeroupper */
        :
        : "D"(a), "S"(b), "d"(out)
        : "xmm0", "xmm1", "xmm2", "memory"
    );
    check("avx_vmovdqu_vpxor_256", memcmp(out, exp, 32) == 0);

    /* Verify VEX.128 zeroes upper 128 bits, while legacy SSE preserves upper 128 bits */
    uint8_t hi_after_sse[32], hi_after_vex128[32];
    memset(hi_after_sse, 0, 32);
    memset(hi_after_vex128, 0, 32);
    __asm__ __volatile__(
        ".byte 0xc5, 0xfe, 0x6f, 0x07\n\t" /* vmovdqu ymm0, [rdi] (sets hi != 0) */
        "pxor %%xmm0, %%xmm0\n\t"          /* legacy SSE: zeroes lo, MUST preserve hi */
        ".byte 0xc5, 0xfe, 0x7f, 0x06\n\t" /* vmovdqu [rsi], ymm0 */
        ".byte 0xc5, 0xf9, 0xef, 0xc0\n\t" /* vpxor xmm0, xmm0, xmm0 (VEX.128: MUST zero hi) */
        ".byte 0xc5, 0xfe, 0x7f, 0x02\n\t" /* vmovdqu [rdx], ymm0 */
        ".byte 0xc5, 0xf8, 0x77\n\t"
        :
        : "D"(a), "S"(hi_after_sse), "d"(hi_after_vex128)
        : "xmm0", "memory"
    );
    uint8_t z16[16] = {0};
    check("legacy_sse_preserves_sw_ymmh",
          memcmp(hi_after_sse, z16, 16) == 0 && memcmp(hi_after_sse + 16, a + 16, 16) == 0);
    check("vex128_zeroes_sw_ymmh",
          memcmp(hi_after_vex128, z16, 16) == 0 && memcmp(hi_after_vex128 + 16, z16, 16) == 0);
}

/* 2. Exact lapis /init sequence: vpbroadcastd + vpshufb + vgf2p8affineqb (c4 63 b5 ce cb 00) */
static void test_lapis_init_gfni(void) {
    uint8_t src[32], shuf[32], out[32];
    uint32_t mat_dw = 0x80402010U;
    /* Set ymm3 = identity 8x8 bit matrix in every qword (Intel SDM: byte 0 = out bit 7, byte 7 = out bit 0) */
    uint64_t id_mat[4] = {
        0x0102040810204080ULL, 0x0102040810204080ULL,
        0x0102040810204080ULL, 0x0102040810204080ULL
    };
    for (int i = 0; i < 32; i++) {
        src[i] = (uint8_t)(0x10 + i);
        shuf[i] = (uint8_t)(15 - (i % 16));
    }
    (void)mat_dw;
    __asm__ __volatile__(
        ".byte 0xc5, 0x7e, 0x6f, 0x0f\n\t"       /* vmovdqu ymm9, [rdi] */
        ".byte 0xc5, 0xfe, 0x6f, 0x16\n\t"       /* vmovdqu ymm2, [rsi] */
        ".byte 0xc5, 0xfe, 0x6f, 0x1a\n\t"       /* vmovdqu ymm3, [rdx] */
        ".byte 0xc4, 0x62, 0x35, 0x00, 0xca\n\t" /* vpshufb ymm9, ymm9, ymm2 */
        ".byte 0xc4, 0x63, 0xb5, 0xce, 0xcb, 0x00\n\t" /* EXACT lapis /init: vgf2p8affineqb ymm9,ymm9,ymm3,0 */
        ".byte 0xc5, 0x7e, 0x7f, 0x09\n\t"       /* vmovdqu [rcx], ymm9 */
        ".byte 0xc5, 0xf8, 0x77\n\t"
        :
        : "D"(src), "S"(shuf), "d"(id_mat), "c"(out)
        : "xmm2", "xmm3", "xmm9", "memory"
    );
    uint8_t exp[32];
    for (int i = 0; i < 32; i++)
        exp[i] = src[(i & 16) + (15 - (i & 15))];
    check("lapis_init_vpshufb_vgf2p8affineqb_256", memcmp(out, exp, 32) == 0);
}

/* 3. AVX-VNNI vpdpwssd + AVX-IFMA vpmadd52luq */
static void test_vnni_ifma(void) {
    uint32_t acc[8] = {1,2,3,4,5,6,7,8};
    uint32_t a[8] = {0x00020003,0x00010004,0x00050002,0x00030003,
                     0x00040001,0x00020002,0x00060001,0x00010007};
    uint32_t b[8] = {0x00040005,0x00020003,0x00010006,0x00020004,
                     0x00030005,0x00070001,0x00020003,0x00040002};
    uint32_t out[8];
    __asm__ __volatile__(
        ".byte 0xc5, 0xfe, 0x6f, 0x07\n\t"       /* vmovdqu ymm0, [rdi] */
        ".byte 0xc5, 0xfe, 0x6f, 0x0e\n\t"       /* vmovdqu ymm1, [rsi] */
        ".byte 0xc5, 0xfe, 0x6f, 0x12\n\t"       /* vmovdqu ymm2, [rdx] */
        ".byte 0xc4, 0xe2, 0x75, 0x52, 0xc2\n\t" /* vpdpwssd ymm0, ymm1, ymm2 */
        ".byte 0xc5, 0xfe, 0x7f, 0x01\n\t"       /* vmovdqu [rcx], ymm0 */
        ".byte 0xc5, 0xf8, 0x77\n\t"
        :
        : "D"(acc), "S"(a), "d"(b), "c"(out)
        : "xmm0", "xmm1", "xmm2", "memory"
    );
    int ok = 1;
    for (int i = 0; i < 8; i++) {
        int16_t a0 = a[i] & 0xffff, a1 = a[i] >> 16;
        int16_t b0 = b[i] & 0xffff, b1 = b[i] >> 16;
        if (out[i] != acc[i] + (uint32_t)(a0*b0 + a1*b1)) ok = 0;
    }
    check("avx_vnni_vpdpwssd_256", ok);

    uint64_t ia[2] = {0x123456789ULL, 0x200000003ULL};
    uint64_t ib[2] = {0x100000002ULL, 0x000000005ULL};
    uint64_t ic[2] = {100, 200}, iout[2];
    __asm__ __volatile__(
        ".byte 0xc5, 0xfa, 0x6f, 0x07\n\t"       /* vmovdqu xmm0, [rdi] */
        ".byte 0xc5, 0xfa, 0x6f, 0x0e\n\t"       /* vmovdqu xmm1, [rsi] */
        ".byte 0xc5, 0xfa, 0x6f, 0x1a\n\t"       /* vmovdqu xmm3, [rdx] */
        ".byte 0xc4, 0xe2, 0xf1, 0xb4, 0xc3\n\t" /* vpmadd52luq xmm0, xmm1, xmm3 */
        ".byte 0xc5, 0xfa, 0x7f, 0x01\n\t"       /* vmovdqu [rcx], xmm0 */
        :
        : "D"(ic), "S"(ia), "d"(ib), "c"(iout)
        : "xmm0", "xmm1", "xmm3", "memory"
    );
    uint64_t m52 = (1ULL << 52) - 1;
    uint64_t e0 = ic[0] + (uint64_t)(((unsigned __int128)ia[0] * ib[0]) & m52);
    uint64_t e1 = ic[1] + (uint64_t)(((unsigned __int128)ia[1] * ib[1]) & m52);
    check("avx_ifma_vpmadd52luq", iout[0] == e0 && iout[1] == e1);
}

/* 4. BMI1 + BMI2 + ADX */
static void test_bmi_adx(void) {
    uint64_t r_andn = 0, r_shrx = 0, r_rorx = 0, r_pext = 0, r_pdep = 0;
    uint64_t r_lo = 0, r_hi = 0;
    uint64_t v1 = 0xF0F0F0F012345678ULL, v2 = 0x0FF00FF0ABCDEF01ULL;
    /* andn rax, rdi, rsi -> c4 e2 c0 f2 c6 (vvvv=rdi(7), rm=rsi(6), reg=rax(0)) */
    __asm__ __volatile__(".byte 0xc4, 0xe2, 0xc0, 0xf2, 0xc6"
                         : "=a"(r_andn) : "D"(v1), "S"(v2) : "cc");
    check("bmi1_andn64", r_andn == ((~v1) & v2));

    /* shrx rax, rdi, rsi -> c4 e2 cb f7 c7 */
    __asm__ __volatile__(".byte 0xc4, 0xe2, 0xcb, 0xf7, 0xc7"
                         : "=a"(r_shrx) : "D"(v1), "S"((uint64_t)12));
    check("bmi2_shrx64", r_shrx == (v1 >> 12));

    /* rorx rax, rdi, 8 -> c4 e3 fb f0 c7 08 */
    __asm__ __volatile__(".byte 0xc4, 0xe3, 0xfb, 0xf0, 0xc7, 0x08"
                         : "=a"(r_rorx) : "D"(v1));
    check("bmi2_rorx64", r_rorx == ((v1 >> 8) | (v1 << 56)));

    /* pext rax, rdi, rsi -> c4 e2 c2 f5 c6 */
    __asm__ __volatile__(".byte 0xc4, 0xe2, 0xc2, 0xf5, 0xc6"
                         : "=a"(r_pext) : "D"((uint64_t)0xA55A), "S"((uint64_t)0x0F0F));
    check("bmi2_pext64", r_pext == 0x5A);

    /* pdep rax, rdi, rsi -> c4 e2 c3 f5 c6 */
    __asm__ __volatile__(".byte 0xc4, 0xe2, 0xc3, 0xf5, 0xc6"
                         : "=a"(r_pdep) : "D"((uint64_t)0x5A), "S"((uint64_t)0x0F0F));
    check("bmi2_pdep64", r_pdep == 0x050A);

    /* mulx rcx, rax, rdi (rdx * rdi -> rcx:rax): c4 e2 fb f6 cf */
    __asm__ __volatile__(".byte 0xc4, 0xe2, 0xfb, 0xf6, 0xcf"
                         : "=a"(r_lo), "=c"(r_hi) : "d"((uint64_t)0x100000000ULL), "D"((uint64_t)0x200000003ULL));
    check("bmi2_mulx64", r_hi == 2 && r_lo == 0x300000000ULL);
}

/* 5. AVX FP + FMA3 + F16C */
static void test_avx_fp_fma(void) {
    float fa[8] = {1.5f, 2.0f, -3.0f, 4.5f, 5.0f, 6.5f, 7.0f, -8.5f};
    float fb[8] = {2.0f, 3.0f,  4.0f, 2.0f, 1.5f, 2.0f, 0.5f,  2.0f};
    float fc[8] = {0.5f, 1.0f,  2.0f, 1.0f, 0.5f, 1.0f, 1.5f,  3.0f};
    float out[8];
    /* vfmadd213ps ymm0, ymm1, ymm2: c4 e2 75 a8 c2 -> ymm0 = ymm1 * ymm0 + ymm2 */
    __asm__ __volatile__(
        ".byte 0xc5, 0xfc, 0x10, 0x07\n\t"       /* vmovups ymm0, [rdi] */
        ".byte 0xc5, 0xfc, 0x10, 0x0e\n\t"       /* vmovups ymm1, [rsi] */
        ".byte 0xc5, 0xfc, 0x10, 0x12\n\t"       /* vmovups ymm2, [rdx] */
        ".byte 0xc4, 0xe2, 0x75, 0xa8, 0xc2\n\t" /* vfmadd213ps ymm0, ymm1, ymm2 */
        ".byte 0xc5, 0xfc, 0x11, 0x01\n\t"       /* vmovups [rcx], ymm0 */
        ".byte 0xc5, 0xf8, 0x77\n\t"
        :
        : "D"(fa), "S"(fb), "d"(fc), "c"(out)
        : "xmm0", "xmm1", "xmm2", "memory"
    );
    int ok = 1;
    for (int i = 0; i < 8; i++) {
        float exp = fb[i] * fa[i] + fc[i];
        if (out[i] != exp) ok = 0;
    }
    check("fma3_vfmadd213ps_256", ok);
}

/* 6. Fork inheritance of per-task software YMMH */
static void test_fork_sw_ymmh(void) {
    uint8_t pat[32], got[32];
    for (int i = 0; i < 32; i++) pat[i] = (uint8_t)(0x80 + i);
    /* Load ymm5 before fork */
    __asm__ __volatile__(".byte 0xc5, 0xfe, 0x6f, 0x2f" :: "D"(pat) : "xmm5", "memory");
    pid_t pid = fork();
    if (pid == 0) {
        memset(got, 0, 32);
        __asm__ __volatile__(".byte 0xc5, 0xfe, 0x7f, 0x2f\n\t.byte 0xc5, 0xf8, 0x77"
                             :: "D"(got) : "memory");
        _exit(memcmp(got + 16, pat + 16, 16) == 0 ? 0 : 1);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    __asm__ __volatile__(".byte 0xc5, 0xf8, 0x77");
    check("fork_preserves_sw_ymmh", WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int main(void) {
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1));
    int fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) close(fd);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== Tremont Non-AVX Kernel Emulator Test Suite ===\n");
    test_avx_ymm_state();
    test_lapis_init_gfni();
    test_vnni_ifma();
    test_bmi_adx();
    test_avx_fp_fma();
    test_fork_sw_ymmh();
    printf("SUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    if (g_fail == 0)
        printf("TREMONT_ISA_EMU_PASS\n");
    else
        printf("TREMONT_ISA_EMU_FAIL\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return g_fail ? 1 : 0;
}
