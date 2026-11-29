/* ACPI Embedded Controller protocol (ACPI 6.5 chapter 12), without any kernel or ACPICA
 * dependency so that kernel/tests/acpi/ec_test.c can run it on the host against a
 * simulated EC. The kernel side (port I/O, ACPICA handlers) is ec.c.
 *
 * Two I/O ports: EC_DATA and EC_SC (status when read, command when written).
 *   read byte  : wait IBF=0, SC <- 0x80; wait IBF=0, DATA <- addr; wait OBF=1, DATA -> value
 *   write byte : wait IBF=0, SC <- 0x81; wait IBF=0, DATA <- addr; wait IBF=0, DATA <- value;
 *                wait IBF=0
 *   query      : wait IBF=0, SC <- 0x84; wait OBF=1, DATA -> query number (0 = none)
 * Every wait is bounded (EC_TIMEOUT_US); a stale output byte left by an aborted
 * transaction is drained before a command is issued. */
#ifndef KERNEL_ACPI_EC_PROTO_H
#define KERNEL_ACPI_EC_PROTO_H
#include <stdint.h>

#define EC_STS_OBF     0x01      /* output buffer full: the EC put a byte in DATA */
#define EC_STS_IBF     0x02      /* input buffer full: the EC has not taken our byte yet */
#define EC_STS_CMD     0x08      /* last write was a command */
#define EC_STS_BURST   0x10
#define EC_STS_SCI_EVT 0x20      /* an event is pending: send QR_EC */
#define EC_STS_SMI_EVT 0x40

#define EC_CMD_READ    0x80
#define EC_CMD_WRITE   0x81
#define EC_CMD_BURST_ENABLE  0x82
#define EC_CMD_BURST_DISABLE 0x83
#define EC_CMD_QUERY   0x84

#define EC_TIMEOUT_US  500000    /* per wait, like Linux's ec_delay */
#define EC_DEAD_AFTER  4         /* consecutive timed-out transactions -> stop using the EC */

struct ec_io {
    uint8_t (*inb)(void *ctx, uint16_t port);
    void (*outb)(void *ctx, uint16_t port, uint8_t v);
    void (*udelay)(void *ctx, uint32_t us);
    uint64_t (*now_us)(void *ctx);
    void *ctx;
};

struct ec_dev {
    uint16_t data_port, sc_port;
    struct ec_io io;
    int dead;                    /* stopped after EC_DEAD_AFTER failures in a row */
    int fail_run;
    uint64_t transactions, timeouts, stale_drained;
    const char *last_error;      /* static string describing the last failure */
};

/* 0 on success, -1 on timeout (or EC dead). */
int ec_read(struct ec_dev *ec, uint8_t addr, uint8_t *val);
int ec_write(struct ec_dev *ec, uint8_t addr, uint8_t val);
int ec_query(struct ec_dev *ec, uint8_t *query);
uint8_t ec_status(struct ec_dev *ec);
#endif
