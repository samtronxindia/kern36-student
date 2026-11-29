which -a sh > /dev/null; echo "status $?"; which -a nosuchcommand-xyz; echo "status $?"
type which | grep -c builtin
