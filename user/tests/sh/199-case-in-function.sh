kind() { case $1 in *.c) echo C;; *.sh) echo shell;; *) echo unknown;; esac; }; kind x.c; kind y.sh; kind z
