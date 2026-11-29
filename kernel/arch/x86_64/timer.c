/* Timekeeping: calibrate the LAPIC timer (and TSC) against a reference clock, then run
 * the LAPIC timer in periodic mode at TIMER_HZ.
 *
 * Reference clock, in order of preference:
 *   1. HPET (ACPI "HPET" table; IA-PC HPET spec 1.0a) - a readable, fixed-rate counter.
 *   2. PIT channel 2 with the gate in port 0x61 (mode 0 one-shot, poll OUT2). Newer Intel
 *      platforms may clock-gate or omit the 8254, so the result is sanity-checked.
 *   3. CPUID leaf 0x15 (Intel: TSC/crystal ratio and crystal Hz; on such CPUs the LAPIC
 *      timer runs at the crystal clock, SDM 10.5.4).
 * Each measurement is done 3 times and the median is used (SMIs/VM exits cause outliers).
 *
 * timer_ns uses the TSC if it is invariant (CPUID 0x80000007 EDX[8]); otherwise ticks plus
 * the LAPIC current count. TSC-deadline mode is not used (periodic mode works everywhere);
 * its presence is only logged. */
#include <kernel/acpi.h>
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/timer.h>

#define CAL_MS 50
#define LAPIC_DIV1 0xB /* divide configuration register value for divide-by-1 */

static volatile uint64_t ticks;
static uint64_t lapic_hz;   /* LAPIC timer input clock (divide by 1) */
static uint64_t tsc_hz;
static uint64_t tsc_mult;   /* ns = (delta * tsc_mult) >> 32 */
static uint64_t tsc0;
static int tsc_invariant;
static uint32_t lapic_period; /* initial count for one tick */
static int running;

/* ---- HPET ---- */
static volatile uint8_t *hpet;
static uint64_t hpet_period_fs; /* femtoseconds per counter tick */
static int hpet_32bit;

static uint64_t hpet_counter(void) {
    return hpet_32bit ? mmio_read32((const void *)(hpet + 0xF0)) : mmio_read64((const void *)(hpet + 0xF0));
}

static int hpet_probe(void) {
    const struct acpi_sdt_header *t = acpi_find_table("HPET", 0);
    if (!t || t->length < 56) return 0;
    const uint8_t *p = (const uint8_t *)t;
    uint8_t space = p[40];
    uint64_t addr; __builtin_memcpy(&addr, p + 44, 8);
    if (space != 0 || !addr) { kprintf("timer: HPET not in system memory space, ignored\n"); return 0; }
    hpet = vmm_map_mmio(addr, 1024);
    if (!hpet) return 0;
    uint64_t cap = mmio_read64((const void *)hpet);
    hpet_period_fs = cap >> 32;
    hpet_32bit = !((cap >> 13) & 1);
    /* Spec: period must be non-zero and <= 100 ns (0x05F5E100 fs). All-ones = no device. */
    if (hpet_period_fs == 0 || hpet_period_fs > 0x05F5E100ULL) {
        kprintf("timer: HPET at %lx has bogus period %lu fs, ignored\n", addr, hpet_period_fs);
        hpet = NULL;
        return 0;
    }
    uint64_t conf = mmio_read64((const void *)(hpet + 0x10));
    if (!(conf & 1)) mmio_write64((void *)(hpet + 0x10), (conf | 1) & ~2ULL); /* ENABLE, no legacy routing */
    /* Make sure it actually counts. */
    uint64_t c0 = hpet_counter();
    for (int i = 0; i < 100000 && hpet_counter() == c0; i++) cpu_pause();
    if (hpet_counter() == c0) { kprintf("timer: HPET counter not running, ignored\n"); hpet = NULL; return 0; }
    return 1;
}

/* ---- one calibration window ---- */
struct sample { uint64_t ref_ns, lapic, tsc; };

static void lapic_count_start(void) {
    lapic_write(LAPIC_REG_TIMER_DIV, LAPIC_DIV1);
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED); /* one-shot, masked */
    lapic_write(LAPIC_REG_TIMER_INIT, 0xFFFFFFFF);
}

static int window_hpet(struct sample *s) {
    uint64_t mask = hpet_32bit ? 0xFFFFFFFFULL : ~0ULL;
    uint64_t target = (uint64_t)CAL_MS * 1000000000000ULL / hpet_period_fs;
    lapic_count_start();
    uint64_t h0 = hpet_counter(), t0 = rdtsc();
    uint32_t l0 = lapic_read(LAPIC_REG_TIMER_CUR);
    uint64_t dh;
    do { dh = (hpet_counter() - h0) & mask; } while (dh < target);
    uint32_t l1 = lapic_read(LAPIC_REG_TIMER_CUR);
    uint64_t t1 = rdtsc();
    s->ref_ns = dh * hpet_period_fs / 1000000;
    s->lapic = l0 - l1;
    s->tsc = t1 - t0;
    return 0;
}

