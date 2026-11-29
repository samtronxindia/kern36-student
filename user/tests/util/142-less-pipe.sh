seq 1 5 | less; printf 'a\tb\n' | less -N; less missing_file_x; echo $?; printf 'x\n' > f; less f f; less -Q f; echo $?
