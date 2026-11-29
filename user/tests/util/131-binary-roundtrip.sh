printf '\000\377\001x\n\000' > bin; cat bin > bin2; cmp bin bin2 && echo identical; head -c 3 bin | wc -c; tail -c 2 bin | hexdump -C
