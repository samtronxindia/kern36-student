printf 'aaa\nab\nabab\nb\n' > f; grep 'a\{2,\}' f; grep '\(ab\)\{2\}' f; grep 'a*b' f
