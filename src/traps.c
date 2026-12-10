/*
 * Velox OS - trap layer: owns the IDT and GDT, diagnoses exceptions and
 * drives timekeeping from the 8254 PIT.
 *
 * Design (v0.3):
 *
 * - The firmware's IDT and GDT are copied verbatim into our own memory
 *   (sidt/sgdt) and we load our copies. The descriptors are identical,
 *   so every selector the firmware uses stays valid; we simply own the
 *   tables and can extend them later (TSS/IST) without disturbing it.
 *
 * - Vectors 0..31 (CPU exceptions) are overlaid with diagnostic stubs
 *   that print the full machine state and panic, instead of letting the
 *   CPU triple-fault into silence.
 *
 * - Vector 0x20 (IRQ0) is Velox's tick clock: the PIT is programmed
 *   for ~1000 Hz and every tick timestamps the TSC, giving an exact
 *   coarse clock; the TSC fills in the sub-millisecond fraction (see
 *   time.c). A firmware handler at 0x20, if any, is detected but
 *   bypassed - Velox owns the vector and the counter outright.
 *
 * Why bypass rather than chain: chaining left the firmware's handler
 * running under our IDT/GDT/PIT ownership, and the firmware handler
 * was observed to fault (spurious #GP in firmware code) after minutes
 * of idling. Firmware timer services are not needed at runtime (v0.1
 * ran the whole OS with no interrupts at all), so owning 0x20 and the
 * PIT outright is simpler and more reliable.
 */
#include "traps.h"
#include "console.h"
#include "printf.h"
#include "panic.h"
#include "string.h"
#include "mm.h"

/* ---- port I/O ---- */
static inline void outb(UINT16 port, UINT8 val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "d"(port));
}

/* ---- firmware table snapshots (owned by us once traps_init returns) -- */
static UINT8 idt_copy[4096] __attribute__((aligned(16)));
static UINT8 gdt_copy[8192] __attribute__((aligned(16)));

typedef struct {
    UINT16 limit;
    UINT64 base;
} __attribute__((packed)) desc_ptr_t;

/* x86-64 interrupt/trap gate, 16 bytes */
typedef struct {
    UINT16 offset_low;     /* 0x0 */
    UINT16 selector;       /* 0x2 */
    UINT8  ist;            /* 0x4: bits 0-2 IST, upper bits reserved */
    UINT8  flags;          /* 0x5: type[3:0] | 0[4] | DPL[6:5] | P[7] */
    UINT16 offset_mid;     /* 0x6 */
    UINT32 offset_high;    /* 0x8 */
    UINT32 reserved;       /* 0xC */
} __attribute__((packed)) gate64_t;

#define GATE_INT  0x0E     /* 64-bit interrupt gate type nibble */
#define GATE_P    0x80     /* present */

/* ---- state ---- */
static int      active;
static int      fw_irq0;          /* firmware had a handler at 0x20 */
static int      fw_vectors;       /* firmware exception gates found */
static volatile UINT64 ticks;
static volatile UINT64 tick_tsc;
static UINT64   tsc_base;
static int      g_in_exc;         /* reentrancy guard */

/* read/written by stubs.S - must stay external symbols */
__attribute__((used)) UINT64 g_irq0_sp;
__attribute__((used)) UINT64 g_chain_irq0;

/* ---- exception stub table (defined in stubs.S) ---- */
#define VELOX_EXC(v) extern void traps_exc_##v(void);
VELOX_EXC(0)  VELOX_EXC(1)  VELOX_EXC(2)  VELOX_EXC(3)
VELOX_EXC(4)  VELOX_EXC(5)  VELOX_EXC(6)  VELOX_EXC(7)
VELOX_EXC(8)  VELOX_EXC(9)  VELOX_EXC(10) VELOX_EXC(11)
VELOX_EXC(12) VELOX_EXC(13) VELOX_EXC(14) VELOX_EXC(15)
VELOX_EXC(16) VELOX_EXC(17) VELOX_EXC(18) VELOX_EXC(19)
VELOX_EXC(20) VELOX_EXC(21) VELOX_EXC(22) VELOX_EXC(23)
VELOX_EXC(24) VELOX_EXC(25) VELOX_EXC(26) VELOX_EXC(27)
VELOX_EXC(28) VELOX_EXC(29) VELOX_EXC(30) VELOX_EXC(31)
#undef VELOX_EXC

static void (*const exc_stubs[32])(void) = {
    traps_exc_0,  traps_exc_1,  traps_exc_2,  traps_exc_3,
    traps_exc_4,  traps_exc_5,  traps_exc_6,  traps_exc_7,
    traps_exc_8,  traps_exc_9,  traps_exc_10, traps_exc_11,
    traps_exc_12, traps_exc_13, traps_exc_14, traps_exc_15,
    traps_exc_16, traps_exc_17, traps_exc_18, traps_exc_19,
    traps_exc_20, traps_exc_21, traps_exc_22, traps_exc_23,
    traps_exc_24, traps_exc_25, traps_exc_26, traps_exc_27,
    traps_exc_28, traps_exc_29, traps_exc_30, traps_exc_31,
};

