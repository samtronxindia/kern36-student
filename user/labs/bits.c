/* bits - show unsigned 32-bit numbers in decimal, hex and binary, and bit-reversed.
 * ECE 3600 lab 1 (labs/lab1/handout.md). Your name: ____________________
 *
 *   bits NUMBER...       NUMBER is decimal (12), octal (012), hex (0x12) or binary (0b1100)
 *
 * For every NUMBER, in order, bits prints three lines on standard output:
 *     0x1234 = 4660 = 0x00001234 = 0b00000000000000000001001000110100
 *     bitrev = 742916096 = 0x2c480000 = 0b00101100010010000000000000000000
 *     (an empty line)
 * Error messages go to standard error (see the handout for the exact rules). The exit
 * status is 0 if every argument was valid and 1 otherwise. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

/* Print x as "0b" followed by exactly 32 binary digits, most significant bit first. */
static void print_binary(unsigned int x) {
   /* TODO(lab 1): for bit = 31 down to 0: print '1' if that bit of x is set, else '0'.
    * Hint: (x >> bit) & 1 is the value of one bit. */
   printf("0b?");
   (void)x;
}

/* Return x with its 32 bits in the opposite order: bit 0 becomes bit 31, bit 1 becomes
 * bit 30, ..., bit 31 becomes bit 0. */
static unsigned int bit_reverse(unsigned int x) {
   /* TODO(lab 1): r = 0; repeat 32 times: shift r left by one, put the lowest bit of x
    * into the lowest bit of r, shift x right by one. Return r. */
   return x;
}

static int exit_status = 0;         /* becomes 1 as soon as any error message is printed */

/* Print "bits: WHY: ARG" on standard error and remember that something went wrong. */
static void complain(const char *why, const char *arg) {
    fprintf(stderr, "bits: %s: %s\n", why, arg);
    exit_status = 1;
}

/* Print one value as "LABEL = decimal = 0xhex = 0bbinary" and a newline. */
static void print_line(const char *label, unsigned int x) {
    printf("%s = %u = 0x%08x = ", label, x, x);
    print_binary(x);
    printf("\n");
}

/* Convert one command-line argument. On success store the value in *value and return 1;
 * otherwise print an error message on stderr and return 0. A value is still produced
 * (return 1) when only the end of the argument is bad ("123abc" -> error message, 123). */
static int convert(const char *arg, unsigned int *value) {
   /* TODO(lab 1), in this order (the handout has the details):
    *  1. if arg starts with "0b" or "0B": the digits start at arg + 2 and the base is 2;
    *     otherwise the digits are arg itself and the base is 0
    *  2. errno = 0; v = strtoul(digits, &end, base);
    *  3. errno != 0      -> perror("strtoul"); exit_status = 1; return 0
    *  4. end == digits   -> complain("bad argument", arg); return 0
    *  5. *end != '\0'    -> complain("bad argument", arg); and keep going
    *  6. v > 0xffffffff  -> complain("does not fit in 32 bits", arg); return 0
    *  7. *value = v; return 1 */
   (void)arg; (void)complain;     /* delete this line when you write the code */
   *value = 0;
   return 1;
}

int main(int argc, char **argv) {
   /* TODO(lab 1): no arguments -> print "usage: bits NUMBER..." on stderr and return 1 */
    for (int i = 1; i < argc; i++) {
        unsigned int x;
        if (!convert(argv[i], &x))
            continue;               /* the error message was already printed */
        print_line(argv[i], x);
        print_line("bitrev", bit_reverse(x));
        printf("\n");
    }
    return exit_status;
}
