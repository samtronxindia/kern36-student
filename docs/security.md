# Users and privilege (milestone 4)

How kern36 decides who may do what: users and groups, the credentials of a process, the
permission checks on files, set-user-ID programs, login, su, passwd and sudo. Written for an
operating-systems student; vocabulary follows OSTEP and the Linux man pages
(credentials(7), path_resolution(7), sudo(8), doas.conf(5)).

| Area | Files |
|---|---|
| credentials, set*id system calls | `kernel/proc/cred.c`, `struct cred` in `kernel/include/kernel/proc.h` |
| set-user-ID exec, AT_SECURE | `kernel/proc/exec.c` (`cred_exec` in `cred.c`) |
| kill permission | `kernel/proc/signal.c` (`may_signal`) |
| **the permission check** | `kernel/fs/perm.c`, `kernel/include/kernel/perm.h` |
| where the VFS asks it | `kernel/fs/vfs.c`, `kernel/fs/sys_path.c`, `kernel/fs/sys_fd.c`, `kernel/fs/file.c` |
| /dev owners and modes | `kernel/dev/devices.c`, `kernel/dev/devfs.c` |
| owners on disk | `fs/k36fs/ops.c` (`kfs_set_creds`, `kfs_chown`, `kfs_utimens`) |
| image ownership map | `rootfs/.k36fs-owners`, `fs/k36fs/tools/mkfs_k36fs.c` |
| SHA-256, HMAC, PBKDF2 | `user/libc/sha256.c`, `user/include/sha256.h` |
| password hashes, reading a password | `user/libc/crypt.c`, `user/include/crypt.h` |
| passwd/group/shadow databases | `user/libc/pwd.c`, `user/include/{pwd,grp,shadow}.h` |
| safe account-file updates | `user/lib/acct.c`, `user/lib/acct.h` |
| programs | `user/bin/{login,su,passwd,sudo,id,groups,chown,chgrp}.c`, `user/sbin/{useradd,userdel,groupadd,usermod}.c` |
| policy and accounts | `rootfs/etc/{passwd,group,shadow,sudo.conf,inittab}` |
| tests | `user/tests/perm/` (`run.sh`), `fs/k36fs/tests/` (ownership in the model and crash tests) |

## 1. The model in one page

* A **user** is a number, the **uid**; a **group** is a number, the **gid**. The kernel knows
  nothing else: names live in `/etc/passwd` and `/etc/group` and are only for people.
  uid 0 is **root**, the superuser.
* Every **file** (inode) has an owner uid, a group gid and 12 mode bits:

      04000 set-user-ID   02000 set-group-ID   01000 sticky
      0400 r   0200 w   0100 x      owner ("user")
      0040 r   0020 w   0010 x      group
      0004 r   0002 w   0001 x      other

  For a directory, `r` lists names, `w` adds/removes/renames entries, `x` ("search") lets
  you use a name inside it, including passing through it in a longer path.
* Every **process** has credentials (`struct cred`): a real uid/gid (who started it), an
  effective uid/gid (what permission checks use), a saved uid/gid (what a set-user-ID
  program may switch back to), and up to 16 supplementary groups.
* Root (effective uid 0) bypasses read/write checks; everyone else gets exactly what the
  mode bits allow. There are no capabilities and no ACLs.

The default image has `root` (password `root`) and `student` (password `student`, uid 1000,
home `/home/student`, member of `wheel`). `/etc/sudo.conf` lets `wheel` use sudo.

## 2. Credentials of a process

```
struct cred {
    uint32_t uid, gid, euid, egid;   /* real and effective */
    uint32_t suid, sgid;             /* saved set-user-ID / set-group-ID */
    uint32_t ngroups;
    uint32_t groups[16];             /* supplementary groups */
};
```

* `fork` copies the whole struct. `exec` keeps it, except for set-ID programs (section 4).
* PID 1 (init) starts as root with no supplementary groups. `login`, `su` and `sudo` are
  the only programs that change who a process is.
* The system calls are those of Linux, with Linux's rules (privileged = euid 0):

