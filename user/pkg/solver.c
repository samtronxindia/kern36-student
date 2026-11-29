/* solver.c - dependency resolution.
 *
 * The algorithm is deliberately simple, greedy and deterministic (no search, no
 * backtracking), so a student can follow it by hand:
 *
 *  1. The TARGET set starts as the installed set.
 *  2. Requested removals leave the target set. Requested installs enter it with their
 *     CANDIDATE: the highest version found in any index (ties: the source listed first);
 *     "name=version" asks for that exact version. A name nobody ships but exactly one
 *     package Provides is replaced by that package. "upgrade" replaces every installed
 *     package whose candidate is newer.
 *  3. Dependencies, to a fixed point: packages are visited in name order; for every
 *     Depends entry that the target set does not satisfy, its alternatives are tried left
 *     to right: (a) a package of that name already in the target set is moved to the
 *     highest version that satisfies the constraint; (b) a package of that name is added
 *     at the highest satisfying version; (c) for an unversioned dependency, a provider is
 *     added (the first by name). If a dependency is unsatisfied because its package is
 *     being removed, the dependent package is removed too (cascading removal). Otherwise
 *     the solver stops and explains which dependency failed.
 *  4. Conflicts: if two packages of the target set conflict (by name or through
 *     Provides), and one of them is an installed package that nobody asked for and that is
 *     not changing, that one is scheduled for removal and step 3 runs again; otherwise the
 *     solver stops with an explanation.
 *
 * What it cannot solve (it reports failure where a full SAT solver might succeed):
 * choosing an OLDER candidate or a later alternative because the newest/first choice
 * leads to a conflict further down; diamond constraints that need a version other than
 * the highest satisfying one of a shared dependency; versioned Provides. */
#include "pkgcore.h"
#include <stdlib.h>
#include <string.h>

struct sel {
    const char *name;
    const struct pkginfo *p;      /* chosen version */
    const struct pkginfo *inst;   /* installed version or NULL */
    int manual;
    int requested;                /* named on the command line (install) */
    int in;                       /* in the target set */
    int forced_out;               /* requested removal or cascade: never re-added */
    char *why_out;                /* reason for a cascade removal */
};

struct S {
    const struct db *db;
    const struct pkginfo *avail;
    size_t navail;
    struct sel *s;
    size_t n, cap;
    struct buf *err;
};

static struct sel *find(struct S *S, const char *name) {
    for (size_t i = 0; i < S->n; i++) if (!strcmp(S->s[i].name, name)) return &S->s[i];
    return 0;
}

static struct sel *get(struct S *S, const char *name) {
    struct sel *x = find(S, name);
    if (x) return x;
    if (S->n == S->cap) { S->cap = S->cap ? S->cap * 2 : 32; S->s = xrealloc(S->s, S->cap * sizeof *S->s); }
    x = &S->s[S->n++];
    memset(x, 0, sizeof *x);
    x->name = name;
    return x;
}

/* Highest version of `name` satisfying op/ver (REL_ANY: any). Ties: first in avail order. */
static const struct pkginfo *best(struct S *S, const char *name, enum relop op, const char *ver) {
    const struct pkginfo *b = 0;
    for (size_t i = 0; i < S->navail; i++) {
        const struct pkginfo *p = &S->avail[i];
        if (strcmp(p->name, name) || !relop_holds(p->version, op, ver)) continue;
        if (!b || ver_cmp(p->version, b->version) > 0) b = p;
    }
    return b;
}

int dep_satisfied_by(const struct dep_atom *a, const struct pkginfo *p) {
    if (!strcmp(p->name, a->name)) return relop_holds(p->version, a->op, a->ver);
    if (a->op != REL_ANY) return 0;           /* provides are unversioned */
    for (size_t i = 0; i < p->provides.n; i++) if (!strcmp(p->provides.d[i].alt[0].name, a->name)) return 1;
    return 0;
}

static int satisfied(struct S *S, const struct dep *d) {
    for (size_t j = 0; j < d->nalt; j++)
        for (size_t i = 0; i < S->n; i++)
            if (S->s[i].in && dep_satisfied_by(&d->alt[j], S->s[i].p)) return 1;
    return 0;
}

static int cmp_sel(const void *a, const void *b) { return strcmp(((const struct sel *)a)->name, ((const struct sel *)b)->name); }

