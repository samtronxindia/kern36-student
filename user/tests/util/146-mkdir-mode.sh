umask 022; mkdir -m 777 a; mkdir -m 700 b; mkdir -p -m 750 p/q/r; mkdir -p -m 700 p/q; mkdir c
ls -ld a b c p p/q p/q/r | cut -c1-10
umask 077; mkdir d; mkdir -m 777 e; mkdir -p -m 770 f/g; ls -ld d e f f/g | cut -c1-10
