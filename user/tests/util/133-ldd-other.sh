D="${0%/*}/data"; printf 'hello\n' > t; ldd t; echo $?; ldd "$D/dyn.elf"; echo $?; ldd -v "$D/dyn.elf"; ldd "$D/elf32.bin"; ldd missing; echo $?; ldd; echo $?
