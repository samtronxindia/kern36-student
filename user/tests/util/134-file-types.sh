mkdir d; : > empty; printf 'plain text\n' > t; printf 'a\r\nb\r\n' > crlf; printf '#!/bin/sh\necho hi\n' > s.sh
printf '#include <stdio.h>\nint main(void) { return 0; }\n' > c.c; printf '\001\002\003\000\377' > bin
printf 'no newline' > nonl; printf 'caf\303\251\n' > utf; ln -s t link; ln -s nowhere broken
file d empty t crlf s.sh c.c bin nonl utf link broken; file -L link; file -b t; echo $?
