printf 'a\nc\nb\n' > f; printf 'a\nb\n' > ok; sort -c f; echo "status $?"; sort -c < f; sort -c ok; echo "status $?"; sort -c ok f; echo "status $?"
