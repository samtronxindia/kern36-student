printf hello > f; stat -c '%s %F %a' f; mkdir d; stat -c '%F' d; ln -s f l; stat -c '%F %N' l
