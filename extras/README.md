# kern36 extras

Optional utilities that are not part of the base system. Each one is a package in its own
signed repository; nothing here changes the kernel, the projects or the grader.

| Package | What it is | Source |
|---|---|---|
| `awk` | the one true awk (Kernighan's) | imported: `third_party/onetrue-awk` |
| `sed` | FreeBSD's sed, with musl's regular expressions | imported: `third_party/freebsd-sed`, `third_party/musl-regex` |
| `make` | pdpmake, a POSIX make | imported: `third_party/pdpmake` |
| `tar`, `unzip` | pack and unpack `.tar`, `.tar.gz` and `.zip` archives | imported: `third_party/libarchive` (bsdtar, bsdunzip), `third_party/zlib` |
| `wget`, `curl` | kern36's own downloaders with HTTPS (a subset of the real tools' options) | written here on the imported BearSSL: `third_party/bearssl`, `extras/httpclient` |
| `pgrep`, `pkill` | find and signal processes by name | written here: `extras/common` |
| `watch` | run a command again and again | written here |

Every package installs `/usr/bin/NAME`, its manual page (`man NAME` says what is and is not
supported) and, for imported code, the licence in `/usr/share/doc/NAME/LICENSE`.

## What students type

On an image that lists the extras repository (see "One-time setup"), exactly as with apt:

    sudo pkg update
    sudo pkg install sed awk make
    sudo pkg upgrade            # later: newer versions of what is installed

Installed packages stay installed when the root disk is rebuilt (`make fsimage`, or
`make run` after a user program changed): the build reads the old disk's package database
and puts the added packages onto the new disk (`tools/pkg/k36keep.sh`; the build prints
`packages: kept ...`). `sudo pkg remove NAME` removes one for good; `make clean` forgets all
of them; `make fsimage KEEP_PKGS=0` builds one disk without them.

On an image that does not list it yet, add it once:

    fetch -o kern36-extras.pub http://pkg.samirtalegaon.com/extras/kern36-extras.pub
    sudo pkg add-repo http://pkg.samirtalegaon.com/extras kern36-extras.pub

## Build the repository (on Ubuntu, in the kern36 folder)

    make extras

Result: `build/extras-repo/` with one `.k36pkg` per utility, `INDEX`, `INDEX.sig` and the
public key `kern36-extras.pub`. The secret signing key is `build/extras-keys/kern36-extras.sec`
(created the first time). Back it up, never upload it and never commit it: whoever has it can
publish to every kern36 that lists the repository, and a package from it can replace any
program of the system.

## Try it on the same machine

    cd build/extras-repo && python3 -m http.server 8000        # terminal 1, leave running
    make run                                                    # terminal 2

Inside kern36 (log in as student / student). 10.0.2.2 is how kern36 sees the machine it
runs on:

    fetch -o kern36-extras.pub http://10.0.2.2:8000/kern36-extras.pub
    sudo pkg add-repo http://10.0.2.2:8000 kern36-extras.pub
    sudo pkg update
    sudo pkg install watch
    watch -n 1 ps

## One-time setup: publishing from GitHub to the course website

The address is `http://pkg.samirtalegaon.com/extras` (`K36_EXTRAS_URL` in `tools/pkg/pkg.mk`).
It must answer over plain `http://` without a redirect to `https://`: `pkg` has no TLS
(docs/updates.md section 2.2). `.github/workflows/extras.yml` builds, signs and uploads the
repository whenever a push to `main` changes `extras/` or `third_party/`, and from the
Actions page (extras -> Run workflow).

1. The signing key. `make extras` creates `build/extras-keys/kern36-extras.sec` and `.pub`.
   Keep a copy of the `.sec` file somewhere safe. Commit the public half where the images
   look for it:

        cp build/extras-keys/kern36-extras.pub rootfs/etc/pkg/keys/kern36-extras.pub
        git add rootfs/etc/pkg/keys/kern36-extras.pub && git commit -m "extras: public key" && git push

   From then on every image (`make run`, release images, the student tree) lists the extras
   repository in `/etc/pkg/sources.list`, pinned to that key.
2. On github.com, in the repository: Settings -> Secrets and variables -> Actions.

   | Tab | Name | Value |
   |---|---|---|
   | Secrets | `K36_EXTRAS_KEY` | the output of `base64 -w0 build/extras-keys/kern36-extras.sec` (macOS: `base64 -i ...`) |
   | Secrets | `K36_UPLOAD_PASSWORD` | the FTP account's password |
   | Variables | `K36_UPLOAD_METHOD` | `ftps` (`ftp` only if the host offers nothing encrypted) |
   | Variables | `K36_UPLOAD_HOST` | the FTP server name the hosting company gave you |
   | Variables | `K36_UPLOAD_USER` | the FTP user name |
   | Variables | `K36_EXTRAS_PATH` | the folder as FTP shows it: `public/kern36/extras` |

   The upload settings are shared with `packages.yml` (docs/updates.md section 2.3), which
   has the remaining options (SFTP host keys, certificate checks).
3. Actions -> extras -> Run workflow. The last step fetches the index back over plain HTTP
   and fails if the address redirects or serves something else.

## Publish it by hand

Upload the contents of `build/extras-repo/` to the folder behind the address above. After any
change: raise `Version:` in the package's `control`, run `make extras`, upload again; students
get it with `sudo pkg update && sudo pkg upgrade`.

## Add a utility

Create `extras/NAME/` with `NAME.c`, `NAME.1` (manual page) and `control` (copy
`watch/control`), then `make extras`. A package that needs more than its own `NAME/*.c`
(imported sources under `third_party/`, relaxed warnings for them, an archive) says so in
`NAME/build.mk` (`NAME_SRCS`, `NAME_CFLAGS`, `NAME_LIBS`; see `extras/Makefile` and
`extras/sed/build.mk`). Imported code goes in `third_party/PROJECT/` with its licence and a
`README.kern36`; add `NAME/LICENSE` so the licence is installed with the package. Each package
has `NAME/tests/run.sh [BUILD_DIR]`, which tests it on Linux and inside kern36.
