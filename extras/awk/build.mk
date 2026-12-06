# awk: the one true awk (third_party/onetrue-awk, unmodified) plus kern36 compat code.
# Paths are relative to extras/. awkgram.tab.[ch] and proctab.c are generated files that are
# committed (see third_party/onetrue-awk/README.kern36); maketab.c is a build-time tool and
# is not part of awk.
AWK_UP := ../third_party/onetrue-awk
awk_SRCS := $(addprefix $(AWK_UP)/,awkgram.tab.c b.c lex.c lib.c main.c parse.c proctab.c \
            run.c tran.c math.c)
# compat.h is force-included everywhere; awk/include supplies <wctype.h> and <fenv.h>.
# Upstream's code is not warning-free under -Wall -Wextra: relax that for awk only.
awk_CFLAGS := -I awk/include -I $(AWK_UP) -include awk/compat.h -Wno-error \
              -Wno-unused-parameter -Wno-sign-compare -Wno-implicit-fallthrough \
              -Wno-unused-but-set-variable -Wno-missing-field-initializers -Wno-unknown-pragmas
$(E)/awk/prog: awk/compat.h awk/include/wctype.h awk/include/fenv.h \
               $(AWK_UP)/awk.h $(AWK_UP)/proto.h $(AWK_UP)/awkgram.tab.h
# The package also ships awk.1 and LICENSE: rebuild it when they change.
$(E)/awk/.built: awk/awk.1 awk/LICENSE
