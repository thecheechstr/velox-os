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

/* drain the UART RX FIFO into the same ring, so a serial terminal can
 * type into the shell exactly like the keyboard */
static void serial_poll(void)
{
    for (;;) {
        int c = serial_getc();
        if (c < 0)
            break;
        UINT16 v = 0;
        if (c == '\r' || c == '\n')      v = KEY_ENTER;
        else if (c == 0x7F || c == 0x08) v = KEY_BS;
        else if (c == 0x09)              v = KEY_TAB;
        else if (c == 0x1B)              v = KEY_ESC;
        else if (c >= 0x20 && c < 0x7F)  v = (UINT16)c;
        if (v)
            push(v);
    }
}

void input_poll(void)
{
    EFI_INPUT_KEY k;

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
