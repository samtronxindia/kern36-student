printf 'one two\nthree four\n' > rf; while read a b; do echo "$b $a"; done < rf
