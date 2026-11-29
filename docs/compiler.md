# The C compiler toolchain (milestone 5)

kern36 can compile C programs on itself:

    $ edit hello.c
    $ cc hello.c -o hello
    $ ./hello

`cc` is written from scratch for kern36 (`user/cc/`, about 13 000 lines of C). It contains
a preprocessor, a C11 front end, an x86-64 code generator, an assembler and a static linker,
and it runs all of them in one process. The same code is also installed as the stand-alone
tools `as`, `ld`, `ar`, `nm` and `size`. The compiler is built with the host gcc against
libk36c, like every kern36 program, so it runs on kern36 and, because the system call ABI is
Linux's, on the Linux build machine too. It can also compile itself (see "Self-hosting").

| File | What |
|---|---|
| `user/cc/cc.h` | shared declarations: tokens, types, AST nodes, objects |
| `user/cc/util.c` | memory arena, strings, hash tables, file reading, diagnostics |
| `user/cc/lex.c` | tokenizer; literal decoding (escapes, UTF-8, integer and float constants) |
| `user/cc/pp.c` | the preprocessor (macros with hide sets, `#if` evaluation, `#include`) |
| `user/cc/type.c` | types, sizes, alignments, integer promotions, usual arithmetic conversions |
| `user/cc/parse.c` | recursive-descent parser and type checker; initializers; constant evaluation |
| `user/cc/gen.c` | code generation to AT&T assembly (System V AMD64 ABI) |
| `user/cc/as.c`, `elf.h` | assembler: AT&T syntax to ELF64 relocatable objects |
| `user/cc/ld.c` | static linker: objects and archives to an ET_EXEC executable |
| `user/cc/ar.c` | `ar`, `nm`, `size` |
| `user/cc/dump.c` | `--dump-tokens`, `--dump-ast` (for learning) |
| `user/cc/main.c` | the `cc` driver |
| `user/cc/tools/*.c` | `main` of the stand-alone `as`, `ld`, `ar`, `nm`, `size` |
| `user/cc/cc.mk` | build and install rules (included by `user/Makefile`) |
| `user/cc/cc.txt`, `examples/` | `/usr/share/doc/cc.txt` and `/usr/share/examples/*.c` |
| `user/tests/cc/` | the test suite, the ABI test, the fuzzer, generators, the in-guest script |

Installed on the image: `/bin/cc`, `/bin/as`, `/bin/ld`, `/bin/ar`, `/bin/nm`, `/bin/size`,
the C library headers in `/usr/include`, `/usr/lib/crt0.o` and `/usr/lib/libk36c.a`
(debugging sections stripped), `/usr/share/doc/cc.txt`, `/usr/share/examples/`. In the
package system these are the `cc` and `libc-dev` packages.

## 1. The pipeline, step by step

The example (`demo.c`, 11 lines):

     1	#include <stdio.h>
     2	#define SQUARE(x) ((x) * (x))
     3
     4	int sum_squares(int n) {
     5	    int s = 0;
     6	    for (int i = 1; i <= n; i++)
     7	        s += SQUARE(i);
     8	    return s;
     9	}
    10
    11	int main(void) { printf("%d\n", sum_squares(10)); return 0; }

### 1.1 Tokens (`lex.c`, `pp.c`) - `cc --dump-tokens demo.c`

The tokenizer first removes backslash-newline pairs, then cuts the text into
*preprocessing tokens*: identifiers, pp-numbers, character constants, string literals and
punctuators (longest match: `<<=` before `<<` before `<`). Each token records its file,
line, whether it starts a line (directives are `#` at the start of a line) and whether
white space preceded it (needed by `#` stringizing and `-E`).

