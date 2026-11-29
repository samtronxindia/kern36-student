mkdir a; touch a/x.c a/y.h a/z.txt; find a -type f ! -name '*.c' | sort; find a \( -name '*.c' -o -name '*.h' \) | sort
