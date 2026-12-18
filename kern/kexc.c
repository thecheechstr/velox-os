/*
 * Velox v1.0 kernel - exception layer (see kexc.h).
 *
 * Design is the preloader's traps.c ported down: snapshot the loaded
 * IDT/GDT into kernel memory, append a TSS whose IST1 stack catches
 * every exception, overlay vectors 0..31 with the diagnostic stubs,
 * and load the copies. A fault then prints the full machine state over
 * the console instead of triple-faulting into silence.
 *
 * Differences from the preloader version (deliberate):
 *   - no PIT/IRQ0 machinery HERE: the kernel boots interrupt-free
 *     (IF=0 from entry); only the CPU exception vectors are owned at
 *     init. The PIT tick (ktick.c) later overlays vector 0x20 via
 *     kexc_irq_gate() and is off until the shell says `tick <hz>`
 *   - SysV ABI (kexc_c takes its frame pointer in RDI)
 *   - no code/stack byte dumps: a wild RIP would fault the dump
 *     itself and lose the whole diagnostic; the printed RIP resolves
 *     offline against kernel.elf (the Makefile links an ELF twin of
 *     kernel.bin with symbols intact for exactly this)
 */
#include <stdint.h>
#include "kexc.h"
#include "kprintf.h"
#include "kcon.h"

/* ---- descriptor layouts (Intel SDM Vol 3A 6.13/6.14; the same
 * structs the preloader's traps.c pins with compile-time asserts) -- */

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) kdesc_ptr_t;

/* x86-64 interrupt/trap gate, 16 bytes */
typedef struct {
    uint16_t offset_low;     /* 0x0 */
    uint16_t selector;       /* 0x2 */
    uint8_t  ist;            /* 0x4: bits 0-2 IST index */
    uint8_t  flags;          /* 0x5: type[3:0] | 0[4] | DPL[6:5] | P[7] */
    uint16_t offset_mid;     /* 0x6 */
    uint32_t offset_high;    /* 0x8 */
    uint32_t reserved;       /* 0xC */
} __attribute__((packed)) kgate64_t;

#define KGATE_INT 0x0E       /* 64-bit interrupt gate type nibble */
#define KGATE_P   0x80       /* present */

/* 64-bit TSS, 104 bytes */
typedef struct {
    uint32_t reserved0;      /* 0x00: must be 0             */
    uint64_t rsp0;           /* 0x04: ring-0 stack          */
    uint64_t rsp1;           /* 0x0C: unused (no CPL 1)     */
    uint64_t rsp2;           /* 0x14: unused (no CPL 2)     */
    uint64_t reserved1;      /* 0x1C: must be 0             */
    uint64_t ist[7];         /* 0x24: IST1 .. IST7          */
    uint64_t reserved2;      /* 0x5C: must be 0             */
    uint16_t reserved3;      /* 0x64: must be 0             */
    uint16_t iomap_base;     /* 0x66: no I/O permission map */
} __attribute__((packed)) ktss64_t;

_Static_assert(sizeof(ktss64_t) == 104, "64-bit TSS must be 104 bytes");
_Static_assert(__builtin_offsetof(ktss64_t, rsp0) == 0x04, "RSP0 at 0x04");
_Static_assert(__builtin_offsetof(ktss64_t, ist) == 0x24, "IST1 at 0x24");

#define IST_STACK_SIZE 4096
static uint8_t  ist_stack[IST_STACK_SIZE] __attribute__((aligned(16)));
static ktss64_t g_tss __attribute__((aligned(16)));

/* our owned copies of the loaded tables. .bss: entry.S zeroes it, and
 * it stays identity-mapped across the kmmu CR3 switch like all of
 * .bss. The IDT base wants 4 KiB alignment. */
static uint8_t idt_copy[4096] __attribute__((aligned(4096)));
static uint8_t gdt_copy[8192] __attribute__((aligned(16)));

static int g_in_exc;         /* reentrancy guard */

