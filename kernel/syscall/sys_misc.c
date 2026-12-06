/* Miscellaneous process-core system calls: uname, sethostname, sysinfo, getrlimit, prlimit64,
 * getrandom, reboot. */
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

struct k_utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };

/* The node name uname reports. One global (no UTS namespaces); init sets it from /etc/hostname
 * at boot. Reads and writes are not split by a preemption: the kernel is not preempted. */
static char nodename[65] = "kern36";

long sys_uname(long ubuf, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    struct k_utsname u;
    memset(&u, 0, sizeof u);
    strlcpy(u.sysname, "kern36", 65);
    strlcpy(u.nodename, nodename, 65);
    strlcpy(u.release, "0.3", 65);
    strlcpy(u.version, "#1 " __DATE__ " " __TIME__, 65);
    strlcpy(u.machine, "x86_64", 65);
    strlcpy(u.domainname, "(none)", 65);
    return copy_to_user((void *)ubuf, &u, sizeof u) < 0 ? -EFAULT : 0;
}

/* sethostname(name, len): root only; len is at most 64 (Linux: EINVAL above), name need not be
 * NUL-terminated. An empty name is accepted, as on Linux. */
long sys_sethostname(long uptr, long len, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    if (cur_proc->cred.euid != 0) return -EPERM;
    if (len < 0 || len > 64) return -EINVAL;
    char buf[65];
    if (len && copy_from_user(buf, (const void *)uptr, (size_t)len) < 0) return -EFAULT;
    buf[len] = 0;
    memcpy(nodename, buf, (size_t)len + 1);
    return 0;
}

struct k_sysinfo {                  /* Linux x86_64 struct sysinfo, 112 bytes */
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t pad2;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    uint32_t pad3;
};
_Static_assert(sizeof(struct k_sysinfo) == 112, "struct sysinfo layout");

long sys_sysinfo(long ubuf, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    struct k_sysinfo si;
    memset(&si, 0, sizeof si);
    si.uptime = (int64_t)(timer_ns() / 1000000000ULL);
    proc_loadavg(si.loads);             /* kernel/proc/acct.c */
    si.totalram = pmm_total_bytes();
    si.freeram = pmm_free_bytes();
    int n = 0;
    for (int i = 0; i < NPROC; i++) if (proc_table[i] && proc_table[i]->state != P_DEAD) n++;
    si.procs = (uint16_t)n;
    si.mem_unit = 1;
    /* loads[] stay 0: no load average is computed. */
    return copy_to_user((void *)ubuf, &si, sizeof si) < 0 ? -EFAULT : 0;
}

/* Resource limits are stored per process and inherited across fork and exec. Enforced:
 * RLIMIT_STACK (stack growth, applied at the next exec) and RLIMIT_NPROC (reported only;
 * the system-wide limit NPROC_USER is what fork enforces). Other values are stored and
 * reported but not enforced by the process core. */
long sys_getrlimit(long res, long urlim, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    if (res < 0 || res >= NRLIMIT) return -EINVAL;
    return copy_to_user((void *)urlim, &cur_proc->rlim[res], sizeof(struct k_rlimit)) < 0 ? -EFAULT : 0;
}

long sys_prlimit64(long pid, long res, long unew, long uold, long e, long f) {
    (void)e; (void)f;
    struct proc *p = pid ? proc_by_pid((int)pid) : cur_proc;
    if (!p || p->kthread) return -ESRCH;
    if (res < 0 || res >= NRLIMIT) return -EINVAL;
    if (p != cur_proc && cur_proc->cred.euid != 0) {
        /* Milestone 4 (Linux rule): another process's limits only if all its ids are ours. */
        const struct cred *s = &cur_proc->cred, *t = &p->cred;
        if (s->uid != t->uid || s->uid != t->euid || s->uid != t->suid ||
            s->gid != t->gid || s->gid != t->egid || s->gid != t->sgid) return -EPERM;
    }
    struct k_rlimit nl;
    if (unew) {
        if (copy_from_user(&nl, (const void *)unew, sizeof nl) < 0) return -EFAULT;
        if (nl.cur > nl.max) return -EINVAL;
        if (nl.max > p->rlim[res].max && cur_proc->cred.euid != 0) return -EPERM;
    }
    if (uold && copy_to_user((void *)uold, &p->rlim[res], sizeof nl) < 0) return -EFAULT;
    if (unew) {
        p->rlim[res] = nl;
        thread_group_sync(p, SYNC_RLIM);    /* limits are the process's, in every thread */
    }
    return 0;
}

long sys_getrandom(long ubuf, long len, long flags, long d, long e, long f) {
    (void)d; (void)e; (void)f;
    if (flags & ~7L) return -EINVAL;            /* GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE */
    if (len < 0) return -EINVAL;
    if (len > 33554431) len = 33554431;         /* Linux caps one call at 32 MiB - 1 */
    uint64_t buf[32];
    long done = 0;
    while (done < len) {
        for (int i = 0; i < 32; i++) buf[i] = random_u64();
        long n = len - done < (long)sizeof buf ? len - done : (long)sizeof buf;
        if (copy_to_user((uint8_t *)ubuf + done, buf, (size_t)n) < 0) return done ? done : -EFAULT;
        done += n;
        if (signal_pending() && done < len) return done;
    }
    return done;
}

#define LINUX_REBOOT_MAGIC1 0xfee1deadUL
#define LINUX_REBOOT_CMD_RESTART   0x01234567UL
#define LINUX_REBOOT_CMD_HALT      0xCDEF0123UL
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321FEDCUL
#define LINUX_REBOOT_CMD_CAD_ON    0x89ABCDEFUL
#define LINUX_REBOOT_CMD_CAD_OFF   0x00000000UL

long sys_reboot(long m1, long m2, long cmd, long arg, long e, long f) {
    (void)arg; (void)e; (void)f;
    if (cur_proc->cred.euid != 0) return -EPERM;
    if ((unsigned long)m1 != LINUX_REBOOT_MAGIC1 ||
        (m2 != 672274793 && m2 != 85072278 && m2 != 369367448 && m2 != 537993216))
        return -EINVAL;
    unsigned long c = (unsigned long)cmd & 0xFFFFFFFFUL;
    if (c == LINUX_REBOOT_CMD_CAD_ON || c == LINUX_REBOOT_CMD_CAD_OFF) return 0;
    if (c != LINUX_REBOOT_CMD_RESTART && c != LINUX_REBOOT_CMD_HALT && c != LINUX_REBOOT_CMD_POWER_OFF)
        return -EINVAL;
    kprintf("proc: reboot(%s) by pid %d (%s)\n", c == LINUX_REBOOT_CMD_RESTART ? "restart" :
            c == LINUX_REBOOT_CMD_HALT ? "halt" : "power off", cur_proc->pid, cur_proc->name);
    /* Like the kernel shell: flush and unmount the root filesystem (or at least sync it when
     * files are still open). Processes are not terminated first. */
    if (vfs_root_mounted() && vfs_umount("/") < 0) vfs_sync();
    if (c == LINUX_REBOOT_CMD_RESTART) machine_restart();
    if (c == LINUX_REBOOT_CMD_POWER_OFF) machine_power_off();
    machine_halt();
}
