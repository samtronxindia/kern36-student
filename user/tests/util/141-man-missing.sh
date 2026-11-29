mkdir -p m/man1; MANPATH=m; export MANPATH
man nosuchpage_x; echo $?; man 3 nosuchpage_x; echo $?; man; echo $?; man -l; echo $?
man true 2>&1 | tail -n 1
