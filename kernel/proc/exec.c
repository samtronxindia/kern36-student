/* execve: replace a process's program with a static ELF64 executable (or a "#!" script).
 *
 * The new image is built in a brand-new address space while the old one stays intact and
 * in use, writing pages through the kernel's direct map (vm_image_page / vm_write). Any
 * error up to the very end leaves the caller exactly as it was and execve just returns
 * -errno. Only after everything succeeded do we switch address spaces (the "point of no
 * return") and free the old one; nothing after that point can fail, so the "kill the
 * process with SIGKILL if exec fails after the point of no return" case cannot arise here.
 *
 * Supported: ET_EXEC, x86-64, little endian, PT_LOAD segments with any R/W/X combination,
 * .bss (p_memsz > p_filesz: demand-zero beyond the last file page), PT_GNU_STACK, "#!"
 * scripts (one level). Not supported: dynamic executables (PT_INTERP) and PIE (ET_DYN).
 *
 * Milestone 4 (users): the file needs execute permission (perm_may(MAY_EXEC); root needs at
 * least one x bit) but not read permission, and every directory on the path needs search
 * permission. A set-user-ID / set-group-ID ELF file changes the effective and saved ids
 * (cred_exec in cred.c) at the point of no return; the auxiliary vector then carries the
 * new AT_UID/AT_EUID/AT_GID/AT_EGID and AT_SECURE = 1 if they differ from the real ones.
 * The set-ID bits of a "#!" script are ignored (the classic race: the script could be
 * replaced between the kernel's check and the interpreter opening it by name); only the
 * interpreter's own bits count, as on Linux. */
#include <kernel/fdtable.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/perm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/trace.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

#define ARGS_MAX     (256 * 1024)   /* total bytes of argument + environment strings */
#define ARGV_MAX     8192           /* max number of argv + envp entries */
#define SEG_MAX      (1ULL << 30)   /* max p_memsz of one segment */

/* ---- ELF64 (System V gABI, x86-64 psABI) ---- */
struct elf64_ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf64_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
#define ET_EXEC 2
#define ET_DYN 3
#define EM_X86_64 62
#define PT_LOAD 1
#define PT_INTERP 3
#define PT_PHDR 6
#define PT_GNU_STACK 0x6474e551
#define PF_X 1
#define PF_W 2
#define PF_R 4
#define MAX_PHNUM 64

/* auxiliary vector entry types (<elf.h>) */
enum { AT_NULL = 0, AT_PHDR = 3, AT_PHENT = 4, AT_PHNUM = 5, AT_PAGESZ = 6, AT_BASE = 7,
       AT_FLAGS = 8, AT_ENTRY = 9, AT_UID = 11, AT_EUID = 12, AT_GID = 13, AT_EGID = 14,
       AT_PLATFORM = 15, AT_HWCAP = 16, AT_CLKTCK = 17, AT_SECURE = 23, AT_RANDOM = 25,
       AT_EXECFN = 31 };

/* ---- argument strings: argv strings then envp strings, NUL-terminated, back to back ---- */

int exec_args_add(struct exec_args *a, const char *s, size_t n) {
    if (a->len + n + 1 > ARGS_MAX) return -E2BIG;
    if (a->len + n + 1 > a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 4096;
        while (cap < a->len + n + 1) cap *= 2;
        if (cap > ARGS_MAX) cap = ARGS_MAX;
        char *nb = kmalloc(cap);
        if (!nb) return -ENOMEM;
        if (a->buf) { memcpy(nb, a->buf, a->len); kfree(a->buf); }
        a->buf = nb;
        a->cap = cap;
    }
    memcpy(a->buf + a->len, s, n);
    a->buf[a->len + n] = 0;
    a->len += n + 1;
    return 0;
}

/* Copy a NULL-terminated array of user string pointers. */
static int copy_strv(struct exec_args *a, const char *const *uv, int *count) {
    *count = 0;
    if (!uv) return 0;                       /* Linux accepts NULL argv / envp */
    char *tmp = kmalloc(PAGE_SIZE);
    if (!tmp) return -ENOMEM;
    int r = 0;
    for (int i = 0; ; i++) {
        uint64_t up;
        if (copy_from_user(&up, uv + i, sizeof up) < 0) { r = -EFAULT; break; }
        if (!up) break;
        if (a->argc + a->envc + *count >= ARGV_MAX) { r = -E2BIG; break; }
        const char *us = (const char *)up;
        for (;;) {                           /* strings longer than a page: in pieces */
            long n = strncpy_from_user(tmp, us, PAGE_SIZE);
            if (n == -ENAMETOOLONG) {
                if ((r = exec_args_add(a, tmp, PAGE_SIZE)) < 0) break;
                a->len--;                    /* drop that NUL: the string continues */
                us += PAGE_SIZE;
                continue;
            }
            r = n < 0 ? (int)n : exec_args_add(a, tmp, (size_t)n);
            break;
        }
        if (r) break;
        (*count)++;
    }
    kfree(tmp);
    return r;
}

