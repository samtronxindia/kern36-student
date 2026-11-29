# cc.mk - the kern36 C compiler toolchain (user/cc/), included by user/Makefile.
#
# Programs: /bin/cc (driver + preprocessor + compiler + assembler + linker in one process)
# and the stand-alone /bin/as, /bin/ld, /bin/ar, /bin/nm, /bin/size.
# Development files on the image: /usr/include (the C library headers), /usr/lib/crt0.o,
# /usr/lib/libk36c.a (debug information stripped), /usr/share/doc/cc.txt and the example
# programs in /usr/share/examples. See docs/compiler.md.
KCC_CORE := util lex pp type parse gen as ld ar dump
KCC_CORE_OBJ := $(addprefix $(B)/cc/,$(addsuffix .o,$(KCC_CORE)))
KCC_TOOLS := as ld ar nm size
KCC_HEADERS := $(patsubst include/%,%,$(shell find include -name '*.h'))
KCC_EXAMPLES := $(notdir $(wildcard cc/examples/*))
KCC_INSTALLED := $(ROOT)/bin/cc $(addprefix $(ROOT)/bin/,$(KCC_TOOLS)) \
                 $(addprefix $(ROOT)/usr/include/,$(KCC_HEADERS)) \
                 $(ROOT)/usr/lib/crt0.o $(ROOT)/usr/lib/libk36c.a $(ROOT)/usr/share/doc/cc.txt \
                 $(addprefix $(ROOT)/usr/share/examples/,$(KCC_EXAMPLES))

$(B)/cc/%.o: cc/%.c cc/cc.h cc/elf.h $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/cc/tools/%.o: cc/tools/%.c cc/cc.h $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/prog/cc: $(KCC_CORE_OBJ) $(B)/cc/main.o $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$(KCC_CORE_OBJ) $(B)/cc/main.o)
$(B)/prog/as: $(B)/cc/tools/as.o $(B)/cc/as.o $(B)/cc/util.o $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$(filter %.o,$(filter-out $(CRT0),$^)))
$(B)/prog/ld: $(B)/cc/tools/ld.o $(B)/cc/ld.o $(B)/cc/util.o $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$(filter %.o,$(filter-out $(CRT0),$^)))
$(B)/prog/ar $(B)/prog/nm $(B)/prog/size: $(B)/prog/%: $(B)/cc/tools/%.o $(B)/cc/ar.o $(B)/cc/util.o $(LIBC) $(CRT0)
	@mkdir -p $(dir $@)
	$(call LINK,$(filter %.o,$(filter-out $(CRT0),$^)))

$(ROOT)/usr/include/%.h: include/%.h
	@mkdir -p $(dir $@)
	install -m 644 $< $@
$(ROOT)/usr/lib/crt0.o: $(CRT0)
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-debug $< $@
$(ROOT)/usr/lib/libk36c.a: $(LIBC)
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-debug $< $@
$(ROOT)/usr/share/doc/cc.txt: cc/cc.txt
	@mkdir -p $(dir $@)
	install -m 644 $< $@
$(ROOT)/usr/share/examples/%: cc/examples/%
	@mkdir -p $(dir $@)
	install -m 644 $< $@

INSTALLED += $(KCC_INSTALLED)

# The compiler test suite (docs/compiler.md, "Testing"): on the host with the toolchain
# just built (and gcc for reference), and staged for kern36 as /tests/cc.
.PHONY: test-cc cc-tests-root
test-cc: install
	sh tests/cc/run.sh $(ROOT)
cc-tests-root: install
	rm -rf $(O)/cc-tests-root && mkdir -p $(O)/cc-tests-root/tests/cc/src/sh $(O)/cc-tests-root/tests/cc/src/lib \
	    $(O)/cc-tests-root/tests/cc/src/cc $(O)/cc-tests-root/tests/cc/src/shtests
	cp -a tests/cc/t tests/cc/tt tests/cc/e tests/cc/abi tests/cc/run.sh tests/cc/k36.sh $(O)/cc-tests-root/tests/cc/
	cp sh/*.c sh/*.h $(O)/cc-tests-root/tests/cc/src/sh/
	cp lib/*.c lib/*.h $(O)/cc-tests-root/tests/cc/src/lib/
	cp cc/*.c cc/*.h $(O)/cc-tests-root/tests/cc/src/cc/
	cp -a tests/sh tests/run_sh_tests.sh $(O)/cc-tests-root/tests/cc/src/shtests/
