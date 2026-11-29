# Packages: pkg, the .k36pkg format, signed repositories (milestone 5)

kern36 is updated the way `sudo apt update && sudo apt upgrade` updates a Linux system:

    sudo pkg update        # fetch the index of every repository, check its signature
    sudo pkg upgrade       # download, verify and install everything that is newer

Everything here is written from scratch: the archive format, SHA-512 and Ed25519, the
dependency solver, the transaction journal, the HTTP client and a FAT32 driver for `/boot`.

| Path | Contents |
|---|---|
| `user/pkg/` | the package system, shared by `/bin/pkg` (kern36's C library) and the host tools (host C library): `util.c version.c control.c archive.c sign.c index.c db.c solver.c fetch.c http.c txn.c sha512.c ed25519.c`, `pkg.c` (the command), `mountboot.c` (`/sbin/mountboot`), `pkg.txt` (`/usr/share/doc/pkg.txt`) |
| `tools/pkg/` | host tools `k36pkg-build`, `k36pkg-repo`, `k36pkg-inspect`; `manifest` (how the system is split into packages); `scripts/` (maintainer scripts of the base packages); `pkg.mk` (make targets); unit tests `test_pkg.c`; `tests/` (host end-to-end suite, in-guest suite, QEMU driver, HTTP test server, the update workflow in QEMU); `fattest/` (FAT driver tests); `k36publish.py`, `k36upload.sh`, `keys/`, `web/` (publishing to the course website, docs/updates.md) |
| `kernel/fs/fat/` | the FAT32 driver: `fat_core.c` (portable, also compiled on the host for tests), `fat_vfs.c` (VFS glue, filesystem type `vfat`), `fat.h` |
| `rootfs/etc/pkg/` | `sources.list` (a template: `make` fills in the published repository), `keys/`, `sources.list.d/`; on the system also `hold` and `auth/` |
| `.github/workflows/packages.yml` | CI: builds, signs and publishes the student and instructor repositories on every push (docs/updates.md, instructor tree only) |

## 1. A tour

    $ pkg list --installed            # anyone may query
    $ pkg install editors
    pkg: you must be root to change the system (are you root? try: sudo pkg ...)
    $ sudo pkg install editors
    The following NEW packages will be installed (1):
      editors 5.0-2
    0 upgraded, 1 newly installed, 0 to remove.
    Need to get 59.3 KiB of archives. After this operation, 58.9 KiB of disk space will be used.
    Do you want to continue? [Y/n]

The image built by `make fsimage` contains the database of what is installed
(`/var/lib/pkg/status`), `/bin/pkg`, the trusted keys and `/etc/pkg/sources.list`, so `pkg
list`, `pkg verify` and `pkg upgrade` work on a fresh system. The source is the course's
published repository (docs/updates.md): the student repository, signed with
`/etc/pkg/keys/kern36-student.pub`, in images built from the student tree; the instructor
repository (`kern36-instructor.pub`, a password in `/etc/pkg/auth/instructor.auth`) in images
built from the full tree. Such a disk runs the kernel and lab programs built from your own
code, so it **holds** the packages `kernel`, `bootloader` and `lab-tools` (`/etc/pkg/hold`):
`pkg upgrade` leaves them alone and says so in one line. `make release-image` builds a disk
without holds, whose kernel pkg upgrades from the repository. Lab images also trust the
build's own key, `/etc/pkg/keys/kern36.pub`, for a repository served from the build machine
(section 7).
`/etc/rc` runs `mountboot`, which mounts the EFI System Partition on `/boot`; the `kernel`
and `bootloader` packages install `/boot/kernel.elf` and `/boot/EFI/BOOT/BOOTX64.EFI`.

## 2. Formats, byte by byte

All integers are little-endian. Text is UTF-8.

### 2.1 The package archive (`NAME_VERSION_ARCH.k36pkg`, `archive.c`)

    offset size  header (32 bytes)
    0      8     magic "K36PKG\r\n"   (\r\n: a text-mode transfer that mangles line ends breaks the magic)
    8      4     format version = 1
    12     4     flags = 0           (no compression: packages are not compressed, see 9.)
    16     4     C = length of the control text
    20     4     N = number of entries
    24     8     total file length, trailer included (detects truncation at once)
    32     C     control text ("Key: value" lines, 2.3)
    then N entries, each:
    0      4     "K36F"
    4      1     type: 'd' directory, 'f' regular file, 'l' symlink, 's' maintainer script
    5      1     0
    6      2     P = path length
    8      4     mode: permission bits including set-user-ID, set-group-ID, sticky (07777)
    12     4     uid
    16     4     gid
    20     4     T = symlink target length (0 otherwise)
    24     8     S = data size (regular files and scripts)
    32     32    SHA-256 of the data (zero for directories and symlinks)
    64     P     path: absolute and normalised ("/bin/sh"); for scripts "postinst" or "prerm"
    64+P   T     symlink target
    ...    S     data
    trailer (40 bytes)
    0      8     "K36END\0\0"
    8      32    SHA-256 of every byte before the trailer

Entries are sorted by path, so a directory precedes its contents; scripts come last. The
reader rejects: a wrong magic, version or flags; a size that disagrees with the header; any
length beyond the end of the file; paths that are relative or contain `//`, `.`, `..`,
control characters; modes with bits outside 07777; unknown types; out-of-order or duplicate
paths; any member whose SHA-256 differs; a wrong trailer. (`test_pkg` flips every single
byte of a test package and truncates it at every 7th byte: every change is detected.)

### 2.2 Versions (`version.c`)

`[EPOCH:]UPSTREAM[-REVISION]`, compared like Debian's: the epoch numerically first (default
0; raise it when upstream numbering goes backwards), then UPSTREAM, then REVISION (after the
last `-`), each split into alternating non-digit and digit runs. Digit runs compare
numerically; non-digit runs character by character, where `~` sorts before everything (even
the end of the string), then the end, then letters, then other characters:

    1.0~rc1 < 1.0 < 1.0-1 < 1.0a < 1.0+fix < 1.0.1 < 1.2 < 1.10 < 2 < 10 < 1:0.1

