env -i A=1 B=2 env | sort; FOO=bar printenv FOO; printenv NOPE_X; echo $?
