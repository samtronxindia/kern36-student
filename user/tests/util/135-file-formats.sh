D="${0%/*}/data"; cp "$(command -v cat)" prog; file -b prog
cp "$D/dyn.elf" "$D/elf32.bin" "$D/k36fs-super.img" .; file dyn.elf elf32.bin k36fs-super.img
printf 'K36PKG\r\n\001\000\000\000\000\000\000\000\033\000\000\000\002\000\000\000\000\000\000\000\000\000\000\000Package: demo\nVersion: 1.0\n' > p.k36pkg
printf '!<arch>\n' > lib.a; printf '\037\213\010\000' > z.gz; printf '%%PDF-1.4\n' > doc.pdf
file p.k36pkg lib.a z.gz doc.pdf; file missing; echo $?; file; echo $?