### 2.3 Control fields

| Field | Meaning |
|---|---|
| `Package` | name: `[a-z0-9][a-z0-9+.-]*` |
| `Version` | see 2.2 |
| `Architecture` | `x86_64` or `all` |
| `Description` | first line: summary; continuation lines start with a space, ` .` is an empty line |
| `Maintainer`, `Section` | informational |
| `Installed-Size` | bytes (computed by `k36pkg-build`) |
| `Depends` | `a (>= 1.0), b \| c (<< 2)`: every comma-separated item must hold; `\|` gives alternatives. Relations `<< <= = >= >>` |
| `Conflicts` | `x (<< 2.0), y`: cannot be installed together (also matches packages that `Provides` the name) |
| `Provides` | virtual names (unversioned), e.g. `editor` |
| `Conffiles` | configuration files: changes made by the administrator survive upgrades (5.4) |
| `Essential: yes` | `pkg remove` refuses (unless `--force-remove-essential`) |
| `Backup-Files` | `PATH=BACKUP`: before replacing PATH, keep the old file as BACKUP (the kernel: `/boot/kernel.elf=/boot/kernel.old`) |
| `Requires-Mount` | refuse to install unless a filesystem is mounted there (`/boot`) |

### 2.4 The repository index (`INDEX`, `index.c`) and its signature (`INDEX.sig`, `sign.c`)

A repository is a directory (on a disk, or behind an HTTP server) with `INDEX`, `INDEX.sig`
and the `.k36pkg` files. `INDEX` is a stanza file: a header, then one stanza per package (its
control fields plus where to find it and what it must hash to):

    K36-Index: 1
    Origin: kern36
    Architecture: x86_64
    Serial: 1795349302        <- strictly increasing with every publication
    Date: 1795349302          <- Unix time of publication
    Valid-Until: 1797941302   <- optional: pkg refuses the index after this time

    Package: sh
    Version: 5.0-2
    ...
    Filename: sh_5.0-2_x86_64.k36pkg
    Size: 167432
    SHA256: 3f0c...

`INDEX.sig`:

    k36-signature 1
    key-id 6cc1131a9184a6b1
    ed25519 <128 hex digits: the 64-byte signature>

