# must not depend on who runs the tests (root in the course container, an ordinary user elsewhere)
case $(id -u) in ''|*[!0-9]*) echo "id -u: not a number";; *) echo "id -u ok";; esac
case $(id -g) in ''|*[!0-9]*) echo "id -g: not a number";; *) echo "id -g ok";; esac
[ "$(id -u)" = "$(id -u "$(id -un)")" ] && echo "id -un round trip ok"
