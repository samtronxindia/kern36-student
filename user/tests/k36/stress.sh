#!/bin/sh
# stress.sh - process and pipe stress for kern36: hundreds of short processes, a long
# pipeline over a large file, background jobs, and a file system workload.
set -e
cd /tmp
# 1. many short processes (each $(...) and each external command is a fork+exec)
i=0
while [ $i -lt 300 ]; do
    x=$(echo $i)
    /bin/true
    i=$((i + 1))
done
echo "300 iterations, $((i * 2)) processes"
# 2. a long pipeline over a big file
seq 1 50000 > big
n=$(cat big | grep 7 | sort -rn | uniq -c | sort -rn | head -n 5 | wc -l)
[ "$n" -eq 5 ]
[ "$(cat big big | wc -l)" -eq 100000 ]
echo "pipeline ok"
# 3. background jobs and wait
for j in 1 2 3 4 5 6 7 8; do (sleep 0.2; echo job $j > job.$j) & done
wait
[ "$(cat job.* | wc -l)" -eq 8 ]
echo "background jobs ok"
# 4. forktest / pipetest demos
forktest 50 | tail -n 1
pipetest | tail -n 1
pipetest seq wc
# 5. file system workload
mkdir -p fsw
k=0
while [ $k -lt 50 ]; do
    echo "file $k" > fsw/f$k
    cp fsw/f$k fsw/g$k
    mv fsw/g$k fsw/h$k
    k=$((k + 1))
done
[ "$(ls fsw | wc -l)" -eq 100 ]
[ "$(cat fsw/h49)" = "file 49" ]
rm -r fsw big job.*
sync
echo "file system workload ok"
echo "stress: all ok"