The signed message is the 8 bytes `"K36SIG1\0"` followed by the exact bytes of `INDEX` (the
prefix makes a signature over an index useless for anything else). Key files
(`/etc/pkg/keys/NAME.pub`) are one line, `k36-ed25519-public <64 hex digits> <comment>`; the
secret key file is `k36-ed25519-secret <64 hex digits of the seed> <comment>`, mode 0600, kept
by whoever publishes the repository. A key id is the first 8 bytes of SHA-256(public key).

### 2.5 The database (`/var/lib/pkg/status`, `db.c`)

One stanza per installed package: its control fields, `Status: installed` (or `unconfigured`:
its post-install script has not run yet), `Reason: manual` (or `auto`: installed only as a
dependency), and `Files:`, one line per entry:

    TYPE MODE UID GID SIZE SHA256 PATH [TARGET]
    f 4755 0 0 64480 9a1c... /bin/sudo          f file, c configuration file,
    d 0755 0 0 0 - /bin                         d directory, l symlink
    l 0777 0 0 0 - /bin/tapp-link tapp

(spaces, backslashes, newlines and tabs in names are written `\s \\ \n \t`). The file is only
ever replaced as a whole: a new version is written next to it, fsynced, and renamed over it.
Maintainer scripts of installed packages are in `/var/lib/pkg/scripts/NAME.{postinst,prerm}`.
Other state: `/var/lib/pkg/lists/SOURCE/` (the last verified `INDEX` and `INDEX.sig` and the
highest `serial` seen), `/var/cache/pkg/archives/` (downloads), `/var/lib/pkg/lock`,
`/var/lib/pkg/journal` (5.).

## 3. The trust model

**What is protected.** Every index must carry a valid Ed25519 signature from a key in
`/etc/pkg/keys/`; the index lists the size and SHA-256 of every package; a package is
checked against the index (size and hash) **before anything in it is unpacked**, and every
member is checked again while unpacking. So nobody who can change the repository, a mirror or
the network can make pkg install something the key holder did not sign: integrity and
authenticity are end to end, from the maintainer's machine to the installed file.

**Replay and rollback.** A signature alone would let an attacker serve an *old*, correctly
signed index that lists old packages with known holes. Each index has a `Serial` that grows
with every publication; pkg remembers the highest serial seen per source
(`/var/lib/pkg/lists/SOURCE/serial`) and refuses an index with a smaller one ("refusing an
older index"), or one with the same serial but different contents. `Valid-Until` (optional,
`k36pkg-repo index --valid-days N`) bounds how long a stale index is accepted (a *freeze*
attack: withholding updates). It depends on the clock, and kern36 trusts the CMOS clock.

**Limits.**
- No TLS: transfers are not encrypted. An observer sees which packages you download.
  Integrity and authenticity: yes. Confidentiality: no.
- Trust is all-or-nothing per key: any key in `/etc/pkg/keys/` may sign any index, unless the
  source line says `[key=NAME]`. Whoever can write `/etc/pkg/keys` (root) owns the system;
  pkg refuses keys and a keys directory that are not owned by root or that others can write.
- The first key arrives with the image; a key added with `pkg add-repo URL KEYFILE` is only as
  good as the way you obtained the file. pkg prints its id: compare it out of band.
- `[trusted=yes]` turns the check off for one source (for local experiments). pkg warns loudly
  at `update` and again before installing anything from it.
- A compromised signing key can sign anything; there is no key revocation other than deleting
  the file. Keep the secret key off the machines that serve the repository.
- The serial memory is per source URL and lives in `/var/lib/pkg/lists`: a different URL for
  the same repository starts from zero.
- `[auth=NAME]` sends a user name and password (HTTP Basic authentication, from the root-only
  file `/etc/pkg/auth/NAME`) to the source's host - and only to that host and port: a redirect
  elsewhere is followed without them. Over plain HTTP anyone watching the network reads the
  password and the downloads: it keeps casual visitors out of a repository (the instructor's,
  with the lab solutions), it is not confidentiality.
- Maintainer scripts run as root with `/bin/sh`: a signed package is trusted completely.

