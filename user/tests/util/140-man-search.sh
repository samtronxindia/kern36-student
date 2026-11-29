mkdir -p m/man1 m/man8
printf 'LS(1)\n\nNAME\n       ls - list directory contents\n\nDESCRIPTION\n       text\n' > m/man1/ls.1
printf 'INIT(8)\n\nNAME\n       init - the first process\n' > m/man8/init.8
printf 'REBOOT(8)\n\nNAME\n       reboot, halt, poweroff - stop the system\n' > m/man8/reboot.8
MANPATH=m; export MANPATH
man -k list; man -k PROCESS; man -k system; man -k nothingmatches; echo $?
man -f ls; man -f init reboot; man -f lis; echo $?
man -l; man -l -s 8; man -a | head -n 2; man ls; man ls | wc -l
man halt | head -n 1; man -f poweroff; man -w 8 halt; man 1 halt; echo $?
