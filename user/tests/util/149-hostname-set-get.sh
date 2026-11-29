h=$(hostname); [ "$h" = "$(uname -n)" ] && echo same-as-uname
hostname a b 2>&1; echo "status $?"; hostname -x 2>&1; echo "status $?"
ok=0
if [ "$(uname -s)" != kern36 ]; then ok=1
elif [ "$(id -u)" = 0 ]; then
    hostname k36-test1 && [ "$(hostname)" = k36-test1 ] && [ "$(uname -n)" = k36-test1 ] && ok=1
    hostname "$h"
else
    hostname k36-test1 2> /dev/null || ok=1
fi
[ $ok = 1 ] && echo set-ok; [ "$(hostname)" = "$h" ] && echo name-restored