**How the signature check works** (`ed25519.c`, RFC 8032). A key pair is a secret 32-byte
seed and a public point A on the twisted Edwards curve −x² + y² = 1 + d·x²y² over the field of
integers modulo p = 2²⁵⁵ − 19. From SHA-512(seed) comes a secret scalar a, and A = a·B for a
fixed base point B. To sign message M: r = SHA-512(second half of SHA-512(seed) ‖ M) mod L
(L is the order of B), R = r·B, k = SHA-512(R ‖ A ‖ M) mod L, S = r + k·a mod L; the
signature is R ‖ S. To verify: decode A and R (rejecting points not on the curve), reject
S ≥ L (malleability), compute k the same way, and check S·B = R + k·A. This works because
S·B = (r + k·a)·B = r·B + k·(a·B) = R + k·A; producing such an S without knowing a means
solving a discrete logarithm on the curve. The code has four layers: field arithmetic with
five 51-bit limbs (products in 128-bit integers, 2²⁵⁵ ≡ 19 folds the overflow back), point
addition/doubling in extended coordinates, scalars modulo L (a deliberately simple bit-by-bit
long division), and the RFC's sign/verify. It is checked against the RFC 8032 test vectors
and 3000 random vectors from Python's `cryptography` (OpenSSL) on the build host.

## 4. Dependencies (`solver.c`)

Greedy and deterministic, no backtracking:
1. The target set starts as the installed set.
2. `remove` takes packages out; `install X` puts X's *candidate* in: the highest version in any
   index (ties: the source listed first), or exactly `X=VERSION`; a name only `Provides`d by one
   package selects that package. `upgrade` replaces every installed package whose candidate is
   newer.
3. Dependencies, to a fixed point, packages in name order: for each `Depends` item the target
   set does not satisfy, the alternatives are tried left to right: a package of that name is
   moved to (or added at) the highest version satisfying the relation; for an unversioned
   item, the first provider by name is added. If an item fails only because something is
   being removed, the dependent is removed too (cascade). Otherwise the solver stops and says
   which dependency failed and what versions exist.
4. Conflicts: if two target packages conflict and one is installed, unchanged and not asked
   for, it is removed (and step 3 runs again); otherwise the solver stops.

It cannot solve (it reports failure where a SAT solver might succeed): cases that need an
*older* candidate or a *later* alternative because the newest/first choice conflicts further
down; diamond constraints needing a version other than the highest satisfying one; versioned
`Provides`. Automatically installed packages are not removed when nothing needs them any more
(no `autoremove`).

## 5. Transactions: never half-installed (`txn.c`)

    1 PLAN      every operation, computed before touching anything: directories to create,
                files to unpack, files to delete, directories to remove if empty, the new
                database. File conflicts between packages are refused here.
    2 JOURNAL   the list of operations -> /var/lib/pkg/journal (temporary name, fsync, rename)
    3 STAGE     create directories; unpack every file as PATH.pkg-new next to PATH (data
                checked against its SHA-256), fsync, chown, chmod (after chown: chown clears
                set-user-ID); run the old versions' prerm scripts; write status.new
    4 COMMIT    append "commit" to the journal and fsync it        <- the commit point
    5 APPLY     rename every PATH.pkg-new over PATH; delete files no longer shipped; remove
                emptied directories; rename status.new over status; delete the journal
    6 CONFIGURE run post-install scripts (Status: unconfigured until each one has run)

`rename()` replaces a name atomically: a program that is running keeps executing its old
file (the kernel loads programs into memory at exec), so `/bin/sh`, `/sbin/init` and `/bin/pkg`
itself are replaced while they run, and a reader sees either the whole old or the whole new
file. A crash before step 4 leaves only `*.pkg-new` files that no one uses; a crash after it
leaves the journal saying exactly what is left to do, and every step of 5 can be repeated.
So every pkg command that changes the system starts with **recovery**: no journal - nothing to
do; journal without "commit" - delete the staged files and created directories (roll back);
journal with "commit" - do step 5 again (roll forward). `/etc/rc` runs `pkg recover` at boot
when a journal exists (after mounting `/boot`), so after a power cut the system is whole
again before anyone logs in; it also deletes a stale lock file. Ctrl+C during step 3 rolls back at once;
signals are blocked from step 4 to the end of step 5. A full disk fails in step 3 and rolls
back. `PKG_CRASH=point[:N]` makes pkg stop dead the N-th time it passes a point (stage, staged,
precommit, committed, commit, remove, postcommit, postinst) - the tests use it to simulate a
power cut at every stage.