/* ---- CPU helpers ---- */
static UINT16 read_cs(void)
{
    UINT16 cs;
    __asm__ volatile ("mov %%cs, %0" : "=r" (cs));
    return cs;
}

static UINT64 read_cr2(void)
{
    UINT64 v;
    __asm__ volatile ("mov %%cr2, %0" : "=r" (v));
    return v;
}

static void lidt_load(const desc_ptr_t *p)
{
    __asm__ volatile ("lidt (%0)" :: "r" (p) : "memory");
}

static void lgdt_load(const desc_ptr_t *p)
{
    __asm__ volatile ("lgdt (%0)" :: "r" (p) : "memory");
}

static void set_gate(gate64_t *g, const void *handler, int dpl)
{
    UINT64 h = (UINT64)handler;

    g->offset_low  = (UINT16)(h & 0xFFFF);
    g->selector    = read_cs();
    g->ist         = 0;
    g->flags       = (UINT8)(GATE_P | GATE_INT | (dpl << 5));
    g->offset_mid  = (UINT16)((h >> 16) & 0xFFFF);
    g->offset_high = (UINT32)((h >> 32) & 0xFFFFFFFF);
    g->reserved    = 0;
}

/* ------------------------------------------------------------------ */
/* exception diagnostics                                               */
/* ------------------------------------------------------------------ */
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

void traps_exc_c(exc_frame_t *f)
{
    const char *name;
    UINT32      vec = (UINT32)(f->vec & 31);

    if (g_in_exc) {
        /* nested fault (or a fault inside the fault handler): nothing
         * left to diagnose - but say so before parking. The last words
         * must never depend on memory we cannot trust, so print only
         * register values, then stop the machine. */
        cprintf_attr(ATTR_ERR,
            "\n  nested exception (vector %u) during diagnostics - parking\n",
            vec);
        __asm__ volatile ("cli");
        for (;;)
            __asm__ volatile ("hlt");
    }
    g_in_exc = 1;

    name = exc_names[vec];

    cprintf_attr(ATTR_ERR, "\n  vector %2u  %s\n", vec, name);
    cprintf_attr(ATTR_ERR, "  err  %016llx   rip  %016llx\n",
                 (unsigned long long)f->err, (unsigned long long)f->rip);
    {
        /* raw bytes at the faulting RIP: proves what the CPU actually
         * saw there (catches frame-layout bugs and loader surprises) -
         * but only when the RIP resolves: a wild pointer (#GP from a
         * bad call, rip = deadbeef...) would fault the dump itself and
         * park the machine nested, losing the whole diagnostic */
        const UINT8 *p = (const UINT8 *)(UINTN)f->rip;
        cprintf_attr(ATTR_ERR, "  code ");
        if (mm_va_readable((UINT64)(UINTN)f->rip - 16) &&
            mm_va_readable((UINT64)(UINTN)f->rip + 11)) {
            for (int i = -16; i < 12; i++)
                cprintf("%02x ", (UINT32)p[i]);
        } else {
            cprintf("<rip not mapped> ");
        }
        cprintf("\n");
        /* stack words at RSP: tells us whose context we faulted in */
        {
            const UINT64 *sp = (const UINT64 *)(UINTN)f->rsp;
            cprintf_attr(ATTR_ERR, "  stack ");
            if (mm_va_readable((UINT64)(UINTN)f->rsp) &&
                mm_va_readable((UINT64)(UINTN)f->rsp + 47)) {
                for (int i = 0; i < 6; i++)
                    cprintf("%016llx ", (unsigned long long)sp[i]);
            } else {
                cprintf("<rsp not mapped>");
            }
            cprintf("\n");
        }
    }
    cprintf_attr(ATTR_ERR, "  cs %04llx  rflags %016llx  ss %04llx\n",
                 (unsigned long long)f->cs, (unsigned long long)f->rflags,
                 (unsigned long long)f->ss);
    cprintf_attr(ATTR_ERR, "  rsp  %016llx   ticks %llu\n",
                 (unsigned long long)f->rsp, (unsigned long long)ticks);
    if (vec == 14) {
        cprintf_attr(ATTR_ERR, "  cr2  %016llx   (faulting address)\n",
                     (unsigned long long)read_cr2());
        cprintf_attr(ATTR_ERR, "  pf   %s, %s, %s%s%s\n",
                     (f->err & 1) ? "present" : "not-present",
                     (f->err & 2) ? "write" : "read",
                     (f->err & 4) ? "user" : "kernel",
                     (f->err & 8) ? " reserved-bit" : "",
                     (f->err & 16) ? " instruction-fetch" : "");
    }

    panic("CPU exception %s, vector %u - see diagnostics above", name, vec);
}

/* ------------------------------------------------------------------ */
/* IRQ0 handler                                                        */
/* ------------------------------------------------------------------ */
void traps_irq0_c(void)
{
    tick_tsc = velox_rdtsc();   /* timestamp before anything else */
    ticks++;
    outb(0x20, 0x20);           /* EOI to the master 8259A */
}

