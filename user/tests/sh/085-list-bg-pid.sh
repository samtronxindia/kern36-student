sleep 0.05 & p=$!; [ -n "$p" ] && echo has-pid; wait $p; echo "wait status $?"