| call | root | anyone else |
|---|---|---|
| `setuid(u)` | uid = euid = suid = u | euid = u if u is the real or saved uid |
| `setreuid(r, e)` | anything | r in {uid, euid}, e in {uid, euid, suid}; suid = new euid if r was given or e differs from the old uid |
| `setresuid(r, e, s)` | anything | each one of {uid, euid, suid} |
| `setgid`, `setregid`, `setresgid` | the same for groups | the same for groups |
| `setgroups(n, list)` | n <= 16 | EPERM |
| `getuid ... getresgid`, `getgroups` | | |

  `-1` means "unchanged" in the re/res forms; `setuid(-1)` is EINVAL. A call either changes
  everything it was asked to or nothing.
* **Becoming another user** is always `setgroups`, `setgid`, `setuid`, in that order: each
  step needs root, and `setuid` gives root up. Then *verify*: `acct_check_ids` in
  `user/lib/acct.c` re-reads all six ids with `getresuid`/`getresgid` and checks that
  `setuid(0)` now fails.

## 3. Permission checks

All decisions are made in **one function**, `perm_check` in `kernel/fs/perm.c`:

```c
int perm_check(const struct cred *c, const struct vfs_stat *st, int mask)   /* MAY_READ|WRITE|EXEC */
{
    if (c->euid == 0)                                   /* root */
        return (!(mask & MAY_EXEC) || is_dir || (mode & 0111)) ? 0 : -EACCES;
    if (c->euid == st->uid)              bits = (mode >> 6) & 7;    /* owner class */
    else if (cred_in_group(c, st->gid))  bits = (mode >> 3) & 7;    /* group class */
    else                                 bits = mode & 7;           /* other class */
    return (mask & ~bits) ? -EACCES : 0;
}
```

Exactly **one** class applies. A file with mode `0077` owned by you is unreadable *by you*
although everyone else may read it. `cred_in_group` looks at the effective gid and the
supplementary groups.

Who asks, and for what:

| operation | check |
|---|---|
| every path walk (`open`, `stat`, `exec`, `chdir` ...) | MAY_EXEC on **each directory passed through**, including the starting directory (the cwd for relative names) and the directories a symlink target walks through. `..` is just another name: `/tmp/../etc/shadow` needs search on `/tmp` and `/`, and opening it still needs read on `shadow` |
| `open` / `openat` | MAY_READ for O_RDONLY/O_RDWR, MAY_WRITE for O_WRONLY/O_RDWR and for O_TRUNC; nothing for O_PATH, nothing if this call just created the file (POSIX: the creator may open a new file whatever its mode) |
| `truncate(path)` | MAY_WRITE (`ftruncate` needs a descriptor open for writing) |
| create, `mkdir`, `symlink`, `link` | MAY_WRITE + MAY_EXEC on the parent directory |
| `unlink`, `rmdir`, `rename` | MAY_WRITE + MAY_EXEC on the parent(s), plus the sticky rule; a directory moved to another parent must itself be writable (its `..` changes) |
| `link` to an existing file | additionally `perm_hardlink`: the owner or root, or (regular, not set-ID) a file you may read and write. This is Linux's `protected_hardlinks`: nobody can pin a copy of `/etc/shadow` or of a set-user-ID program in a directory they control |
| `chdir`, `fchdir` | MAY_EXEC on the directory |
| `execve` | MAY_EXEC on the file (read permission is *not* needed: a `0711` program runs but cannot be copied); root needs at least one x bit |
| `chmod`, `fchmod`, `fchmodat` | owner or root (EPERM). A non-root owner who is not in the file's group cannot set S_ISGID (the bit is silently dropped) |
| `chown`, `fchown`, `lchown`, `fchownat` | root: anything. Owner: only the group, only to a group it belongs to (`chown` to its own uid is a no-op and allowed). Everyone else: EPERM. Any ownership change of a non-directory clears S_ISUID, and S_ISGID if group-execute is set (even by root, as on Linux) |
| `utimensat`, `futimens` | explicit times: owner or root (EPERM). "Now" (`times == NULL`, both UTIME_NOW): also anyone with write permission (else EACCES). Both UTIME_OMIT: nothing to do |
| `write` to a set-ID executable by non-root | clears S_ISUID / S_ISGID first (Linux `file_remove_privs`) |
| `access`, `faccessat` | the same checks with the **real** uid/gid (`perm_use_real_ids`); AT_EACCESS uses the effective ones |
| `mount`, `umount2`, `reboot`, `settimeofday`, `clock_settime`, `setgroups` | root only (EPERM) |
| `prlimit64` on another process | root, or all of the target's ids equal ours |
| `kill` | see section 5 |
| `stat`, `readlink`, `statfs`, `getcwd` | no check on the object itself (only the path walk) |

