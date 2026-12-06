/* pkill - signal processes by name.   pkill [-SIGNAL | -s SIGNAL] [options] [PATTERN]   (see pkill(1))
 * All the work is in ../common/pmatch.c, shared with pgrep. */
#include "../common/pmatch.h"
int main(int argc, char **argv) { return pm_main(argc, argv, 1); }