### 5.4 Configuration files, removed files, directories, ownership
- A configuration file the administrator did not change (its hash equals the hash recorded
  when it was installed) is replaced. One that was changed is kept, and the new version is
  written next to it as `FILE.pkgnew`. On removal a changed configuration file is kept.
- Files of the old version that the new version (or any other package) no longer has are
  deleted. Directories are removed only when they are empty and no remaining package lists
  them (`/bin` stays while any package has files in it).
- A file may belong to only one package: an install that would overwrite another package's
  file is refused before anything happens. Files that belong to no package are overwritten.
- A lock file (`/var/lib/pkg/lock`, holding the process id; one whose process is gone is
  removed, and `/etc/rc` deletes it at boot) keeps two pkg processes from running at once.
  Read-only commands do not take it.
- A package may not contain pkg's own state (`/var/lib/pkg`, `/var/cache/pkg`) or names
  ending in `.pkg-new` / `.pkg-tmp`.

## 6. The kernel and the bootloader: /boot on FAT32

UEFI firmware only reads FAT, so the kernel and the loader live on the EFI System Partition.
`kernel/fs/fat/` is a FAT32 driver (filesystem type `vfat`): long file names (read and write),
read, write, create, delete, rename, mkdir, rmdir, truncate, fsync, timestamps; no FAT12/16, no
owners/modes/links (files show as root, 0755). `/sbin/mountboot` (run by `/etc/rc`; unmounted
by an `/etc/inittab` shutdown entry) finds the partition with the EFI System type GUID - or, in
QEMU's `make run`, the boot disk that is one FAT volume without a partition table - and mounts
it on `/boot`.

Upgrading the kernel: the new kernel is written as `/boot/kernel.elf.pkg-new` and fsynced;
at commit, pkg copies the current kernel to `kernel.old.pkg-tmp`, fsyncs, renames it over
`kernel.old` (`Backup-Files`), then renames `kernel.elf.pkg-new` over `kernel.elf`. FAT has no
atomic rename, so the driver makes "rename over an existing name" as safe as FAT allows: it
rewrites the *target's* 32-byte directory entry in one sector write so that it points at the
new file's clusters, then deletes the source entry, then frees the old clusters. At every
moment `kernel.elf` names a complete kernel (old or new). **The remaining window**: a power cut
between those writes leaves a second name for the new kernel (`kernel.elf.pkg-new`, which the
next pkg run removes) or clusters that belong to no file; `fsck.fat` reports them as
"cross-linked" or "lost" and repairs them, and nothing that is booted is damaged. A crash
while a sector of the directory itself is being written (a torn sector, below the level any
filesystem can control) could still damage the entry; the loader does not fall back to
`kernel.old` by itself - if a new kernel does not boot, use the firmware's shell to rename
`kernel.old` back, or boot the USB image. (`tools/pkg/fattest` replays the upgrade's writes and
cuts the power after each one: kernel.elf is always complete and fsck.fat always repairs.)

## 7. Making packages and running a repository

On the build machine:

    make packages O=build                     # split the built system into packages:
                                              # build/repo/*.k36pkg + signed INDEX
    cd build/repo && python3 -m http.server 8080
    # in kern36 (QEMU user networking: the host is 10.0.2.2), with networking up: remove the
    # '#' in front of "repo http://10.0.2.2:8080" in /etc/pkg/sources.list, and to upgrade
    # the kernel of a disk built by make also delete /etc/pkg/hold; then
    sudo pkg update && sudo pkg upgrade

`make packages` stages rootfs/ + the user programs + lab programs + pkg, then
`k36pkg-build --manifest tools/pkg/manifest` assigns every file to the first package whose
`Files:` pattern matches (`/dir/...` = a directory and everything below; globs where `*` does
not cross `/`); a file no package claims lands in `misc-files` with a warning. Ownership comes
from `rootfs/.k36fs-owners` (the same map `mkfs.k36fs` uses), so `/bin/sudo` is 4755 root.
The signing key is `$(O)/pkg-keys/kern36.sec` (created on first use; `PKG_KEY=` to use
another) and its public half goes into lab images as `/etc/pkg/keys/kern36.pub`. A new
version: `make packages O=build2 PKG_VERSION=5.0-2 PKG_KEY=build/pkg-keys/kern36.sec`.

