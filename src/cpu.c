/*
 * Velox OS - CPU identification via CPUID.
 * Used by the `about` command and to report hardware capabilities.
 */
#include "cpu.h"
#include "string.h"

cpu_info_t g_cpu;

/* CPUID leaf fetch; the "=b" constraint lets the compiler save rbx
 * per the MS x64 ABI (callee-saved) for us. */
static void cpuid(UINT32 leaf, UINT32 sub,
                  UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d)
{
    __asm__ volatile(
        "cpuid"
        : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
        : "a"(leaf), "c"(sub)
    );
}

void cpu_detect(void)
{
    UINT32 a, b, c, d;
    UINT32 w[4];
    UINTN  i, j, l;
    char  *p;

    velox_memset(&g_cpu, 0, sizeof(g_cpu));

    /* leaf 0: max supported leaf + vendor ID string (ebx, edx, ecx) */
    cpuid(0, 0, &a, &b, &c, &d);
    g_cpu.max_leaf = a;
    for (i = 0; i < 4; i++) {
        g_cpu.vendor[i]      = (char)((b >> (i * 8)) & 0xFF);
        g_cpu.vendor[4 + i]  = (char)((d >> (i * 8)) & 0xFF);
        g_cpu.vendor[8 + i]  = (char)((c >> (i * 8)) & 0xFF);
    }
    g_cpu.vendor[12] = '\0';

    /* leaf 1: family/model/stepping + feature flags */
    if (g_cpu.max_leaf >= 1) {
        cpuid(1, 0, &a, &b, &c, &d);
        g_cpu.stepping   = a & 0xF;
        g_cpu.model      = (a >> 4) & 0xF;
        g_cpu.family     = (a >> 8) & 0xF;
        g_cpu.type       = (a >> 12) & 0x3;
        g_cpu.ext_model  = (a >> 16) & 0xF;
        g_cpu.ext_family = (a >> 20) & 0xFF;
        if (g_cpu.family == 0xF)
            g_cpu.family += g_cpu.ext_family;
        if (g_cpu.family == 0x6 || g_cpu.family == 0xF)
            g_cpu.model |= g_cpu.ext_model << 4;
        g_cpu.feat_edx = d;
        g_cpu.feat_ecx = c;
        g_cpu.has_fpu  = (d >> 0) & 1;
        g_cpu.has_sse  = (d >> 25) & 1;
        g_cpu.has_sse2 = (d >> 26) & 1;
        g_cpu.has_pae  = (d >> 6) & 1;
        g_cpu.has_apic = (d >> 9) & 1;
        g_cpu.has_mtrr = (d >> 12) & 1;
        g_cpu.has_avx  = (c >> 28) & 1;
    }

    /* leaf 7: structured extended features */
    if (g_cpu.max_leaf >= 7) {
        cpuid(7, 0, &a, &b, &c, &d);
        g_cpu.has_avx2 = (b >> 5) & 1;
    }

    /* extended leaves */
    cpuid(0x80000000, 0, &a, &b, &c, &d);
    g_cpu.max_ext_leaf = a;

    if (g_cpu.max_ext_leaf >= 0x80000001) {
        cpuid(0x80000001, 0, &a, &b, &c, &d);
        g_cpu.feat_ext_ecx = c;
        g_cpu.feat_ext_edx = d;
        g_cpu.has_nx     = (d >> 20) & 1;
        g_cpu.has_rdtscp = (d >> 27) & 1;
        g_cpu.has_lm     = (d >> 29) & 1;
    }

    /* brand string: leaves 0x80000002..0x80000004, 48 bytes */
    if (g_cpu.max_ext_leaf >= 0x80000004) {
        p = g_cpu.brand;
        for (i = 0x80000002; i <= 0x80000004; i++) {
            cpuid((UINT32)i, 0, &a, &b, &c, &d);
            w[0] = a; w[1] = b; w[2] = c; w[3] = d;
            for (j = 0; j < 4; j++) {
                p[0] = (char)(w[j] & 0xFF);
                p[1] = (char)((w[j] >> 8) & 0xFF);
                p[2] = (char)((w[j] >> 16) & 0xFF);
                p[3] = (char)((w[j] >> 24) & 0xFF);
                p += 4;
            }
        }
        p[0] = '\0';
        l = velox_strlen(g_cpu.brand);
        while (l > 0 && g_cpu.brand[l - 1] == ' ')
            l--;
        g_cpu.brand[l] = '\0';
    }
}

void cpu_feature_string(char *buf, UINTN size)
{
    UINTN n = 0;

    if (size == 0)
        return;
    buf[0] = '\0';

#define APPEND(cond, name)                                          \
    do {                                                            \
        if (cond) {                                                 \
            if (n)                                                  \
                buf[n++] = ' ';                                     \
            for (const char *q = (name); *q && n + 1 < size; )      \
                buf[n++] = *q++;                                    \
        }                                                           \
    } while (0)

    APPEND(g_cpu.has_fpu,    "FPU");
    APPEND(g_cpu.has_sse,    "SSE");
    APPEND(g_cpu.has_sse2,   "SSE2");
    APPEND(g_cpu.has_avx,    "AVX");
    APPEND(g_cpu.has_avx2,   "AVX2");
    APPEND(g_cpu.has_pae,    "PAE");
    APPEND(g_cpu.has_nx,     "NX");
    APPEND(g_cpu.has_lm,     "LM");
    APPEND(g_cpu.has_apic,   "APIC");
    APPEND(g_cpu.has_mtrr,   "MTRR");
    APPEND(g_cpu.has_rdtscp, "RDTSCP");

#undef APPEND
    buf[n] = '\0';
}