static int window_pit(struct sample *s) {
    const uint32_t count = 1193182u * CAL_MS / 1000; /* < 65536 for CAL_MS <= 54 */
    uint8_t p61 = inb(0x61);
    outb(0x61, (p61 & ~0x02) | 0x01);       /* gate2 high, speaker off */
    outb(0x43, 0xB0);                       /* ch2, lo/hi byte, mode 0, binary */
    outb(0x42, count & 0xFF);
    outb(0x42, count >> 8);                 /* counting starts now */
    lapic_count_start();
    uint64_t t0 = rdtsc();
    uint32_t l0 = lapic_read(LAPIC_REG_TIMER_CUR);
    /* OUT2 must start low in mode 0; if it is already high the PIT is absent/gated. */
    if (inb(0x61) & 0x20) { outb(0x61, p61); return -1; }
    uint64_t polls = 0;
    while (!(inb(0x61) & 0x20)) {
        /* Bail out after ~2e9 TSC cycles (>= 0.2 s even at 10 GHz). */
        if ((++polls & 0xFF) == 0 && rdtsc() - t0 > 2000000000ULL) { outb(0x61, p61); return -1; }
    }
    uint32_t l1 = lapic_read(LAPIC_REG_TIMER_CUR);
    uint64_t t1 = rdtsc();
    outb(0x61, p61);
    s->ref_ns = (uint64_t)count * 1000000000ULL / 1193182u;
    s->lapic = l0 - l1;
    s->tsc = t1 - t0;
    return polls < 16 ? -1 : 0; /* finished impossibly fast: not a real PIT */
}

static uint64_t median3(uint64_t a, uint64_t b, uint64_t c) {
    if (a > b) { uint64_t t = a; a = b; b = t; } /* a <= b */
    if (b > c) b = c;                            /* b = min(b, c) */
    return a > b ? a : b;                        /* max(a, min(b, c)) = median */
}

static int calibrate(int (*window)(struct sample *)) {
    uint64_t lh[3], th[3];
    for (int i = 0; i < 3; i++) {
        struct sample s;
        if (window(&s) < 0 || s.ref_ns == 0) return -1;
        lh[i] = s.lapic * 1000000000ULL / s.ref_ns;
        th[i] = s.tsc * 1000000000ULL / s.ref_ns;
    }
    lapic_hz = median3(lh[0], lh[1], lh[2]);
    tsc_hz = median3(th[0], th[1], th[2]);
    return 0;
}

static int calibrate_cpuid15(void) {
    uint32_t a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    if (a < 0x15) return -1;
    cpuid(0x15, 0, &a, &b, &c, &d); /* EAX denominator, EBX numerator, ECX crystal Hz */
    if (!a || !b || !c) return -1;
    lapic_hz = c;
    tsc_hz = (uint64_t)c * b / a;
    return 0;
}

static void tick_irq(struct interrupt_frame *f, void *ctx) {
    (void)f; (void)ctx;
    ticks++;
    sched_timer_tick(); /* process core: accounting, time slices, sleep timeouts, tick hooks */
}

uint64_t timer_ticks(void) { return ticks; }

static uint64_t tsc_to_ns(uint64_t delta) {
    return (uint64_t)(((unsigned __int128)delta * tsc_mult) >> 32);
}

uint64_t timer_ns(void) {
    if (tsc_invariant) return tsc_to_ns(rdtsc() - tsc0);
    if (!running) return 0;
    static uint64_t last;
    uint64_t fl = irq_save();
    uint64_t t = ticks;
    uint32_t cur = lapic_read(LAPIC_REG_TIMER_CUR);
    /* If the counter reloaded but its interrupt is still pending (we have IF=0, or it is
     * racing us), the tick has not been counted yet. IRR: 8 x 32-bit regs, 0x10 apart. */
    uint32_t irr = lapic_read(LAPIC_REG_IRR0 + (VEC_LAPIC_TIMER / 32) * 0x10);
    if (irr & (1u << (VEC_LAPIC_TIMER % 32))) t++;
    uint64_t ns = t * (1000000000ULL / TIMER_HZ) + (uint64_t)(lapic_period - cur) * 1000000000ULL / lapic_hz;
    if (ns < last) ns = last; /* keep it monotonic across the pending-check race */
    last = ns;
    irq_restore(fl);
    return ns;
}

