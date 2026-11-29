mkdir -p s/t; printf 1 > s/x; printf 2 > s/t/y; cp -r s c; ls -R c; cat c/t/y; echo
