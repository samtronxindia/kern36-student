# (cases from here on test kern36's own programs; expected output reviewed by hand)
cp "$(command -v cat)" prog; ldd prog; echo $?; ldd prog prog; ldd -v prog
