printf '1\n2\n3\n' | while read n; do [ $n = 2 ] && continue; echo $n; done
