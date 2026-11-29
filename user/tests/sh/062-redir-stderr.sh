ls /nonexistent-path 2> err; echo "status $?"; [ -s err ] && echo "err has text"