The course's own repositories are built, signed and uploaded by CI (`.github/workflows/
packages.yml`, docs/updates.md): version `5.0+N` (N = commits on `main`), a package whose
content did not change keeps its published version (`tools/pkg/k36publish.py assemble`), the
last 3 versions of each package stay in the index. Make variables: `K36_CHANNEL`
(`instructor`/`student`, from the tree), `K36_STUDENT_URL`, `K36_INSTRUCTOR_URL`
(`tools/pkg/instructor.mk`), `K36_REPO_URL` (the one the images use), `PKG_HOLD` (default
`kernel bootloader lab-tools`; empty: no `/etc/pkg/hold`), `PKG_DB_REPO` (the repository the
image's database is made from), `RELEASE_IMG`, `RELEASE_MB` (`make release-image`).

Your own package:

    mkdir -p tree/usr/bin && cp hello tree/usr/bin/
    cat > control <<EOF
    Package: hello
    Version: 1.0-1
    Depends: base-files
    Description: says hello
    EOF
    k36pkg-build -c control -d myrepo tree            # -> myrepo/hello_1.0-1_x86_64.k36pkg
    k36pkg-repo keygen my.sec my.pub "my repository"   # once
    k36pkg-repo index -k my.sec myrepo                 # INDEX + INDEX.sig, serial goes up
    k36pkg-inspect -i myrepo -p my.pub                 # check what you publish
    # on kern36:  sudo pkg add-repo http://10.0.2.2:8000 /path/to/my.pub ; sudo pkg update

`--postinst FILE` / `--prerm FILE` add scripts. They run as root with `/bin/sh` and get
`PKG_ROOT` (empty on a live system, the directory with `--root`), `PKG_NAME`; postinst gets
`configure VERSION`, prerm gets `remove` or `upgrade NEWVERSION`. Write paths as
`"$PKG_ROOT/etc/x"`. A `.k36pkg` file can also be installed directly: `sudo pkg install ./x.k36pkg`.

## 8. Commands

| Command | |
|---|---|
| `pkg update` | for each source in `/etc/pkg/sources.list` and `/etc/pkg/sources.list.d/*.list`: fetch `INDEX` + `INDEX.sig`, verify, check the serial, keep |
| `pkg upgrade [-y]` | upgrade everything (summary, `[Y/n]`, download to the cache, verify, install) |
| `pkg install NAME[=VER]\|FILE.k36pkg...`, `pkg reinstall NAME...`, `pkg remove NAME...` | |
| `pkg list [--installed\|--upgradable]`, `pkg search WORD...`, `pkg info NAME...` | queries |
| `pkg files NAME`, `pkg owner PATH...`, `pkg verify [NAME...]` | installed files; `verify` re-hashes every file and checks type, mode, owner, symlink targets (exit 1 on a problem; changed configuration files are reported but allowed) |
| `pkg add-repo URL [KEYFILE\|--trusted]`, `pkg remove-repo URL`, `pkg sources` | sources |
| `/etc/pkg/hold` | one package name per line, then the reason shown: `upgrade` keeps those at their installed version (one line names them), `install`/`reinstall`/`remove` of one is refused |
| `pkg clean`, `pkg recover`, `pkg configure` | cache; finish an interrupted run; run pending postinst |
| options | `-y`, `-v`, `--no-scripts`, `--root DIR` (operate on a tree, e.g. on the build host), `--force-remove-essential`; `PKG_HTTP_TIMEOUT` (seconds, default 30) |

Sources: `repo URL [trusted=yes] [key=NAME] [auth=NAME]`; URL is `http://host[:port]/path`,
`file:///dir` or `/dir`. The HTTP client (`http.c`) speaks HTTP/1.1 GET with `Content-Length`
or chunked bodies, follows up to 5 redirects (http only), times out, refuses bodies larger
than the index says, uses only the BSD socket API and `getaddrinfo` - so the same static
`/bin/pkg` works on kern36 and on the Linux build host. `auth=NAME`: HTTP Basic
authentication with the line `user:password` of `/etc/pkg/auth/NAME`, which must be a regular
file owned by root with mode 0600 (or 0400) in a directory only root can write; otherwise pkg
refuses before sending anything. The header goes only to the host and port of the source URL
(not after a redirect to another one); `user:password@` inside a URL is refused; a `401`
answer is explained (no `auth=`, wrong password, or credentials withheld after a redirect).

## 9. Testing

| Suite | Command | What |
|---|---|---|
| unit | `make pkg-test O=...` | 1025 checks with ASan+UBSan: SHA-512 (FIPS vectors), Ed25519 (RFC 8032 vectors, bit flips, non-canonical S, 200 random keys), versions (also the `5.0+N` scheme), base64, dependencies, stanzas, archive round trip and every 1-byte corruption, signatures, index, database, solver; then 3000 Ed25519 vectors from Python `cryptography` |
| host end-to-end | `make pkg-e2e O=...` (root) | 166 checks: builds repositories v1/v2 and broken ones, runs the kern36 `pkg` binary with `--root` in scratch trees: install/upgrade/remove, conffiles, setuid, owners, symlinks, removed files and directories, conflicts, file conflicts, essential packages, untrusted key, bad signature, unsigned, tampered package, rollback, same-serial, expired index, lock, non-root, add/remove-repo, self-replacement of the running pkg, simulated crashes at 18 points, 25 SIGKILLs at random moments, SIGINT, full disk (tmpfs), HTTP (plain, chunked, redirects, 404, loop, truncated body, stalled server, refused), HTTP Basic authentication (no `auth=`, missing file, mode 0644, world-writable `/etc/pkg/auth`, bad file, wrong password, same-host redirects keep the credentials, a redirect to another host (127.0.0.2) gets none, `user:pass@` URLs, `auth=` on a file: source), holds (upgrade keeps the held package with one line, install/remove refused, `list` shows it) |
| FAT | `sh tools/pkg/fattest/run.sh O` | random operations vs a model with 512-byte and 4 KiB clusters, checked with `fsck.fat -n` and mtools; ENOSPC on a tiny volume; the kernel rename-over replayed with a power cut after every sector write |
| publication | part of `make pkg-test` | `tools/pkg/tests/test_k36publish.py`: version order identical to `version.c`, reuse of unchanged packages, kept and pruned versions, a changed package with an old version refused, the student-repository check |
| updates | `python3 tools/pkg/tests/updates_e2e.py WORK --keys DIR` (root) | docs/updates.md section 7: student and instructor repositories end to end in QEMU (publish, release image, upgrade including the kernel, reboot, rollback refused, lab-image holds, Basic authentication, keys not shared) |
| kern36 | `python3 tools/pkg/tests/qemu_pkg.py O1 --v2 O2` | 163 checks inside QEMU: `guest.sh` (51 in-guest checks: functional tests, attacks, 8 simulated crashes), sudo, the whole base system N -> N+1 including kernel and loader and a reboot into the new kernel, power cuts (QEMU killed) at N moments during that upgrade (each recovered at the next boot by `/etc/rc`), the same upgrade on a `tools/mkdisk.sh` GPT disk, `pkg update`/`upgrade` over HTTP from the host through kern36's TCP stack; `fsck.k36fs` and `fsck.fat -n` after every boot |

## 10. Limitations

- Packages are not compressed (the format has a flags field for it; nothing uses it).
- No `autoremove`, no version pinning (only holds, `/etc/pkg/hold`), no partial/resumed
  downloads, no HTTPS (HTTP Basic authentication is visible on the network), no mirrors list,
  no delta updates. One architecture.
- The solver is greedy (section 4).
- Maintainer scripts are not undone if a transaction rolls back (a prerm that already ran).
- With `--root`, scripts run on the host with `PKG_ROOT` set: they must use it.
- FAT driver: FAT32 only; no files of 4 GiB or more; unlink of an open file on /boot is
  refused (EBUSY); the directory-entry torn-write window of section 6; the loader has no
  automatic fallback to kernel.old.
- An instructor repository built from the instructor tree contains the lab solutions
  compiled into the kernel and the lab programs: students' repositories are built from the
  student tree (CI checks it before uploading, docs/updates.md).
- The download cache keeps every package downloaded (`sudo pkg clean` empties it).
