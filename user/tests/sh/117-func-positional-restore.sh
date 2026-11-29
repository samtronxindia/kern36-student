set -- outer; f() { echo "in $1"; }; f inner; echo "out $1"