/* ------------------------------------------------------------------ */
/* init                                                                */
/* ------------------------------------------------------------------ */
void traps_init(void)
{
    desc_ptr_t idt_p, gdt_p;
    desc_ptr_t new_idt, new_gdt;

    __asm__ volatile ("sidt (%0)" :: "r" (&idt_p) : "memory");
    __asm__ volatile ("sgdt (%0)" :: "r" (&gdt_p) : "memory");

    if ((UINT64)gdt_p.limit + 1 > sizeof(gdt_copy))
        panic("traps: firmware GDT too large (%u bytes)",
              (UINT32)(gdt_p.limit + 1));

    /* The firmware IDT need not be the full 256-gate table: some
     * firmware install only 128 gates (limit 2047). Copy only the bytes
     * the firmware actually provides and zero the remainder of our
     * buffer, so vectors the firmware never installed become null gates
     * in the table we load instead of us reading past the firmware's
     * copy. Velox's own table is still the full 256 gates below. */
    {
        UINT64 idt_bytes = (UINT64)idt_p.limit + 1;

        if (idt_bytes > sizeof(idt_copy))
            idt_bytes = sizeof(idt_copy);
        velox_memcpy(idt_copy, (const void *)idt_p.base, idt_bytes);
        if (idt_bytes < sizeof(idt_copy))
            velox_memset(idt_copy + idt_bytes, 0,
                         sizeof(idt_copy) - idt_bytes);
    }
    velox_memcpy(gdt_copy, (const void *)gdt_p.base, gdt_p.limit + 1);

    /* count the firmware exception gates we are taking over */
    for (int i = 0; i < 32; i++) {
        const gate64_t *g = (const gate64_t *)&idt_copy[i * 16];
        if (g->flags & GATE_P)
            fw_vectors++;
    }

    /* Detect - but do not chain - a firmware handler at 0x20. Velox
     * owns the vector outright: firmware timer services are not needed
     * at runtime (v0.1 proved the OS runs with no interrupts at all),
     * and chaining left the firmware's handler running under our
     * IDT/GDT/PIT ownership, after which it eventually faulted (a
     * spurious #GP in firmware code after minutes of idling, observed
     * repeatedly). Bypassing it is the reliable choice; the PIT is
     * reprogrammed below so the tick rate is ours, not the
     * firmware's. */
    {
        const gate64_t *g = (const gate64_t *)&idt_copy[0x20 * 16];
        if (g->flags & GATE_P)
            fw_irq0 = 1;
    }

    /* load our GDT copy: the descriptors are identical, so every
     * selector the firmware uses remains valid */
    new_gdt.limit = gdt_p.limit;
    new_gdt.base  = (UINT64)gdt_copy;
    lgdt_load(&new_gdt);

    /* overlay our gates: exceptions at DPL 3 (so a future user mode
     * could fault into us), IRQ0 at DPL 0 */
    for (int i = 0; i < 32; i++)
        set_gate((gate64_t *)&idt_copy[i * 16], exc_stubs[i], 3);
    set_gate((gate64_t *)&idt_copy[0x20 * 16], traps_irq0_stub, 0);

    new_idt.limit = 4095;
    new_idt.base  = (UINT64)idt_copy;
    lidt_load(&new_idt);

    /* Program the PIT: channel 0, lo/hi, square wave (mode 3), binary,
     * divisor 1193 -> 1193182.5 / 1193 = 1000.15 Hz. Velox owns both
     * the vector and the counter (the firmware handler is bypassed),
     * so nothing overrides the divisor and we finally get the rate we
     * asked for. On machines where IRQ0 is masked or absent, ticks stay
     * zero and time.c falls back to the pure TSC clock. */
    outb(0x43, 0x36);
    outb(0x40, 0xA9);           /* 1193 low byte */
    outb(0x40, 0x04);           /* 1193 high byte */

    /* NOTE: we deliberately do NOT unmask IRQ0 on the master 8259A
     * here. Under OVMF the PIC arrives with IRQ0 masked (IMR 0xff),
     * and unmasking it at this point was observed to deliver a
     * spurious vector-0 exception mid-init. Velox therefore reports
     * the mask state (`traps` prints IMR and a live tick check) and
     * degrades gracefully to the TSC clock when ticks are silent;
     * fixing the handoff mask is on the v0.4 list. */

    /* With the vector and the counter both ours, the tick rate is the
     * divisor's doing, not a measurement: 1193182.5 / 1193 = 1000.15 Hz
     * plus/minus the PIT crystal's tolerance (~0.01% on real hardware,
     * exact under emulation). time.c uses the exact tick period; no
     * reference-clock measurement is needed. If IRQ0 is masked or
     * absent, ticks stay zero and time.c falls back to the TSC clock. */

    tsc_base = velox_rdtsc();
    tick_tsc = tsc_base;
    active   = 1;
}

/* ---- accessors ---- */
int     traps_active(void)       { return active; }
UINT64  traps_ticks(void)        { return ticks; }
UINT64  traps_tick_tsc(void)     { return tick_tsc; }
UINT64  traps_tsc_base(void)     { return tsc_base; }
int     traps_irq0_fw_present(void) { return fw_irq0; }
int     traps_fw_vectors(void)   { return fw_vectors; }