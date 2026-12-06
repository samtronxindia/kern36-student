# tools/pkg/pkg.mk - package targets, included by the top-level Makefile (owned by packages,
# see docs/packages.md).
#
#   make packages O=...           build everything, split it into packages ($(O)/repo/*.k36pkg)
#                                 following tools/pkg/manifest, write the signed INDEX
#   make packages O=... PKG_VERSION=5.0-2   ... with another version (e.g. for an upgrade test)
#   make fsimage O=...            as before, and the image now also holds the package database
#                                 (/var/lib/pkg/status), /bin/pkg and the trusted key
#                                 (PKG=0 builds the image without any of that)
#   make pkg-test O=...           unit tests of the package tools (host, sanitizers)
#   make pkg-e2e O=...            end-to-end tests of pkg on the host (scratch root dirs)
#
#   make release-image O=...      one bootable disk (tools/mkdisk.sh) for a VM, whose pkg
#                                 upgrades everything, kernel included, from the published
#                                 repository (docs/updates.md); -> $(RELEASE_IMG)
#
# PKG_KEY: the secret signing key (created on first use; keep it safe and out of git);
# its public half is installed on lab images as /etc/pkg/keys/kern36.pub (for a developer's
# own repository, the commented-out http://10.0.2.2:8080 line of sources.list) and
# published as $(PKG_REPO)/kern36.pub.
PKG ?= 1
PKG_REPO ?= $(O)/repo
PKG_KEY ?= $(O)/pkg-keys/kern36.sec
PKG_VERSION ?=
PKG_STAGE_DIR := $(O)/pkg-stage
PKGH = $(O)/pkghost
# The repository whose newest packages the image's package database describes (CI: the
# assembled published repository, where unchanged packages keep their earlier version).
PKG_DB_REPO ?= $(PKG_REPO)

# ---- the published repository the images use (docs/updates.md) ---------------------------
# K36_CHANNEL: `instructor` in the full tree (it has labs/tools/mkstudent.py), `student` in the
# student tree. Images list that channel's repository in /etc/pkg/sources.list, pinned to its
# key /etc/pkg/keys/kern36-CHANNEL.pub: rootfs/etc/pkg/keys/kern36-instructor.pub in the full
# tree; the student tree gets tools/pkg/keys/kern36-student.pub there instead (labs/manifest.txt
# `move`), and never the instructor key or URL (`make student-check` checks it). The instructor
# repository's URL is in tools/pkg/instructor.mk, which is not copied to the student tree.
K36_CHANNEL ?= $(if $(wildcard labs/tools/mkstudent.py),instructor,student)
-include tools/pkg/instructor.mk
K36_STUDENT_URL ?= http://pkg.samirtalegaon.com/student
K36_REPO_URL ?= $(if $(filter instructor,$(K36_CHANNEL)),$(K36_INSTRUCTOR_URL),$(K36_STUDENT_URL))
K36_REPO_LINE := repo $(K36_REPO_URL) [key=kern36-$(K36_CHANNEL)$(if $(filter instructor,$(K36_CHANNEL)), auth=instructor.auth)]
# The extras repository (extras/, optional utilities such as sed and awk; extras/README.md):
# listed in the images, pinned to its own key, once that key's public half is in the tree as
# rootfs/etc/pkg/keys/kern36-extras.pub. Without the file the images do not mention it.
K36_EXTRAS_URL ?= http://pkg.samirtalegaon.com/extras
K36_EXTRAS_LINE := $(if $(wildcard rootfs/etc/pkg/keys/kern36-extras.pub),repo $(K36_EXTRAS_URL) [key=kern36-extras])
K36_HASH := \#
K36_REPO_NOTE := $(K36_HASH) $(if $(filter instructor,$(K36_CHANNEL)),The instructor repository needs its \
  password in /etc/pkg/auth/instructor.auth (docs/updates.md),The kern36 student repository \
  (docs/BUILDING.md section 6.1))
# Lab images (make fsimage / run / grade, tools/mkdisk.sh) run the kernel and lab programs
# built from the student's own code: pkg must not replace them with the repository's copies.
PKG_HOLD ?= kernel bootloader lab-tools
PKG_HOLD_WHY := this disk was built by make from your own source tree: rebuild it with make run; only a release image (make release-image) takes these from the repository
RELEASE_IMG ?= $(O)/kern36-$(K36_CHANNEL)-release.img
RELEASE_MB ?= 512

.PHONY: pkgtools pkgprogs packages pkg-test pkg-e2e
pkgtools:
	@$(MAKE) --no-print-directory -C tools/pkg O=$(abspath $(O)) all
pkgprogs: user
	@$(MAKE) --no-print-directory -C user/pkg O=$(abspath $(O))