/* Try to make dependency d of package `who` true. 1 changed something, 0 impossible. */
static int fix_dep(struct S *S, const char *who, const struct dep *d) {
    for (size_t j = 0; j < d->nalt; j++) {
        const struct dep_atom *a = &d->alt[j];
        struct sel *x = find(S, a->name);
        if (x && x->forced_out) continue;
        const struct pkginfo *c = best(S, a->name, a->op, a->ver);
        if (c) {
            x = get(S, a->name);
            if (!x->in) { x->in = 1; x->manual = x->inst ? x->inst->manual : 0; }
            x->p = c;
            if (pkg_verbose) {
                char *ds = dep_str(d);
                pkg_note("solver: %s needs %s: choosing %s %s", who, ds, c->name, c->version);
                free(ds);
            }
            return 1;
        }
        if (a->op == REL_ANY) {
            /* a provider, first by name (avail is not sorted: scan for the minimum) */
            const struct pkginfo *pv = 0;
            for (size_t i = 0; i < S->navail; i++) {
                const struct pkginfo *p = &S->avail[i];
                struct sel *y = find(S, p->name);
                if (y && y->forced_out) continue;
                if (!dep_satisfied_by(a, p)) continue;
                if (!pv || strcmp(p->name, pv->name) < 0 ||
                    (!strcmp(p->name, pv->name) && ver_cmp(p->version, pv->version) > 0)) pv = p;
            }
            if (pv) {
                struct sel *y = get(S, pv->name);
                if (!y->in) { y->in = 1; y->manual = y->inst ? y->inst->manual : 0; }
                y->p = pv;
                return 1;
            }
        }
    }
    return 0;
}

/* Is dependency d unsatisfiable only because something was removed? */
static int broken_by_removal(struct S *S, const struct dep *d) {
    for (size_t j = 0; j < d->nalt; j++) {
        struct sel *x = find(S, d->alt[j].name);
        if (x && x->forced_out) return 1;
        for (size_t i = 0; i < S->n; i++)
            if (S->s[i].forced_out && S->s[i].inst && dep_satisfied_by(&d->alt[j], S->s[i].inst)) return 1;
    }
    return 0;
}

static void explain_missing(struct S *S, const char *who, const struct dep *d) {
    char *ds = dep_str(d);
    buf_printf(S->err, "%s depends on %s, which cannot be satisfied:\n", who, ds);
    free(ds);
    for (size_t j = 0; j < d->nalt; j++) {
        const struct dep_atom *a = &d->alt[j];
        const struct pkginfo *any = best(S, a->name, REL_ANY, 0);
        if (any) buf_printf(S->err, "  %s: the newest available version is %s\n", a->name, any->version);
        else buf_printf(S->err, "  %s: no repository provides it (run 'pkg update'?)\n", a->name);
    }
}

static int conflicts_with(const struct pkginfo *a, const struct pkginfo *b) {
    for (size_t i = 0; i < a->conflicts.n; i++) {
        const struct dep_atom *c = &a->conflicts.d[i].alt[0];
        if (!strcmp(b->name, c->name)) { if (relop_holds(b->version, c->op, c->ver)) return 1; continue; }
        if (c->op == REL_ANY)
            for (size_t k = 0; k < b->provides.n; k++)
                if (!strcmp(b->provides.d[k].alt[0].name, c->name) && strcmp(a->name, b->name)) return 1;
    }
    return 0;
}

static int same_version(const struct pkginfo *a, const struct pkginfo *b) {
    return a && b && !ver_cmp(a->version, b->version);
}

