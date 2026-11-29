printf 'echo "$0 $# $1 $2"\n' > a.sh; sh a.sh one two | sed_free=1 cat
