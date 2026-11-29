printf 'start end\nend start\nmiddle\n' > f; grep '^start' f; grep 'start$' f; grep -c '^' f
