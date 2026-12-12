# Velox OS - build
#
# Toolchain: clang (UEFI x86-64 target) + lld-link. No libc, no
# external dependencies. Sources live in src/, objects and the final
# image land in the project root.

CC      := clang
LD      := lld-link-21
VPATH   := src

CFLAGS  := -target x86_64-unknown-uefi -ffreestanding -fno-stack-protector \
           -O2 -Wall -Wextra -std=c11 -g -MMD -MP
CFLAGS  += $(EXTRA_CFLAGS)
ASFLAGS := $(filter-out -std=c11,$(CFLAGS))
LDFLAGS := /nologo /nodefaultlib /entry:efi_main \
           /subsystem:EFI_APPLICATION /out:velox.efi

SRC := main.c string.c printf.c panic.c cpu.c mem.c kmalloc.c \
       time.c console.c txtcon.c gfx.c edid.c serial.c input.c shell.c traps.c mm.c xfer.c \
       pci.c ahci.c disk.c fat.c
OBJ := $(SRC:.c=.o) stubs.o

all: velox.efi

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.S
	$(CC) $(ASFLAGS) -c $< -o $@

velox.efi: $(OBJ)
	$(LD) $(LDFLAGS) $(OBJ)

clean:
	rm -f *.o *.d velox.efi

-include $(wildcard *.d)

.PHONY: all clean