D="${0%/*}/data"; printf 'text\n' > t; readelf -h t; echo $?; readelf t; echo $?; cp "$D/elf32.bin" e32; readelf -h e32; echo $?
readelf -l "$D/dyn.elf"; readelf -d "$D/dyn.elf"
