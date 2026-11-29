echo abc | read x; echo "[$x]"; echo xyz | { read y; echo "in:$y"; }
