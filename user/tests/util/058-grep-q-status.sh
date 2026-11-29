printf 'x\n' > f; grep -q x f; echo $?; grep -q z f; echo $?; grep x nofile 2>/dev/null; echo $?
