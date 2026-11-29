for m in segv null divide illegal abort; do sh -c "crash $m" > /dev/null 2>&1; echo "$m $?"; done
