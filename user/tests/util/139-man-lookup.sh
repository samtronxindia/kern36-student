mkdir -p m/man1 m/man2 m/man5 m/man7 m/man8
for p in foo.1 foo.8 bar.8 bar.2 baz.2 baz.5 qux.5 qux.7 zap.7; do n=${p%.*}; s=${p#*.}
  printf '%s(%s)\n\nNAME\n       %s - the %s page in section %s\n' "$n" "$s" "$n" "$n" "$s" > m/man$s/$p; done
MANPATH=m; export MANPATH
man foo | head -n 1; man bar | head -n 1; man baz | head -n 1; man qux | head -n 1; man zap | head -n 1
man 8 foo | head -n 1; man -s 2 bar | head -n 1; man 5 foo; echo $?
man -w foo; man -w 7 qux; man -w; MANPATH=x:m man -w bar
