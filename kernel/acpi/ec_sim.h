/* A simulated ACPI embedded controller (ACPI 6.5 chapter 12 behaviour), pure C, no kernel
 * dependency. Used twice:
 *  - kernel/tests/acpi/ec_test.c runs the EC protocol (ec_proto.c) against it on the host,
 *    with fault modes (stuck IBF, no answer, absent EC) and virtual time;
 *  - the kernel uses it when booted with acpitest=ec or acpitest=ecpower (ec.c): QEMU has
 *    no EC, so the EmbeddedControl address-space handler, the EC's _REG, AML reading and
 *    writing EC registers and the query (_Qxx) path can then be exercised end to end in
 *    QEMU against this model instead of real ports. Never used otherwise.
 * The model: IBF stays set for `latency` status reads after each byte written; OBF is set
 * when an answer is in DATA and cleared by reading DATA; SCI_EVT is set while events are
 * queued and QR_EC returns them in order (0 = none). */
#ifndef KERNEL_ACPI_EC_SIM_H
#define KERNEL_ACPI_EC_SIM_H
#include <stdint.h>

enum ec_sim_fault { EC_SIM_OK, EC_SIM_IBF_STUCK, EC_SIM_NO_ANSWER, EC_SIM_ABSENT };

struct ec_sim {
    uint16_t data_port, sc_port;
    uint8_t ram[256];
    uint8_t sts, data_out;
    int busy;                    /* status reads until IBF clears */
    int latency;                 /* status reads per byte */
    int st;                      /* protocol state (ec_sim.c) */
    uint8_t addr;
    uint8_t queries[8];
    int nq;
    enum ec_sim_fault fault;
    int cmds;                    /* commands received (tests) */
};

void ec_sim_init(struct ec_sim *s, uint16_t data_port, uint16_t sc_port, int latency);
/* Port accessors with the ec_io signature (ctx = the struct ec_sim). */
uint8_t ec_sim_inb(void *ctx, uint16_t port);
void ec_sim_outb(void *ctx, uint16_t port, uint8_t v);
/* Queue an event for QR_EC (sets SCI_EVT). 0 if queued, -1 if the queue is full. */
int ec_sim_queue_event(struct ec_sim *s, uint8_t query);
#endif