**Sticky directories** (mode `1777`, `/tmp`): anyone may create files, but an entry may be
removed or renamed (also *replaced* by a rename) only by the owner of the entry, the owner of
the directory, or root (EPERM).

**New files** belong to the effective uid. Their group is the effective gid, unless the
parent directory has the set-group-ID bit: then the file gets the directory's group, and a
new subdirectory also inherits the set-group-ID bit (BSD semantics, used for shared project
directories). The **umask** (per process, inherited by fork, `umask(2)`) clears bits from the
mode given to `open(O_CREAT)` and `mkdir`. The filesystem records the owner in the same
journal transaction that creates the inode (`kfs_set_creds` before `kfs_create`), so a crash
can never leave a root-owned file created by a user.

**Errors**: EACCES means "the mode bits say no"; EPERM means "only the owner (or root) may do
this at all". EROFS (read-only mount) is checked before permissions for writes, as on Linux.

**Device files** (`/dev`, generated by devfs, always owned by root; `chmod`/`chown` on them
fail with EPERM):

| node | mode | who |
|---|---|---|
| null, zero, full, random, urandom, tty | 0666 | everyone |
| kmsg | 0644 | everyone reads; only root writes the kernel log |
| console | 0620 root:tty | root; group `tty` (gid 5) may write |
| ahci0, ahci0p1, nvme0n1, ram0, ... | 0600 | root only: raw disk access bypasses every file permission |

A login session does not need to open the console: its descriptors 0-2 are inherited from
init and login, which opened it as root.

### A worked example: `cat /home/student/notes` as user `alice`

1. `open("/home/student/notes", O_RDONLY)` -> `vfs_open_file` -> `walk`.
2. `/` (0755 root): alice is "other", `r-x`: search OK. Look up `home`.
3. `/home` (0755 root): search OK. Look up `student`.
4. `/home/student` (0750 student:student): alice is neither the owner nor in group
   `student`, so the class is "other" = `---`: MAY_EXEC fails, **EACCES**. The file's own
   mode (even 0644) is never looked at. `cat: /home/student/notes: Permission denied`.

## 4. Set-user-ID programs

A program file with the set-user-ID bit (`chmod 4755`, `ls -l` shows `rws`) runs with the
**effective uid of the file's owner**. `passwd` is the classic case: `/etc/shadow` is
`0600 root`, yet every user must be able to change their own password, so `/bin/passwd` is
owned by root and set-user-ID; the program itself enforces "only your own password".