/* ---- stubs (kexcasm.S) ---- */
#define KEXC_EXC(v) extern void kexc_exc_##v(void);
KEXC_EXC(0)  KEXC_EXC(1)  KEXC_EXC(2)  KEXC_EXC(3)
KEXC_EXC(4)  KEXC_EXC(5)  KEXC_EXC(6)  KEXC_EXC(7)
KEXC_EXC(8)  KEXC_EXC(9)  KEXC_EXC(10) KEXC_EXC(11)
KEXC_EXC(12) KEXC_EXC(13) KEXC_EXC(14) KEXC_EXC(15)
KEXC_EXC(16) KEXC_EXC(17) KEXC_EXC(18) KEXC_EXC(19)
KEXC_EXC(20) KEXC_EXC(21) KEXC_EXC(22) KEXC_EXC(23)
KEXC_EXC(24) KEXC_EXC(25) KEXC_EXC(26) KEXC_EXC(27)
KEXC_EXC(28) KEXC_EXC(29) KEXC_EXC(30) KEXC_EXC(31)
#undef KEXC_EXC

static const void *const exc_stubs[32] = {
    kexc_exc_0,  kexc_exc_1,  kexc_exc_2,  kexc_exc_3,
    kexc_exc_4,  kexc_exc_5,  kexc_exc_6,  kexc_exc_7,
    kexc_exc_8,  kexc_exc_9,  kexc_exc_10, kexc_exc_11,
    kexc_exc_12, kexc_exc_13, kexc_exc_14, kexc_exc_15,
    kexc_exc_16, kexc_exc_17, kexc_exc_18, kexc_exc_19,
    kexc_exc_20, kexc_exc_21, kexc_exc_22, kexc_exc_23,
    kexc_exc_24, kexc_exc_25, kexc_exc_26, kexc_exc_27,
    kexc_exc_28, kexc_exc_29, kexc_exc_30, kexc_exc_31,
};

static const char *const exc_names[32] = {
    "divide error (#DE)",             /* 0  */
    "debug (#DB)",                    /* 1  */
    "non-maskable interrupt",         /* 2  */
    "breakpoint (#BP)",               /* 3  */
    "overflow (#OF)",                 /* 4  */
    "bounds range (#BR)",             /* 5  */
    "invalid opcode (#UD)",           /* 6  */
    "device not available (#NM)",     /* 7  */
    "double fault (#DF)",             /* 8  */
    "reserved (9)",                   /* 9  */
    "invalid TSS (#TS)",              /* 10 */
    "segment not present (#NP)",      /* 11 */
    "stack-segment fault (#SS)",      /* 12 */
    "general protection (#GP)",       /* 13 */
    "page fault (#PF)",               /* 14 */
    "reserved (15)",                  /* 15 */
    "x87 FPU error (#MF)",            /* 16 */
    "alignment check (#AC)",          /* 17 */
    "machine check (#MC)",            /* 18 */
    "SIMD floating-point (#XM)",      /* 19 */
    "reserved (20)",                  /* 20 */
    "control protection (#CP)",       /* 21 */
    "reserved (22)",                  /* 22 */
    "reserved (23)",                  /* 23 */
    "reserved (24)",                  /* 24 */
    "reserved (25)",                  /* 25 */
    "reserved (26)",                  /* 26 */
    "reserved (27)",                  /* 27 */
    "reserved (28)",                  /* 28 */
    "reserved (29)",                  /* 29 */
    "reserved (30)",                  /* 30 */
    "reserved (31)",                  /* 31 */
};

/* ---- CPU helpers ---- */
static uint16_t kexc_read_cs(void)
{
    uint16_t cs;

    __asm__ volatile ("mov %%cs, %0" : "=r" (cs));
    return cs;
}

static uint64_t kexc_read_cr2(void)
{
    uint64_t v;

    __asm__ volatile ("mov %%cr2, %0" : "=r" (v));
    return v;
}

static void kexc_memcpy(uint8_t *d, const uint8_t *s, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++)
        d[i] = s[i];
}

static void kexc_set_gate(kgate64_t *g, const void *handler)
{
    uint64_t h = (uint64_t)handler;

    g->offset_low  = (uint16_t)(h & 0xFFFFu);
    g->selector    = kexc_read_cs();
    g->ist         = 1;                   /* every vector runs on IST1 */
    g->flags       = (uint8_t)(KGATE_P | KGATE_INT);   /* DPL 0 */
    g->offset_mid  = (uint16_t)((h >> 16) & 0xFFFFu);
    g->offset_high = (uint32_t)((h >> 32) & 0xFFFFFFFFu);
    g->reserved    = 0;
}

/* Fill the TSS (RSP0..2 and IST1 all point at the dedicated stack;
 * Velox never changes CPL, so RSP0..2 are only a safety net), append
 * a 16-byte TSS descriptor to the GDT copy at the first free
 * 16-byte-aligned slot and return that descriptor's selector. The
 * caller's GDT limit is widened via *limit_out. (Preloader pattern.) */