static const char *arg_at(const struct exec_args *a, int i) {
    const char *s = a->buf;
    while (i-- > 0) s += strlen(s) + 1;
    return s;
}

/* ---- the initial user stack (System V x86-64 psABI 3.4.1; Linux fs/binfmt_elf.c) ------
 *
 *   USER_STACK_TOP
 *     "x86_64\0" (AT_PLATFORM), 16 random bytes (AT_RANDOM), program path (AT_EXECFN),
 *     argument strings, environment strings
 *     padding to 16 bytes
 *     auxv: (type, value) pairs ... AT_NULL
 *     0, envp[envc-1] ... envp[0]
 *     0, argv[argc-1] ... argv[0]
 *   RSP -> argc                               (16-byte aligned)
 */
struct image_info { uint64_t entry, phdr, phnum, brk; int exec_stack; const struct cred *cred; int secure; };

static int build_stack(struct addr_space *as, const struct exec_args *a, const char *path,
                       const struct image_info *ii, uint64_t *rsp_out) {
    uint64_t sp = USER_STACK_TOP;
    int r;
    sp -= 7;
    if ((r = vm_write(as, sp, "x86_64", 7)) < 0) return r;
    uint64_t platform = sp;
    uint64_t rnd[2] = { random_u64(), random_u64() };
    sp = (sp - 16) & ~15ULL;
    if ((r = vm_write(as, sp, rnd, 16)) < 0) return r;
    uint64_t random_at = sp;
    size_t plen = strlen(path) + 1;
    sp -= plen;
    if ((r = vm_write(as, sp, path, plen)) < 0) return r;
    uint64_t execfn = sp;
    sp -= a->len;
    if ((r = vm_write(as, sp, a->buf, a->len)) < 0) return r;
    uint64_t strings = sp;

    uint32_t ca, cb, cc, cd;
    cpuid(1, 0, &ca, &cb, &cc, &cd);
    const uint64_t aux[][2] = {
        { AT_PHDR, ii->phdr }, { AT_PHENT, sizeof(struct elf64_phdr) }, { AT_PHNUM, ii->phnum },
        { AT_PAGESZ, PAGE_SIZE }, { AT_BASE, 0 }, { AT_FLAGS, 0 }, { AT_ENTRY, ii->entry },
        { AT_UID, ii->cred->uid }, { AT_EUID, ii->cred->euid }, { AT_GID, ii->cred->gid },
        { AT_EGID, ii->cred->egid },
        { AT_PLATFORM, platform }, { AT_HWCAP, cd }, { AT_CLKTCK, 100 }, { AT_SECURE, (uint64_t)ii->secure },
        { AT_RANDOM, random_at }, { AT_EXECFN, execfn }, { AT_NULL, 0 },
    };
    size_t nwords = 3 + (size_t)a->argc + (size_t)a->envc + sizeof aux / 8;
    sp = (sp - nwords * 8) & ~15ULL;
    uint64_t *v = kmalloc(nwords * 8);
    if (!v) return -ENOMEM;
    size_t k = 0;
    uint64_t s = strings;
    v[k++] = (uint64_t)a->argc;
    for (int i = 0; i < a->argc; i++) { v[k++] = s; s += strlen(a->buf + (s - strings)) + 1; }
    v[k++] = 0;
    for (int i = 0; i < a->envc; i++) { v[k++] = s; s += strlen(a->buf + (s - strings)) + 1; }
    v[k++] = 0;
    memcpy(&v[k], aux, sizeof aux);
    r = vm_write(as, sp, v, nwords * 8);
    kfree(v);
    *rsp_out = sp;
    return r;
}

/* ---- ELF loading ------------------------------------------------------------------------ */

static uint32_t pf_to_prot(uint32_t f) {
    return ((f & PF_R) ? PROT_READ : 0) | ((f & PF_W) ? PROT_WRITE : 0) | ((f & PF_X) ? PROT_EXEC : 0);
}

static int bad_elf(const char *path, const char *why) {
    kprintf("exec: %s: %s\n", path, why);
    return -ENOEXEC;
}

