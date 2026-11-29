time -p true 2>&1 | tr 0-9 NNNNNNNNNN; time true 2>&1 | tr 0-9 NNNNNNNNNN
time sh -c 'exit 3' 2>/dev/null; echo $?; time nonexistent_cmd_x 2>&1 | head -n 1; time nonexistent_cmd_x 2>/dev/null; echo $?
time 2>&1; echo $?; time -v false 2>&1 | head -n 1; time -p sh -c 'echo out; echo err >&2' 2>&1 | head -n 2
