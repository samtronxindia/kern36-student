printf 'the cat the dog the end cat\n' | tr ' ' '\n' | sort | uniq -c | sort -rn | head -n 2