static uint16_t kexc_tss_install(uint16_t gdt_limit, uint16_t *limit_out)
{
    uint64_t top  = (uint64_t)(uintptr_t)(ist_stack + IST_STACK_SIZE);
    uint64_t base = (uint64_t)(uintptr_t)&g_tss;
    uint64_t idx  = ((uint64_t)gdt_limit + 1 + 7) / 8;   /* next slot */
    uint8_t *d;

    if (idx & 1)
        idx++;                             /* keep the descriptor aligned */
    if (idx * 8 + 16 > sizeof(gdt_copy))
        return 0;                          /* caller must not ltr */

    for (unsigned i = 0; i < sizeof(g_tss); i++)
        ((uint8_t *)&g_tss)[i] = 0;
    g_tss.rsp0       = top;
    g_tss.rsp1       = top;
    g_tss.rsp2       = top;
    g_tss.ist[0]     = top;                /* IST1: every exception */
    g_tss.iomap_base = 0x68;               /* past the TSS: no bitmap */

    d = gdt_copy + idx * 8;
    d[0]  = 0x67;                          /* limit[7:0]  = 103 (104 B) */
    d[1]  = 0x00;                          /* limit[15:8]               */
    d[2]  = (uint8_t)(base & 0xFF);        /* base[7:0]                 */
    d[3]  = (uint8_t)((base >> 8) & 0xFF);
    d[4]  = (uint8_t)((base >> 16) & 0xFF);
    d[5]  = 0x89;                          /* P | DPL0 | system | TSS64 */
    d[6]  = 0x00;                          /* limit[19:16] = 0          */
    d[7]  = (uint8_t)((base >> 24) & 0xFF);
    d[8]  = (uint8_t)((base >> 32) & 0xFF);
    d[9]  = (uint8_t)((base >> 40) & 0xFF);
    d[10] = (uint8_t)((base >> 48) & 0xFF);
    d[11] = (uint8_t)((base >> 56) & 0xFF);
    d[12] = d[13] = d[14] = d[15] = 0;     /* reserved                  */

    if ((uint64_t)gdt_limit < idx * 8 + 15)
        *limit_out = (uint16_t)(idx * 8 + 15);
    return (uint16_t)(idx * 8);
}

/* ------------------------------------------------------------------ */
/* init                                                                */
/* ------------------------------------------------------------------ */
void kexc_init(void)
{
    kdesc_ptr_t idt_p, gdt_p, new_idt, new_gdt;

    __asm__ volatile ("sidt (%0)" :: "r" (&idt_p) : "memory");
    __asm__ volatile ("sgdt (%0)" :: "r" (&gdt_p) : "memory");

    if ((uint64_t)gdt_p.limit + 1 > sizeof(gdt_copy)) {
        kprintf("kexc: loaded GDT too large (%u) - no handlers\n",
                (unsigned)(gdt_p.limit + 1));
        return;
    }

    /* The loaded IDT need not be the full 256 gates (some firmware
     * install 128): copy what exists and zero the rest, so vectors the
     * table never had become null gates in ours. */
    {
        uint64_t idt_bytes = (uint64_t)idt_p.limit + 1;

        if (idt_bytes > sizeof(idt_copy))
            idt_bytes = sizeof(idt_copy);
        kexc_memcpy(idt_copy, (const uint8_t *)(uintptr_t)idt_p.base,
                    idt_bytes);
        if (idt_bytes < sizeof(idt_copy))
            for (uint64_t i = idt_bytes; i < sizeof(idt_copy); i++)
                idt_copy[i] = 0;
    }
    kexc_memcpy(gdt_copy, (const uint8_t *)(uintptr_t)gdt_p.base,
                (uint64_t)gdt_p.limit + 1);

    /* load our GDT copy (identical descriptors: every selector stays
     * valid), with the TSS descriptor appended so the limit already
     * covers it, then make the TSS live */
    {
        uint16_t gdt_limit = gdt_p.limit;
        uint16_t tss_sel = kexc_tss_install(gdt_limit, &gdt_limit);

        if (!tss_sel) {
            kprintf("kexc: no room in the GDT copy for the TSS\n");
            return;
        }
        new_gdt.limit = gdt_limit;
        new_gdt.base  = (uint64_t)(uintptr_t)gdt_copy;
        __asm__ volatile ("lgdt (%0)" :: "r" (&new_gdt) : "memory");
        __asm__ volatile ("ltr %%ax" :: "a" (tss_sel) : "memory");
    }

    /* overlay the CPU exception vectors: every gate runs on IST1, so a
     * fault (e.g. one caused by a bad stack) still gets a usable stack
     * to print its diagnostics on */
    for (int i = 0; i < 32; i++)
        kexc_set_gate((kgate64_t *)(uintptr_t)(idt_copy + i * 16),
                      exc_stubs[i]);

    new_idt.limit = 4095;
    new_idt.base  = (uint64_t)(uintptr_t)idt_copy;
    __asm__ volatile ("lidt (%0)" :: "r" (&new_idt) : "memory");

    kprintf("kexc: 32 exception vectors owned (IST1 diagnostics)\n");
}

