# Velox OS - build
#
# Toolchain: clang + lld. Two targets, two modes:
#
#   velox.efi   the preloader (UEFI application: x86_64-unknown-uefi
#               target, Microsoft x64 ABI, linked with lld-link)
#   kernel.bin  the v1.0 kernel (flat binary at 0x400000: x86_64-elf
#               target, SysV ABI, linked with ld.lld --oformat=binary)
#
# The kernel shares exactly two headers with the preloader -
# src/handoff.h (the handoff contract) and src/font.h (the generated
# 8x16 bitmap font, pure data) - and nothing else.

CC      := clang
LD      := lld-link-21
VPATH   := src

CFLAGS  := -target x86_64-unknown-uefi -ffreestanding -fno-stack-protector \
           -O2 -Wall -Wextra -std=c11 -g -MMD -MP
CFLAGS  += $(EXTRA_CFLAGS)
ASFLAGS := $(filter-out -std=c11,$(CFLAGS))
LDFLAGS := /nologo /nodefaultlib /entry:efi_main \
           /subsystem:EFI_APPLICATION /out:velox.efi

# v1.0 kernel: freestanding, no PIE/PIC (it runs where it is linked),
# SysV ABI, shares only src/handoff.h + src/font.h (-Isrc)
KCC     := clang -target x86_64-elf -ffreestanding -fno-stack-protector \
           -fno-pie -fno-pic -O2 -Wall -Wextra -std=c11 -g -MMD -MP -Isrc
KLD     := ld.lld-21

SRC := main.c string.c printf.c panic.c cpu.c mem.c kmalloc.c \
       time.c console.c txtcon.c gfx.c edid.c serial.c input.c shell.c traps.c mm.c xfer.c \
       pci.c ahci.c disk.c gpt.c fwio.c wipe.c format.c fat.c bootk.c
OBJ := $(SRC:.c=.o) stubs.o

KOBJ := kern/entry.o kern/main.o kern/kser.o kern/kcon.o kern/kprintf.o \
        kern/kgfx.o kern/kpmm.o kern/kmmu.o kern/kpci.o kern/kshell.o \
        kern/ktime.o kern/kakhi.o kern/kgpt.o kern/kehci.o kern/khid.o \
        kern/kexc.o kern/kexcasm.o kern/ktick.o

all: velox.efi kernel.bin kernel.elf

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.S
	$(CC) $(ASFLAGS) -c $< -o $@

velox.efi: $(OBJ)
	$(LD) $(LDFLAGS) $(OBJ)

# explicit rules, not patterns: the generic %.o rules above carry the
# UEFI target and must never touch the kernel objects
kern/entry.o: kern/entry.S
	$(KCC) -c $< -o $@

kern/main.o: kern/main.c
	$(KCC) -c $< -o $@

kern/kser.o: kern/kser.c
	$(KCC) -c $< -o $@

kern/kcon.o: kern/kcon.c
	$(KCC) -c $< -o $@

kern/kprintf.o: kern/kprintf.c
	$(KCC) -c $< -o $@

kern/kgfx.o: kern/kgfx.c
	$(KCC) -c $< -o $@

kern/kpmm.o: kern/kpmm.c
	$(KCC) -c $< -o $@

kern/kmmu.o: kern/kmmu.c
	$(KCC) -c $< -o $@

kern/kpci.o: kern/kpci.c
	$(KCC) -c $< -o $@

kern/kshell.o: kern/kshell.c
	$(KCC) -c $< -o $@

kern/ktime.o: kern/ktime.c
	$(KCC) -c $< -o $@

kern/kakhi.o: kern/kakhi.c
	$(KCC) -c $< -o $@

kern/kgpt.o: kern/kgpt.c
	$(KCC) -c $< -o $@

kern/kehci.o: kern/kehci.c
	$(KCC) -c $< -o $@

kern/khid.o: kern/khid.c
	$(KCC) -c $< -o $@

kern/kexc.o: kern/kexc.c
	$(KCC) -c $< -o $@

kern/kexcasm.o: kern/kexcasm.S
	$(KCC) -c $< -o $@

kern/ktick.o: kern/ktick.c
	$(KCC) -c $< -o $@

kernel.bin: $(KOBJ) kern/link.ld
	$(KLD) --oformat=binary -T kern/link.ld -nostdlib -e _start \
	       $(KOBJ) -o $@

# ELF twin of kernel.bin: same objects and link script, but symbols
# and debug info survive - for offline symbolisation of a RIP printed
# by kexc (llvm-addr2line -e kernel.elf <rip>). Not booted; the flat
# binary remains the delivery artifact.
kernel.elf: $(KOBJ) kern/link.ld
	$(KLD) -T kern/link.ld -nostdlib -e _start $(KOBJ) -o $@

clean:
	rm -f *.o *.d velox.efi kern/*.o kern/*.d kernel.bin kernel.elf

-include $(wildcard *.d)
-include $(wildcard kern/*.d)

.PHONY: all clean