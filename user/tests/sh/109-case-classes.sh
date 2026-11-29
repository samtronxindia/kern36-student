for c in a 5 Z -; do case $c in [a-z]) echo lower;; [0-9]) echo digit;; [[:upper:]]) echo upper;; *) echo other;; esac; done
