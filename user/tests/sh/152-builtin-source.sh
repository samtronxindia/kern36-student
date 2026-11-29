echo 'sourced_var=yes; echo "in source $1"' > s.sh; . ./s.sh arg; echo $sourced_var
