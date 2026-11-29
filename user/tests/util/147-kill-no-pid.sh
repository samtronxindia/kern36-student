K=$(which kill)
$K -9; echo "status $?"; $K; echo "status $?"; $K -s KILL; echo "status $?"
$K -s 0 -- -0; echo "status $?"; $K -TERM -99999999 2>&1; echo "status $?"
