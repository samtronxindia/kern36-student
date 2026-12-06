# kern36 - top-level build.  `make` builds everything, `make run` boots it in QEMU.
# Use O=<dir> for a private build directory (agents working in parallel MUST do this).
# kern36's makefiles need GNU make 4 or newer. macOS ships 3.81, which chooses between
# pattern rules differently and builds some files with the wrong flags.
ifeq ($(filter 4.% 5.% 6.%,$(MAKE_VERSION)),)
$(error kern36 needs GNU make 4 or newer, this is $(MAKE_VERSION). On macOS: brew install make, \
then put it first on PATH: export PATH="$$(brew --prefix make)/libexec/gnubin:$$PATH")
endif
O ?= build

# Cross-compilation: the kernel and bootloader-independent parts need a compiler and linker
# that produce x86_64 code. CROSS is the target-triple prefix of a cross toolchain
# (CC=$(CROSS)gcc, LD=$(CROSS)ld): empty on an x86_64 host (the usual case), autodetected as
# x86_64-linux-gnu- otherwise (Debian/Ubuntu arm64 package `gcc-x86-64-linux-gnu`); override
# on the command line for a different toolchain, e.g. CROSS=x86_64-elf- for the Homebrew tap
# used on macOS (docs/BUILDING.md). `user/Makefile` applies the same rule to user programs;
# the bootloader (boot/Makefile) already cross-compiles unconditionally with clang. Host
# tools (fs/k36fs/tools, tools/pkg, labs/tools) always use the host compiler: they run on
# the build machine, not inside kern36, so CROSS is not exported to them.
HOSTARCH := $(shell uname -m)
HOSTOS := $(shell uname -s)
ifeq ($(HOSTOS),Darwin)
# macOS (Apple Silicon or Intel): Apple's own compiler cannot produce ELF, use Homebrew's.
CROSS ?= x86_64-elf-
else ifeq ($(HOSTARCH),x86_64)
CROSS ?=
else
CROSS ?= x86_64-linux-gnu-
endif
export CROSS
CC := $(CROSS)gcc
LD := $(CROSS)ld

KCFLAGS := -std=gnu11 -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
           -mno-red-zone -mcmodel=kernel -mgeneral-regs-only -fno-omit-frame-pointer \
           -fno-asynchronous-unwind-tables -Wall -Wextra -O2 -g \
           -Iinclude -Ikernel/include -Ifs/k36fs -DKFS_KERNEL -MMD -MP
KASFLAGS := -Iinclude -Ikernel/include -g -MMD -MP

