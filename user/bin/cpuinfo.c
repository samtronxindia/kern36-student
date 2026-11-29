/* cpuinfo - processor vendor, model and features, read with the CPUID instruction (which
 * works in user mode: no system call needed). */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

int main(void) {
    uint32_t a, b, c, d, max_ext;
    char vendor[13] = { 0 }, brand[49] = { 0 };
    cpuid(0, &a, &b, &c, &d);
    memcpy(vendor, &b, 4); memcpy(vendor + 4, &d, 4); memcpy(vendor + 8, &c, 4);
    cpuid(0x80000000, &max_ext, &b, &c, &d);
    if (max_ext >= 0x80000004)
        for (uint32_t i = 0; i < 3; i++) {
            uint32_t r[4];
            cpuid(0x80000002 + i, &r[0], &r[1], &r[2], &r[3]);
            memcpy(brand + i * 16, r, 16);
        }
    const char *name = brand;
    while (*name == ' ') name++;
    cpuid(1, &a, &b, &c, &d);
    unsigned family = (a >> 8 & 0xf) + (a >> 20 & 0xff), model = (a >> 4 & 0xf) | (a >> 12 & 0xf0);
    printf("vendor:   %s\nmodel:    %s\nfamily %u model %u stepping %u\n", vendor,
           *name ? name : "(no brand string)", family, model, a & 0xf);
    printf("features:%s%s%s%s%s%s%s%s\n", d & (1u << 0) ? " fpu" : "", d & (1u << 9) ? " apic" : "",
           c & (1u << 21) ? " x2apic" : "", d & (1u << 25) ? " sse" : "", d & (1u << 26) ? " sse2" : "",
           c & (1u << 0) ? " sse3" : "", c & (1u << 28) ? " avx" : "", c & (1u << 31) ? " hypervisor" : "");
    return 0;
}
