/* ec_test.c - host test of the ACPI EC protocol (kernel/acpi/ec_proto.c) against a simulated
 * embedded controller. Build and run: kernel/tests/acpi/run_ec_test.sh
 *
 * QEMU has no EC, so this is where the protocol itself is exercised: the simulated EC is a
 * state machine with the ACPI 6.5 chapter 12 behaviour (IBF set while it "processes" a
 * byte for a configurable number of status polls, OBF set when it has an answer, SCI_EVT
 * with a query queue) and fault modes: never clearing IBF, never answering, a stale byte
 * left in DATA, and garbage status (0xFF, nothing at the ports). Time is virtual: udelay
 * advances a counter, so the 500 ms timeouts cost nothing. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../acpi/ec_proto.h"
#include "../../acpi/ec_sim.h"

/* The simulated EC is kernel/acpi/ec_sim.c (the kernel uses the same model with
 * acpitest=ec); this file adds virtual time and the checks. */
struct host { struct ec_sim s; uint64_t now_us; };

#define DATA 0x62
#define SC 0x66

static uint8_t h_inb(void *c, uint16_t port) { return ec_sim_inb(&((struct host *)c)->s, port); }
static void h_outb(void *c, uint16_t port, uint8_t v) { ec_sim_outb(&((struct host *)c)->s, port, v); }
static void sim_udelay(void *c, uint32_t us) { ((struct host *)c)->now_us += us; }
static uint64_t sim_now(void *c) { return ((struct host *)c)->now_us; }

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void setup(struct host *h, struct ec_dev *ec, int latency) {
    memset(h, 0, sizeof *h);
    memset(ec, 0, sizeof *ec);
    ec_sim_init(&h->s, DATA, SC, latency);
    for (int i = 0; i < 256; i++) h->s.ram[i] = (uint8_t)(i * 7 + 3);
    ec->data_port = DATA;
    ec->sc_port = SC;
    ec->io = (struct ec_io){ h_inb, h_outb, sim_udelay, sim_now, h };
}

int main(void) {
    struct host h;
    struct ec_dev ec;
    uint8_t v;

    /* 1. reads and writes with various EC speeds */
    for (int lat = 1; lat <= 50; lat += 7) {
        setup(&h, &ec, lat);
        for (int a = 0; a < 256; a += 17) {
            CHECK(ec_read(&ec, (uint8_t)a, &v) == 0 && v == (uint8_t)(a * 7 + 3), "read 0x%x latency %d", a, lat);
        }
        CHECK(ec_write(&ec, 0x40, 0x99) == 0 && h.s.ram[0x40] == 0x99, "write latency %d", lat);
        CHECK(ec_read(&ec, 0x40, &v) == 0 && v == 0x99, "read back latency %d", lat);
        CHECK(ec.timeouts == 0, "no timeouts at latency %d", lat);
    }

    /* 2. queries: SCI_EVT set while events are queued; QR_EC returns them in order, then 0 */
    setup(&h, &ec, 3);
    h.s.queries[0] = 0x20; h.s.queries[1] = 0x51; h.s.nq = 2;
    CHECK(ec_status(&ec) & EC_STS_SCI_EVT, "SCI_EVT with queued events");
    CHECK(ec_query(&ec, &v) == 0 && v == 0x20, "first query 0x20 (got 0x%x)", v);
    CHECK(ec_query(&ec, &v) == 0 && v == 0x51, "second query 0x51 (got 0x%x)", v);
    CHECK(ec_query(&ec, &v) == 0 && v == 0, "no more events -> 0");
    CHECK(!(ec_status(&ec) & EC_STS_SCI_EVT), "SCI_EVT clear");

    /* 3. a stale output byte (OBF set before our command) is drained, not taken as the answer */
    setup(&h, &ec, 2);
    h.s.data_out = 0xEE; h.s.sts |= EC_STS_OBF;
    CHECK(ec_read(&ec, 0x10, &v) == 0 && v == (uint8_t)(0x10 * 7 + 3), "stale byte drained (got 0x%x)", v);
    CHECK(ec.stale_drained == 1, "stale byte counted");

    /* 4. IBF never clears: bounded wait, error, and after EC_DEAD_AFTER failures the EC is
     * declared dead and later calls fail immediately (no more 500 ms stalls) */
    setup(&h, &ec, 2);
    h.s.fault = EC_SIM_IBF_STUCK;
    uint64_t t0 = h.now_us;
    CHECK(ec_read(&ec, 1, &v) == -1, "stuck IBF -> error");
    uint64_t took = h.now_us - t0;
    CHECK(took >= EC_TIMEOUT_US && took < EC_TIMEOUT_US + 1000, "timeout bounded (%llu us)", (unsigned long long)took);
    for (int i = 1; i < EC_DEAD_AFTER; i++) ec_read(&ec, 1, &v);
    CHECK(ec.dead, "EC dead after %d failures", EC_DEAD_AFTER);
    t0 = h.now_us;
    int cmds = h.s.cmds;
    CHECK(ec_write(&ec, 1, 2) == -1 && h.now_us == t0 && h.s.cmds == cmds, "dead EC: fails at once, touches nothing");

    /* 5. no answer to RD_EC: OBF wait times out */
    setup(&h, &ec, 2);
    h.s.fault = EC_SIM_NO_ANSWER;
    CHECK(ec_read(&ec, 5, &v) == -1 && ec.last_error && strstr(ec.last_error, "OBF"), "no answer -> OBF timeout (%s)", ec.last_error);
    h.s.fault = EC_SIM_OK;
    CHECK(ec_read(&ec, 5, &v) == 0 && v == (uint8_t)(5 * 7 + 3), "recovers after a single failure");
    CHECK(!ec.dead && ec.fail_run == 0, "failure run reset");

    /* 6. nothing at the ports (status 0xFF: IBF always set) */
    setup(&h, &ec, 1);
    h.s.fault = EC_SIM_ABSENT;
    CHECK(ec_status(&ec) == 0xFF, "absent EC reads 0xFF");
    CHECK(ec_read(&ec, 0, &v) == -1, "absent EC -> error, no hang");

    printf("ec_test: %d/%d checks passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}
