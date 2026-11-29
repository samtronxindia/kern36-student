for i in $(seq 1 30); do touch file$i; done; COLUMNS=60 ls -C
