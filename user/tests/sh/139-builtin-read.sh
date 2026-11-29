printf 'a b c d\n' | { read x y z; echo "$x|$y|$z"; }
