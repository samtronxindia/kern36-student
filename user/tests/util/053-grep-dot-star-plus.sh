printf 'ac\nabc\nabbc\n' > f; grep -E 'ab+c' f; grep -E 'ab?c' f; grep 'a.c' f