At exec (`cred_exec` in `kernel/proc/cred.c`, applied at exec's point of no return):

```
if (mode & S_ISUID)                     euid = file owner
if ((mode & S_ISGID) && (mode & 0010))  egid = file group
suid = euid; sgid = egid                (POSIX: the saved ids follow the effective ones)
AT_SECURE = (euid != uid || egid != gid)
```

The real ids are unchanged, so the program knows who ran it (`getuid()`). The auxiliary
vector carries the new AT_UID/AT_EUID/AT_GID/AT_EGID and **AT_SECURE**; our C library then
ignores `MALLOC_CHECK` and `TMPDIR` (glibc's "secure mode"). A set-user-ID program can drop
privileges temporarily (`seteuid(getuid())`) and regain them (`seteuid(0)`, allowed because
the saved uid is 0), or permanently (`setresuid(uid, uid, uid)`).

**`#!` scripts never run set-user-ID**: the kernel would check the script, then the
interpreter opens it again by name, and in between an attacker could swap the file (a
classic race). The bits are ignored (and logged); only an interpreter's own bits would
count, as on Linux. A non-root `write` to a set-ID file and any `chown` clear the bits.

Set-user-ID root programs in the image: `/bin/sudo`, `/bin/su`, `/bin/passwd` (set by
`rootfs/.k36fs-owners`). Find them all with `ls -l /bin /sbin | grep rws`.

## 5. Signals

`kill(pid, sig)` is allowed if the sender is root, or the sender's real or effective uid
equals the target's real or saved uid (Linux `kill_ok_by_cred`); `SIGCONT` is also allowed
within the same session. Signal 0 ("does it exist?") follows the same rule. `kill(-1, sig)`
and process-group kills reach the processes we may signal; EPERM if there were candidates
but none was allowed, ESRCH if there were none. The kernel's own signals (Ctrl+C from the
terminal, SIGCHLD, SIGPIPE, faults) are not checked. `si_uid` in `siginfo_t` is the
sender's real uid. Consequences: a user cannot kill init or another user's processes, but
can kill their own set-user-ID programs (the real uid matches), as on Linux.

## 6. Accounts: the files

`/etc/passwd` (0644) - one line per user, seven fields:

    student:x:1000:1000:Student:/home/student:/bin/sh
    name   :pw:uid:gid :comment:home        :shell

`/etc/group` (0644): `wheel:x:10:student,alice` (name, password (unused), gid, members).

`/etc/shadow` (**0600 root**): `student:$k36$20000$<salt>$<hash>:20000:0:99999:7:::`
(name, hash, day of last change, then fields kept but not enforced). A hash field that is
not a valid `$k36$` string (`!`, `*`, empty, `!$k36$...` for a locked account) matches no
password.

The C library reads them line by line (`getpwnam`, `getpwuid`, `getgrnam`, `getgrgid`,
`getpwent`, `getgrent`, `getspnam`, `getgrouplist`, `initgroups`); a line that does not
parse (wrong number of fields, a uid that is not a number) is **skipped**, never half-used.

**Changing them safely** (`user/lib/acct.c`, used by passwd, useradd, userdel, groupadd,
usermod): (1) create `/etc/.pwd.lock` with `O_CREAT|O_EXCL` (one writer at a time; a lock
whose process no longer exists is removed); (2) block Ctrl+C and friends; (3) read the whole
file and build the complete new contents in memory; (4) write them to `FILE.new`, created
`O_EXCL|O_NOFOLLOW`, `fchown` + `fchmod` to the final owner and mode, `fsync`; (5)
`rename(FILE.new, FILE)` - atomic, so a reader (or a crash, thanks to the journal) sees the
old file or the new one, never half of each; (6) remove the lock.

## 7. Password hashes

Format (`user/include/crypt.h`):

    $k36$ITERATIONS$SALT$HASH
    $k36$20000$6b33362d73747564656e742d73616c74$07fb05bb...cd089

* SALT: 16 random bytes (`getrandom`) as 32 hex digits, new for every password, so equal
  passwords have different hashes and precomputed tables are useless.
* HASH: **PBKDF2-HMAC-SHA256**(password, salt, ITERATIONS), 32 bytes as 64 hex digits
  (RFC 8018; HMAC is RFC 2104; SHA-256 is FIPS 180-4, implemented from the specification in
  `user/libc/sha256.c`). Iterating makes every guess cost ITERATIONS x 2 SHA-256
  compressions; new hashes use 20000 (about 0.1 s in QEMU). Accepted range 1000-10^7.
* `crypt_verify` recomputes the hash and compares **all** bytes (OR of XORs, no early exit),
  so the time does not reveal how many leading characters of a guess were right.
* Buffers that held a password are wiped with `explicit_bzero`.
* Standard algorithm, so it can be checked outside kern36:

      python3 -c "import hashlib; print(hashlib.pbkdf2_hmac('sha256', b'student',
                  bytes.fromhex('6b33362d73747564656e742d73616c74'), 20000).hex())"

  prints the HASH field of student's default entry. The host libc test checks the
  FIPS/RFC test vectors.

`getpass_tty` reads a password from `/dev/tty` with ECHO off (canonical mode kept), restoring
the terminal even when Ctrl+C arrives (the signal is caught, the terminal restored, then the
signal re-raised).

## 8. Login, step by step

`/etc/inittab` has `tty1:respawn:/bin/login` ... `tty4:respawn:/bin/login`, one login per
virtual console (docs/io.md section 6). init (root) starts each in a new session with its
console as controlling terminal.

1. `login` prints `kern36 (tty2) login: ` (host name and terminal), reads a name (echo on),
   then `Password: ` (echo off).
2. Looks up the name in `/etc/passwd` and the hash in `/etc/shadow` (root may read it),
   `crypt_verify`. An **unknown user is verified against a dummy hash** with the same cost,
   so the time does not reveal which names exist.
3. Failure: wait 2 s, print `Login incorrect`, log `login: FAILED LOGIN for 'NAME' on /dev/ttyN` to the
   kernel log (`/dev/kmsg`). After 3 failures login exits and init starts a fresh one.
