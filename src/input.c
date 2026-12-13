/*
 * Velox OS - keyboard input.
 *
 * The UEFI ConIn protocol delivers EFI_INPUT_KEY {ScanCode, UnicodeChar}.
 * Printable characters arrive as UnicodeChar; control keys (backspace,
 * tab, enter) arrive as Unicode control characters; special keys
 * (arrows, home, end, delete, esc) arrive as UEFI SCAN_* codes, which
 * are NOT PS/2 scan codes. Keys are queued in a single-producer
 * (firmware event) / single-consumer (main loop) ring buffer, so no
 * key is ever lost to timing and no locking is required.
 *
 * UEFI scan code values per MdePkg Protocol/SimpleTextIn.h:
 *   UP 0x01 DOWN 0x02 RIGHT 0x03 LEFT 0x04 HOME 0x05 END 0x06
 *   INSERT 0x07 DELETE 0x08 PAGE_UP 0x09 PAGE_DOWN 0x0A
 *   F1..F10 0x0B..0x14, ESC 0x17
 */
#include "input.h"
#include "uefi.h"
#include "serial.h"
#include "time.h"

static inline void outb(UINT16 port, UINT8 val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "d"(port));
}

static inline UINT8 inb(UINT16 port)
{
    UINT8 val;
    __asm__ volatile ("inb %1, %0" : "=a"(val) : "d"(port));
    return val;
}

#define RING_SIZE 256
#define LOG_SIZE  8

static UINT16 ring[RING_SIZE];
static UINTN  head, tail;
static UINT64 drops;
static UINT16 last_scan, last_uni;

static UINT32 klog[LOG_SIZE];        /* (scan << 16) | unicode */
static UINTN  klog_head, klog_count;

static void klog_push(UINT16 scan, UINT16 uni)
{
    klog[klog_head] = ((UINT32)scan << 16) | uni;
    klog_head = (klog_head + 1) & (LOG_SIZE - 1);
    if (klog_count < LOG_SIZE)
        klog_count++;
}

/* newest first */
UINTN input_keylog(UINTN max, UINT32 *out)
{
    UINTN n = klog_count < max ? klog_count : max;

    for (UINTN i = 0; i < n; i++) {
        UINTN idx = (klog_head + LOG_SIZE - 1 - i) & (LOG_SIZE - 1);
        out[i] = klog[idx];
    }
    return n;
}

static void push(UINT16 v)
{
    UINTN nh = (head + 1) & (RING_SIZE - 1);

    if (nh == tail) {          /* full: drop the new key, count it */
        drops++;
        return;
    }
    ring[head] = v;
    head = nh;
}

/* A serial terminal sends arrows/home/end as escape sequences
 * (ESC [ A, or ESC O A in application cursor mode), not as UEFI scan
 * codes, so they must be assembled here. The ESC is HELD (nothing is
 * pushed) until the next byte resolves it: a real UART delivers the
 * sequence's bytes ~87 us apart at 115200, but the shell's own output
 * can delay the next poll past that, so a sequence may arrive split
 * across batches - holding keeps the whole thing intact. If no
 * continuation byte shows up within ESC_FLUSH_US the ESC was pressed
 * by itself and is delivered as KEY_ESC (clears the line). An unknown
 * sequence is a no-op: nothing was ever pushed, so nothing to retract. */
#define ESC_FLUSH_US 10000

static int    esc_state;     /* 0 none, 1 ESC, 2 ESC [, 3 ESC O */
static UINT64 esc_t0;        /* time_us() when the ESC arrived   */

static int seq_key(int c)    /* map a sequence final byte, -1 = none */
{
    switch (c) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    default:  return -1;
    }
}

/* feed one byte to the sequence machine; 1 = consumed, 0 = the ESC
 * was lone (caller pushes KEY_ESC, then processes c as a fresh byte) */
static int seq_feed(int c)
{
    int v;

    if (esc_state == 1) {
        if (c == '[') { esc_state = 2; return 1; }
        if (c == 'O') { esc_state = 3; return 1; }
        return 0;                     /* lone ESC: caller delivers it */
    }
    if (esc_state == 2) {
        if (c >= 0x40 && c <= 0x7E) { /* CSI final byte */
            v = seq_key(c);
            if (v >= 0)
                push((UINT16)v);
            esc_state = 0;
            return 1;
        }
        if (c >= 0x20 && c <= 0x3F)
            return 1;                 /* parameter/intermediate byte */
        esc_state = 0;
        return 1;                     /* junk: swallow the sequence */
    }
    /* esc_state == 3: ESC O takes exactly one final byte (SS3) */
    v = seq_key(c);
    if (v >= 0)
        push((UINT16)v);
    esc_state = 0;
    return 1;
}

