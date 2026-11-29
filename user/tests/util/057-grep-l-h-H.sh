printf 'x\n' > a; printf 'y\n' > b; printf 'x\n' > c; grep -l x a b c; grep -L x a b c; grep -H x a; grep -h x a c
