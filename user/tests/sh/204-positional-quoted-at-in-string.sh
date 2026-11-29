set -- a b; echo "pre $@ post"; for x in "pre $@ post"; do echo "[$x]"; done