# fs/k36fs/*.c is the portable filesystem library (tools/ and tests/ below it are host-only)
KSRC_C := $(shell find kernel -path kernel/tests -prune -o -name '*.c' -print | sort) $(sort $(wildcard fs/k36fs/*.c))
KSRC_S := $(shell find kernel -path kernel/tests -prune -o -name '*.S' -print | sort)
KOBJ   := $(patsubst %.c,$(O)/%.o,$(KSRC_C)) $(patsubst %.S,$(O)/%.o,$(KSRC_S))

KERNEL := $(O)/kernel.elf
LOADER := $(O)/BOOTX64.EFI
IMG    := $(O)/disk.img

# UEFI firmware for QEMU: the Ubuntu `ovmf` package, or the copies shipped with Homebrew's
# qemu on macOS (/opt/homebrew on Apple Silicon, /usr/local on Intel). Override either on
# the command line if yours is somewhere else.
OVMF_CODE ?= $(firstword $(wildcard /usr/share/OVMF/OVMF_CODE_4M.fd \
    /opt/homebrew/share/qemu/edk2-x86_64-code.fd /usr/local/share/qemu/edk2-x86_64-code.fd) \
    /usr/share/OVMF/OVMF_CODE_4M.fd)
OVMF_VARS ?= $(firstword $(wildcard /usr/share/OVMF/OVMF_VARS_4M.fd \
    /opt/homebrew/share/qemu/edk2-i386-vars.fd /usr/local/share/qemu/edk2-i386-vars.fd) \
    /usr/share/OVMF/OVMF_VARS_4M.fd)
QEMU_MEM  ?= 512M
QEMU_FLAGS := -machine q35 -cpu qemu64,+x2apic,+rdrand -m $(QEMU_MEM) \
    -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
    -drive if=pflash,format=raw,file=$(O)/OVMF_VARS.fd \
    -drive format=raw,file=$(IMG) -net none -no-reboot
# Second disk with a K36FS volume, attached if $(O)/k36fs.img exists (`make fsimage`).
# DISK_BUS=ahci (default, like UTM) or nvme (like the laptop).
DISK_BUS ?= ahci
FSIMG := $(O)/k36fs.img
FSIMG_MB ?= 64
ifeq ($(DISK_BUS),nvme)
FS_DRIVE = -drive if=none,id=k36fs,format=raw,file=$(FSIMG) -device nvme,drive=k36fs,serial=k360
else
FS_DRIVE = -drive format=raw,file=$(FSIMG)
endif
FS_FLAGS = $$(test -f $(FSIMG) && echo "$(FS_DRIVE)")

# The home disk: a second K36FS volume (label k36-home) mounted on /home by /sbin/mounthome.
# It is made ONCE and never rebuilt, so the files users create in their home directories
# inside kern36 survive `make fsimage`, a new kernel and `make clean`. It lives in the source
# folder, not in $(O), for exactly that reason. Only the interactive targets (run, run-term,
# debug) attach it; tests and graders boot without it and get a clean /home every time.
# HOME_DISK=0 runs without it. To start over with an empty home: delete home.img.
HOME_DISK ?= 1
HOME_IMG ?= home.img
HOME_MB ?= 64
ifeq ($(HOME_DISK),1)
HOME_DEP := $(HOME_IMG)
HOME_FLAGS = -drive format=raw,file=$(HOME_IMG)
else
HOME_DEP :=
HOME_FLAGS =
endif
# (this rule stands before `all` in the file; the default goal stays `all`)
.DEFAULT_GOAL := all
$(HOME_IMG): | hosttools
	@echo "(making the home disk $(HOME_IMG), $(HOME_MB) MiB: files in /home inside kern36 are kept on it)"
	@rm -rf $(O)/home-stage && mkdir -p $(O)/home-stage
	@if [ -d rootfs/home ]; then cp -a rootfs/home/. $(O)/home-stage/; fi
	@printf '%s\n' '/student/...  1000 1000' '/student  1000 1000 0750' > $(O)/home-stage/.k36fs-owners
	@truncate -s $(HOME_MB)M $(HOME_IMG).tmp
	@$(O)/host/mkfs.k36fs -q -L k36-home -d $(O)/home-stage $(HOME_IMG).tmp
	@$(O)/host/fsck.k36fs $(HOME_IMG).tmp >/dev/null
	@mv $(HOME_IMG).tmp $(HOME_IMG)

.PHONY: all kernel loader image run run-headless clean
all: image
kernel: $(KERNEL)
loader: $(LOADER)
image: $(IMG)

$(O)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -c $< -o $@
$(O)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(KASFLAGS) -c $< -o $@

$(KERNEL): $(KOBJ) kernel/linker.ld
	$(LD) -n -static -z max-page-size=0x1000 -z noexecstack -T kernel/linker.ld -o $@ $(KOBJ)

# boot/Makefile (owned by the bootloader) must produce $(O)/BOOTX64.EFI given O=<abs dir>.
$(LOADER): FORCE
	@mkdir -p $(O)
	$(MAKE) -C boot O=$(abspath $(O))

# 64 MiB FAT32 EFI System Partition image (superfloppy, no partition table: fine for
# QEMU/OVMF; tools/mkusb.sh makes a GPT image for real hardware).
# CMDLINE="init=/bin/sh quiet" puts a kernel command line in \kern36.cfg on the boot disk.
CMDLINE ?=
$(IMG): $(KERNEL) $(LOADER) FORCE
	rm -f $@ && truncate -s 64M $@
	mformat -i $@ -F -v KERN36 ::
	mmd -i $@ ::/EFI ::/EFI/BOOT
	mcopy -i $@ $(LOADER) ::/EFI/BOOT/BOOTX64.EFI
	mcopy -i $@ $(KERNEL) ::/kernel.elf
	@if [ -n "$(CMDLINE)" ]; then printf '%s\n' "$(CMDLINE)" > $(O)/kern36.cfg && mcopy -i $@ $(O)/kern36.cfg ::/kern36.cfg; fi

$(O)/OVMF_VARS.fd:
	@mkdir -p $(O)
	cp $(OVMF_VARS) $@

# `make run` (and friends) rebuild the root disk first when it is missing or older than a
# user program, lab file or rootfs file, so an edited program is always the one that runs.
# Rebuilding resets files created inside kern36; FSAUTO=0 turns this off.
FSAUTO ?= 1
.PHONY: fsimage-auto
fsimage-auto:
ifeq ($(FSAUTO),1)
	@if [ ! -f $(FSIMG) ] || [ -n "$$(find user rootfs -type f -newer $(FSIMG) -print -quit 2>/dev/null)" ]; then \
	    echo "(root disk missing or older than the sources: running make fsimage; files created inside kern36 are reset, installed packages are kept)"; \
	    $(MAKE) --no-print-directory fsimage O=$(O); fi
endif

run: fsimage-auto $(IMG) $(O)/OVMF_VARS.fd $(HOME_DEP)
	qemu-system-x86_64 $(QEMU_FLAGS) $(FS_FLAGS) $(HOME_FLAGS) -serial stdio $(QEMU_EXTRA)

# No display; serial -> $(O)/serial.log; QEMU monitor on a unix socket for screendumps
# and sendkey. Kill with `timeout` (e.g. `timeout 20 make run-headless O=...`).
run-headless: fsimage-auto $(IMG) $(O)/OVMF_VARS.fd
	qemu-system-x86_64 $(QEMU_FLAGS) $(FS_FLAGS) -display none -serial file:$(O)/serial.log \
	    -debugcon file:$(O)/debugcon.log -monitor unix:$(O)/monitor.sock,server,nowait $(QEMU_EXTRA)

# Host tools (mkfs.k36fs, fsck.k36fs, tests) are built by fs/k36fs/tools/Makefile into
# $(O)/host/. `make fsimage` creates a fresh K36FS volume populated from rootfs/.
.PHONY: hosttools fsimage fstest
hosttools:
	$(MAKE) -C fs/k36fs/tools O=$(abspath $(O))
# User programs: user/Makefile (owned by userland) builds everything and installs the files
# that belong on the root filesystem into $(O)/user-root/ (bin/, sbin/, etc/ ...).
# The root filesystem image is staged from: rootfs/ + $(O)/user-root/ + $(ROOTFS_EXTRA)
# (later directories win), so tests can add or replace files without touching the tree.
ROOTFS_EXTRA ?=
STAGE := $(O)/rootfs-stage
# Packages (tools/pkg/pkg.mk, milestone 5): `stage` also installs pkg and the database of
# installed packages (PKG_STAGE_CMD); PKG=0 leaves them out.
-include tools/pkg/pkg.mk
.PHONY: user stage
user:
	@if [ -f user/Makefile ]; then $(MAKE) -C user O=$(abspath $(O)); fi
stage: user $(PKG_STAGE_DEPS)
	rm -rf $(STAGE) && mkdir -p $(STAGE) && cp -a rootfs/. $(STAGE)/
	@if [ -d $(O)/user-root ]; then cp -a $(O)/user-root/. $(STAGE)/; fi
	$(PKG_STAGE_CMD)
	@for d in $(ROOTFS_EXTRA); do cp -a $$d/. $(STAGE)/; done
# Packages a user installed inside kern36 (`sudo pkg install sed`) are put back onto the new
# disk, so they stay installed until removed, as on Ubuntu (tools/pkg/k36keep.sh explains how;
# KEEP_PKGS=0 builds a disk without them). Files created inside kern36 are still reset.
KEEP_PKGS ?= 1
fsimage: hosttools stage
ifeq ($(KEEP_PKGS),1)
	@sh tools/pkg/k36keep.sh save $(O)/host/k36fs-debug $(FSIMG) $(STAGE) $(O)/pkg-keep $(O)/pkghost/k36pkg-build
	@sh tools/pkg/k36keep.sh apply $(O)/pkghost/pkg-host $(STAGE) $(O)/pkg-keep
else
	@if [ -s $(O)/pkg-keep/list ]; then touch $(O)/pkg-keep/built-without; fi
endif
	rm -f $(FSIMG) && truncate -s $(FSIMG_MB)M $(FSIMG)
	$(O)/host/mkfs.k36fs -L k36-root -d $(STAGE) $(FSIMG)
	$(O)/host/fsck.k36fs $(FSIMG)
fstest: hosttools
	$(MAKE) -C fs/k36fs/tools O=$(abspath $(O)) test

clean:
	rm -rf $(O)

FORCE:
-include $(KOBJ:.o=.d)

# Lab targets (labprogs, grade, student, ...): see labs/labs.mk
-include labs/labs.mk

# Networking options (NET, NIC, NET_FWD): see kernel/net/net.mk
-include kernel/net/net.mk

# ACPICA (third_party/acpica, imported ACPI interpreter): see docs/acpi.md
-include third_party/acpica/acpica.mk

# Optional utilities outside the base system, as their own signed package repository
# (extras/Makefile): <O>/extras-repo/, to be served over plain HTTP and added inside kern36
# with `sudo pkg add-repo URL KEYFILE`.
.PHONY: extras
extras: all pkgtools
	$(MAKE) -C user O=$(abspath $(O))
	$(MAKE) -C extras O=$(abspath $(O))
