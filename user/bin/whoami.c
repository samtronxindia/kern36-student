/* whoami - print the effective user name. */
#include <stdio.h>
#include <unistd.h>
#include "util.h"

int main(void) {
    puts(user_name(geteuid()));
    return 0;
}