The preprocessor then runs the directives and expands macros. `#include <stdio.h>` splices
the tokens of `/usr/include/stdio.h` (and the files it includes) into the list, which is
why the dump has 1171 tokens; the part for our function is:

       4  IDENT    sum_squares
       4  PUNCT    (
       4  KEYWORD  int
       ...
       6  IDENT    i
       6  PUNCT    <=
       6  IDENT    n
       ...
       7  IDENT    s
       7  PUNCT    +=
       7  PUNCT    (   [from macro SQUARE]
       7  PUNCT    (   [from macro SQUARE]
       7  IDENT    i   [from macro SQUARE]
       7  PUNCT    )   [from macro SQUARE]
       7  PUNCT    *   [from macro SQUARE]
       7  PUNCT    (   [from macro SQUARE]
       7  IDENT    i   [from macro SQUARE]
       7  PUNCT    )   [from macro SQUARE]
       7  PUNCT    )   [from macro SQUARE]
       7  PUNCT    ;

**Macro expansion** uses the *hide set* algorithm (Dave Prosser's, from the C
standardisation work; it is the algorithm behind the standard's wording): every token
carries the set of macro names that produced it, and a name in its own hide set is not
expanded again, so `#define x (x + 1)` stops after one step. For a function-like macro
the result's hide set is the intersection of the hide sets of the macro name and of the
closing parenthesis, plus the macro itself. Arguments are fully expanded before they are
substituted, except when they are operands of `#` or `##`. Expanded tokens remember the
macro call (`origin`), so errors inside macros are reported at the call with a note
naming the macro.

After preprocessing, `convert_tokens` turns identifiers that are keywords into keywords,
pp-numbers into typed numbers (`0` is `int`, `2147483648` is `long`, `0x80000000` is
`unsigned int`, `1.5f` is `float`, following C11 6.4.4.1), and decodes character and
string literals.

### 1.2 The syntax tree (`parse.c`) - `cc --dump-ast demo.c`

`parse.c` is a recursive-descent parser: one C function per grammar rule
(`assign`, `conditional`, `logor`, ..., `cast_expr`, `unary`, `postfix`, `primary`), with
the precedence of the operators built into the call chain. It *type-checks while it
parses*: every node gets its C type, and every implicit conversion becomes an explicit
`cast` node, so the code generator never needs to know C's conversion rules:

    function sum_squares   <int (int)>
      param n   <int>
      body: block
        block
          expression-statement
            =   <int>
              var s (local)   <int>
              num 0   <int>
        for/while
          init: block ... = var i, num 1
          cond: <=   <int>
            var i (local)   <int>
            var n (local)   <int>
          step: =   <int>
            var i (local)   <int>
            +   <int>
              var i (local)   <int>
              num 1   <int>
          body: expression-statement
            =   <int>
              var s (local)   <int>
              +   <int>
                var s (local)   <int>
                *   <int>
                  var i (local)   <int>
                  var i (local)   <int>
        return
          var s (local)   <int>
    function main   <int (void)>
      body: block
        expression-statement
          call   <int>
            function: address-of &   <int (*)(char *, ...)>
              var printf (global)   <int (char *, ...)>
            arg: cast   <char *>
              address-of &   <char *>
                var .LS.3 (global)   <char[4]>
            arg: call   <int>
              function: address-of &   <int (*)(int)>
                var sum_squares (global)   <int (int)>
              arg: num 10   <int>

Things to notice:

- **Lowering.** `s += SQUARE(i)` became `s = s + i * i`, and `i++` (whose value is not
  used) became `i = i + 1`. In general `a op= b` is rewritten as
  `tmp = &a, *tmp = *tmp op b` so that `a` is evaluated once, and `a++` as
  `tmp = &a, old = *tmp, *tmp = old + 1, old`.
- **Decay.** The string literal is a global array `char[4]` (`.LS.3`); used as a value it
  becomes `&.LS.3[0]` of type `char *`, which is then converted to the parameter type.
  The function name `printf` likewise decays to a pointer to the function.
- **Scopes** are hash tables of names with a stack of bindings per name; leaving a block
  pops its bindings. Typedef names live in the same table as variables, which is how the
  parser knows that `T * x;` declares `x` when `T` is a typedef.
- **Initializers** are parsed into a tree that mirrors the object (with brace elision,
  designators `.a.b[3] =`, ranges `[1 ... 4] =`, strings for char arrays). For a local
  it becomes "zero the object, then assign each initialized element"; for a static
  object it is evaluated into bytes plus *relocations* ("8 bytes here hold the address
  of `L` + 16"), see 1.4.
- **Constant expressions** (array sizes, `case`, enumerators, `#if` is separate) are
  evaluated on the tree with C semantics for each type: `(unsigned char)300` is 44,
  `-1 >> 1` is -1, `0x80000000 >> 31` is 1.
- **Errors.** Semantic errors are reported and parsing goes on. A syntax error unwinds
  (`longjmp`) to the enclosing statement or declaration, which skips to the next `;` or
  `}` and continues, so one run reports several errors; a missing `;` at the end of a
  line is reported and treated as present.

### 1.3 Assembly (`gen.c`) - `cc -S demo.c`

The code generator walks the tree and prints AT&T assembly. It is an *accumulator and
stack* machine: every expression leaves its value in `%rax` (integers, pointers) or
`%xmm0` (`float`, `double`); a binary operator evaluates its right operand, pushes it,
evaluates the left operand and pops the right one into `%rdi`/`%xmm1`. Locals live at
fixed offsets below `%rbp`. Integer values in registers are kept *canonical*: a value of a
type narrower than 64 bits is always sign- or zero-extended to 64 bits according to its
type, so comparisons and `switch` can always use 64-bit compares. (`-S` adds a comment
with the source line before each statement; they are left out here.)

    sum_squares:
        push %rbp                   # standard frame
        movq %rsp, %rbp
        subq $16, %rsp              # room for n, s, i
        movl %edi, -16(%rbp)        # 1st argument n arrives in %edi
        xorl %eax, %eax             # s = 0
        movl %eax, -12(%rbp)
        movl $1, %eax               # i = 1
        movl %eax, -8(%rbp)
    .L.begin.0:
        movslq -8(%rbp), %rax       # i <= n ?  (int loads are sign-extended)
        movslq -16(%rbp), %rdi
        cmpq %rdi, %rax
        jg .Lbrk.0                  # comparisons in conditions jump directly
        movslq -8(%rbp), %rax       # i * i
        movslq -8(%rbp), %rdi       # (a variable is loaded straight into %rdi: no push)
        imull %edi, %eax            # 32-bit multiply for int ...
        movslq %eax, %rax           # ... then back to canonical form
        push %rax                   # right operand of +
        movslq -12(%rbp), %rax      # s
        pop %rdi
        addl %edi, %eax             # s + i*i
        movslq %eax, %rax
        movl %eax, -12(%rbp)        # store into s
    .Lcont.1:
        movslq -8(%rbp), %rax       # i = i + 1
        movl $1, %edi
        addl %edi, %eax
        movslq %eax, %rax
        movl %eax, -8(%rbp)
        jmp .L.begin.0
    .Lbrk.0:
        movslq -12(%rbp), %rax      # return s
        jmp .L.return.sum_squares
    .L.return.sum_squares:
        leave
        ret

    main:
        push %rbp
        movq %rsp, %rbp
        movl $10, %eax              # arguments are evaluated last to first and pushed,
        push %rax                   # then popped into their registers
        pop %rdi
        xorl %eax, %eax             # %al = number of vector registers used (varargs rule)
        call sum_squares
        movslq %eax, %rax           # the callee returns int in %eax: extend it
        push %rax
        leaq .LS.3(%rip), %rax      # address of "%d\n"
        push %rax
        pop %rdi
        pop %rsi
        xorl %eax, %eax
        call printf
        ...
        .section .rodata
    .LS.3:
        .byte 37,100,10,0           # "%d\n"

This is "correct before clever": no register allocation, no optimisation (`-O` is
accepted and ignored). The only refinements are cheap ones: constants and simple
variables as right operands without push/pop, compare-and-jump for conditions, direct
loads and stores for simple variables. Generated code is roughly 3-5 times slower than
`gcc -O2`.

### 1.4 The object file (`as.c`) - `cc -c demo.c`

The assembler reads the text line by line. Each instruction is encoded at once into the
current section (`.text`, `.data`, `.rodata`, ...): prefixes (`0x66` for 16-bit
operands, the SSE prefix), a REX byte when 64-bit operands or registers `%r8`-`%r15` are
used, the opcode, a ModRM byte (and SIB byte) describing the operands, displacement and
immediate. Every instruction has a fixed size (branches always use 32-bit offsets), so
labels never move and a single pass suffices; each use of a symbol is recorded as a
*fixup* and resolved at the end:

- a branch or RIP-relative reference to a local symbol in the same section is patched
  directly (`jg .Lbrk.0` became `0f 8f 32 00 00 00`: jump 0x32 bytes ahead);
- everything else becomes an ELF *relocation* for the linker.

    $ objdump -d demo.o          (or look at the bytes with hexdump)
       0:  55                    push   %rbp
       1:  48 89 e5              mov    %rsp,%rbp
       4:  48 83 ec 10           sub    $0x10,%rsp
       8:  89 7d f0              mov    %edi,-0x10(%rbp)
       ...
      20:  48 39 f8              cmp    %rdi,%rax
      23:  0f 8f 32 00 00 00     jg     5b <sum_squares+0x5b>

    $ readelf -S demo.o
      [ 1] .text      PROGBITS  size 0x9b  AX     the code
      [ 2] .data      PROGBITS  size 0     WA
      [ 3] .bss       NOBITS    size 0     WA
      [ 4] .rodata    PROGBITS  size 4     A      the string "%d\n"
      [ 6] .rela.text RELA                        relocations for .text
      [ 7] .symtab    SYMTAB                      symbols
    $ nm demo.o
    0000000000000066 T main
                     U printf
    0000000000000000 T sum_squares
    $ readelf -r demo.o
      Offset  Type            Symbol + Addend
      000074  R_X86_64_PLT32  sum_squares - 4     call sum_squares
      00007f  R_X86_64_PC32   .rodata - 4         leaq .LS.3(%rip), %rax
      000089  R_X86_64_PLT32  printf - 4          call printf

`.L` labels (like `.LS.3`) are assembler-local: they are not in the symbol table, and a
relocation that refers to one uses the *section symbol* plus an offset instead
(`.rodata + 0`). The `- 4` addends exist because a PC-relative displacement is measured
from the end of the instruction, 4 bytes after the start of the displacement field.
Like GNU as, the assembler keeps relocations against global symbols even in the same
section (`call sum_squares`), so that the linker decides. Its output was checked against
GNU as: for every test program, both assemblers' objects disassemble to the same
instructions and have identical data sections.

### 1.5 The executable (`ld.c`) - `cc -o demo demo.c`

The driver links `/usr/lib/crt0.o`, `demo.o` and `/usr/lib/libk36c.a`:

1. **Load and resolve.** Objects are read in command-line order and their global symbols
   entered in a table (two strong definitions are an error; strong beats weak; `COMMON`
   symbols are merged). An *archive* is searched when it is reached: a member is pulled
   in if it defines a symbol that is still undefined, and the archive is rescanned until
   nothing more is pulled. `printf` pulls `printf.o` out of libk36c.a, which needs
   `__vformat`, which pulls in more members, and so on.
2. **Garbage collection** (`--gc-sections`, on by default in `cc`): starting from the
   entry point `_start` and the init/fini arrays, follow relocations from section to
   section and keep only the sections reached. libk36c is built with
   `-ffunction-sections`, so unused functions inside pulled members are dropped.
3. **Layout.** Input sections are grouped into output sections in three segments: R+X
   (ELF and program headers, `.text`) at 0x400000, R (`.rodata`) and RW (`.init_array`,
   `.fini_array`, `.data`, `.got`, `.bss`), each starting on a new 4 KiB page with file
   offset congruent to the address modulo the page size, as the kernel's ELF loader
   requires. `.eh_frame`, `.note.*`, `.comment` and debugging sections are discarded.
4. **Relocate.** With S = the symbol's final address, A = the addend and P = the address
   of the place being patched: `R_X86_64_64` stores S+A (8 bytes); `PC32` and `PLT32`
   store S+A-P (4 bytes; there is no PLT in a static program, a call goes straight to the
   function); `32` and `32S` store S+A and check it fits in 32 bits unsigned/signed;
   `GOTPCREL`, `GOTPCRELX`, `REX_GOTPCRELX` are relaxed from `mov foo@GOTPCREL(%rip)` to
   `lea foo(%rip)` where possible and otherwise get a `.got` slot. An overflow gives
   "relocation truncated to fit"; an undefined symbol gives
   "undefined reference to `foo'" with the function that referred to it.
5. **Write** the ELF header (type `ET_EXEC`, entry = `_start`), the program headers
   (three `PT_LOAD` and a non-executable `PT_GNU_STACK`), the contents, a symbol table
   and section headers (so `nm`, `readelf` and `gdb` work).

<!-- -->

    $ readelf -l demo
      Type      Offset   VirtAddr  FileSiz  MemSiz   Flg
      LOAD      0x000000 0x400000  0x0032fe 0x0032fe R E    headers + .text
      LOAD      0x004000 0x404000  0x000750 0x000750 R      .rodata
      LOAD      0x005000 0x405000  0x0000a8 0x001848 RW     .data, then .bss (zeroed)
      GNU_STACK                                       RW
    $ nm demo | grep -E ' (_start|main|sum_squares|printf)$'
    0000000000400120 T _start
    0000000000400195 T main
    00000000004009a0 T printf
    000000000040012f T sum_squares
    $ size demo
       text    data     bss     dec     hex filename
      14638     164    6024   20826    515a demo

When kern36's `execve` runs `demo`, it maps these segments, builds the start-up stack and
jumps to `_start` in crt0.o, which calls `__libc_start` (libk36c), which calls `main`
(docs/userland.md, "How a program starts").

## 2. The C language accepted

C11 (ISO/IEC 9899:2011) without the optional features, plus some GNU extensions; it is
enough to compile all of kern36's userland except two programs that use inline assembly.

**Supported**

- Types: `_Bool`, `char` (signed), `signed`/`unsigned` `char`, `short`, `int`, `long`,
  `long long`, `float`, `double`, pointers, arrays (multidimensional, incomplete `[]`
  completed by an initializer, flexible array members), `struct`, `union` (anonymous
  members too), bit-fields (all integer types, laid out exactly like gcc), `enum` (the
  underlying type is `unsigned int` when no value is negative, as with gcc), `typedef`,
  function pointers, `const`/`volatile`/`restrict` (accepted; see limitations),
  `__builtin_va_list`.
- Declarations: `static`, `extern`, `register`, `auto`, `inline`, `_Noreturn`,
  `_Alignas`, `_Static_assert`, tentative definitions, block-scope `extern` and
  function declarations, all declarator forms (`int (*(*f)(int))[3]`, ...).
- Statements: all of them, including `switch` with fall-through, `goto` and labels,
  `break`/`continue`, `for` with a declaration.
- Expressions: all operators with C semantics (integer promotions, usual arithmetic
  conversions, pointer arithmetic and differences, short-circuit `&&`/`||`, `?:`,
  comma, compound assignment, `++`/`--`, `sizeof`, `_Alignof`, casts), compound
  literals, string literal concatenation (also `L"..."`, `u"..."`, `U"..."`, `u8"..."`),
  universal character names.
- Initializers: aggregate, nested, brace elision, designated (`.m`, `[i]`, chains),
  strings for `char` arrays, and static initializers with address constants
  (`&x`, `&a[3]`, `&s.m`, `"str" + 2`, function names).
- Functions: prototypes, variadic functions (definitions use `<stdarg.h>`, which maps
  `va_start`/`va_arg`/`va_end`/`va_copy` to compiler built-ins), structs and unions passed
  and returned by value, calls through pointers. Calling an undeclared function is a
  warning and declares it as `int f()` (C89 rule, like gcc 13).
- Floating point: `float` and `double` arithmetic, comparisons (NaN-correct), all
  conversions including `unsigned long` <-> floating point.
- Preprocessor: everything in C11 6.10, including `__VA_ARGS__`, `__VA_OPT__`, GNU
  `args...` and `, ## __VA_ARGS__`, `_Pragma`, `#pragma once`, `__has_include`,
  `__COUNTER__`, `#line`, computed `#include`.
- GNU extensions: `__attribute__((packed))`, `aligned(N)` (others such as `format`,
  `noreturn`, `unused` are accepted and ignored), statement expressions `({ ... })`,
  `typeof`, case ranges `case 1 ... 5:`, designator ranges `[0 ... 3] =`, `__extension__`,
  `__builtin_offsetof`, `__builtin_expect`, `__builtin_constant_p`, `__builtin_bswap16/32/64`,
  `__builtin_clz/ctz/popcount[l][l]`, `__builtin_isnan/isinf/isfinite/signbit`,
  `__builtin_huge_val/inf/nan`, `__builtin_trap/unreachable`, `__builtin_memcpy` and friends
  (= the library functions), arithmetic on `void *`, zero-length arrays, `$` in identifiers.

Predefined macros: `__kern36__`, `__kcc__`, `__x86_64__`, `__LP64__`, `__ELF__`,
`__unix__`, `__STDC__` (1), `__STDC_VERSION__` (201112L), `__STDC_HOSTED__`,
`__STDC_NO_ATOMICS__`, `__STDC_NO_COMPLEX__`, `__STDC_NO_THREADS__`, `__STDC_NO_VLA__`,
`__FILE__`, `__LINE__`, `__DATE__`, `__TIME__`, `__COUNTER__`, `__BASE_FILE__`, the
`__SIZEOF_*__` family, `__SIZE_TYPE__`, `__PTRDIFF_TYPE__`, `__WCHAR_TYPE__`,
`__INT_MAX__` etc. `__GNUC__` is *not* defined (we are not gcc-compatible enough to
claim it).

**Rejected with an error message**: `long double` (declarations are accepted so that the
C library headers parse; any use is an error), variable-length arrays, `_Generic`,
`_Complex`, `_Atomic`, `_Thread_local`, inline assembly (`asm`), K&R-style function
definitions, labels as values (`&&label`), `__int128`, `alloca`, bit-fields in packed
structs.

**Diagnostics**: `file:line:column: error: message`, the source line and a caret, gcc's
wording where possible ("expected ';' before 'return'", "'x' undeclared", "too few
arguments to function 'f'", "makes pointer from integer without a cast", ...), up to 20
errors per run. Warnings: implicit declarations, pointer/integer conversions,
incompatible pointer types, shift counts, division by zero; with `-Wall` unused
variables and `=` used as a condition; with `-Wextra` signed/unsigned comparisons.

## 3. The calling convention as implemented

`cc` follows the System V AMD64 ABI, so its code can call libk36c (built by gcc) and be
called from gcc-compiled code. The ABI test (`user/tests/cc/abi/`) builds the same calls
with the caller and the callee compiled by different compilers in all four combinations.

- **Integer and pointer arguments** go in `%rdi, %rsi, %rdx, %rcx, %r8, %r9`, in order;
  **`float`/`double`** in `%xmm0`-`%xmm7`. The rest go on the stack, in 8-byte slots,
  the first one at the lowest address (just above the return address).
- **Structs and unions**: up to 16 bytes, the struct is split into one or two
  *eightbytes*; an eightbyte that contains only `float`/`double` is class SSE (an `%xmm`
  register), any other is class INTEGER (a general register). `struct {double d; long l;}`
  travels in `%xmm0` + `%rdi`; `struct {float a, b;}` in one `%xmm` register. If not all
  of its registers are free, the whole struct goes on the stack. Larger structs (and
  packed structs with misaligned members) are passed in memory: copied to the stack.
- **Return values**: integers in `%rax` (narrow types are extended by the caller, as
  gcc's code expects), `float`/`double` in `%xmm0`, small structs in `%rax`/`%rdx`/
  `%xmm0`/`%xmm1` by the same classification. A large struct is returned through a
  hidden pointer: the caller passes the address of a temporary in `%rdi` (so the
  arguments start at `%rsi`) and the callee returns that address in `%rax`.
- **Variadic calls**: `%al` holds the number of vector registers used (set on every
  call). A variadic function saves all six argument registers and `%xmm0`-`%xmm7` into a
  176-byte *register save area* in its frame; `va_list` is the ABI's
  `struct {unsigned gp_offset, fp_offset; void *overflow_arg_area, *reg_save_area;}[1]`,
  and `va_arg` takes the next value from the save area while registers last, then from the
  stack. Structs are fetched by `va_arg` too (copied out of the save area when their
  eightbytes are not contiguous there). Arguments of unprototyped or `...` parameters get
  the default promotions (`float` -> `double`, small integers -> `int`).
- **Stack**: `%rsp` is 16-byte aligned at every `call`. The code generator counts its
  pushes (`depth`) and inserts `subq $8, %rsp` before a call when needed.
- **Frame**: `push %rbp; mov %rsp, %rbp; sub $N, %rsp`, register arguments stored into
  local slots at the start, stack arguments addressed at `16(%rbp)` and up, `leave; ret`.
  Callee-saved registers (`%rbx`, `%r12`-`%r15`) are never used, so they are trivially
  preserved. `main` returns 0 when it reaches its closing brace.

## 4. Object files, archives and linking

- `as` produces ELF64 `ET_REL` objects with sections `.text`, `.data`, `.bss`,
  `.rodata`, any `.section` named in the source, `.rela.*`, `.symtab` (locals first, then
  globals; `sh_info` = first global), `.strtab`, `.shstrtab`. Relocation types it emits:
  `R_X86_64_PC32` (RIP-relative data), `PLT32` (calls), `64` (`.quad sym`), `32`/`32S`
  (absolute 32-bit addresses), `16`, `8`, `PC64`.
- Supported directives: `.text .data .bss .section .previous .globl .local .weak .hidden
  .type .size .align .balign .p2align .byte .short .word .long .int .quad .ascii .asciz
  .string .zero .skip .space .fill .comm .lcomm .set .equ .float .double`; `.file`,
  `.ident`, `.loc`, `.cfi_*` are ignored. Numeric local labels (`1:` ... `jmp 1b`) work.
  The kern36 C library's `setjmp.S` and `crt0.S` assemble to the same instructions as
  with GNU as.
- `ar` writes deterministic GNU-format archives (`/` symbol index, `//` long names);
  `ld` does not need the index (it reads each member's symbol table).
- `ld` accepts objects from gcc as well as from `as`: the whole gcc-built userland
  (91 programs) links with it and passes its test suites. Its output passes `readelf -a`
  without complaints.

## 5. Limitations and risks (frankly)

- **No optimisation.** Code is 3-5x slower than gcc -O2 and bigger. Functions are not
  aligned.
- **Qualifiers are ignored**: writing to a `const` object is not diagnosed and `const`
  data is not put in `.rodata` (string literals are). `volatile` needs no special
  treatment because every access goes to memory anyway.
- **No debugging information**: `-g` is accepted and ignored; `gdb` sees symbols only.
- **Static linking only**, at 0x400000 (`-Wl,-Ttext-segment=` changes it); no shared
  libraries, no TLS, no `.init_array` callers in libk36c (the sections are laid out but
  nothing runs them).
- **Limits**: expressions and statements may nest 1500 levels deep (parentheses, unary
  operators, blocks); deeper input gets "nested too deeply" and stops. Long flat
  constructs have no limit: `a + b + c + ...`, comma lists and `else if` chains are
  handled without recursion. Memory: about 0.7 KB per token of a translation unit (a
  200 000-term expression uses 140 MB; the compiler's own biggest file, parse.c with 3900
  lines, 14 MB); a big
  constant initializer of a local array is copied from a hidden static object.
- **Alignment above 16** (`aligned(32)`) is honoured for globals and struct layout but
  not for locals (the stack frame is only 16-byte aligned).
- A designator chain inside a brace-elided sub-object (`{ .a.b = 1, 2 }`) continues after
  `.a`, not after `.a.b` as the standard says (rare).
- Assembler: only the instructions listed in `as.c`'s header comment (what a C compiler
  needs plus common hand-written ones); no Intel syntax, no `.macro`, no `.if`. Branches
  are never relaxed to 8-bit offsets.
- **Miscompilation risk.** The places where bugs would most likely hide are the ones the
  tests exercise least: unusual combinations of bit-fields in unions passed by value,
  `va_arg` of structs mixing classes, deeply nested designated initializers with brace
  elision, and floating-point corner cases inside constant expressions (the compiler
  folds them with the host's `double`, which matches the target since both are IEEE).
  None is known to be wrong. Differential fuzzing (7000 random programs against gcc),
  the generated torture tests and building and testing the whole userland found no
  remaining differences; the bugs they did find during development are listed in the
  milestone report.

## 6. Testing

All of this runs on the Linux host (no root needed); `run.sh` and `k36.sh` also run inside
kern36.

    make -C user O=/tmp/x                       # builds and installs cc into /tmp/x/user-root
    make -C user O=/tmp/x test-cc               # = sh user/tests/cc/run.sh /tmp/x/user-root
    sh user/tests/cc/host.sh /tmp/x             # cross-checks with gcc and GNU binutils (below)
    sh user/tests/cc/fuzz/fuzz.sh 1 1000        # differential fuzzing (KCC_SYSROOT=/tmp/x/user-root)

| Part | What | How |
|---|---|---|
| `t/*.c` (31) | hand-written feature tests: arithmetic, control flow, pointers, structs, floats, varargs, strings, function pointers, initializers, bit-fields, preprocessor, scopes, declarators, literals, large frames, builtins, packed structs | output and exit status compared with `NAME.expected` (made by gcc) |
| `tt/*.c` (218) | generated torture tests (`gen/gen_torture.py`): every operator (also compound assignment, `++`/`--`, and a sample as constant expressions) on edge values of every pair of integer types (144 files, 384 000 results; tables say which cases are defined, computed with C semantics so undefined behaviour is never executed; each operator's results are hashed, `-DVERBOSE` prints them all), struct/union layouts with bit-fields checked with `sizeof`/`offsetof`/`_Alignof` (30), conversions between all arithmetic types (14), switch with dense/sparse/negative/64-bit cases (12), static initializers with addresses (8), structs by value (10) | same |
| `e/*.c` (28) | bad programs: expected exit status and messages (with line:column and caret) | `NAME.expect` |
| `abi/` | struct passing/returning in 30 size classes, 21-argument spills, varargs with structs (`gen/gen_abi.py`) | `run.sh` runs the kcc-only build; on the host compare with gcc in all four combinations (caller/callee by gcc/kcc) |
| `fuzz/` | differential fuzzer: `gen.py SEED` writes a random program without undefined behaviour (overflow-checked signed arithmetic, masked shifts, in-range indices, no unsequenced side effects); `fuzz.sh A B` compiles it with gcc -O0, gcc -O2 and cc and compares the outputs | host only |
| `host.sh` | `abi`: the ABI test in all four gcc/cc combinations; `as`: every test program assembled by GNU as and by ours, same instructions and data, `readelf -a` clean on objects and executables; `ld`: the gcc-built userland linked by our `ld`, utility and shell suites; `userland`: the userland built by `cc`, same suites; `self`: the three-stage bootstrap; `ldfeat`: gcc objects built with `-fcommon -fPIC` (COMMON, weak definitions and undefined weak references, `GOTPCREL`/`REX_GOTPCRELX`, `.init_array` walked through `__init_array_start`) linked by GNU ld and by ours, same output; `stress`: a 200 000-term expression, a 30 000-branch `else if` chain, a 100 000-element local initializer, 2000 functions, and nesting beyond the limits (a clean error) | host only, about 20 seconds |
| `k36.sh` | everything inside kern36 as user `student` (below) | `make -C user cc-tests-root`, `make fsimage ROOTFS_EXTRA=$O/cc-tests-root` |

`gen_expected.sh` recreates the `.expected` files with gcc (`user/tools/k36-cc`) after
adding tests.

**Results** (host): 278/278 tests pass; the four ABI combinations agree; 7000 fuzz
programs agree with gcc; the assembler matches GNU as on all test programs; the whole
userland except `cpuinfo` and `crash` (inline assembly) builds with `cc` (92 programs,
libk36util built with `cc -c` and `ar`) and passes the utility tests (131/131) and the
shell tests (215/215); all gcc-built userland objects link with our `ld` and pass the
same suites.

**Inside kern36** (QEMU without KVM, 512 MiB, as `student`, `sh /tests/cc/k36.sh`):

| Step | Time |
|---|---|
| `cc hello.c -o hello` (preprocess 9 ms, parse 12 ms, codegen 4 ms, assemble 8 ms, link 17 ms) | 0.06-0.08 s |
| each example in /usr/share/examples | under 1 s |
| the kern36 shell + libk36util, 6746 lines (`cc -c` + `ar` + `cc`) | 1.2-1.5 s |
| the compiler itself, 12 947 lines | 2.5-4.5 s |
| a 16 384-term expression (made by macro doubling) / a 2000-branch `else if` chain | 0.7 s / 0.25 s |
| the whole test suite (278 tests) | 72 s |

The shell built inside kern36 by `cc` passes the shell test suite there (215/215); the
compiler compiled inside kern36 works; `cc` on a missing file and on erroneous input
exits with 1 and the messages above; a macro that expands to 2^26 tokens makes `cc` print
"out of memory" and exit 1 instead of crashing. Afterwards the host's `fsck.k36fs` finds
the file system clean.

## 7. Self-hosting

`cc` compiles its own source. On the host:

    cc -o cc2 user/cc/*.c                  # stage 2: built by the gcc-built cc
    ./cc2 -o cc3 user/cc/*.c               # stage 3: built by stage 2
    ./cc3 -o cc4 user/cc/*.c
    cmp cc3 cc4 && cmp cc2 cc3             # identical: the compiler reproduces itself

and stage 3 passes the whole test suite. Inside kern36 the compiler builds itself in a few
seconds and the result compiles programs correctly. (`user/cc/tools/*.c` are left out of
the commands above: each has its own `main`.)

## 8. Credits

Written for kern36 without copying from any other compiler, using well-known techniques:
recursive-descent parsing with precedence climbing as in most compiler textbooks; the
hide-set macro expansion algorithm by Dave Prosser (as described in the C standard's
rationale literature and many preprocessor implementations); a stack-machine code
generator of the kind used by teaching compilers such as Rui Ueyama's chibicc and 8cc and
the "compiler construction" tradition (Wirth); type checking during parsing with explicit
conversion nodes; the System V AMD64 ABI document (classification of struct
eightbytes, register save area for varargs); the ELF gABI and x86-64 psABI for objects,
relocations and executables; the Intel SDM for instruction encodings; GNU as and ld
conventions for syntax, directives and archive search order.
