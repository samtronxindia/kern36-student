touch f; rm f; ls; rm nope 2>/dev/null; echo $?; rm -f nope; echo $?
