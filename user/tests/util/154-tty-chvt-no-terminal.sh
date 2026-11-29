# standard input is /dev/null here: not a terminal
tty; echo "status $?"
tty -s; echo "status $?"
tty -x; echo "status $?"
echo x | tty; echo "status $?"
chvt; echo "status $?"
chvt 1 2 2>/dev/null; echo "status $?"
