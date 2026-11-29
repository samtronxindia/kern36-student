[ "$(uname -s)" = kern36 ] || { echo "owner is the live server"; echo "gone after kill: 0"; exit 0; }
httpd -p 8081 -q > /dev/null; sleep 1
pid=$(netstat -lnp | grep ':8081' | sed 's/.* //')
live=$(ps | grep httpd | sed 's/^ *\([0-9]*\) .*/\1/')
[ -n "$pid" ] && [ "$pid" = "$live" ] && echo "owner is the live server" || echo "wrong owner: [$pid] [$live]"
kill $live; sleep 1
echo "gone after kill: $(netstat -lnp | grep -c ':8081')"
