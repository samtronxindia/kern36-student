mkdir -p d/s; printf 'needle\n' > d/a; printf 'hay\n' > d/b; printf 'needle too\n' > d/s/c; grep -r needle d; grep -rl needle d
