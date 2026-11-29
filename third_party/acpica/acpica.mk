# third_party/acpica/acpica.mk - builds the imported ACPICA sources into the kernel.
# Included from the top-level Makefile with one line: -include third_party/acpica/acpica.mk
# Owned by the ACPI engineer (docs/acpi.md). The sources under source/ are upstream ACPICA,
# unmodified except for the one documented line in source/include/platform/acenv.h
# (README.kern36).
#
#   ACPI_DEBUG=1   build ACPICA with ACPI_DEBUG_OUTPUT (ACPI_DEBUG_PRINT tracing, the AML
#                  Debug object, AcpiDbgLevel); about +40% ACPICA code size. Rebuild from a
#                  clean O= directory when you change it.

ACPICA_DIR  := third_party/acpica
ACPI_DEBUG ?= 0
ACPICA_COMPONENTS := dispatcher events executer hardware namespace parser resources tables utilities
ACPICA_SRC  := $(sort $(foreach d,$(ACPICA_COMPONENTS),$(wildcard $(ACPICA_DIR)/source/components/$(d)/*.c)))
# rsdump.c (resource-descriptor dumps) needs the tables of rsdumpinfo.c, which exist only
# with ACPI_DEBUG_OUTPUT: it is a debugger aid, like the components we did not import.
ifneq ($(ACPI_DEBUG),1)
ACPICA_SRC  := $(filter-out %/rsdump.c,$(ACPICA_SRC))
endif
ACPICA_OBJ  := $(patsubst %.c,$(O)/%.o,$(ACPICA_SRC))

# Include paths for ACPICA itself and for kern36 files that use ACPICA headers
# (kernel/acpi/*.c). -isystem: warnings inside upstream headers are not ours to fix, and
# would otherwise break the kernel's zero-warning rule for our own -Wall -Wextra files.
# -MD (not the kernel's -MMD): -MMD leaves -isystem headers out of the .d files, and a
# change to ackern36.h or an upstream header must rebuild everything that includes it.
ACPICA_INC  := -D_KERN36 -isystem $(ACPICA_DIR)/kern36 -isystem $(ACPICA_DIR)/source/include \
               -isystem $(ACPICA_DIR)/source/include/platform
ifeq ($(ACPI_DEBUG),1)
ACPICA_INC  += -DACPI_DEBUG_OUTPUT
endif

# The kernel's flags without -Wall -Wextra, plus what ACPICA needs: upstream code is
# compiled warning-free with -w (we do not patch it to silence warnings), with
# -fno-strict-aliasing as every other ACPICA host OS does (it casts between object types).
ACPICA_CFLAGS := $(filter-out -Wall -Wextra -MMD,$(KCFLAGS)) -MD -w -fno-strict-aliasing $(ACPICA_INC)

# A static pattern rule, so that it wins over the generic $(O)/%.o rule in every make version.
$(ACPICA_OBJ): $(O)/%.o: %.c
	@mkdir -p $(dir $@)
	@echo "  CC [acpica] $<"
	@$(CC) $(ACPICA_CFLAGS) -c $< -o $@

# kern36's own ACPI glue (kernel/acpi/) sees the ACPICA headers too.
$(O)/kernel/acpi/%.o: KCFLAGS := $(filter-out -MMD,$(KCFLAGS)) -MD $(ACPICA_INC)

KOBJ += $(ACPICA_OBJ)
$(KERNEL): $(ACPICA_OBJ)
-include $(ACPICA_OBJ:.o=.d)