static int load_elf(const char *path, struct kfile *f, uint64_t fsize, const uint8_t *hdr,
                    struct addr_space *as, struct image_info *ii) {
    struct elf64_ehdr eh;
    memcpy(&eh, hdr, sizeof eh);
    if (memcmp(eh.ident, "\x7f" "ELF", 4)) return -ENOEXEC;    /* silently: not ELF */
    if (eh.ident[4] != 2 || eh.ident[5] != 1 || eh.ident[6] != 1)
        return bad_elf(path, "not a little-endian ELF64 file");
    if (eh.machine != EM_X86_64) return bad_elf(path, "not an x86-64 executable");
    if (eh.type == ET_DYN) return bad_elf(path, "position-independent (ET_DYN) executables are not supported");
    if (eh.type != ET_EXEC) return bad_elf(path, "not an executable (ET_EXEC)");
    if (eh.version != 1 || eh.phentsize != sizeof(struct elf64_phdr) || !eh.phnum ||
        eh.phnum > MAX_PHNUM || eh.phoff > fsize || eh.phoff + (uint64_t)eh.phnum * 56 > fsize)
        return bad_elf(path, "bad ELF header");

    size_t phsz = (size_t)eh.phnum * sizeof(struct elf64_phdr);
    struct elf64_phdr *ph = kmalloc(phsz);
    if (!ph) return -ENOMEM;
    int r = 0;
    if (kfile_pread(f, ph, phsz, eh.phoff) != (int64_t)phsz) { r = bad_elf(path, "short read of program headers"); goto out; }

    /* Pass 1: validate everything before touching the address space. */
    int nload = 0, entry_ok = 0;
    uint64_t hi = 0;
    ii->exec_stack = 1;          /* x86-64 Linux default without PT_GNU_STACK */
    ii->phdr = 0;
    for (int i = 0; i < eh.phnum; i++) {
        struct elf64_phdr *p = &ph[i];
        if (p->type == PT_INTERP) { r = bad_elf(path, "dynamically linked (PT_INTERP) programs are not supported"); goto out; }
        if (p->type == PT_GNU_STACK) ii->exec_stack = (p->flags & PF_X) != 0;
        if (p->type == PT_PHDR) ii->phdr = p->vaddr;
        if (p->type != PT_LOAD || p->memsz == 0) continue;
        if (p->filesz > p->memsz || p->memsz > SEG_MAX || p->vaddr < USER_MIN_ADDR ||
            p->vaddr + p->memsz < p->vaddr || p->vaddr + p->memsz > USER_MMAP_TOP ||
            p->offset + p->filesz < p->offset || p->offset + p->filesz > fsize ||
            (p->vaddr & (PAGE_SIZE - 1)) != (p->offset & (PAGE_SIZE - 1))) {
            r = bad_elf(path, "bad PT_LOAD segment");
            goto out;
        }
        if (PAGE_ALIGN_DOWN(p->vaddr) < hi && nload) {
            /* Segments must be sorted (gABI) and may share at most a boundary page. */
            if (PAGE_ALIGN_DOWN(p->vaddr) + PAGE_SIZE < hi || p->vaddr < hi - PAGE_SIZE) {
                r = bad_elf(path, "overlapping PT_LOAD segments");
                goto out;
            }
        }
        if (p->vaddr + p->memsz > hi) hi = p->vaddr + p->memsz;
        if ((p->flags & PF_X) && eh.entry >= p->vaddr && eh.entry < p->vaddr + p->memsz) entry_ok = 1;
        if (!ii->phdr && eh.phoff >= p->offset && eh.phoff + phsz <= p->offset + p->filesz)
            ii->phdr = p->vaddr + (eh.phoff - p->offset);
        nload++;
    }
    if (!nload) { r = bad_elf(path, "no PT_LOAD segments"); goto out; }
    if (!entry_ok) { r = bad_elf(path, "entry point is not in an executable segment"); goto out; }

    /* Pass 2: VMAs + file contents. File-backed pages are read now; pages entirely past
     * p_filesz (the rest of .bss) are demand-zero. */
    for (int i = 0; i < eh.phnum; i++) {
        struct elf64_phdr *p = &ph[i];
        if (p->type != PT_LOAD || p->memsz == 0) continue;
        uint32_t prot = pf_to_prot(p->flags);
        uint64_t start = PAGE_ALIGN_DOWN(p->vaddr), end = PAGE_ALIGN_UP(p->vaddr + p->memsz);
        struct vma *prev = vm_find(as, start);
        if (prev) { prev->prot |= prot; start = prev->end; }    /* shared boundary page */
        if (start < end && (r = vm_map(as, start, end - start, prot, VMA_IMAGE | VMA_ANON)) < 0) goto out;
        for (uint64_t va = PAGE_ALIGN_DOWN(p->vaddr); va < p->vaddr + p->filesz; va += PAGE_SIZE) {
            struct vma *v = vm_find(as, va);
            uint8_t *kp = vm_image_page(as, va, vm_prot_to_pte(v ? v->prot : prot));
            if (!kp) { r = -ENOMEM; goto out; }
            uint64_t lo = va > p->vaddr ? va : p->vaddr;
            uint64_t he = va + PAGE_SIZE < p->vaddr + p->filesz ? va + PAGE_SIZE : p->vaddr + p->filesz;
            int64_t n = kfile_pread(f, kp + (lo - va), he - lo, p->offset + (lo - p->vaddr));
            if (n != (int64_t)(he - lo)) { r = n < 0 ? (int)n : -EIO; goto out; }
        }
    }
    ii->entry = eh.entry;
    ii->phnum = eh.phnum;
    ii->brk = PAGE_ALIGN_UP(hi);
out:
    kfree(ph);
    return r;
}

