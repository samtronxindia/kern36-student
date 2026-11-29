/* sync - write all cached file data to disk. */
#include <unistd.h>

int main(void) {
    sync();
    return 0;
}