int solve(const struct db *installed, const struct pkginfo *avail, size_t navail,
          const struct solver_req *req, struct plan *out, struct buf *err) {
    struct S S = { installed, avail, navail, 0, 0, 0, err };
    memset(out, 0, sizeof *out);
    for (size_t i = 0; i < installed->n; i++) {
        struct sel *x = get(&S, installed->pkgs[i].name);
        x->p = x->inst = &installed->pkgs[i];
        x->in = 1;
        x->manual = installed->pkgs[i].manual;
    }
    int ok = 1;
    for (size_t i = 0; i < req->remove.n; i++) {
        struct sel *x = find(&S, req->remove.v[i]);
        if (!x || !x->inst) { buf_printf(err, "package %s is not installed\n", req->remove.v[i]); ok = 0; continue; }
        x->in = 0;
        x->forced_out = 1;
    }
    for (size_t i = 0; i < req->install.n; i++) {
        char *nm = xstrdup(req->install.v[i]);
        char *eq = strchr(nm, '=');
        const char *ver = 0;
        if (eq) { *eq = 0; ver = eq + 1; }
        const struct pkginfo *c = ver ? best(&S, nm, REL_EQ, ver) : best(&S, nm, REL_ANY, 0);
        if (!c && !ver) {
            /* a virtual package: the distinct names of the packages providing it */
            struct strlist prov = { 0, 0, 0 };
            struct dep_atom a = { nm, REL_ANY, 0 };
            for (size_t k = 0; k < navail; k++)
                if (strcmp(avail[k].name, nm) && dep_satisfied_by(&a, &avail[k]) && !sl_has(&prov, avail[k].name))
                    sl_add(&prov, avail[k].name);
            sl_sort(&prov);
            if (prov.n == 1) {
                printf("Note: selecting %s, which provides %s\n", prov.v[0], nm);
                c = best(&S, prov.v[0], REL_ANY, 0);
            } else if (prov.n > 1) {
                buf_printf(err, "%s is a virtual package provided by", nm);
                for (size_t k = 0; k < prov.n; k++) buf_printf(err, " %s", prov.v[k]);
                buf_puts(err, "; install one of them by name\n");
                sl_free(&prov);
                ok = 0;
                free(nm);
                continue;
            }
            sl_free(&prov);
        }
        if (!c) {
            struct sel *x = find(&S, nm);
            if (ver) buf_printf(err, "version %s of %s is not available\n", ver, nm);
            else if (x && x->inst) c = x->inst;   /* installed but in no index: keep it */
            else buf_printf(err, "unable to locate package %s\n", nm);
            if (!c) { ok = 0; free(nm); continue; }
        }
        struct sel *x = get(&S, c->name);
        if (x->forced_out) { buf_printf(err, "%s is both to be installed and removed\n", c->name); ok = 0; free(nm); continue; }
        x->in = 1;
        x->p = c;
        x->manual = 1;
        x->requested = 1;
        free(nm);
    }
    if (req->upgrade_all)
        for (size_t i = 0; i < S.n; i++) {
            struct sel *x = &S.s[i];
            if (!x->in || !x->inst || x->requested) continue;
            const struct pkginfo *c = best(&S, x->name, REL_ANY, 0);
            if (c && ver_cmp(c->version, x->inst->version) > 0) x->p = c;
        }
    if (!ok) goto fail;

    for (int round = 0; ; round++) {
        if (round > 10000) { buf_puts(err, "dependency resolution did not converge\n"); goto fail; }
        int changed = 0;
        qsort(S.s, S.n, sizeof *S.s, cmp_sel);
        for (size_t i = 0; i < S.n && !changed; i++) {
            struct sel *x = &S.s[i];
            if (!x->in) continue;
            for (size_t k = 0; k < x->p->depends.n && !changed; k++) {
                const struct dep *d = &x->p->depends.d[k];
                if (satisfied(&S, d)) continue;
                if (broken_by_removal(&S, d) && !x->requested) {
                    char *ds = dep_str(d);
                    x->in = 0;
                    x->forced_out = 1;
                    free(x->why_out);
                    x->why_out = xasprintf("it depends on %s", ds);
                    free(ds);
                    changed = 1;
                    break;
                }
                const char *who = x->name;
                if (fix_dep(&S, who, d)) { changed = 1; break; }
                explain_missing(&S, who, d);
                goto fail;
            }
        }
        if (changed) continue;
        /* conflicts */
        for (size_t i = 0; i < S.n && !changed; i++) {
            struct sel *a = &S.s[i];
            if (!a->in) continue;
            for (size_t j = 0; j < S.n && !changed; j++) {
                struct sel *b = &S.s[j];
                if (i == j || !b->in) continue;
                if (!conflicts_with(a->p, b->p) && !conflicts_with(b->p, a->p)) continue;
                /* remove whichever side is installed, unchanged and not asked for */
                struct sel *victim = 0;
                if (b->inst && same_version(b->p, b->inst) && !b->requested && !(a->inst && same_version(a->p, a->inst))) victim = b;
                else if (a->inst && same_version(a->p, a->inst) && !a->requested && !(b->inst && same_version(b->p, b->inst))) victim = a;
                if (!victim) {
                    buf_printf(err, "%s %s conflicts with %s %s; remove one of them first\n", a->name,
                               a->p->version, b->name, b->p->version);
                    goto fail;
                }
                struct sel *other = victim == a ? b : a;
                victim->in = 0;
                victim->forced_out = 1;
                free(victim->why_out);
                victim->why_out = xasprintf("it conflicts with %s %s", other->name, other->p->version);
                changed = 1;
            }
        }
        if (!changed) break;
    }

    /* the plan, in name order */
    qsort(S.s, S.n, sizeof *S.s, cmp_sel);
    out->a = xcalloc(S.n ? S.n : 1, sizeof *out->a);
    for (size_t i = 0; i < S.n; i++) {
        struct sel *x = &S.s[i];
        struct action a = { ACT_KEEP, x->name, x->inst, x->in ? x->p : 0, x->manual };
        if (!x->in) {
            if (!x->inst) continue;
            a.act = ACT_REMOVE;
            if (x->why_out) printf("Note: %s will be removed because %s.\n", x->name, x->why_out);
        } else if (!x->inst) a.act = ACT_INSTALL;
        else {
            int c = ver_cmp(x->p->version, x->inst->version);
            if (c > 0) a.act = ACT_UPGRADE;
            else if (c < 0) a.act = ACT_DOWNGRADE;
            else if (x->requested && req->reinstall) a.act = ACT_REINSTALL;
            else a.to = x->inst;          /* same version: keep what is installed */
        }
        if (a.act == ACT_REINSTALL || a.act == ACT_KEEP) a.manual = x->manual;
        out->a[out->n++] = a;
        free(x->why_out);
    }
    free(S.s);
    return 0;
fail:
    for (size_t i = 0; i < S.n; i++) free(S.s[i].why_out);
    free(S.s);
    return -1;
}

void plan_free(struct plan *p) { free(p->a); p->a = 0; p->n = 0; }