/* ---- execve --------------------------------------------------------------------------- */

static int exec_depth(struct proc *p, const char *path, struct exec_args *args, int depth);

/* "#!interpreter [one-argument]" (Linux semantics: everything after the interpreter name,
 * trimmed, is ONE argument). New argv: interpreter, [argument], script path, argv[1..]. */
static int exec_script(struct proc *p, const char *path, struct exec_args *args,
                       const uint8_t *hdr, int64_t n) {
    char line[256];
    int64_t i = 2, k = 0;
    while (i < n && hdr[i] != '\n' && k < (int64_t)sizeof line - 1) line[k++] = (char)hdr[i++];
    if (i >= n || hdr[i] != '\n') return -ENOEXEC;          /* line too long / unterminated */
    line[k] = 0;
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    char *interp = s;
    while (*s && *s != ' ' && *s != '\t') s++;
    char *opt = NULL;
    if (*s) {
        *s++ = 0;
        while (*s == ' ' || *s == '\t') s++;
        char *e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
        if (*s) opt = s;
    }
    if (!*interp) return -ENOEXEC;
    struct exec_args na = { 0 };
    int r = exec_args_add(&na, interp, strlen(interp));
    if (!r && opt) r = exec_args_add(&na, opt, strlen(opt));
    if (!r) r = exec_args_add(&na, path, strlen(path));
    na.argc = opt ? 3 : 2;
    for (int j = 1; !r && j < args->argc; j++, na.argc++) {
        const char *a = arg_at(args, j);
        r = exec_args_add(&na, a, strlen(a));
    }
    for (int j = 0; !r && j < args->envc; j++, na.envc++) {
        const char *a = arg_at(args, args->argc + j);
        r = exec_args_add(&na, a, strlen(a));
    }
    if (!r) r = exec_depth(p, interp, &na, 1);
    kfree(na.buf);
    return r;
}

/* Install the finished image: from here on nothing can fail. In a process with several
 * threads, the others end first and p becomes the process's only thread (thread.c). */
static void exec_commit(struct proc *p, struct addr_space *as, const char *path, uint64_t entry,
                        uint64_t sp, const struct cred *nc) {
    thread_exec_takeover(p);
    /* The tid pointers point into the old image (Linux clears them at exec too): writing
     * 0 there at exit would now hit the new program's memory. */
    p->clear_child_tid = 0;
    p->robust_list = 0;
    struct addr_space *old = p->as;
    if (__builtin_expect(trace_on, 0)) trace_exec(p, nc);  /* set-user-ID: stop tracing */
    p->cred = *nc;                          /* set-user-ID / set-group-ID take effect */
    p->as = as;
    if (p == cur_proc) as_switch(as);
    as_put(p, old, TRACE_VM_REL_EXEC);      /* the last reference: the other threads are gone
                                             * (unless p is a vfork child: then its parent's) */
    proc_vfork_release(p);                  /* a vfork child: the parent may continue */
    if (p->io) io_proc_exec(p->io);         /* close FD_CLOEXEC descriptors */
    signal_exec_reset(p);
    const char *base = path;
    for (const char *s = path; *s; s++) if (*s == '/' && s[1]) base = s + 1;
    watch_exec(p, base);                    /* grading support (watch.c) */
    if (__builtin_expect(trace_on, 0)) trace_proc_exec(p, path);   /* kernel/trace */
    strlcpy(p->name, base, sizeof p->name);
    if (__builtin_expect(trace_on, 0)) trace_vm_exec(p, path);   /* pagewatch: new regions */
    p->fs_base = p->gs_base = 0;
    fpu_init_state(p->fpu);
    if (p == cur_proc) {
        arch_set_fs_base(0);
        arch_set_gs_base(0);
        fpu_restore(p->fpu);
    }
    struct interrupt_frame *f = proc_uframe(p);
    memset(f, 0, sizeof *f);
    f->rip = entry;
    f->rsp = sp;
    f->rflags = 0x202;
    f->cs = 0x20 | 3;
    f->ss = 0x18 | 3;
    f->vector = SYSCALL_VECTOR;
}