void timer_udelay(uint64_t us) {
    if (tsc_hz) {
        uint64_t cycles = us * (tsc_hz / 1000000) + us * (tsc_hz % 1000000) / 1000000;
        uint64_t start = rdtsc();
        while (rdtsc() - start < cycles) cpu_pause();
    } else {
        while (us--) io_wait(); /* ~1 us per port 0x80 write on PC hardware; rough */
    }
}

void timer_sleep_ms(uint64_t ms) {
    uint64_t fl; __asm__ volatile("pushfq; pop %0" : "=r"(fl));
    if (!running || !(fl & (1ULL << 9))) { timer_udelay(ms * 1000); return; }
    uint64_t end = timer_ns() + ms * 1000000ULL;
    while (timer_ns() < end) cpu_halt(); /* the periodic tick wakes us at least every 1/TIMER_HZ */
}

void timer_init(void) {
    if (!lapic_ready()) { kprintf("timer: no LAPIC, timer unavailable\n"); return; }
    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    int has_deadline = (c >> 24) & 1;
    cpuid(0x80000000, 0, &a, &b, &c, &d);
    if (a >= 0x80000007) { cpuid(0x80000007, 0, &a, &b, &c, &d); tsc_invariant = (d >> 8) & 1; }

    const char *src = "none";
    if (hpet_probe() && calibrate(window_hpet) == 0) src = "HPET";
    else if (calibrate(window_pit) == 0) src = "PIT";
    else if (calibrate_cpuid15() == 0) src = "CPUID.15h";
    /* Sanity limits: anything outside these is a broken reference clock. */
    if (lapic_hz < 1000000 || lapic_hz > 10000000000ULL) {
        kprintf("timer: calibration via %s failed (LAPIC %lu Hz); assuming 100 MHz\n", src, lapic_hz);
        lapic_hz = 100000000; src = "guess";
    }
    if (tsc_hz < 50000000 || tsc_hz > 20000000000ULL) tsc_hz = 0;
    if (!tsc_hz) tsc_invariant = 0;
    if (tsc_hz) tsc_mult = (1000000000ULL << 32) / tsc_hz;

#if CORE_SELFTEST
    {
        /* Cross-check: time a 20 ms TSC-based udelay with the LAPIC counter (one-shot) and,
         * if present, the HPET. All three should agree within a few percent. */
        lapic_count_start();
        uint64_t h0 = hpet ? hpet_counter() : 0;
        uint32_t l0 = lapic_read(LAPIC_REG_TIMER_CUR);
        timer_udelay(20000);
        uint32_t l1 = lapic_read(LAPIC_REG_TIMER_CUR);
        uint64_t hpet_us = hpet ? ((hpet_counter() - h0) & (hpet_32bit ? 0xFFFFFFFFULL : ~0ULL)) *
                                      hpet_period_fs / 1000000000ULL : 0;
        uint64_t lapic_us = (uint64_t)(l0 - l1) * 1000000ULL / lapic_hz;
        kprintf("timer: selftest udelay(20000us): LAPIC measured %lu us, HPET measured %lu us%s\n",
                lapic_us, hpet_us, hpet ? "" : " (no HPET)");
        if (lapic_us < 19000 || lapic_us > 21000 || (hpet && (hpet_us < 19000 || hpet_us > 21000)))
            kprintf("timer: WARNING: clocks disagree by more than 5%%\n");
    }
#endif

    lapic_period = (uint32_t)(lapic_hz / TIMER_HZ);
    irq_install(VEC_LAPIC_TIMER, tick_irq, NULL);
    lapic_write(LAPIC_REG_TIMER_DIV, LAPIC_DIV1);
    lapic_write(LAPIC_REG_LVT_TIMER, VEC_LAPIC_TIMER | (1u << 17)); /* periodic, unmasked */
    lapic_write(LAPIC_REG_TIMER_INIT, lapic_period);
    tsc0 = rdtsc();
    running = 1;

    kprintf("timer: ref %s, LAPIC %lu.%03lu MHz, TSC %lu.%03lu MHz (%s), %u Hz periodic tick, "
            "TSC-deadline %s (unused)\n", src, lapic_hz / 1000000, lapic_hz / 1000 % 1000,
            tsc_hz / 1000000, tsc_hz / 1000 % 1000,
            tsc_invariant ? "invariant, used for timer_ns" : "not invariant", TIMER_HZ,
            has_deadline ? "available" : "absent");
}