/* drain the UART RX FIFO into the same ring, so a serial terminal can
 * type into the shell exactly like the keyboard */
static void serial_poll(void)
{
    serial_tx_revive();          /* TX mute is self-healing, not final */
    for (;;) {
        int c = serial_getc();
        if (c < 0)
            break;
        if (esc_state && seq_feed(c))
            continue;
        if (esc_state) {              /* lone ESC: deliver, then this byte */
            esc_state = 0;
            push(KEY_ESC);
        }
        if (c == 0x1B) {
            esc_state = 1;
            esc_t0 = time_us();
            continue;
        }
        UINT16 v = 0;
        if (c == '\r' || c == '\n')      v = KEY_ENTER;
        else if (c == 0x7F || c == 0x08) v = KEY_BS;
        else if (c == 0x09)              v = KEY_TAB;
        else if (c >= 0x20 && c < 0x7F)  v = (UINT16)c;
        if (v)
            push(v);
    }
    /* flush a held ESC that nothing followed (a real lone press);
     * a stalled partial sequence is dropped */
    if (esc_state && time_us() - esc_t0 > ESC_FLUSH_US) {
        if (esc_state == 1)
            push(KEY_ESC);
        esc_state = 0;
    }
}

void input_poll(void)
{
    EFI_INPUT_KEY k;

    /* Any pending PIT tick must never land inside firmware code: the
     * PIT counter runs (traps_init programmed it) and OVMF's ConIn
     * re-enables interrupts, so a tick can arrive mid-ReadKeyStroke and
     * corrupt firmware state (observed under QEMU/OVMF: a wild-pointer
     * #PF - rip in low VGA memory, cr2 a top-of-space sign-extended
     * value - seconds to a minute into an otherwise idle shell). cli
     * alone does not hold the tick out: the firmware's own sti
     * overrides it. Masking at the PIC does. The mask in effect is
     * saved first and restored after the loop - except that IRQ0 stays
     * masked on the way out: this build runs interrupt-free (no ICW
     * re-init, no sti - see main.c), time.c falls back to the TSC when
     * ticks stay zero, and a restored-unmasked IRQ0 lets the latched
     * tick fire the instant the mask lifts - into whatever the PIC's
     * vector base happens to be. OVMF on q35 never sets it (it uses
     * the APIC), so the tick then arrives as vector 0 and panics
     * (#DE) - a race that killed roughly one boot in five under QEMU,
     * right after the banner. Forcing IRQ0 masked removes the whole
     * tick class; every other IRQ bit is restored as found. */
    UINT8 imr_saved = inb(0x21);
    outb(0x21, 0xFF);

    while (gST->ConIn->ReadKeyStroke(gST->ConIn, &k) == EFI_SUCCESS) {
        UINT16 v = 0;

        last_scan = k.ScanCode;
        last_uni  = k.UnicodeChar;
        klog_push(k.ScanCode, k.UnicodeChar);

        /* printable characters and control characters arrive via
         * UnicodeChar; special keys via the UEFI scan codes */
        if (k.UnicodeChar) {
            switch (k.UnicodeChar) {
            case 0x08: v = KEY_BS;    break;
            case 0x09: v = KEY_TAB;   break;
            case 0x0D: v = KEY_ENTER; break;
            case 0x1B: v = KEY_ESC;   break;
            default:
                if (k.UnicodeChar >= 0x20 && k.UnicodeChar < 0x7F)
                    v = (UINT16)k.UnicodeChar;
                break;
            }
        }
        if (!v) {
            switch (k.ScanCode) {
            case 0x01: v = KEY_UP;    break;
            case 0x02: v = KEY_DOWN;  break;
            case 0x03: v = KEY_RIGHT; break;
            case 0x04: v = KEY_LEFT;  break;
            case 0x05: v = KEY_HOME;  break;
            case 0x06: v = KEY_END;   break;
            case 0x08: v = KEY_DEL;   break;
            case 0x17: v = KEY_ESC;   break;
            default:   break;         /* unhandled: ignore */
            }
        }
        if (v)
            push(v);
    }

    outb(0x21, imr_saved | 0xFE);   /* restore, IRQ0 stays masked      */

    serial_poll();
}

int input_get(void)
{
    UINT16 v;

    if (tail == head)
        return -1;
    v = ring[tail];
    tail = (tail + 1) & (RING_SIZE - 1);
    return v;
}

UINT64 input_drops(void)    { return drops; }
UINT16 input_last_scan(void){ return last_scan; }
UINT16 input_last_uni(void) { return last_uni; }
