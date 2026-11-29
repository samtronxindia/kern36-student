printf 'orig\n' > f; printf 'a\nnew\n.\n' | edit f > /dev/null 2>&1; echo "status $?"; cat f
printf 'p\n' | edit f > /dev/null; echo "status $?"
printf 'a\nnew\n.\nwq\n' | edit f > /dev/null; cat f
