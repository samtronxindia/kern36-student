# labs/labs.mk - lab targets for kern36, included at the end of the top-level Makefile.
# Owned by the labs (see labs/tools/README.md). Works in both the instructor and the
# student tree.
#
#   make labprogs O=...                build user/labs/*.c (bits, pipe, tsh, ...) into $(O)/labs-root/bin
#   make run / make fsimage            ... now also put those programs into /bin on the disk
#   make grade PROJECT=n [HIDDEN=1] O=...  build, boot QEMU headless, run project n's tests, print the grade
#                                      (LAB=n is the same thing; students see the labs as Projects 1-7)
#   make student O=... [STUDENT_DIR=...]   (instructor tree) generate the student tree + tarball
#   make student-publish [MSG=...]     (instructor tree) push the student tree to the students' git repository
#   make student-check O=...           (instructor tree) validate markers and manifest only
#   make selfcheck O=...               (instructor tree) full self-check of tree + grader
#   make handouts O=...                lab handouts as HTML (pandoc) in $(O)/handouts
#   make labs-test                     unit tests of the lab tools themselves

PYTHON ?= python3

# ---- prebuilt objects -------------------------------------------------------------------
# In the student tree, prebuilt/kernel/.../x.o replaces kernel/.../x.c (see labs/manifest.txt).
# An object is only used if its source is absent, so a stray prebuilt/ directory in the
# instructor tree can never cause duplicate symbols. KOBJ is only expanded when the kernel
# is linked (recipe), so appending here, after the kernel rule, works.
# Kernel objects: prebuilt/kernel/** and prebuilt/fs/** (the K36FS library is compiled into
# the kernel too). prebuilt/host/ holds the host-tool builds of fs/k36fs files, linked by
# fs/k36fs/tools/Makefile.
PREBUILT_KOBJ := $(foreach o,$(sort $(shell find prebuilt/kernel prebuilt/fs -name '*.o' 2>/dev/null)),\
                   $(if $(wildcard $(patsubst prebuilt/%.o,%.c,$(o)) $(patsubst prebuilt/%.o,%.S,$(o))),,$(o)))
KOBJ += $(PREBUILT_KOBJ)
$(KERNEL): $(PREBUILT_KOBJ)

# ---- lab user programs -------------------------------------------------------------------
# Every user/labs/NAME.c is one program, compiled with user/tools/k36-cc (kern36's own C
# library) and installed as /bin/NAME on the disk image.
LAB_SRC := $(sort $(wildcard user/labs/*.c))
LABS_ROOT := $(O)/labs-root
LAB_PROGS := $(patsubst user/labs/%.c,$(LABS_ROOT)/bin/%,$(LAB_SRC))
override ROOTFS_EXTRA := $(LABS_ROOT) $(ROOTFS_EXTRA)

.PHONY: labprogs labprogs-only grade student student-publish student-check selfcheck handouts labs-test
labprogs: user
	@$(MAKE) --no-print-directory labprogs-only
labprogs-only: $(LAB_PROGS)
	@mkdir -p $(LABS_ROOT)/bin
$(LABS_ROOT)/bin/%: user/labs/%.c $(wildcard user/labs/*.h) $(wildcard $(O)/user/libk36c.a)
	@mkdir -p $(dir $@)
	K36_BUILD=$(abspath $(O)) user/tools/k36-cc -g -Iuser/labs -o $@ $<
stage: labprogs

# ---- grading -----------------------------------------------------------------------------
LAB ?=
# PROJECT=n is an alias for LAB=n (same numbers): the handouts call the labs projects.
PROJECT ?=
ifneq ($(strip $(PROJECT)),)
override LAB := $(PROJECT)
endif
HIDDEN ?=
grade:
	@if [ -z "$(LAB)" ]; then echo "usage: make grade PROJECT=n [HIDDEN=1] [O=build]"; exit 2; fi
	$(PYTHON) labs/tools/grade.py --lab $(LAB) --O $(O) $(if $(filter 1 yes,$(HIDDEN)),--hidden)

# ---- the student tree (instructor tree only) ---------------------------------------------
STUDENT_DIR ?= $(O)/student/kern36
student:
	@test -f labs/tools/mkstudent.py || { echo "make student: this is already a student tree"; exit 2; }
	$(PYTHON) labs/tools/mkstudent.py --out $(abspath $(STUDENT_DIR)) --build $(abspath $(O)) --tar
student-publish:
	@test -f labs/tools/publish-student.sh || { echo "make student-publish: instructor tree only"; exit 2; }
	labs/tools/publish-student.sh $(if $(MSG),-m "$(MSG)") $(STUDENT_REPO)
student-check:
	$(PYTHON) labs/tools/mkstudent.py --check-only
selfcheck:
	$(PYTHON) labs/tools/mkstudent.py --self-check --build $(abspath $(O))/selfcheck $(if $(LABS),--labs $(LABS))

handouts:
	@mkdir -p $(O)/handouts
	@for d in labs/lab[1-9]; do [ -f $$d/handout.md ] || continue; n=$$(basename $$d); \
	    if command -v pandoc >/dev/null; then \
	        pandoc -s --metadata title="kern36 $$n" -o $(O)/handouts/$$n.html $$d/handout.md && echo "  $(O)/handouts/$$n.html"; \
	    else cp $$d/handout.md $(O)/handouts/$$n.md && echo "  $(O)/handouts/$$n.md (pandoc not installed)"; fi; done

labs-test:
	$(PYTHON) -m unittest discover -s labs/tools/tests -p "test_*.py" -v

# ---- running without a window, and debugging (docs/BUILDING.md) ------------------------
# run-term: the console in this terminal (QEMU -nographic: serial + monitor on stdio,
#           Ctrl+A then X quits, Ctrl+A then C switches to the QEMU monitor).
# debug:    the same, stopped at the first instruction with a gdb server on port 1234;
#           in a second terminal:  gdb -x labs/tools/kern36.gdb   (O=build) or
#                                  gdb -ex 'file $(O)/kernel.elf' -x labs/tools/kern36.gdb
.PHONY: run-term debug
run-term: fsimage-auto $(IMG) $(O)/OVMF_VARS.fd $(HOME_DEP)
	qemu-system-x86_64 $(QEMU_FLAGS) $(FS_FLAGS) $(HOME_FLAGS) -nographic $(QEMU_EXTRA)
debug: fsimage-auto $(IMG) $(O)/OVMF_VARS.fd $(HOME_DEP)
	@echo "kern36: waiting for gdb on localhost:1234 (gdb -x labs/tools/kern36.gdb)"
	qemu-system-x86_64 $(QEMU_FLAGS) $(FS_FLAGS) $(HOME_FLAGS) -nographic -s -S $(QEMU_EXTRA)