/* Overlay an IRQ gate (vector >= 32) in the IDT copy. The PIT tick
 * (vector 0x20, ktick.h) is the only kernel IRQ to date; it is inert
 * while IF=0 and the PIC masks IRQ0. Same IST1 discipline as the
 * exception vectors: an interrupt landing in a deep context gets the
 * dedicated stack. */
void kexc_irq_gate(int vec, void *handler)
{
    if (vec < 32 || vec > 255)
        return;
    kexc_set_gate((kgate64_t *)(uintptr_t)(idt_copy + vec * 16),
                  handler);
}

/* ------------------------------------------------------------------ */
/* diagnostics                                                         */
/* ------------------------------------------------------------------ */
void kexc_c(kexc_frame_t *f)
{
    uint32_t vec = (uint32_t)(f->vec & 31);

    if (g_in_exc) {
        /* nested fault (or a fault inside the handler): nothing left
         * to diagnose - say so, then stop. The first diagnostic was
         * already on the wire, so this is not a loss. */
        kcon_write("\nkexc: nested exception (vector ");
        kprintf("%u", vec);
        kcon_write(") during diagnostics - parking\n");
        __asm__ volatile ("cli");
        for (;;)
            __asm__ volatile ("hlt");
    }
    g_in_exc = 1;

    kprintf("\nkexc: CPU exception - %s (vector %u)\n",
            exc_names[vec], vec);
    kprintf("  err    %016llx\n", (unsigned long long)f->err);
    kprintf("  rip    %016llx  cs %04llx\n",
            (unsigned long long)f->rip, (unsigned long long)f->cs);
    kprintf("  rflags %016llx  ss %04llx\n",
            (unsigned long long)f->rflags, (unsigned long long)f->ss);
    kprintf("  rsp    %016llx\n", (unsigned long long)f->rsp);
    if (vec == 14) {
        kprintf("  cr2    %016llx  (faulting address)\n",
                (unsigned long long)kexc_read_cr2());
        kprintf("  pf     %s, %s, %s%s%s\n",
                (f->err & 1) ? "present" : "not-present",
                (f->err & 2) ? "write" : "read",
                (f->err & 4) ? "user" : "kernel",
                (f->err & 8) ? " reserved-bit" : "",
                (f->err & 16) ? " instruction-fetch" : "");
    }
    kprintf("kexc: parking - a physical power cycle returns the "
            "machine to the preloader\n");

    __asm__ volatile ("cli");
    for (;;)
        __asm__ volatile ("hlt");
}

/* On-demand dump of the loaded IDT copy (2026-12-17, v14): 256
 * entries, 8 per line, "vec: offset selector ist flags". The
 * firmware's STALE entries (vectors the kernel does not own: 0x21-
 * 0x1FF minus the ktick gate) are visible here - that is where the
 * real machine's IRQ0 tick arrives when the 8259's vector base is
 * left at the firmware's unreadable value (v13's minimal handoff
 * #PF'd into one of them: rip == cr2 == the stale gate's offset).
 * Read-only; the gate at 0x20 shows our ktick_stub. */
void kexc_idt_dump(void)
{
    for (int i = 0; i < 256; i++) {
        const kgate64_t *g = (const kgate64_t *)(uintptr_t)(idt_copy + i * 16);
        uint64_t off = (uint64_t)g->offset_low
                     | ((uint64_t)g->offset_mid << 16)
                     | ((uint64_t)g->offset_high << 32);

        if (i % 8 == 0)
            kprintf("idt: ");
        kprintf("%02x:%016llx %02x %02x %02x ", i,
                (unsigned long long)off, g->selector, g->ist, g->flags);
        if (i % 8 == 7)
            kprintf("\n");
    }
}