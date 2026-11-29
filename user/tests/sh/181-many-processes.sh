i=0; while [ $i -lt 100 ]; do true | true; i=$((i+1)); done; echo $i
