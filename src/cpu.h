#pragma once
#include "uefi.h"

typedef struct {
    char     vendor[13];
    char     brand[49];
    UINT32   max_leaf;
    UINT32   max_ext_leaf;
    UINT32   family;
    UINT32   model;
    UINT32   stepping;
    UINT32   type;
    UINT32   ext_model;
    UINT32   ext_family;
    UINT64   feat_edx;      /* CPUID.1:EDX */
    UINT64   feat_ecx;      /* CPUID.1:ECX */
    UINT64   feat_ext_ecx;  /* CPUID.8000_0001:ECX */
    UINT64   feat_ext_edx;  /* CPUID.8000_0001:EDX */
    /* decoded features */
    int      has_fpu;
    int      has_sse;
    int      has_sse2;
    int      has_pae;
    int      has_apic;
    int      has_lm;        /* long mode (x86-64) */
    int      has_nx;        /* no-execute */
    int      has_avx;
    int      has_avx2;
    int      has_rdtscp;
    int      has_mtrr;
} cpu_info_t;

extern cpu_info_t g_cpu;

void cpu_detect(void);
/* appends a human readable feature list to buf */
void cpu_feature_string(char *buf, UINTN size);
