#!/usr/bin/env python3
"""mkfixtures.py DIR - archives for the tar/unzip tests, made with Python and the host's zip
and tar, so that kern36's tools are tested on files other programs wrote. Same data each run."""
import io, os, random, subprocess, sys, tarfile, zipfile
d = os.path.abspath(sys.argv[1]); os.makedirs(d, exist_ok=True); os.chdir(d)
rnd = random.Random(3600)
big = bytes(rnd.getrandbits(8) for _ in range(300000)) + b"kern36 " * 200000
files = {"src/hello.c": b"int main(void) { return 0; }\n", "src/sub/deep/note.txt": b"deep\n",
         "src/empty": b"", "src/two words.txt": b"space\n", "src/big.bin": big,
         "src/caf\u00e9.txt": b"utf8\n"}
def mkzip(name, items, comp=zipfile.ZIP_DEFLATED):
    with zipfile.ZipFile(name, "w", comp) as z:
        for n, b in items:
            i = zipfile.ZipInfo(n, (2026, 12, 1, 10, 20, 30)); i.compress_type = comp
            i.external_attr = 0o100644 << 16; z.writestr(i, b)
mkzip("good.zip", files.items()); mkzip("stored.zip", files.items(), zipfile.ZIP_STORED)
mkzip("empty.zip", [])
mkzip("many.zip", [(f"m/f{i:03d}", f"{i}\n".encode()) for i in range(300)])
# hostile: names that point outside the target folder
mkzip("evil-dotdot.zip", [("ok.txt", b"ok\n"), ("../escaped-zip", b"bad\n"), ("a/../../escaped-zip2", b"bad\n")])
mkzip("evil-abs.zip", [("/tmp/escaped-abs-zip", b"bad\n")])
with zipfile.ZipFile("evil-link.zip", "w") as z:     # link -> .., then a file through the link
    i = zipfile.ZipInfo("link"); i.create_system = 3; i.external_attr = 0o120777 << 16
    z.writestr(i, ".."); z.writestr("link/escaped-link-zip", "bad\n")
g = open("good.zip", "rb").read()
open("trunc.zip", "wb").write(g[:len(g) // 2])
c = bytearray(open("stored.zip", "rb").read()); p = c.find(b"kern36 kern36"); c[p] ^= 0xff
open("badcrc.zip", "wb").write(c)
open("garbage.zip", "wb").write(big[:5000])
def mktar(name, items, mode="w"):
    with tarfile.open(name, mode, format=tarfile.GNU_FORMAT) as t:
        for n, b, link in items:
            i = tarfile.TarInfo(n); i.mtime = 1796120430; i.mode = 0o644
            if link: i.type = tarfile.SYMTYPE; i.linkname = link; t.addfile(i)
            else: i.size = len(b); t.addfile(i, io.BytesIO(b))
L = [(n, b, None) for n, b in files.items()] + [("src/ln", b"", "hello.c"), ("src/" + "long" * 40 + ".txt", b"long\n", None)]
mktar("good.tar", L); mktar("good.tar.gz", L, "w:gz")
mktar("evil-dotdot.tar", [("ok.txt", b"ok\n", None), ("../escaped-tar", b"bad\n", None)])
mktar("evil-abs.tar", [("/tmp/escaped-abs-tar", b"bad\n", None)])
mktar("evil-link.tar", [("link", b"", ".."), ("link/escaped-link-tar", b"bad\n", None)])
g = open("good.tar.gz", "rb").read(); open("trunc.tar.gz", "wb").write(g[:len(g) // 2])
os.makedirs("exp", exist_ok=True)
for n, b in files.items():
    p = os.path.join("exp", n); os.makedirs(os.path.dirname(p), exist_ok=True); open(p, "wb").write(b)
for f in ("pw.zip",):
    if os.path.exists(f): os.unlink(f)
subprocess.run(["zip", "-q", "-P", "secret", "../pw.zip", "src/hello.c"], cwd="exp", check=True)
