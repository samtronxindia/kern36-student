# Lab 7 (journaling) - host tools, no kernel boot.
#
#   make -C labs/lab7 O=/abs/build              build k36fs-replay (YOUR recovery), k36fs-jdump,
#                                               k36fs-crashgen into $(O)/lab7/
#   make -C labs/lab7 O=/abs/build images       make the crashed images in $(O)/lab7/images/
#   make -C labs/lab7 O=/abs/build test         recover each image with YOUR code and compare
#                                               (same checks as `make grade LAB=7`)
#
# The K36FS library objects come from fs/k36fs/tools (built first); in the student tree the
# reference recovery (fs/k36fs/journal_recover.c) is one of them, prebuilt.
O ?= $(abspath ../../build)
override O := $(abspath $(O))
H := $(O)/host
B := $(O)/lab7
LIBDIR := ../../fs/k36fs
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -I$(LIBDIR) -I$(LIBDIR)/tests -I.
LIB_SRC := $(wildcard $(LIBDIR)/*.c)
LIB_OBJ := $(patsubst $(LIBDIR)/%.c,$(H)/obj/lib/%.o,$(LIB_SRC))
PREBUILT_HOST := $(abspath ../../prebuilt/host)
LIB_OBJ += $(foreach o,$(wildcard $(PREBUILT_HOST)/obj/lib/*.o),$(if $(wildcard $(LIBDIR)/$(basename $(notdir $(o))).c),,$(o)))

.PHONY: all lib images test clean
all: $(B)/k36fs-replay $(B)/k36fs-jdump $(B)/k36fs-crashgen

lib:
	@$(MAKE) --no-print-directory -s -C ../../fs/k36fs/tools O=$(O)

$(B)/%.o: %.c lab7.h
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/memdev.o: $(LIBDIR)/tests/memdev.c
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/k36fs-replay: $(B)/main.o $(B)/recover.o $(B)/support.o lib
	$(CC) $(CFLAGS) -o $@ $(B)/main.o $(B)/recover.o $(B)/support.o $(LIB_OBJ)
$(B)/k36fs-jdump: $(B)/jdump.o $(B)/memdev.o lib
	$(CC) $(CFLAGS) -o $@ $(B)/jdump.o $(B)/memdev.o $(LIB_OBJ)
$(B)/k36fs-crashgen: $(B)/crashgen.o $(B)/memdev.o lib
	$(CC) $(CFLAGS) -o $@ $(B)/crashgen.o $(B)/memdev.o $(LIB_OBJ)

$(B)/images/.done: $(B)/k36fs-crashgen
	@rm -rf $(B)/images && mkdir -p $(B)/images
	$(B)/k36fs-crashgen $(B)/images
	@touch $@
images: $(B)/images/.done

test: all images
	python3 tests/check.py --O $(O)

clean:
	rm -rf $(B)
