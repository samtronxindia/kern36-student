# Lab 1 tests: `bits` (user/labs/bits.c) and the observation questions (labs/lab1/answers.txt).
# Run with:  make grade LAB=1
from gradelib import *

LAB_TITLE = "Hello, kern36"
SUBMIT = ["user/labs/bits.c", "labs/lab1/answers.txt"]


def rev32(x):
    return int('{:032b}'.format(x)[::-1], 2)


def block(arg, v):
    """The three lines bits prints for one valid argument."""
    r = rev32(v)
    return ('%s = %d = 0x%08x = 0b%s\n' % (arg, v, v, '{:032b}'.format(v)) +
            'bitrev = %d = 0x%08x = 0b%s\n\n' % (r, r, '{:032b}'.format(r)))


def mismatch_hint(pairs, got, parse_hint):
    """The hint that fits the first wrong line: the value line wrong -> how the argument is
    parsed or printed; value right but bitrev line wrong -> bit_reverse()."""
    lines = got.split('\n')
    for i, (arg, v) in enumerate(pairs):
        want = block(arg, v).split('\n')
        have = lines[3 * i:3 * i + 3] + [''] * 3
        if have[0] != want[0]:
            parts = have[0].split(' = ')
            if len(parts) == 4 and parts[1] == str(v):
                return ("the value %d is right but printed wrong: hex as 0x%%08x, binary with exactly 32 digits "
                        "(print_binary())" % v)
            return parse_hint
        if have[1] != want[1]:
            r = rev32(v)
            parts = have[1].split(' = ')
            mine = int(parts[1]) if len(parts) == 4 and parts[1].isdigit() else None
            if mine == r:
                return "the bit-reversed value %d is right but printed wrong (0x%%08x, 32 binary digits)" % r
            if mine is not None and (mine == r >> 1 or mine == (r << 1) & 0xffffffff):
                return ("the value is right, but the bit-reversed value is off by one bit position (%d instead of %d): "
                        "bit_reverse() must move every one of the 32 bits: bit 0 -> bit 31, ..., bit 31 -> bit 0 "
                        "(does the loop run exactly 32 times?)" % (mine, r))
            return ("the value is right, but the bit-reversed value is wrong: check bit_reverse() (bit i of x "
                    "becomes bit 31 - i of the result, for all 32 bits)")
        if have[2] != want[2]:
            return "each value is followed by an empty line"
    return parse_hint


def check_values(c, pairs, hint=None):
    c.r.expect_exit(0)
    want = ''.join(block(a, v) for a, v in pairs)
    if c.r.stdout != want:
        c.r.expect_stdout(want, hint=mismatch_hint(pairs, c.r.stdout, hint))
    c.r.expect_empty_stderr(hint="a valid argument must not produce an error message")


def one(arg, value, points, what, hint):
    @test("bits %s (%s)" % (arg, what), points=points, run="bits " + arg, needs=["bits"])
    def _(c):
        check_values(c, [(arg, value)], hint)


one("12", 12, 8, "decimal", "for a plain decimal number strtoul with base 0 does the work")
one("012", 0o12, 8, "octal: 10", "a leading 0 means octal; strtoul with base 0 handles it")
one("0x12", 0x12, 8, "hex: 18", "0x means hex; strtoul with base 0 handles it")
one("0b1011", 0b1011, 8, "binary: 11", "strtoul does not understand 0b: skip those two characters and use base 2")


@test("several arguments, in order (the Project 1 example)", points=8,
      run="bits 0x1234 0b101100111000 7", needs=["bits"])
def _(c):
    check_values(c, [("0x1234", 0x1234), ("0b101100111000", 2872), ("7", 7)])


@test("zero and the largest 32-bit value", points=8,
      run="bits 0 4294967295 0xffffffff 0b10000000000000000000000000000000", needs=["bits"])
