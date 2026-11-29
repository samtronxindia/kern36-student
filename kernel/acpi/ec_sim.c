/* Simulated embedded controller: see ec_sim.h. Pure C (host test and kernel test mode). */
#include "ec_sim.h"
#include "ec_proto.h"

enum { S_IDLE, S_RD_ADDR, S_WR_ADDR, S_WR_DATA };

void ec_sim_init(struct ec_sim *s, uint16_t data_port, uint16_t sc_port, int latency) {
    uint8_t *b = (uint8_t *)s;
    for (unsigned i = 0; i < sizeof *s; i++) b[i] = 0;
    s->data_port = data_port;
    s->sc_port = sc_port;
    s->latency = latency;
}

static void sim_tick(struct ec_sim *s) {
    if (s->busy > 0 && --s->busy == 0) s->sts &= (uint8_t)~EC_STS_IBF;
}

uint8_t ec_sim_inb(void *ctx, uint16_t port) {
    struct ec_sim *s = ctx;
    if (s->fault == EC_SIM_ABSENT) return 0xFF;
    if (port == s->sc_port) {
        sim_tick(s);
        uint8_t v = s->sts;
        if (s->nq) v |= EC_STS_SCI_EVT;
        return v;
    }
    if (port != s->data_port) return 0xFF;
    s->sts &= (uint8_t)~EC_STS_OBF;
    return s->data_out;
}

static void answer(struct ec_sim *s, uint8_t v) {
    if (s->fault == EC_SIM_NO_ANSWER) return;
    s->data_out = v;
    s->sts |= EC_STS_OBF;
}

void ec_sim_outb(void *ctx, uint16_t port, uint8_t v) {
    struct ec_sim *s = ctx;
    if (s->fault == EC_SIM_ABSENT || (port != s->sc_port && port != s->data_port)) return;
    s->sts |= EC_STS_IBF;
    s->busy = s->fault == EC_SIM_IBF_STUCK ? 1 << 30 : s->latency;
    if (port == s->sc_port) {
        s->sts |= EC_STS_CMD;
        s->cmds++;
        switch (v) {
        case EC_CMD_READ: s->st = S_RD_ADDR; break;
        case EC_CMD_WRITE: s->st = S_WR_ADDR; break;
        case EC_CMD_QUERY:
            s->st = S_IDLE;
            if (s->nq) {
                answer(s, s->queries[0]);
                for (int i = 1; i < s->nq; i++) s->queries[i - 1] = s->queries[i];
                s->nq--;
            } else {
                answer(s, 0);
            }
            break;
        default: s->st = S_IDLE;
        }
        return;
    }
    s->sts &= (uint8_t)~EC_STS_CMD;
    switch (s->st) {
    case S_RD_ADDR: answer(s, s->ram[v]); s->st = S_IDLE; break;
    case S_WR_ADDR: s->addr = v; s->st = S_WR_DATA; break;
    case S_WR_DATA: s->ram[s->addr] = v; s->st = S_IDLE; break;
    default: break;
    }
}

int ec_sim_queue_event(struct ec_sim *s, uint8_t query) {
    if (s->nq >= (int)sizeof s->queries) return -1;
    s->queries[s->nq++] = query;
    return 0;
}
