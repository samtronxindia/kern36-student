/* pgrep - list processes by name.   pgrep [options] [PATTERN]   (see pgrep(1))
 * All the work is in ../common/pmatch.c, shared with pkill. */
#include "../common/pmatch.h"
int main(int argc, char **argv) { return pm_main(argc, argv, 0); }