static int exec_depth(struct proc *p, const char *path, struct exec_args *args, int depth) {
    struct kfile *f;
    int r = kfile_open_exec(path, &f);
    if (r == -EISDIR) return -EACCES;       /* Linux: execve of a directory is EACCES */
    if (r < 0) return r;
    struct vfs_stat st;
    r = kfile_stat(f, &st);
    if (r == 0 && !VFS_S_ISREG(st.mode)) r = -EACCES;
    if (r == 0) r = perm_check(&p->cred, &st, MAY_EXEC);   /* x for the class; root: any x */
    uint8_t hdr[256];
    int64_t n = 0;
    if (r == 0) {
        n = kfile_pread(f, hdr, sizeof hdr, 0);
        if (n < 0) r = (int)n;
    }
    if (r < 0) { kfile_close(f); return r; }
    if (n >= 2 && hdr[0] == '#' && hdr[1] == '!') {
        kfile_close(f);
        if (depth) return -ELOOP;           /* the interpreter must itself be an ELF file */
        if (st.mode & (VFS_S_ISUID | VFS_S_ISGID))
            kprintf("exec: %s: set-user/group-ID bits ignored on a #! script\n", path);
        return exec_script(p, path, args, hdr, n);
    }
    if (n < (int64_t)sizeof(struct elf64_ehdr)) { kfile_close(f); return -ENOEXEC; }

    struct addr_space *as = as_create();
    if (!as) { kfile_close(f); return -ENOMEM; }
    struct image_info ii = { 0 };
    struct cred nc;
    ii.secure = cred_exec(&p->cred, st.mode, st.uid, st.gid, &nc);
    ii.cred = &nc;
    r = load_elf(path, f, st.size, hdr, as, &ii);
    kfile_close(f);
    uint64_t sp = 0;
    if (r == 0) {
        as->brk_start = as->brk = ii.brk;
        as->stack_max = p->rlim[3].cur < USER_STACK_TOP / 2 ? p->rlim[3].cur : USER_STACK_MAX;
        if (as->stack_max < USER_STACK_INIT) as->stack_max = USER_STACK_INIT;
        r = vm_map(as, USER_STACK_TOP - USER_STACK_INIT, USER_STACK_INIT,
                   PROT_READ | PROT_WRITE | (ii.exec_stack ? PROT_EXEC : 0), VMA_STACK | VMA_ANON);
    }
    if (r == 0) r = build_stack(as, args, path, &ii, &sp);
    if (r < 0) { as_destroy(as); return r; }
    if (p->leader->group_exit) {            /* another thread is ending the process */
        as_destroy(as);
        do_exit(0);
    }
    exec_commit(p, as, path, ii.entry, sp, &nc);
    return 0;
}

int exec_image(struct proc *p, const char *path, struct exec_args *args) {
    return exec_depth(p, path, args, 0);
}

long sys_execve(long upath, long uargv, long uenvp, long d, long e, long f) {
    (void)d; (void)e; (void)f;
    char *path = kmalloc(VFS_PATH_MAX);
    if (!path) return -ENOMEM;
    long r = strncpy_from_user(path, (const char *)upath, VFS_PATH_MAX);
    if (r == 0) r = -ENOENT;
    struct exec_args a = { 0 };
    int cnt;
    if (r > 0) {
        r = copy_strv(&a, (const char *const *)uargv, &cnt);
        a.argc = cnt;
    }
    if (r == 0) {
        r = copy_strv(&a, (const char *const *)uenvp, &cnt);
        a.envc = cnt;
    }
    if (r == 0) r = exec_image(cur_proc, path, &a);
    kfree(a.buf);
    kfree(path);
    return r;
}
