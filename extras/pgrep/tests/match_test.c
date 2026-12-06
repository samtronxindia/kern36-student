/* match_test.c - host/kern36 unit test of the pattern matcher shared by pgrep and pkill.
 * Built by run.sh with the kern36 flags and linked with common/pmatch.c. Prints one line per
 * failed case and "cases N failed M". Exit status 1 if any case failed. */
#include <stdio.h>
#include <k36.h>
#include "../../common/pmatch.h"

struct tc { const char *pat, *name; int exact, icase, want; };

static const struct tc cases[] = {
    /* substring, anchors */
    {"sleep", "sleep", 0, 0, 1},       {"lee", "sleep", 0, 0, 1},       {"sleepy", "sleep", 0, 0, 0},
    {"^sle", "sleep", 0, 0, 1},        {"^lee", "sleep", 0, 0, 0},      {"eep$", "sleep", 0, 0, 1},
    {"lee$", "sleep", 0, 0, 0},        {"^sleep$", "sleep", 0, 0, 1},   {"^$", "", 0, 0, 1},
    {"^$", "x", 0, 0, 0},              {"", "anything", 0, 0, 1},       {"", "", 0, 0, 1},
    /* exact */
    {"sleep", "sleep", 1, 0, 1},       {"slee", "sleep", 1, 0, 0},      {"leep", "sleep", 1, 0, 0},
    {"sl.*", "sleep", 1, 0, 1},        {"sl", "sleep", 1, 0, 0},        {"a|sleep", "sleep", 1, 0, 1},
    {"sle|sleep", "sleep", 1, 0, 1},   {"^sleep$", "sleep", 1, 0, 1},
    /* dot and quantifiers */
    {"s.eep", "sleep", 0, 0, 1},       {"s..p", "sleep", 0, 0, 0},      {"s...p", "sleep", 0, 0, 1},
    {"sl*eep", "seep", 0, 0, 1},       {"sl+eep", "seep", 0, 0, 0},     {"sl+eep", "slllleep", 0, 0, 1},
    {"sle?ep", "slep", 0, 0, 1},       {"sle?ep", "sleep", 0, 0, 1},    {"sle?ep", "sleeep", 0, 0, 0},
    {"^s.*p$", "sleep", 0, 0, 1},      {"^s.*x$", "sleep", 0, 0, 0},    {".*", "", 0, 0, 1},
    {".+", "", 0, 0, 0},               {"a*a*a*b", "aaaaaaaaaaaaaaaaaaaaaaac", 0, 0, 0},
    /* sets */
    {"sl[a-z]ep", "sleep", 0, 0, 1},   {"sl[0-9]ep", "sleep", 0, 0, 0}, {"sl[^0-9]ep", "sleep", 0, 0, 1},
    {"[xyz]", "sleep", 0, 0, 0},       {"[xyze]", "sleep", 0, 0, 1},    {"[]]", "a]b", 0, 0, 1},
    {"[^]]", "]", 0, 0, 0},            {"[a-]", "-", 0, 0, 1},          {"[-a]", "-", 0, 0, 1},
    {"[a-c]+$", "xxabcba", 0, 0, 1},   {"x[", "x[", 0, 0, 1},           {"[abc", "[abc", 0, 0, 1},
    {"[|]", "a|b", 0, 0, 1},           {"[|]", "ab", 0, 0, 0},
    /* escapes */
    {"a\\.b", "a.b", 0, 0, 1},         {"a\\.b", "axb", 0, 0, 0},       {"a\\*", "a*", 0, 0, 1},
    {"\\[", "[", 0, 0, 1},             {"a\\|b", "a|b", 0, 0, 1},       {"a\\|b", "a", 0, 0, 0},
    {"a\\", "a\\", 0, 0, 1},           {"\\^a", "^a", 0, 0, 1},         {"a\\$", "a$", 0, 0, 1},
    /* alternatives */
    {"cat|dog", "hotdog", 0, 0, 1},    {"cat|dog", "bird", 0, 0, 0},    {"^cat|dog$", "catfish", 0, 0, 1},
    {"^cat|dog$", "doggy", 0, 0, 0},   {"|x", "zzz", 0, 0, 1},          {"x|", "zzz", 0, 0, 1},
    /* case */
    {"SLEEP", "sleep", 0, 1, 1},       {"SLEEP", "sleep", 0, 0, 0},     {"[A-Z]+", "sleep", 0, 1, 1},
    {"[A-Z]+", "sleep", 0, 0, 0},      {"s[L]eep", "SLEEP", 0, 1, 1},   {"x", "SLEEP", 0, 1, 0},
    /* odd characters */
    {"a+b", "a+b", 0, 0, 0},           {"+", "+", 0, 0, 1},             {"*", "*", 0, 0, 1},
    {"a{2}", "aa", 0, 0, 0},           {"(a)", "(a)", 0, 0, 1},         {"x$y", "x$y", 0, 0, 1},
};

int main(void) {
    int failed = 0, n = (int)(sizeof cases / sizeof cases[0]);
    for (int i = 0; i < n; i++) {
        const struct tc *c = &cases[i];
        int got = pm_match(c->pat, c->name, c->exact, c->icase) != 0;
        if (got != c->want) {
            printf("FAIL pattern '%s' name '%s' exact %d icase %d: got %d want %d\n", c->pat, c->name, c->exact, c->icase, got, c->want);
            failed++;
        }
    }
    printf("cases %d failed %d\n", n, failed);
    return failed != 0;
}
