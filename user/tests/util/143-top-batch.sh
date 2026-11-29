top -b -n 1 > out; echo $?; head -n 1 out | cut -c 1-6; head -n 2 out | tail -n 1 | cut -c 1-6
head -n 3 out | tail -n 1 | cut -c 1-8; head -n 4 out | tail -n 1 | cut -c 1-8; head -n 6 out | tail -n 1
top -b -n 0; echo $?; top -d x; echo $?