def _(c):
    check_values(c, [("0", 0), ("4294967295", 4294967295), ("0xffffffff", 0xffffffff),
                     ("0b10000000000000000000000000000000", 1 << 31)],
                 hint="0 and 4294967295 (= 0xffffffff) are valid 32-bit values: compare with 0xffffffff, not with "
                      "a smaller limit")


@test("bad arguments without any digit: message on stderr, nothing on stdout, exit 1", points=8,
      run="bits xyz 0b 0b2", needs=["bits"])
def _(c):
    c.r.expect_exit(1, hint="bits must exit with status 1 if any argument was bad")
    c.r.expect_empty_stdout(hint="error messages go to standard error (fprintf(stderr, ...)), and an argument without digits prints no value")
    want = "bits: bad argument: xyz\nbits: bad argument: 0b\nbits: bad argument: 0b2\n"
    expect(c.r.stderr == want, "expected exactly these lines on standard error:\n%s\ngot:\n%s" % (want, c.r.stderr or '(nothing)'))


@test("trailing junk: message on stderr AND the value of the leading digits (Project 1)", points=8,
      run="bits 123abcefg 09", needs=["bits"])
def _(c):
    c.r.expect_exit(1)
    pairs = [("123abcefg", 123), ("09", 0)]
    c.r.expect_stdout(block("123abcefg", 123) + block("09", 0),
                      hint=mismatch_hint(pairs, c.r.stdout, "after the error message, bits still prints the value strtoul "
                                         "converted (123 for 123abcefg; 0 for 09, since 9 is not an octal digit)"))
    want = "bits: bad argument: 123abcefg\nbits: bad argument: 09\n"
    expect(c.r.stderr == want, "expected on standard error:\n%s\ngot:\n%s" % (want, c.r.stderr or '(nothing)'))


@test("values that do not fit: strtoul overflow (perror) and more than 32 bits", points=8,
      run="bits 99999999999999999999 4294967296 0x100000000", needs=["bits"])
def _(c):
    c.r.expect_exit(1)
    c.r.expect_empty_stdout()
    want = ("strtoul: Numerical result out of range\n"
            "bits: does not fit in 32 bits: 4294967296\n"
            "bits: does not fit in 32 bits: 0x100000000\n")
    expect(c.r.stderr == want, "expected on standard error:\n%s\ngot:\n%s\nhint: set errno = 0 before strtoul and "
           "call perror(\"strtoul\") if it is not 0 afterwards; then compare the value with 0xffffffff" % (want, c.r.stderr or '(nothing)'))


@test("no arguments: usage message on stderr, exit 1", points=8, run="bits", needs=["bits"])
def _(c):
    c.r.expect_exit(1)
    c.r.expect_empty_stdout()
    c.r.expect_stderr_match(r"^usage: bits NUMBER\.\.\.$")


# ---- observation questions ----------------------------------------------------------
def answers(c):
    import os
    path = os.path.join(c.root, "labs", "lab1", "answers.txt")
    a = {}
    if os.path.exists(path):
        for line in open(path, errors="replace"):
            line = line.strip()
            if line[:1] == "Q" and ":" in line:
                k, v = line.split(":", 1)
                a[k.strip().upper()] = v.strip()
    return a


def ask(q, points, ok, what):
    @test("labs/lab1/answers.txt %s: %s" % (q, what), points=points, host=True)
    def _(c):
        got = answers(c).get(q, "")
        expect(got != "", "%s is not answered in labs/lab1/answers.txt (write the answer after '%s:')" % (q, q))
        expect(ok(got), "%s: %r is not right; look again (handout, part 2)" % (q, got))


ask("Q1", 5, lambda s: s.split()[0] == "1", "PID of init")
ask("Q2", 5, lambda s: s.split()[0] == "139", "exit status after crash null")
ask("Q3", 5, lambda s: s.upper().replace("SIG", "").split()[0] in ("SEGV", "SEGV.") or "SEGMENTATION" in s.upper(), "signal")
ask("Q4", 5, lambda s: s.split()[0].lower().strip('".') == "default", "scheduling policy")