packages: $(KERNEL) $(LOADER) pkgprogs pkgtools
	@if [ -f labs/labs.mk ]; then $(MAKE) --no-print-directory labprogs O=$(O); fi
	rm -rf $(PKG_STAGE_DIR) && mkdir -p $(PKG_STAGE_DIR)
	cp -a rootfs/. $(PKG_STAGE_DIR)/
	@if [ -z "$(K36_REPO_URL)" ]; then echo "make packages: no repository URL for channel '$(K36_CHANNEL)' (K36_REPO_URL; tools/pkg/instructor.mk)" >&2; exit 2; fi
	@if [ ! -f $(PKG_STAGE_DIR)/etc/pkg/keys/kern36-$(K36_CHANNEL).pub ]; then \
	    if [ -f tools/pkg/keys/kern36-$(K36_CHANNEL).pub ]; then cp tools/pkg/keys/kern36-$(K36_CHANNEL).pub $(PKG_STAGE_DIR)/etc/pkg/keys/; \
	    else echo "make packages: no public key kern36-$(K36_CHANNEL).pub for channel '$(K36_CHANNEL)'" >&2; exit 2; fi; fi
	@for k in $(PKG_STAGE_DIR)/etc/pkg/keys/kern36-*.pub; do \
	    [ "$$k" = $(PKG_STAGE_DIR)/etc/pkg/keys/kern36-$(K36_CHANNEL).pub ] || \
	    [ "$$k" = $(PKG_STAGE_DIR)/etc/pkg/keys/kern36-extras.pub ] || rm -f "$$k"; done
	awk -v note='$(K36_REPO_NOTE)' -v line='$(K36_REPO_LINE)' -v xline='$(K36_EXTRAS_LINE)' \
	    '$$0 == "#@K36_REPOSITORY@" { print note; print line; \
	         if (xline != "") { print "$(K36_HASH) Optional utilities (sudo pkg install sed awk make ...): extras/README.md"; print xline } next } \
	     { print }' \
	    rootfs/etc/pkg/sources.list > $(PKG_STAGE_DIR)/etc/pkg/sources.list
	@if [ -d $(O)/user-root ]; then cp -a $(O)/user-root/. $(PKG_STAGE_DIR)/; fi
	@if [ -d $(O)/labs-root ]; then cp -a $(O)/labs-root/. $(PKG_STAGE_DIR)/; fi
	cp -a $(O)/pkg-root/. $(PKG_STAGE_DIR)/
	@if [ ! -f $(PKG_KEY) ]; then mkdir -p $(dir $(PKG_KEY)) && chmod 700 $(dir $(PKG_KEY)) && \
	    $(PKGH)/k36pkg-repo keygen $(PKG_KEY) $(PKG_KEY:.sec=.pub) "kern36 build key ($(notdir $(abspath $(O))))"; fi
	mkdir -p $(PKG_REPO) && rm -f $(PKG_REPO)/*.k36pkg
	$(PKGH)/k36pkg-build --manifest tools/pkg/manifest --scripts tools/pkg/scripts \
	    --tree $(PKG_STAGE_DIR) --owners $(PKG_STAGE_DIR)/.k36fs-owners \
	    --add /boot/kernel.elf=$(KERNEL) --add /boot/EFI/BOOT/BOOTX64.EFI=$(LOADER) \
	    $(if $(PKG_VERSION),--version $(PKG_VERSION)) -d $(PKG_REPO)
	$(PKGH)/k36pkg-repo index -k $(PKG_KEY) $(PKG_REPO)
	cp $(PKG_KEY:.sec=.pub) $(PKG_REPO)/kern36.pub

# Run by `stage` (top-level Makefile) after rootfs/ and the user programs are copied and
# before ROOTFS_EXTRA: /bin/pkg and friends, the database of what is installed, the keys and
# sources exactly as packaged (/etc/pkg of the `pkg` package), and on lab images the
# developer key kern36.pub and /etc/pkg/hold (PKG_HOLD). PKG_RELEASE=1 (make release-image)
# leaves out those last two.
ifneq ($(PKG),0)
PKG_STAGE_DEPS := packages
define PKG_STAGE_CMD
	cp -a $(O)/pkg-root/. $(STAGE)/
	$(PKGH)/k36pkg-repo mkdb --root $(STAGE) $(PKG_DB_REPO)
	rm -rf $(STAGE)/etc/pkg/keys && cp -a $(PKG_STAGE_DIR)/etc/pkg/keys $(STAGE)/etc/pkg/keys
	cp $(PKG_STAGE_DIR)/etc/pkg/sources.list $(STAGE)/etc/pkg/sources.list
	@if [ "$(PKG_RELEASE)" != 1 ]; then cp $(PKG_KEY:.sec=.pub) $(STAGE)/etc/pkg/keys/kern36.pub; \
	    if [ -n "$(strip $(PKG_HOLD))" ]; then \
	        { echo "# /etc/pkg/hold - packages that pkg upgrade/install/remove leave alone, written by make"; \
	          echo "# for this lab image (see pkg(1)). One name per line, then the reason pkg shows."; \
	          for p in $(PKG_HOLD); do echo "$$p $(PKG_HOLD_WHY)"; done; } > $(STAGE)/etc/pkg/hold; fi; fi
endef
endif

# One bootable disk for a VM (UTM, VirtualBox, QEMU) or a USB stick, from this tree: its pkg
# upgrades everything, kernel included, from $(K36_REPO_URL). Its own staging directory, so
# the lab image's stage and tools/mkdisk.sh without -r are not affected.
.PHONY: release-image
release-image: hosttools
	$(MAKE) --no-print-directory stage O=$(O) STAGE=$(O)/release-stage PKG_RELEASE=1
	sh tools/mkdisk.sh -o $(RELEASE_IMG) -s $(RELEASE_MB) -r $(O)/release-stage $(O)
	@echo "release image: $(RELEASE_IMG) (channel $(K36_CHANNEL), repository $(K36_REPO_URL));"
	@echo "copy it to a permanent folder (not /tmp) before booting it: docs/BUILDING.md section 6.1"

pkg-test:
	$(MAKE) -C tools/pkg O=$(abspath $(O)) test
pkg-e2e: pkgprogs pkgtools
	sh tools/pkg/tests/e2e.sh $(abspath $(O))

# The repository URL and channel of this tree (used by .github/workflows/packages.yml).
.PHONY: print-repo print-extras-repo
print-repo:
	@echo "$(K36_CHANNEL) $(K36_REPO_URL)"
# The extras repository's URL (used by .github/workflows/extras.yml).
print-extras-repo:
	@echo "$(K36_EXTRAS_URL)"
