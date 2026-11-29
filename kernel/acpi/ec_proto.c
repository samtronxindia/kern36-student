/* ACPI EC protocol state machine (see ec_proto.h). Pure C: compiled into the kernel and,
 * by kernel/tests/acpi/run_ec_test.sh, into a host program with a simulated EC. */
#include "ec_proto.h"

uint8_t ec_status(struct ec_dev *ec) { return ec->io.inb(ec->io.ctx, ec->sc_port); }

/* Wait until (status & mask) == want, at most EC_TIMEOUT_US. Polls every ~10 us: an EC
 * answers in tens of microseconds; a busy wait is fine on our non-preemptive kernel and
 * keeps the transaction atomic (no other EC user can run in between on one CPU). */
static int wait_for(struct ec_dev *ec, uint8_t mask, uint8_t want, const char *what) {
    uint64_t start = ec->io.now_us(ec->io.ctx);
    for (;;) {
        uint8_t s = ec_status(ec);
        if ((s & mask) == want) return 0;
        if (ec->io.now_us(ec->io.ctx) - start > EC_TIMEOUT_US) {
            ec->last_error = what;
            return -1;
        }
        ec->io.udelay(ec->io.ctx, 10);
    }
}

static int begin(struct ec_dev *ec) {
    if (ec->dead) { ec->last_error = "EC disabled after repeated timeouts"; return -1; }
    /* A byte left in DATA by an earlier, timed-out transaction would be taken for our
     * answer: read it away (bounded: a broken EC reporting OBF forever must not hang us). */
    for (int i = 0; i < 16 && (ec_status(ec) & EC_STS_OBF); i++) {
        (void)ec->io.inb(ec->io.ctx, ec->data_port);
        ec->stale_drained++;
        ec->io.udelay(ec->io.ctx, 10);
    }
    return wait_for(ec, EC_STS_IBF, 0, "IBF stuck before command");
}

static int done(struct ec_dev *ec, int r) {
    ec->transactions++;
    if (r == 0) { ec->fail_run = 0; return 0; }
    ec->timeouts++;
    if (++ec->fail_run >= EC_DEAD_AFTER) ec->dead = 1;
    return -1;
}

int ec_read(struct ec_dev *ec, uint8_t addr, uint8_t *val) {
    if (begin(ec)) return done(ec, -1);
    ec->io.outb(ec->io.ctx, ec->sc_port, EC_CMD_READ);
    if (wait_for(ec, EC_STS_IBF, 0, "IBF stuck after RD_EC")) return done(ec, -1);
    ec->io.outb(ec->io.ctx, ec->data_port, addr);
    if (wait_for(ec, EC_STS_OBF, EC_STS_OBF, "no data (OBF) after RD_EC address")) return done(ec, -1);
    *val = ec->io.inb(ec->io.ctx, ec->data_port);
    return done(ec, 0);
}

int ec_write(struct ec_dev *ec, uint8_t addr, uint8_t val) {
    if (begin(ec)) return done(ec, -1);
    ec->io.outb(ec->io.ctx, ec->sc_port, EC_CMD_WRITE);
    if (wait_for(ec, EC_STS_IBF, 0, "IBF stuck after WR_EC")) return done(ec, -1);
    ec->io.outb(ec->io.ctx, ec->data_port, addr);
    if (wait_for(ec, EC_STS_IBF, 0, "IBF stuck after WR_EC address")) return done(ec, -1);
    ec->io.outb(ec->io.ctx, ec->data_port, val);
    if (wait_for(ec, EC_STS_IBF, 0, "IBF stuck after WR_EC data")) return done(ec, -1);
    return done(ec, 0);
}

int ec_query(struct ec_dev *ec, uint8_t *query) {
    if (begin(ec)) return done(ec, -1);
    ec->io.outb(ec->io.ctx, ec->sc_port, EC_CMD_QUERY);
    if (wait_for(ec, EC_STS_OBF, EC_STS_OBF, "no data (OBF) after QR_EC")) return done(ec, -1);
    *query = ec->io.inb(ec->io.ctx, ec->data_port);
    return done(ec, 0);
}
