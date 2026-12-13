# Velox OS - build
#
# Toolchain: clang + lld. Two targets, two modes:
#
#   velox.efi   the preloader (UEFI application: x86_64-unknown-uefi
#               target, Microsoft x64 ABI, linked with lld-link)
#   kernel.bin  the v1.0 kernel (flat binary at 0x400000: x86_64-elf
#               target, SysV ABI, linked with ld.lld --oformat=binary)
#
# The kernel shares exactly one header with the preloader -
# src/handoff.h, the handoff contract - and nothing else.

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
# SysV ABI, shares only src/handoff.h (-Isrc)
KCC     := clang -target x86_64-elf -ffreestanding -fno-stack-protector \
           -fno-pie -fno-pic -O2 -Wall -Wextra -std=c11 -g -MMD -MP -Isrc
KLD     := ld.lld-21

SRC := main.c string.c printf.c panic.c cpu.c mem.c kmalloc.c \
       time.c console.c txtcon.c gfx.c edid.c serial.c input.c shell.c traps.c mm.c xfer.c \
       pci.c ahci.c disk.c gpt.c fwio.c wipe.c format.c fat.c bootk.c
OBJ := $(SRC:.c=.o) stubs.o

KOBJ := kern/entry.o kern/main.o kern/kser.o

all: velox.efi kernel.bin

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

kernel.bin: $(KOBJ) kern/link.ld
	$(KLD) --oformat=binary -T kern/link.ld -nostdlib -e _start \
	       $(KOBJ) -o $@

clean:
	rm -f *.o *.d velox.efi kern/*.o kern/*.d kernel.bin

-include $(wildcard *.d)
-include $(wildcard kern/*.d)

.PHONY: all clean