4. Success: `initgroups` (supplementary groups from `/etc/group`), `setgid`, `setuid`, then
   verify all ids and that root cannot be regained.
5. A fresh environment: `HOME USER LOGNAME SHELL PATH TERM` only; `cd` to the home directory
   (or `/` with a warning); exec the shell as a login shell (`argv[0] = "-sh"`), which reads
   `/etc/profile` and `~/.profile`. The prompt (`\$` in PS1) shows `$` for users and `#` for
   root (effective uid).
6. When the shell exits, init starts login again.

**Autologin** (tests, demos; anyone at the console gets a shell): in `/etc/inittab` replace
a line with `tty1:respawn:/bin/login -f root` (or `-f student`). `login -f USER` skips
the password and is refused unless the caller is root. The host test helper
`user/tools/k36serial.py` logs in by itself when it sees `login:` (default root/root;
`K36_LOGIN=user:password` or `K36_LOGIN=none`).

## 9. su and passwd

* `su [-] [-c CMD] [USER]` (set-user-ID root, default USER root): asks for the **target's**
  password (not needed if you are root), 2 s delay and a kernel-log line on failure, then
  becomes the target exactly like login. With `-` a login shell (clean environment, cd
  home); without, the environment is kept except HOME, SHELL, USER, LOGNAME (and PATH for
  root).
* `passwd [USER]` (set-user-ID root): users may change only their own password and must
  type the current one; new passwords are typed twice, at least 6 characters and not the
  user name. Root may set anyone's (`passwd alice`) and lock/unlock (`passwd -l/-u`).
* `useradd [-u UID] [-g GROUP] [-G G1,G2] [-d HOME] [-s SHELL] [-c COMMENT] [-m] NAME`,
  `userdel [-r] NAME`, `groupadd [-g GID] NAME`, `usermod -aG G1,G2 USER | -G ... | -s SHELL`:
  root only, safe updates as in section 6. A new account is locked until `passwd NAME`.
  Group changes take effect at the next login (the kernel's group list is set by
  `initgroups` when the session starts).
* `id`, `whoami`, `groups`, `chown`, `chgrp`, `chmod` (octal and `u+x,go-w` symbolic),
  `ls -l`, `stat` and `ps -u` show names.

## 10. sudo

