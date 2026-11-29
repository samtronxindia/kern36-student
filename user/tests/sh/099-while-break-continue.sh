i=0; while true; do i=$((i+1)); [ $i = 2 ] && continue; [ $i = 5 ] && break; echo $i; done
