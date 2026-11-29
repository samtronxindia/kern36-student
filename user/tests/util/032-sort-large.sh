# through files, not "sort | head": head leaving early makes sort's last writes fail, and whether
# that is silent depends on how the caller set SIGPIPE
seq 1 5000 | sort > a; head -n 3 a; seq 1 5000 | sort -rn > b; head -n 2 b