`sudo` runs one command as another user (root by default) if `/etc/sudo.conf` allows it,
after the **caller** proves who they are with **their own** password. It is kern36's own
implementation (`user/bin/sudo.c`), installed set-user-ID root.

    sudo [-n] [-u USER] COMMAND [ARG...]
    sudo [-n] [-u USER] -i                  login shell of USER (cd to USER's home)
    sudo [-n] [-u USER] -s [COMMAND...]     USER's shell (-c "COMMAND..." if given)
    sudo -l                                 the rules that apply to you
    sudo -k                                 forget your recent authentication
    -n                                      never ask for a password; fail instead

### The policy language (`/etc/sudo.conf`)

One rule per line; `#` starts a comment; words are separated by blanks (no quoting):

    permit [nopass] [persist] [keepenv] IDENTITY [as TARGET] [cmd PATH [args [ARG ...]]]
    deny IDENTITY [as TARGET] [cmd PATH [args [ARG ...]]]

* IDENTITY: a user name, or `:group` (the caller's process groups: primary + supplementary).
* `as TARGET`: the rule applies only when running as that user; omitted: any target.
* `cmd PATH`: only that program (absolute path, compared after resolving symlinks);
  omitted: any command. `args` with nothing after it: no arguments allowed; `args A B`:
  exactly these arguments; no `args`: any arguments.
* `nopass`: no password. `persist`: after a successful password, no password again for 5
  minutes in the same login session. `keepenv`: keep the caller's environment (minus
  dangerous variables) instead of a fresh one.
* **The last matching rule wins**; no match means denied. Root may run anything.
* The file must be a regular file owned by root and not writable by group or others, in a
  root-owned `/etc` that is not group/world-writable; otherwise sudo refuses to run
  anything. Any syntax error also makes sudo refuse everything (an error in a security
  policy must not silently allow or deny the wrong thing).

Examples:

    permit persist :wheel                      # the default: wheel may do anything
    deny :wheel cmd /bin/sh                    # ... except running /bin/sh this way
    permit nopass student cmd /sbin/reboot     # student may reboot without a password
    permit alice as student cmd /bin/ls args -l /home/student
    deny bob as root

The full reference for users is `/usr/share/doc/sudo.txt`.

### What sudo does, in order

1. **Sanity**: effective uid must be 0 (installed correctly); descriptors 0-2 that are
   closed are opened on `/dev/null` (so nothing sudo opens lands on them); umask 022.
2. **Who is calling**: the *real* uid (`getuid`) and the process's groups. Never `$USER`.
3. **Read the policy** with the ownership/mode checks above (`fstat` on the open file, so
   the file checked is the file read; `O_NOFOLLOW`).
4. **Find the command**: a name with `/` is made absolute with `realpath`; a bare name is
   searched in the **fixed** path `/bin:/sbin:/usr/bin:/usr/sbin`, never the caller's
   `$PATH` (a planted `./id` cannot be run as root by accident).
5. **Decide**: last matching rule; deny or no match -> refuse, log `command NOT allowed`.
6. **Authenticate the caller** unless root or `nopass`, or `persist` with a valid ticket:
   3 tries, echo off, 2 s delay and a kernel-log line after each failure, give up after 3.
   Tickets: `/var/run/sudo/UID-SID` (directory 0700 root, checked on every use; `/etc/rc`
   deletes it at boot), holding uid, session id, the start time of the session leader
   (a reused session id does not match), the boot identity (realtime minus monotonic
   clock) and the monotonic time of the authentication. Valid for 300 s.
7. **Environment**: by default a fresh one: `TERM`, `PATH=/bin:/sbin:/usr/bin`, `HOME`,
   `USER`, `LOGNAME`, `SHELL` of the target, `SUDO_USER`, `SUDO_UID`, `SUDO_GID`,
   `SUDO_COMMAND`. With `keepenv`: the caller's minus `ENV BASH_ENV IFS CDPATH PS4
   SHELLOPTS MALLOC_CHECK HOSTALIASES TMPDIR LD_* SUDO_*`, plus the variables above.
   Logs `sudo: USER : PWD=... ; USER=TARGET ; COMMAND=...` to the kernel log.
8. **Close** every descriptor above 2; **drop** to the target: `initgroups`, `setgid`,
   `setuid`; **verify** all six ids (and that root cannot be regained when the target is
   not root); `-i`: `cd` to the target's home; `execve`.

Every system call result is checked; on any unexpected result sudo stops with a message.

### Threat model

**Defends against** a local user without the needed rule or password:

* running commands as another user without being allowed by the policy, or without
  knowing their own password (3 tries per invocation, 2 s per failure, every failure in the
  kernel log);
* PATH tricks (fixed search path), environment tricks (`ENV`, `IFS`, `LD_*` ... removed),
  inherited descriptors (closed), a closed stdin/stdout/stderr (filled with /dev/null);
* a tampered policy file (ownership and mode checks, refuse on syntax errors, last-match
  semantics so a later `deny` cannot be bypassed by an earlier `permit`);
* forged tickets (root-only directory checked each time; tickets bound to uid, session,
  session-leader start time, boot and a 5-minute window; `sudo -k` deletes them);
* a half-changed identity (setgroups/setgid/setuid order, then verification);
* in the kernel: reading `/etc/shadow`, writing system files or `/bin`, chown to others,
  killing other users' processes or init, raw disk access, mount/umount, reboot, setting
  the clock, symlink and `..` tricks (permissions are checked on what is finally opened
  and on every directory passed), hard links to files one cannot read and write, renames
  in `/tmp` (sticky bit), set-user-ID `#!` scripts, writable set-ID programs.

**Does not defend against** (known limitations):

* **Physical console access**: whoever sits at the console can boot another kernel or an
  `init=/bin/sh` command line (no boot loader password, no disk encryption); the autologin
  line gives a root shell without a password. The console is trusted.
* Anyone who knows a wheel member's password is root (that is the policy). Weak passwords:
  only "6 characters, not the user name" is enforced; there is no lockout across
  invocations (only the 2 s delay), and no password ageing (the shadow fields are stored,
  not enforced).
* No PAM, no syslog: the only log is the kernel log, printed on the console and not stored
  anywhere, so there is no audit trail after a reboot.
* Tickets are per (user, session) on the one console: kern36 has a single terminal, so
  "tty tickets" across terminals do not exist; tickets never survive a reboot.
* The command path is resolved as root before dropping privileges, so a user can learn
  whether a path exists in a directory they cannot search (sudo prints "not found").
* `keepenv` keeps a filtered environment: a program that trusts other variables can still
  be influenced. Use it only for trusted users.
* Kernel-level gaps listed in section 11.

## 11. Limitations of the kernel side

* No capabilities, ACLs, extended attributes, user namespaces, `chroot`, `fsuid`.
* No `protected_symlinks`: in a sticky world-writable directory a root process following a
  symlink planted by another user can be fooled (Linux refuses such follows). Root programs
  in kern36 that use `/tmp` should create files with `O_EXCL|O_NOFOLLOW` (the account tools
  write only into `/etc`).
* `k36_procinfo` (ps) reports the real uid only; `ps` shows the real user of a set-user-ID
  process.
* Time-of-check/time-of-use inside the kernel cannot happen today: the kernel is not
  preempted and the filesystem never sleeps, so a path walk, its checks and the operation
  run to completion without another process in between (docs/io.md, section 9). With SMP or
  sleeping disk I/O, the checks would need the per-mount lock that section mentions.
* `access()` with real ids uses a global "override" pointer that is safe only because
  nothing sleeps during the check (one CPU, no kernel preemption).
* The console is root:tty 0620 but there is no `write`/`mesg`; `/dev/tty` is the console for
  everyone.
* `chown` clears set-ID bits in a second journal transaction right after the ownership
  change (not one atomic step); a crash in between leaves a set-ID file with the *new*
  owner, which only root could have caused.

## 12. Testing

`user/tests/perm/run.sh [BUILD_DIR]` builds everything, stages `/tests/perm/perm_test` into
the normal image (login enabled) and boots it:

* **`perm_test`** (C, run as root inside kern36, forks children that become uid 1000/1001/
  1002 with different groups): 194 checks - owner/group/other/root classes on open,
  exclusive classes (0077, 0604), O_TRUNC, O_PATH, search permission on every directory
  (0700, 0711 x-only, 0744 r-only, `..`, an unsearchable cwd), w+x on the parent for
  create/unlink/mkdir/rmdir/rename/link/symlink, EEXIST before EACCES, sticky directories
  (unlink, rename away, replace by rename, rmdir, owner/dir-owner/root may), umask,
  ownership of new files and set-group-ID directories, chmod/chown/chgrp/lchown/fchown
  rules and set-ID clearing, utimensat (NULL vs explicit times, OMIT), set-user-ID and
  set-group-ID exec with AT_SECURE, execute-only programs, root and the x bit, setuid
  `#!` scripts, set-ID cleared by writes, `access()` with real ids, AT_EACCESS, saved
  set-user-ID switching, all set*id rules, getgroups/setgroups, inheritance across fork,
  kill rules (other user, own, own set-user-ID process, root, `kill(-1)`, si_uid), /dev
  owners and modes, root-only calls, a hostile-user checklist (shadow, passwd, /bin,
  chown, kill init, raw disks, kmsg, device chmod, symlink and hard-link tricks, `../`
  traversal, 255/256-character names, a 5000-byte path, mount, reboot, clock, setgroups,
  prlimit on init), a **rename/symlink race** (3000 swaps against 3000 opens: never shadow's
  contents) and a **fuzz** pass (20000 random credential/ownership/time/mount calls as a
  normal user: never root afterwards, no panic).
* **`run_perm_tests.py`** (host, types at the console over serial with
  `user/tools/k36serial.py`'s Guest): 93 checks - login failure/unknown user/no echo/3
  failures/success, environment and prompt, the hostile user from the shell, chmod/chgrp/
  chown/umask commands, sudo (password of the caller, retry, logging, persist, -u, -i, -s,
  -l, -k, -n, sanitised and SUDO_* environment, safe PATH, closed descriptors, Ctrl+C
  restores echo, 3 failures, deny/last-match/nopass/args/as rules, insecure, foreign-owned
  and broken sudo.conf), su (failure, -c, -, root to user), useradd/groupadd/usermod/
  userdel/passwd as root, passwd as a user (weak, mismatch, wrong old, success, then login
  with the new password only), perm_test as root, halt; then fsck of the image.
* The K36FS library tests cover `kfs_set_creds`, `kfs_chown`, `kfs_utimens` and the mode
  bits (functional test), and the reference model now has chown/chmod/utimes operations, so
  the model test and the crash-consistency test (every write boundary of random
  workloads) check owners, modes and explicit times after every crash point.
