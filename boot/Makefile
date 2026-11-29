# kern36 UEFI loader -> $(O)/BOOTX64.EFI (PE32+ EFI application), objects in $(O)/boot/.
# Invoked by the top-level Makefile as `make -C boot O=<absolute build dir>`.
O ?= $(abspath ../build)
OBJDIR := $(O)/boot
TARGET := $(O)/BOOTX64.EFI

CC := clang
LD := lld-link

# -mno-stack-arg-probe: no __chkstk calls (Windows-target default for big frames; we have no CRT).
# -mgeneral-regs-only: firmware does not promise us anything about SSE state use.
CFLAGS := --target=x86_64-unknown-windows -std=gnu11 -ffreestanding -fshort-wchar \
          -mno-red-zone -fno-stack-protector -mno-stack-arg-probe -mgeneral-regs-only \
          -fno-asynchronous-unwind-tables -O2 -Wall -Wextra \
          -I. -I../include -MMD -MP
LDFLAGS := /subsystem:efi_application /entry:efi_main /nodefaultlib /machine:x64 \
           /dynamicbase /nxcompat

SRC_C := $(wildcard *.c)
SRC_S := $(wildcard *.S)
OBJ := $(patsubst %.c,$(OBJDIR)/%.o,$(SRC_C)) $(patsubst %.S,$(OBJDIR)/%.o,$(SRC_S))

.PHONY: all clean
all: $(TARGET)

$(OBJDIR)/%.o: %.c Makefile
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.S Makefile
	@mkdir -p $(OBJDIR)
	$(CC) --target=x86_64-unknown-windows -c $< -o $@

$(TARGET): $(OBJ)
	$(LD) $(LDFLAGS) /out:$@ $(OBJ)

clean:
	rm -rf $(OBJDIR) $(TARGET)

-include $(OBJ:.o=.d)
