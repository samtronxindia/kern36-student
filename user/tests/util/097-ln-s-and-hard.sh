printf x > f; ln f h; ln -s f s; stat -c %h f; readlink_free=1 ls -l s | cut -d'>' -f2; cat s; echo
