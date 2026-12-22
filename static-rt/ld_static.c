/*
 * ld-static-apt-ohos.so — Freestanding AArch64 user-space interpreter & syscall
 * virtualizer for statically-linked Linux ARM64 ELF binaries on HarmonyOS PC.
 *
 * How it works:
 *   1. `apt-ohos relocate` injects PT_INTERP = <root>/rt/lib/ld-static-apt-ohos.so
 *      into static AArch64 executables (ET_EXEC or static-PIE ET_DYN).
 *   2. HongMeng Kernel maps the static binary's PT_LOAD segments natively, maps
 *      this zero-relocation freestanding interpreter, and jumps to `_start`.
 *   3. Step 1 (SIGSYS Shield): Installs a catchable SIGSYS (SA_SIGINFO|SA_ONSTACK)
 *      handler so ANY blocked raw syscall (rseq, clone3, setfsuid, unshare,
 *      epoll_pwait2, fchmodat2, close_range, SysV IPC, POSIX MQ...) cleanly
 *      returns -ENOSYS/-EPERM/0 instead of terminating the process.
 *   4. Step 2 (AArch64 svc #0 Trampoline Rewriter): Unless APT_OHOS_STATIC_MODE=sigsys,
 *      remaps executable PT_LOAD segments into anonymous MAP_FIXED pages, locates
 *      `svc #0` (0xd4000001) inside SHF_EXECINSTR sections, and redirects each site
 *      via `b stub_i` (clobbering zero registers) to an in-process freestanding
 *      syscall dispatcher with full FHS path translation, virtual root UID/GID,
 *      stat UID/GID normalization, uname("Linux 6.8.0-ohos"), and NETLINK_AUDIT fix.
 *   5. Restores the exact kernel initial stack (with AT_BASE=0, AT_UID/EUID/GID/EGID=0)
 *      and jumps directly to the static binary's real AT_ENTRY with x0 = 0.
 *
 * Build constraints (enforced by static-rt/Makefile):
 *   - Compiled with -O2 -fPIE -nostdlib -shared -Wl,-e,_start -Wl,-Bsymbolic
 *     -fno-builtin -mgeneral-regs-only
 *   - ZERO dynamic relocations (verified via `readelf -r`)
 *   - ZERO libc / tpidr_el0 / FP / SIMD dependencies
 */

#include <stddef.h>
#include <stdint.h>

/* -------------------------------------------------------------------------- */
/* 1. Embedded 256-byte root placeholder slot (stamped by `apt-ohos relocate`) */
/* -------------------------------------------------------------------------- */

#define PLACEHOLDER_PFX     "/.apt-ohos-root-placeholder-"
#define PLACEHOLDER_PFX_LEN 28

static char g_root_slot[256] __attribute__((used, aligned(8))) =
    "/.apt-ohos-root-placeholder-"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";

static inline const char *get_root(void) {
    const char *p = g_root_slot;
    __asm__ volatile("" : "+r"(p) :: "memory");
    return p;
}

/* -------------------------------------------------------------------------- */
/* 2. Freestanding helpers & raw AArch64 syscall wrappers                     */
/* -------------------------------------------------------------------------- */

static inline long raw_svc0(long nr) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0");
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}

static inline long raw_svc3(long nr, long a0, long a1, long a2) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}

static inline long raw_svc4(long nr, long a0, long a1, long a2, long a3) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3)
                     : "memory");
    return x0;
}

static inline long raw_svc6(long nr, long a0, long a1, long a2,
                            long a3, long a4, long a5) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}

static inline size_t ao_strlen(const char *s) {
    size_t n = 0;
    while (s[n] != '\0') n++;
    return n;
}

static inline void ao_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static inline void ao_memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)c;
}

static inline int ao_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static inline int ao_strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i] || a[i] == '\0')
            return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}

static inline int ao_match_pfx(const char *path, const char *pfx) {
    size_t i = 0;
    while (pfx[i] != '\0') {
        if (path[i] != pfx[i]) return 0;
        i++;
    }
    return path[i] == '\0' || path[i] == '/';
}

static inline int ao_match_mapped_pfx(const char *path, const char *pfx) {
    size_t i = 0;
    while (pfx[i] != '\0') {
        if (path[i] != pfx[i]) return 0;
        i++;
    }
    return path[i] == '\0' || path[i] == '/' || path[i] == '.';
}

/* Fixed 2D char arrays => ZERO pointers => ZERO dynamic relocations! */
static const char PASSTHROUGH_PFX[][16] = {
    "/proc",
    "/sys",
    "/dev",
    "/selinux",
    "/storage",
    "/mnt",
    "/media",
};

static const char MAPPED_PFX[][16] = {
    "/bin",
    "/sbin",
    "/lib",
    "/lib64",
    "/lib32",
    "/libx32",
    "/usr",
    "/etc",
    "/var",
    "/opt",
    "/srv",
    "/home",
    "/root",
    "/boot",
    "/run",
    "/tmp",
    "/snap",
    "/cdrom",
    "/nonexistent",
    "/lost+found",
    /* Hide HarmonyOS host system partitions from Linux guest processes */
    "/data",
    "/system",
    "/vendor",
    "/chip_prod",
    "/config",
    "/cust",
    "/module_update",
    "/preload",
    "/sys_prod",
    "/version",
};

static int root_is_active(const char *root) {
    if (root[0] != '/' || root[1] == '\0') return 0;
    const char pfx[] = PLACEHOLDER_PFX;
    for (size_t i = 0; i < PLACEHOLDER_PFX_LEN; i++) {
        if (root[i] != pfx[i]) return 1;
    }
    return 0;
}

static int is_passthrough(const char *path) {
    for (size_t i = 0; i < sizeof(PASSTHROUGH_PFX) / sizeof(PASSTHROUGH_PFX[0]); i++) {
        if (ao_match_pfx(path, PASSTHROUGH_PFX[i])) return 1;
    }
    return 0;
}

static int is_mapped(const char *path) {
    if (path[0] == '/' && path[1] == '.' && path[2] != '\0' && path[2] != '/' &&
        !(path[2] == '.' && (path[3] == '\0' || path[3] == '/')))
        return 1;
    for (size_t i = 0; i < sizeof(MAPPED_PFX) / sizeof(MAPPED_PFX[0]); i++) {
        if (ao_match_mapped_pfx(path, MAPPED_PFX[i])) return 1;
    }
    return 0;
}

static const char *translate_path(const char *path, char *buf, size_t buflen) {
    if (!path) return NULL;
    const char *root = get_root();
    if (!root_is_active(root)) return path;

    if (path[0] == '/' && path[1] == '\0') {
        size_t rlen = ao_strlen(root);
        if (rlen + 1 > buflen) return path;
        ao_memcpy(buf, root, rlen + 1);
        return buf;
    }
    if (path[0] != '/') return path;
    if (ao_match_pfx(path, root)) return path;

    /* Rule 3a: exact /system/etc/resolv.conf passthrough (for realpath DNS) */
    {
        const char rc[] = "/system/etc/resolv.conf";
        if (ao_strcmp(path, rc) == 0) return path;
    }

    /* Rule 3b: /dev/shm & /dev/__parameters__ -> <root>/dev/... */
    {
        const char dshm[] = "/dev/shm";
        const char dpar[] = "/dev/__parameters__";
        if (ao_match_pfx(path, dshm) || ao_match_pfx(path, dpar)) {
            size_t rlen = ao_strlen(root);
            size_t plen = ao_strlen(path);
            if (rlen + plen + 1 > buflen) return path;
            ao_memcpy(buf, root, rlen);
            ao_memcpy(buf + rlen, path, plen + 1);
            return buf;
        }
    }

    /* Rule 3c: /sys/bus/pci/devices -> <root>/run/empty-pci */
    {
        const char pci[] = "/sys/bus/pci/devices";
        if (ao_match_pfx(path, pci) && (path[20] == '\0' || (path[20] == '/' && path[21] == '\0'))) {
            const char epci[] = "/run/empty-pci";
            size_t rlen = ao_strlen(root);
            if (rlen + sizeof(epci) <= buflen) {
                ao_memcpy(buf, root, rlen);
                ao_memcpy(buf + rlen, epci, sizeof(epci));
                return buf;
            }
        }
    }

    /* Rule 3d: virtual /proc kernel identity files */
    if (path[1] == 'p' && path[2] == 'r' && path[3] == 'o' && path[4] == 'c' && path[5] == '/') {
        const char p_ostype[] = "/proc/sys/kernel/ostype";
        const char p_osrel[]  = "/proc/sys/kernel/osrelease";
        const char p_ver[]    = "/proc/version";
        const char r_ostype[] = "/usr/share/apt-ohos/proc/ostype";
        const char r_osrel[]  = "/usr/share/apt-ohos/proc/osrelease";
        const char r_ver[]    = "/usr/share/apt-ohos/proc/version";
        const char *rel = NULL;
        size_t rellen = 0;
        if (ao_strcmp(path, p_ostype) == 0) { rel = r_ostype; rellen = sizeof(r_ostype); }
        else if (ao_strcmp(path, p_osrel) == 0) { rel = r_osrel; rellen = sizeof(r_osrel); }
        else if (ao_strcmp(path, p_ver) == 0) { rel = r_ver; rellen = sizeof(r_ver); }
        if (rel != NULL) {
            size_t rlen = ao_strlen(root);
            if (rlen + rellen <= buflen) {
                ao_memcpy(buf, root, rlen);
                ao_memcpy(buf + rlen, rel, rellen);
                return buf;
            }
        }
    }

    if (is_passthrough(path)) return path;
    if (is_mapped(path)) {
        size_t rlen = ao_strlen(root);
        size_t plen = ao_strlen(path);
        if (rlen + plen + 1 > buflen) return path;
        ao_memcpy(buf, root, rlen);
        ao_memcpy(buf + rlen, path, plen + 1);
        return buf;
    }
    return path;
}

static long untranslate_link(const char *orig_path, char *buf, long n) {
    if (n <= 0 || !buf) return n;
    const char *root = get_root();
    if (!root_is_active(root)) return n;
    if (orig_path && ao_match_pfx(orig_path, "/proc")) return n;

    size_t rlen = ao_strlen(root);
    if ((size_t)n <= rlen) return n;
    for (size_t i = 0; i < rlen; i++) {
        if (buf[i] != root[i]) return n;
    }
    if (buf[rlen] != '/') return n;

    size_t rem = (size_t)n - rlen;
    char tmp[16];
    size_t chk = rem < sizeof(tmp) - 1 ? rem : sizeof(tmp) - 1;
    ao_memcpy(tmp, buf + rlen, chk);
    tmp[chk] = '\0';
    if (!is_mapped(tmp)) return n;

    for (size_t i = 0; i < rem; i++) buf[i] = buf[rlen + i];
    return (long)rem;
}

/* -------------------------------------------------------------------------- */
/* 3. Virtualized UID/GID state, stat normalization, & smart execve helpers   */
/* -------------------------------------------------------------------------- */

static uint32_t g_ruid = 1000, g_euid = 1000, g_suid = 1000;
static uint32_t g_rgid = 1000, g_egid = 1000, g_sgid = 1000;
static int g_ngroups = 2;
static uint32_t g_groups[64] = { 1000, 27 };

static int is_sensitive_dotdir(const char *path) {
    if (!path) return 0;
    for (size_t i = 0; path[i] != '\0'; i++) {
        if (i == 0 || path[i - 1] == '/') {
            if (path[i] == '.' && path[i + 1] == 's' && path[i + 2] == 's' &&
                path[i + 3] == 'h' && (path[i + 4] == '\0' || path[i + 4] == '/'))
                return 1;
            if (path[i] == '.' && path[i + 1] == 'g' && path[i + 2] == 'n' &&
                path[i + 3] == 'u' && path[i + 4] == 'p' && path[i + 5] == 'g' &&
                (path[i + 6] == '\0' || path[i + 6] == '/'))
                return 1;
        }
    }
    return 0;
}

static void fix_stat_mode(const char *path, uint32_t orig_gid, uint32_t *modep) {
    if (!modep || orig_gid != 1006U || (*modep & 0077U) == 0) return;
    if (!root_is_active(get_root())) return;
    if (is_sensitive_dotdir(path)) *modep &= ~0077U;
}

static void fix_stat_mode_u16(const char *path, uint32_t orig_gid, uint16_t *modep) {
    if (!modep || orig_gid != 1006U || (*modep & 0077U) == 0) return;
    if (!root_is_active(get_root())) return;
    if (is_sensitive_dotdir(path)) *modep &= (uint16_t)~0077U;
}

static void fix_fstat_mode(int fd, uint32_t orig_gid, uint32_t *modep) {
    if (fd < 0 || !modep || orig_gid != 1006U || (*modep & 0077U) == 0) return;
    if (!root_is_active(get_root())) return;
    char fdpath[40];
    const char pfx[] = "/proc/self/fd/";
    size_t pos = sizeof(pfx) - 1;
    ao_memcpy(fdpath, pfx, pos);
    char digits[16];
    int nd = 0;
    unsigned int v = (unsigned int)fd;
    do { digits[nd++] = (char)('0' + (v % 10U)); v /= 10U; } while (v > 0);
    while (nd > 0) fdpath[pos++] = digits[--nd];
    fdpath[pos] = '\0';
    char lbuf[4096];
    long n = raw_svc4(78 /* readlinkat */, -100, (long)(uintptr_t)fdpath,
                      (long)(uintptr_t)lbuf, (long)(sizeof(lbuf) - 1));
    if (n > 0) {
        lbuf[n] = '\0';
        if (is_sensitive_dotdir(lbuf)) *modep &= ~0077U;
    }
}

static int ao_ends_with(const char *s, const char *suf) {
    size_t sl = ao_strlen(s), fl = ao_strlen(suf);
    if (sl < fl) return 0;
    for (size_t i = 0; i < fl; i++)
        if (s[sl - fl + i] != suf[i]) return 0;
    return 1;
}

/*
 * HarmonyOS enforces fs-verity read-only protection on self-signed ELFs:
 * openat(O_TRUNC) over an existing signed file fails with -EPERM even for its
 * owner, whereas unlinkat() + openat(O_CREAT) succeeds. Helper checks whether
 * the target is an existing regular file outside /proc|/sys|/dev and unlinks it
 * so AppImage re-extraction, tar, cp, and compilers can overwrite signed files.
 */
static int ao_unlink_signed_for_trunc(int dfd, const char *path, int oflag,
                                      uint32_t *saved_mode) {
    if (!path) return 0;
    if ((oflag & 01000 /* O_TRUNC */) == 0 || (oflag & 0200 /* O_EXCL */) != 0)
        return 0;
    if ((oflag & 3) == 0 /* O_RDONLY */)
        return 0;
    if (ao_match_pfx(path, "/proc") || ao_match_pfx(path, "/sys") ||
        ao_match_pfx(path, "/dev"))
        return 0;
    uint64_t st[16];
    if (raw_svc4(79 /* newfstatat */, dfd, (long)(uintptr_t)path,
                 (long)(uintptr_t)st, 0x100 /* AT_SYMLINK_NOFOLLOW */) != 0)
        return 0;
    uint32_t mode = *(uint32_t *)((uint8_t *)st + 16);
    if ((mode & 0170000U) != 0100000U) /* !S_ISREG */
        return 0;
    if (saved_mode) *saved_mode = mode & 0777U;
    return raw_svc3(35 /* unlinkat */, dfd, (long)(uintptr_t)path, 0) == 0 ? 1 : 0;
}

static int ao_str_contains(const char *s, const char *sub) {
    size_t sl = ao_strlen(s), fl = ao_strlen(sub);
    if (fl == 0 || sl < fl) return 0;
    for (size_t i = 0; i + fl <= sl; i++) {
        size_t j = 0;
        while (j < fl && s[i + j] == sub[j]) j++;
        if (j == fl) return 1;
    }
    return 0;
}

static int is_ohos_musl_elf(const char *path) {
    long fd = raw_svc4(56, -100, (long)(uintptr_t)path, 0x80000, 0);
    if (fd < 0) return 0;
    uint8_t eh[64];
    long n = raw_svc3(63, fd, (long)(uintptr_t)eh, 64);
    if (n < 64 || eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' ||
        eh[4] != 2 || eh[5] != 1) {
        raw_svc3(57, fd, 0, 0);
        return 0;
    }
    uint64_t phoff = *(uint64_t *)(eh + 32);
    uint16_t phent = *(uint16_t *)(eh + 54);
    uint16_t phnum = *(uint16_t *)(eh + 56);
    int res = 0;
    if (phoff && phent == 56 && phnum > 0 && phnum <= 64) {
        for (uint16_t i = 0; i < phnum; i++) {
            uint8_t ph[56];
            if (raw_svc4(67 /* pread64 */, fd, (long)(uintptr_t)ph, 56,
                         (long)(phoff + (uint64_t)i * 56)) != 56)
                break;
            uint32_t ptype = *(uint32_t *)ph;
            if (ptype == 3 /* PT_INTERP */) {
                uint64_t ioff = *(uint64_t *)(ph + 8);
                uint64_t isz  = *(uint64_t *)(ph + 32);
                if (isz > 0 && isz < 256) {
                    char ibuf[256];
                    long rn = raw_svc4(67 /* pread64 */, fd, (long)(uintptr_t)ibuf,
                                       (long)isz, (long)ioff);
                    if (rn > 0) {
                        if (rn >= (long)sizeof(ibuf)) rn = (long)sizeof(ibuf) - 1;
                        ibuf[rn] = '\0';
                        if (ao_str_contains(ibuf, "ld-musl")) res = 1;
                    }
                }
                break;
            }
        }
    }
    raw_svc3(57, fd, 0, 0);
    return res;
}

static char *const *sanitize_env_for_musl(const char *path, char *const envp[],
                                          char **out_env, size_t max_env) {
    if (!envp || !is_ohos_musl_elf(path)) return envp;
    int has_ld = 0;
    size_t count = 0;
    while (envp[count] && count < max_env - 1) {
        if (ao_strncmp(envp[count], "LD_LIBRARY_PATH=", 16) == 0 ||
            ao_strncmp(envp[count], "LD_PRELOAD=", 11) == 0)
            has_ld = 1;
        count++;
    }
    if (!has_ld || envp[count] != NULL) return envp;
    size_t k = 0;
    for (size_t i = 0; i < count; i++) {
        if (ao_strncmp(envp[i], "LD_LIBRARY_PATH=", 16) == 0 ||
            ao_strncmp(envp[i], "LD_PRELOAD=", 11) == 0)
            continue;
        out_env[k++] = envp[i];
    }
    out_env[k] = NULL;
    return out_env;
}

static int is_aarch64_elf(const char *path) {
    long fd = raw_svc4(56 /* openat */, -100, (long)(uintptr_t)path,
                       0x80000 /* O_RDONLY|O_CLOEXEC */, 0);
    if (fd < 0) return 0;
    uint8_t hdr[20];
    long n = raw_svc3(63 /* read */, fd, (long)(uintptr_t)hdr, 20);
    raw_svc3(57 /* close */, fd, 0, 0);
    if (n < 20) return 0;
    if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') return 0;
    if (hdr[4] != 2 || hdr[5] != 1) return 0;
    uint16_t et = (uint16_t)(hdr[16] | ((uint16_t)hdr[17] << 8));
    uint16_t em = (uint16_t)(hdr[18] | ((uint16_t)hdr[19] << 8));
    return (et == 2 || et == 3) && em == 183;
}

static int run_apt_ohos_relocate(const char *path) {
    const char *root = get_root();
    if (!root_is_active(root)) return -1;
    char tool[512];
    const char rel[] = "/usr/libexec/apt-ohos";
    size_t rlen = ao_strlen(root);
    if (rlen + sizeof(rel) > sizeof(tool)) return -1;
    ao_memcpy(tool, root, rlen);
    ao_memcpy(tool + rlen, rel, sizeof(rel));

    long pid = raw_svc6(220 /* clone */, 17 /* SIGCHLD */, 0, 0, 0, 0, 0);
    if (pid < 0) return -1;
    if (pid == 0) {
        const char dn[] = "/dev/null";
        long devnull = raw_svc4(56, -100, (long)(uintptr_t)dn, 2, 0);
        if (devnull >= 0) {
            raw_svc3(24 /* dup3 */, devnull, 1, 0);
            raw_svc3(24 /* dup3 */, devnull, 2, 0);
            if (devnull > 2) raw_svc3(57, devnull, 0, 0);
        }
        char s_rel[] = "relocate";
        char s_vir[] = "--virtual";
        char s_fol[] = "--follow";
        char *argv[6] = { tool, s_rel, s_vir, s_fol, (char *)path, NULL };
        char *envp[1] = { NULL };
        raw_svc3(221, (long)(uintptr_t)tool, (long)(uintptr_t)argv, (long)(uintptr_t)envp);
        raw_svc3(94, 127, 0, 0);
        for (;;) {}
    }
    int status = 0;
    for (;;) {
        long wr = raw_svc4(260 /* wait4 */, pid, (long)(uintptr_t)&status, 0, 0);
        if (wr == -4) continue;
        if (wr < 0) return -1;
        break;
    }
    return ((status & 0x7f) == 0 && ((status >> 8) & 0xff) == 0) ? 0 : -1;
}

static long smart_execve(const char *orig_path, char *const argv[], char *const envp[]) {
    if (!orig_path)
        return raw_svc3(221, 0, (long)(uintptr_t)argv, (long)(uintptr_t)envp);

    char tr_buf[4096];
    const char *tr_path = translate_path(orig_path, tr_buf, sizeof(tr_buf));

    /* 1. Transparent shebang interpreter translation without modifying file */
    if (root_is_active(get_root()) &&
        raw_svc4(48 /* faccessat */, -100, (long)(uintptr_t)tr_path, 1 /* X_OK */, 0) == 0) {
        long fd = raw_svc4(56, -100, (long)(uintptr_t)tr_path, 0x80000, 0);
        if (fd >= 0) {
            char shdr[256];
            long n = raw_svc3(63, fd, (long)(uintptr_t)shdr, (long)(sizeof(shdr) - 1));
            raw_svc3(57, fd, 0, 0);
            if (n >= 4 && shdr[0] == '#' && shdr[1] == '!') {
                shdr[n] = '\0';
                size_t line_end = 0;
                while (line_end < (size_t)n && shdr[line_end] != '\n' && shdr[line_end] != '\r')
                    line_end++;
                shdr[line_end] = '\0';
                size_t p = 2;
                while (p < line_end && (shdr[p] == ' ' || shdr[p] == '\t')) p++;
                if (p < line_end && shdr[p] == '/') {
                    size_t istart = p;
                    while (p < line_end && shdr[p] != ' ' && shdr[p] != '\t') p++;
                    char saved = shdr[p];
                    shdr[p] = '\0';
                    const char *interp = shdr + istart;
                    char mibuf[4096];
                    const char *mi = translate_path(interp, mibuf, sizeof(mibuf));
                    if (mi != interp) {
                        char *opt_arg = NULL;
                        if (saved != '\0') {
                            size_t astart = p + 1;
                            while (astart < line_end && (shdr[astart] == ' ' || shdr[astart] == '\t'))
                                astart++;
                            size_t aend = line_end;
                            while (aend > astart && (shdr[aend - 1] == ' ' || shdr[aend - 1] == '\t'))
                                aend--;
                            if (aend > astart) {
                                shdr[aend] = '\0';
                                opt_arg = shdr + astart;
                            }
                        }
                        int argc = 0;
                        if (argv) while (argv[argc] && argc < 508) argc++;
                        if (!argv || !argv[argc]) {
                            char *new_argv[512];
                            int k = 0;
                            new_argv[k++] = (char *)mi;
                            if (opt_arg) new_argv[k++] = opt_arg;
                            new_argv[k++] = (char *)orig_path;
                            for (int i = 1; i < argc; i++) new_argv[k++] = argv[i];
                            new_argv[k] = NULL;
                            long sr = raw_svc3(221, (long)(uintptr_t)mi,
                                               (long)(uintptr_t)new_argv,
                                               (long)(uintptr_t)envp);
                            if (sr != -1 && sr != -2) return sr;
                        }
                    }
                }
            }
        }
    }

    /* 2. Normal execve (strip Linux glibc LD_LIBRARY_PATH when crossing into OHOS musl) */
    char *musl_envp[512];
    char *const *exec_envp = sanitize_env_for_musl(tr_path, envp, musl_envp, 512);
    long r = raw_svc3(221, (long)(uintptr_t)tr_path, (long)(uintptr_t)argv,
                      (long)(uintptr_t)exec_envp);

    /* 3. Auto-relocate & self-sign on first exec of external/unsigned AArch64 ELF */
    const char s_tool1[] = "/usr/libexec/apt-ohos";
    const char s_tool2[] = "/rt/bin/apt-ohos";
    if ((r == -2 || r == -1 || r == -13 || r == -22) && root_is_active(get_root()) &&
        !ao_ends_with(tr_path, s_tool1) && !ao_ends_with(tr_path, s_tool2) &&
        raw_svc4(48, -100, (long)(uintptr_t)tr_path, 1, 0) == 0 &&
        is_aarch64_elf(tr_path)) {
        if (run_apt_ohos_relocate(tr_path) == 0) {
            r = raw_svc3(221, (long)(uintptr_t)tr_path, (long)(uintptr_t)argv,
                         (long)(uintptr_t)exec_envp);
        }
    }
    return r;
}

static int ao_is_user_owned_vpath(const char *vpath) {
    if (!vpath || vpath[0] != '/') return 0;
    const char p_home[]  = "/home/harmonyos";
    const char p_stor[]  = "/storage";
    const char p_mnt[]   = "/mnt";
    const char p_med[]   = "/media";
    const char p_xdg[]   = "/run/apt-ohos-xdg";
    const char p_tmp[]   = "/tmp";
    const char p_vtmp[]  = "/var/tmp";
    const char p_lock[]  = "/run/lock";
    const char p_shm[]   = "/dev/shm";
    if (ao_match_pfx(vpath, p_home) || ao_match_pfx(vpath, p_stor) ||
        ao_match_pfx(vpath, p_mnt)  || ao_match_pfx(vpath, p_med)  ||
        ao_match_pfx(vpath, p_xdg))
        return 1;
    if (ao_match_pfx(vpath, p_tmp)  && vpath[4] == '/' && vpath[5] != '\0') return 1;
    if (ao_match_pfx(vpath, p_vtmp) && vpath[8] == '/' && vpath[9] != '\0') return 1;
    if (ao_match_pfx(vpath, p_lock) && vpath[9] == '/' && vpath[10] != '\0') return 1;
    if (ao_match_pfx(vpath, p_shm)  && vpath[8] == '/' && vpath[9] != '\0') return 1;
    return 0;
}

static long ao_readlink_fd(int fd, char *buf, size_t bufsz) {
    if (fd < 0 || bufsz < 2) return -1;
    char fdpath[40];
    const char pfx[] = "/proc/self/fd/";
    size_t pos = sizeof(pfx) - 1;
    ao_memcpy(fdpath, pfx, pos);
    char digits[16];
    int nd = 0;
    unsigned int v = (unsigned int)fd;
    do { digits[nd++] = (char)('0' + (v % 10U)); v /= 10U; } while (v > 0);
    while (nd > 0) fdpath[pos++] = digits[--nd];
    fdpath[pos] = '\0';
    long n = raw_svc4(78 /* readlinkat */, -100, (long)(uintptr_t)fdpath,
                      (long)(uintptr_t)buf, (long)(bufsz - 1));
    if (n > 0) buf[n] = '\0';
    return n;
}

static const char *ao_resolve_vpath(int dfd, const char *path, char *out, size_t outsz) {
    if (outsz < 4) return NULL;
    char absbuf[4096];
    const char *abs = NULL;
    if (path && path[0] == '/') {
        abs = path;
    } else {
        char base[4096];
        long bn = -1;
        if (dfd == -100) {
            bn = raw_svc3(17 /* getcwd */, (long)(uintptr_t)base, (long)sizeof(base), 0);
            if (bn > 0) bn -= 1;
        } else if (dfd >= 0) {
            bn = ao_readlink_fd(dfd, base, sizeof(base));
        }
        if (bn <= 0 || base[0] != '/') return NULL;
        base[bn] = '\0';
        if (!path || path[0] == '\0' || (path[0] == '.' && path[1] == '\0')) {
            ao_memcpy(absbuf, base, (size_t)bn + 1);
            abs = absbuf;
        } else if (path[0] == '.' && path[1] == '.' && (path[2] == '\0' || path[2] == '/')) {
            size_t bl = (size_t)bn;
            while (bl > 1 && base[bl - 1] == '/') bl--;
            while (bl > 1 && base[bl - 1] != '/') bl--;
            if (bl > 1) bl--;
            base[bl] = '\0';
            const char *rest = path + 2;
            size_t rsl = ao_strlen(rest);
            if (bl + rsl + 1 >= sizeof(absbuf)) return NULL;
            ao_memcpy(absbuf, base, bl);
            ao_memcpy(absbuf + bl, rest, rsl + 1);
            abs = absbuf;
        } else {
            size_t bl = (size_t)bn;
            while (bl > 1 && base[bl - 1] == '/') bl--;
            const char *rel = path;
            if (rel[0] == '.' && rel[1] == '/') rel += 2;
            size_t rl = ao_strlen(rel);
            if (bl + 1 + rl + 1 >= sizeof(absbuf)) return NULL;
            ao_memcpy(absbuf, base, bl);
            size_t pos = bl;
            if (pos == 0 || absbuf[pos - 1] != '/') absbuf[pos++] = '/';
            ao_memcpy(absbuf + pos, rel, rl + 1);
            abs = absbuf;
        }
    }
    const char *root = get_root();
    size_t rlen = ao_strlen(root);
    const char *v = abs;
    if (ao_match_pfx(abs, root)) {
        if (abs[rlen] == '\0') { out[0] = '/'; out[1] = '\0'; return out; }
        v = abs + rlen;
    }
    size_t vlen = ao_strlen(v);
    while (vlen > 1 && v[vlen - 1] == '/') vlen--;
    if (vlen + 1 > outsz) return NULL;
    ao_memcpy(out, v, vlen);
    out[vlen] = '\0';
    return out;
}

static void fix_stat_ids_at(int dfd, const char *path, uint32_t *uidp, uint32_t *gidp) {
    int fix_u = (uidp && *uidp >= 20000000U);
    int fix_g = (gidp && (*gidp >= 20000000U || *gidp == 1006U || *gidp == 1076U));
    if (!fix_u && !fix_g) return;
    if (!root_is_active(get_root())) return;
    char vbuf[4096];
    const char *vpath = ao_resolve_vpath(dfd, path, vbuf, sizeof(vbuf));
    uint32_t tu = g_euid, tg = g_egid;
    if (vpath) {
        int u = ao_is_user_owned_vpath(vpath);
        tu = u ? 1000U : 0U;
        tg = u ? 1000U : 0U;
    }
    if (fix_u) *uidp = tu;
    if (fix_g) *gidp = tg;
}

static int allow_chown_eperm(uint32_t owner, uint32_t group) {
    if (!root_is_active(get_root())) return 0;
    if (g_euid == 0) return 1;
    if ((owner == ~0U || owner == g_euid) && (group == ~0U || group == g_egid)) return 1;
    return 0;
}

static long blocked_syscall_return(long nr) {
    switch (nr) {
    case 39:  /* umount2 */
    case 40:  /* mount */
    case 41:  /* pivot_root */
    case 58:  /* vhangup */
    case 89:  /* acct */
    case 104: /* kexec_load */
    case 105: /* init_module */
    case 106: /* delete_module */
    case 112: /* clock_settime */
    case 142: /* reboot */
    case 161: /* sethostname */
    case 162: /* setdomainname */
    case 171: /* adjtimex */
    case 224: /* swapon */
    case 225: /* swapoff */
    case 266: /* clock_adjtime */
    case 273: /* finit_module */
        return -1; /* -EPERM */
    default:
        return -38; /* -ENOSYS */
    }
}

/* -------------------------------------------------------------------------- */
/* 4. Step 1: Global catchable SIGSYS fallback handler                        */
/* -------------------------------------------------------------------------- */

/* Verified AArch64 Linux/HongMeng ABI offsets:
 *   ucontext_t.uc_mcontext.regs = 184 (uint64_t regs[31])
 *   siginfo_t.si_syscall        = 24  (int32_t)
 */
#define UCTX_REGS_OFF    184
#define SIGINFO_SYS_OFF  24

#define K_SIGSYS         31
#define K_SA_SIGINFO     0x00000004UL
#define K_SA_RESTORER    0x04000000UL
#define K_SA_ONSTACK     0x08000000UL

struct k_sigaction {
    void (*sa_handler)(int);
    unsigned long sa_flags;
    void (*sa_restorer)(void);
    uint64_t sa_mask;
};

struct k_stack_t {
    void *ss_sp;
    int ss_flags;
    int _pad;
    size_t ss_size;
};

extern void ao_sig_restorer(void) __attribute__((visibility("hidden")));
__asm__(
    ".text\n"
    ".hidden ao_sig_restorer\n"
    ".align 2\n"
    "ao_sig_restorer:\n"
    "  mov x8, #139\n" /* __NR_rt_sigreturn */
    "  svc #0\n"
);

static inline void (*get_sig_restorer(void))(void) {
    void (*p)(void);
    __asm__("adrp %0, ao_sig_restorer\n"
            "add  %0, %0, :lo12:ao_sig_restorer"
            : "=r"(p));
    return p;
}

static void ao_sigsys_handler(int sig, void *si_raw, void *uctx_raw) {
    (void)sig;
    if (!uctx_raw) return;
    uint64_t *regs = (uint64_t *)((uint8_t *)uctx_raw + UCTX_REGS_OFF);
    long nr = (long)regs[8];
    if (nr <= 0 && si_raw)
        nr = (long)(*(int32_t *)((uint8_t *)si_raw + SIGINFO_SYS_OFF));

    if (nr == 151) { regs[0] = (uint64_t)g_euid; return; }
    if (nr == 152) { regs[0] = (uint64_t)g_egid; return; }
    if (nr == 452 && regs[3] == 0) {
        char fbuf[4096];
        const char *fp = translate_path((const char *)(uintptr_t)regs[1], fbuf, sizeof(fbuf));
        regs[0] = (uint64_t)raw_svc3(53 /* fchmodat */, (long)regs[0], (long)(uintptr_t)fp, (long)regs[2]);
        return;
    }
    regs[0] = (uint64_t)blocked_syscall_return(nr);
}

static void install_sigsys_shield(void) {
    /* Allocate 64 KiB alternate signal stack so SIGSYS is safe on tiny goroutine stacks */
    long alt = raw_svc6(222 /* mmap */, 0, 65536, 3 /* RW */,
                        0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
    if (alt > 0 || alt < -4095) {
        struct k_stack_t ss;
        ss.ss_sp = (void *)(uintptr_t)alt;
        ss.ss_flags = 0;
        ss._pad = 0;
        ss.ss_size = 65536;
        raw_svc3(132 /* sigaltstack */, (long)(uintptr_t)&ss, 0, 0);
    }

    struct k_sigaction sa;
    ao_memset(&sa, 0, sizeof(sa));
    sa.sa_handler = (void (*)(int))(uintptr_t)ao_sigsys_handler;
    sa.sa_flags = K_SA_SIGINFO | K_SA_ONSTACK | K_SA_RESTORER;
    sa.sa_restorer = get_sig_restorer();
    sa.sa_mask = 0;
    raw_svc4(134 /* rt_sigaction */, K_SIGSYS, (long)(uintptr_t)&sa, 0, 8);
}

/* -------------------------------------------------------------------------- */
/* 5. Lock-free 32 KiB scratch stack pool (Go 2 KiB stack & thread-safe!)     */
/* -------------------------------------------------------------------------- */

#define SCRATCH_SLOTS 128
#define SCRATCH_SIZE  32768

static uint8_t *g_scratch_pool = NULL;
static volatile int g_scratch_busy[SCRATCH_SLOTS];
static volatile long g_scratch_owner[SCRATCH_SLOTS];
static volatile int g_vfork_slots_held = 0;
static long g_main_pid = 0;

extern void ao_call_on_stack(void *new_sp, void (*fn)(uint64_t *), uint64_t *regs)
    __attribute__((visibility("hidden")));
__asm__(
    ".text\n"
    ".hidden ao_call_on_stack\n"
    ".align 2\n"
    "ao_call_on_stack:\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  mov x29, sp\n"
    "  mov sp, x0\n"
    "  mov x9, x1\n"
    "  mov x0, x2\n"
    "  blr x9\n"
    "  mov sp, x29\n"
    "  ldp x29, x30, [sp], #16\n"
    "  ret\n"
);

static void init_scratch_pool(void) {
    g_main_pid = raw_svc0(172 /* getpid */);
    long p = raw_svc6(222 /* mmap */, 0, (long)SCRATCH_SLOTS * SCRATCH_SIZE,
                      3 /* RW */, 0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
    if (p > 0 || p < -4095)
        g_scratch_pool = (uint8_t *)(uintptr_t)p;
}

/* Reclaim any scratch stack slot acquired by a CLONE_VM|CLONE_VFORK child that
 * subsequently succeeded in execve() (replacing its address space without
 * returning to run_on_scratch_stack). Called on the parent's return from clone. */
static __attribute__((noinline)) void reclaim_vfork_slot(long child_pid) {
    if (child_pid <= 0) return;
    if (__atomic_load_n(&g_vfork_slots_held, __ATOMIC_ACQUIRE) <= 0) return;
    for (int i = 0; i < SCRATCH_SLOTS; i++) {
        if (__atomic_load_n(&g_scratch_owner[i], __ATOMIC_ACQUIRE) == child_pid) {
            __atomic_store_n(&g_scratch_owner[i], 0, __ATOMIC_RELAXED);
            __atomic_fetch_sub(&g_vfork_slots_held, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&g_scratch_busy[i], 0, __ATOMIC_RELEASE);
        }
    }
}

static __attribute__((noinline)) void run_on_scratch_stack(void (*fn)(uint64_t *),
                                                           uint64_t *regs) {
    if (!g_scratch_pool) {
        fn(regs);
        return;
    }
    long my_pid = raw_svc0(172 /* getpid */);
    int is_vfork_child = (g_main_pid > 0 && my_pid != g_main_pid);
    int slot = -1;
    for (int spins = 0; spins < 1000000; spins++) {
        for (int i = 0; i < SCRATCH_SLOTS; i++) {
            if (!__atomic_exchange_n(&g_scratch_busy[i], 1, __ATOMIC_ACQUIRE)) {
                slot = i;
                break;
            }
        }
        if (slot >= 0) break;
        raw_svc0(124 /* sched_yield */);
    }
    if (slot < 0) {
        fn(regs);
        return;
    }
    if (is_vfork_child) {
        __atomic_store_n(&g_scratch_owner[slot], my_pid, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_vfork_slots_held, 1, __ATOMIC_RELEASE);
    }
    void *top = g_scratch_pool + (size_t)(slot + 1) * SCRATCH_SIZE - 16;
    ao_call_on_stack(top, fn, regs);
    if (is_vfork_child) {
        __atomic_store_n(&g_scratch_owner[slot], 0, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&g_vfork_slots_held, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_scratch_busy[slot], 0, __ATOMIC_RELEASE);
}

/* -------------------------------------------------------------------------- */
/* 6. Step 2: Full FHS path + identity + ABI syscall dispatcher               */
/* -------------------------------------------------------------------------- */

struct k_sockaddr_un {
    uint16_t sun_family;
    char sun_path[108];
};

static __attribute__((noinline)) void path_svc_dispatch(uint64_t *regs) {
    long nr = (long)regs[8];
    char b1[4096];
    char b2[4096];
    long r;

    switch (nr) {
    /* Single-path *at syscalls: path in regs[1] */
    case 56: /* openat (with signed-file O_TRUNC -EPERM unlink-and-retry) */ {
        const char *p = translate_path((const char *)(uintptr_t)regs[1], b1, sizeof(b1));
        r = raw_svc6(56, (long)regs[0], (long)(uintptr_t)p,
                     (long)regs[2], (long)regs[3], 0, 0);
        uint32_t smode = 0644;
        if ((r == -1 /* EPERM */ || r == -26 /* ETXTBSY */) && root_is_active(get_root()) &&
            ao_unlink_signed_for_trunc((int)regs[0], p, (int)regs[2], &smode)) {
            long new_flags = (long)regs[2] | 0100 /* O_CREAT */;
            long new_mode  = ((regs[2] & 0100) != 0) ? (long)regs[3] : (long)smode;
            r = raw_svc6(56, (long)regs[0], (long)(uintptr_t)p, new_flags, new_mode, 0, 0);
        }
        regs[0] = (uint64_t)r;
        return;
    }

    case 437: /* openat2 */
    case 48:  /* faccessat */
    case 439: /* faccessat2 */
    case 34:  /* mkdirat */
    case 33:  /* mknodat */
    case 35:  /* unlinkat */
    case 53:  /* fchmodat */
    case 88:  /* utimensat */
    case 281: /* execveat */ {
        const char *p = translate_path((const char *)(uintptr_t)regs[1], b1, sizeof(b1));
        regs[0] = (uint64_t)raw_svc6(nr, (long)regs[0], (long)(uintptr_t)p,
                                     (long)regs[2], (long)regs[3],
                                     (long)regs[4], (long)regs[5]);
        return;
    }

    case 452: /* fchmodat2 -> fallback to fchmodat when flags==0, else -ENOSYS */ {
        if (regs[3] == 0) {
            const char *p = translate_path((const char *)(uintptr_t)regs[1], b1, sizeof(b1));
            regs[0] = (uint64_t)raw_svc3(53, (long)regs[0], (long)(uintptr_t)p, (long)regs[2]);
        } else {
            regs[0] = (uint64_t)(-38L);
        }
        return;
    }

    case 54: /* fchownat */ {
        const char *p = translate_path((const char *)(uintptr_t)regs[1], b1, sizeof(b1));
        r = raw_svc6(54, (long)regs[0], (long)(uintptr_t)p,
                     (long)regs[2], (long)regs[3], (long)regs[4], 0);
        if (r == -1 && allow_chown_eperm((uint32_t)regs[2], (uint32_t)regs[3])) r = 0;
        regs[0] = (uint64_t)r;
        return;
    }

    case 79: /* newfstatat */ {
        const char *p = translate_path((const char *)(uintptr_t)regs[1], b1, sizeof(b1));
        r = raw_svc4(79, (long)regs[0], (long)(uintptr_t)p, (long)regs[2], (long)regs[3]);
        if (r == 0 && regs[2] != 0) {
            uint8_t *st = (uint8_t *)(uintptr_t)regs[2];
            uint32_t ogid = *(uint32_t *)(st + 28);
            fix_stat_mode(p, ogid, (uint32_t *)(st + 16));
            fix_stat_ids_at((int)regs[0], p, (uint32_t *)(st + 24), (uint32_t *)(st + 28));
        }
        regs[0] = (uint64_t)r;
        return;
    }

    case 80: /* fstat */ {
        r = raw_svc3(80, (long)regs[0], (long)regs[1], 0);
        if (r == 0 && regs[1] != 0) {
            uint8_t *st = (uint8_t *)(uintptr_t)regs[1];
            uint32_t ogid = *(uint32_t *)(st + 28);
            fix_fstat_mode((int)regs[0], ogid, (uint32_t *)(st + 16));
            fix_stat_ids_at((int)regs[0], "", (uint32_t *)(st + 24), (uint32_t *)(st + 28));
        }
        regs[0] = (uint64_t)r;
        return;
    }

    case 291: /* statx */ {
        const char *p = translate_path((const char *)(uintptr_t)regs[1], b1, sizeof(b1));
        r = raw_svc6(291, (long)regs[0], (long)(uintptr_t)p,
                     (long)regs[2], (long)regs[3], (long)regs[4], 0);
        if (r == 0 && regs[4] != 0) {
            uint8_t *stx = (uint8_t *)(uintptr_t)regs[4];
            uint32_t ogid = *(uint32_t *)(stx + 24);
            fix_stat_mode_u16(p, ogid, (uint16_t *)(stx + 28));
            fix_stat_ids_at((int)regs[0], p, (uint32_t *)(stx + 20), (uint32_t *)(stx + 24));
        }
        regs[0] = (uint64_t)r;
        return;
    }

    case 78: /* readlinkat */ {
        const char *orig = (const char *)(uintptr_t)regs[1];
        const char *p = translate_path(orig, b1, sizeof(b1));
        r = raw_svc4(78, (long)regs[0], (long)(uintptr_t)p, (long)regs[2], (long)regs[3]);
        r = untranslate_link(orig, (char *)(uintptr_t)regs[2], r);
        regs[0] = (uint64_t)r;
        return;
    }

    /* Dual-path *at syscalls: paths in regs[1] and regs[3] */
    case 38:  /* renameat */
    case 276: /* renameat2 */
    case 37:  /* linkat */ {
        const char *p1 = translate_path((const char *)(uintptr_t)regs[1], b1, sizeof(b1));
        const char *p2 = translate_path((const char *)(uintptr_t)regs[3], b2, sizeof(b2));
        regs[0] = (uint64_t)raw_svc6(nr, (long)regs[0], (long)(uintptr_t)p1,
                                     (long)regs[2], (long)(uintptr_t)p2,
                                     (long)regs[4], (long)regs[5]);
        return;
    }

    case 36: /* symlinkat: target in regs[0], linkpath in regs[2] */ {
        const char *p1 = translate_path((const char *)(uintptr_t)regs[0], b1, sizeof(b1));
        const char *p2 = translate_path((const char *)(uintptr_t)regs[2], b2, sizeof(b2));
        regs[0] = (uint64_t)raw_svc3(36, (long)(uintptr_t)p1, (long)regs[1], (long)(uintptr_t)p2);
        return;
    }

    case 221: /* execve (with shebang + auto-relocate!) */ {
        regs[0] = (uint64_t)smart_execve((const char *)(uintptr_t)regs[0],
                                         (char *const *)(uintptr_t)regs[1],
                                         (char *const *)(uintptr_t)regs[2]);
        return;
    }

    /* Single-path syscalls with path in regs[0] */
    case 49:  /* chdir */
    case 45:  /* truncate */
    case 43:  /* statfs */
    case 8:   /* getxattr */
    case 9:   /* lgetxattr */
    case 11:  /* listxattr */
    case 12:  /* llistxattr */
    case 14:  /* removexattr */
    case 15:  /* lremovexattr */ {
        const char *p = translate_path((const char *)(uintptr_t)regs[0], b1, sizeof(b1));
        regs[0] = (uint64_t)raw_svc6(nr, (long)(uintptr_t)p, (long)regs[1],
                                     (long)regs[2], (long)regs[3],
                                     (long)regs[4], (long)regs[5]);
        return;
    }

    case 5: /* setxattr */
    case 6: /* lsetxattr */ {
        const char *p = translate_path((const char *)(uintptr_t)regs[0], b1, sizeof(b1));
        r = raw_svc6(nr, (long)(uintptr_t)p, (long)regs[1], (long)regs[2],
                     (long)regs[3], (long)regs[4], 0);
        if (r == -1 && root_is_active(get_root())) r = -95; /* -EOPNOTSUPP */
        regs[0] = (uint64_t)r;
        return;
    }

    case 17: /* getcwd */ {
        r = raw_svc3(17, (long)regs[0], (long)regs[1], 0);
        if (r > 0 && regs[0] != 0) {
            const char *root = get_root();
            if (root_is_active(root)) {
                char *out = (char *)(uintptr_t)regs[0];
                size_t rlen = ao_strlen(root);
                if (ao_strcmp(out, root) == 0) {
                    if (regs[1] >= 2) {
                        out[0] = '/';
                        out[1] = '\0';
                        r = 2;
                    }
                } else if (ao_strncmp(out, root, rlen) == 0 && out[rlen] == '/' &&
                           is_mapped(out + rlen)) {
                    size_t rem = ao_strlen(out + rlen);
                    for (size_t i = 0; i <= rem; i++) out[i] = out[rlen + i];
                    r = (long)(rem + 1);
                }
            }
        }
        regs[0] = (uint64_t)r;
        return;
    }

    case 200: /* bind */
    case 203: /* connect */ {
        long addr_ptr = (long)regs[1];
        long addr_len = (long)regs[2];
        struct k_sockaddr_un un_copy;
        if (addr_ptr != 0 && addr_len > 2) {
            const struct k_sockaddr_un *orig = (const struct k_sockaddr_un *)(uintptr_t)addr_ptr;
            if (orig->sun_family == 1 /* AF_UNIX */ && orig->sun_path[0] == '/') {
                size_t maxp = (size_t)(addr_len - 2);
                if (maxp >= sizeof(un_copy.sun_path)) maxp = sizeof(un_copy.sun_path) - 1;
                char pbuf[108];
                ao_memcpy(pbuf, orig->sun_path, maxp);
                pbuf[maxp] = '\0';
                const char *tr = translate_path(pbuf, b1, sizeof(b1));
                size_t trlen = ao_strlen(tr);
                if (tr != pbuf && trlen < sizeof(un_copy.sun_path)) {
                    un_copy.sun_family = 1;
                    ao_memcpy(un_copy.sun_path, tr, trlen + 1);
                    addr_ptr = (long)(uintptr_t)&un_copy;
                    addr_len = (long)(2 + trlen + 1);
                }
            }
        }
        regs[0] = (uint64_t)raw_svc3(nr, (long)regs[0], addr_ptr, addr_len);
        return;
    }

    default:
        regs[0] = (uint64_t)raw_svc6(nr, (long)regs[0], (long)regs[1],
                                     (long)regs[2], (long)regs[3],
                                     (long)regs[4], (long)regs[5]);
        return;
    }
}

static void static_svc_dispatch(uint64_t *regs) {
    long nr = (long)regs[8];

    switch (nr) {
    case 221: /* execve fast-path: skip scratch stack for already-relocated non-shebang ELFs */ {
        const char *orig = (const char *)(uintptr_t)regs[0];
        const char *root = get_root();
        if (orig && (!root_is_active(root) || orig[0] != '/' ||
                     ao_match_pfx(orig, root) || is_passthrough(orig) || !is_mapped(orig))) {
            uint8_t mag[4] = {0, 0, 0, 0};
            long fd = raw_svc4(56, -100, (long)(uintptr_t)orig, 0x80000, 0);
            if (fd >= 0) {
                raw_svc3(63, fd, (long)(uintptr_t)mag, 4);
                raw_svc3(57, fd, 0, 0);
            }
            if (mag[0] == 0x7f && mag[1] == 'E' && mag[2] == 'L' && mag[3] == 'F') {
                long r = raw_svc3(221, (long)(uintptr_t)orig, (long)regs[1], (long)regs[2]);
                if (r != -2 && r != -1 && r != -13 && r != -22) {
                    regs[0] = (uint64_t)r;
                    return;
                }
            }
        }
        run_on_scratch_stack(path_svc_dispatch, regs);
        return;
    }

    /* Path-translating syscalls -> switch to 32 KiB scratch stack */
    case 5:   case 6:   case 8:   case 9:   case 11:  case 12:
    case 14:  case 15:  case 17:  case 33:  case 34:  case 35:
    case 36:  case 37:  case 38:  case 43:  case 45:  case 48:
    case 49:  case 53:  case 54:  case 56:  case 78:  case 79:
    case 80:  case 88:  case 200: case 203: case 276:
    case 281: case 291: case 437: case 439: case 452:
        run_on_scratch_stack(path_svc_dispatch, regs);
        return;

    /* Fast in-place virtualizations (zero large buffers on caller's stack!) */
    case 51: /* chroot */
        if (root_is_active(get_root())) {
            if (g_euid != 0) { regs[0] = (uint64_t)(-1L); return; }
            regs[0] = (regs[0] == 0) ? (uint64_t)(-14L) : 0;
            return;
        }
        break;

    case 55: /* fchown */ {
        long r = raw_svc3(55, (long)regs[0], (long)regs[1], (long)regs[2]);
        if (r == -1 && allow_chown_eperm((uint32_t)regs[1], (uint32_t)regs[2])) r = 0;
        regs[0] = (uint64_t)r;
        return;
    }

    case 160: /* uname */ {
        long r = raw_svc3(160, (long)regs[0], 0, 0);
        if (r == 0 && regs[0] != 0 && root_is_active(get_root())) {
            char *u = (char *)(uintptr_t)regs[0];
            const char sysn[] = "Linux";
            const char rel[]  = "6.8.0-45-generic";
            ao_memcpy(u + 0, sysn, sizeof(sysn));
            ao_memcpy(u + 130, rel, sizeof(rel));
        }
        regs[0] = (uint64_t)r;
        return;
    }

    case 198: /* socket: normalize NETLINK_AUDIT (9) EACCES -> EPROTONOSUPPORT */
        if (regs[0] == 16 && regs[2] == 9 && root_is_active(get_root())) {
            regs[0] = (uint64_t)(-93L);
            return;
        }
        break;

    /* Virtualized root UID/GID */
    case 174: /* getuid */  if (root_is_active(get_root())) { regs[0] = g_ruid; return; } break;
    case 175: /* geteuid */ if (root_is_active(get_root())) { regs[0] = g_euid; return; } break;
    case 176: /* getgid */  if (root_is_active(get_root())) { regs[0] = g_rgid; return; } break;
    case 177: /* getegid */ if (root_is_active(get_root())) { regs[0] = g_egid; return; } break;
    case 151: /* setfsuid */ regs[0] = g_euid; return;
    case 152: /* setfsgid */ regs[0] = g_egid; return;
    case 146: /* setuid */
        if (root_is_active(get_root())) {
            uint32_t u = (uint32_t)regs[0];
            if (g_euid == 0) { g_ruid = g_euid = g_suid = u; regs[0] = 0; return; }
            if (u == g_ruid || u == g_euid || u == g_suid) { g_euid = u; regs[0] = 0; return; }
            regs[0] = (uint64_t)(-1L); return;
        }
        break;
    case 144: /* setgid */
        if (root_is_active(get_root())) {
            uint32_t g = (uint32_t)regs[0];
            if (g_euid == 0) { g_rgid = g_egid = g_sgid = g; regs[0] = 0; return; }
            if (g == g_rgid || g == g_egid || g == g_sgid) { g_egid = g; regs[0] = 0; return; }
            regs[0] = (uint64_t)(-1L); return;
        }
        break;
    case 145: /* setreuid */
        if (root_is_active(get_root())) {
            uint32_t ru = (uint32_t)regs[0], eu = (uint32_t)regs[1];
            if (g_euid != 0) {
                if (ru != ~0U && ru != g_ruid && ru != g_euid) { regs[0] = (uint64_t)(-1L); return; }
                if (eu != ~0U && eu != g_ruid && eu != g_euid && eu != g_suid) { regs[0] = (uint64_t)(-1L); return; }
            }
            if (ru != ~0U) g_ruid = ru;
            if (eu != ~0U) g_euid = eu;
            regs[0] = 0; return;
        }
        break;
    case 143: /* setregid */
        if (root_is_active(get_root())) {
            uint32_t rg = (uint32_t)regs[0], eg = (uint32_t)regs[1];
            if (g_euid != 0) {
                if (rg != ~0U && rg != g_rgid && rg != g_egid) { regs[0] = (uint64_t)(-1L); return; }
                if (eg != ~0U && eg != g_rgid && eg != g_egid && eg != g_sgid) { regs[0] = (uint64_t)(-1L); return; }
            }
            if (rg != ~0U) g_rgid = rg;
            if (eg != ~0U) g_egid = eg;
            regs[0] = 0; return;
        }
        break;
    case 147: /* setresuid */
        if (root_is_active(get_root())) {
            uint32_t ru = (uint32_t)regs[0], eu = (uint32_t)regs[1], su = (uint32_t)regs[2];
            if (g_euid != 0) {
                if (ru != ~0U && ru != g_ruid && ru != g_euid && ru != g_suid) { regs[0] = (uint64_t)(-1L); return; }
                if (eu != ~0U && eu != g_ruid && eu != g_euid && eu != g_suid) { regs[0] = (uint64_t)(-1L); return; }
                if (su != ~0U && su != g_ruid && su != g_euid && su != g_suid) { regs[0] = (uint64_t)(-1L); return; }
            }
            if (ru != ~0U) g_ruid = ru;
            if (eu != ~0U) g_euid = eu;
            if (su != ~0U) g_suid = su;
            regs[0] = 0; return;
        }
        break;
    case 149: /* setresgid */
        if (root_is_active(get_root())) {
            uint32_t rg = (uint32_t)regs[0], eg = (uint32_t)regs[1], sg = (uint32_t)regs[2];
            if (g_euid != 0) {
                if (rg != ~0U && rg != g_rgid && rg != g_egid && rg != g_sgid) { regs[0] = (uint64_t)(-1L); return; }
                if (eg != ~0U && eg != g_rgid && eg != g_egid && eg != g_sgid) { regs[0] = (uint64_t)(-1L); return; }
                if (sg != ~0U && sg != g_rgid && sg != g_egid && sg != g_sgid) { regs[0] = (uint64_t)(-1L); return; }
            }
            if (rg != ~0U) g_rgid = rg;
            if (eg != ~0U) g_egid = eg;
            if (sg != ~0U) g_sgid = sg;
            regs[0] = 0; return;
        }
        break;
    case 148: /* getresuid */
        if (root_is_active(get_root())) {
            if (regs[0]) *(uint32_t *)(uintptr_t)regs[0] = g_ruid;
            if (regs[1]) *(uint32_t *)(uintptr_t)regs[1] = g_euid;
            if (regs[2]) *(uint32_t *)(uintptr_t)regs[2] = g_suid;
            regs[0] = 0; return;
        }
        break;
    case 150: /* getresgid */
        if (root_is_active(get_root())) {
            if (regs[0]) *(uint32_t *)(uintptr_t)regs[0] = g_rgid;
            if (regs[1]) *(uint32_t *)(uintptr_t)regs[1] = g_egid;
            if (regs[2]) *(uint32_t *)(uintptr_t)regs[2] = g_sgid;
            regs[0] = 0; return;
        }
        break;
    case 158: /* getgroups */
        if (root_is_active(get_root())) {
            int sz = (int)regs[0];
            if (sz == 0) { regs[0] = (uint64_t)g_ngroups; return; }
            if (sz < g_ngroups) { regs[0] = (uint64_t)(-22L); return; }
            uint32_t *list = (uint32_t *)(uintptr_t)regs[1];
            for (int i = 0; i < g_ngroups; i++) list[i] = g_groups[i];
            regs[0] = (uint64_t)g_ngroups; return;
        }
        break;
    case 159: /* setgroups */
        if (root_is_active(get_root())) {
            int n = (int)regs[0];
            if (n < 0) n = 0;
            if (n > 64) n = 64;
            const uint32_t *list = (const uint32_t *)(uintptr_t)regs[1];
            for (int i = 0; i < n; i++) g_groups[i] = list[i];
            g_ngroups = n;
            regs[0] = 0; return;
        }
        break;

    /* SIGSYS-blocked syscalls intercepted directly without kernel signal roundtrip */
    case 39:  case 40:  case 41:  case 58:  case 89:  case 97:
    case 104: case 105: case 106: case 112: case 142: case 161:
    case 162: case 171: case 180: case 181: case 182: case 183:
    case 184: case 185: case 186: case 187: case 188: case 189:
    case 190: case 191: case 192: case 193: case 194: case 195:
    case 196: case 197: case 224: case 225: case 238: case 262:
    case 263: case 264: case 265: case 266: case 268: case 273:
    case 288: case 289: case 290: case 293: case 425: case 426:
    case 427: case 428: case 429: case 430: case 431: case 432:
    case 433: case 435: case 436: case 441: case 442: case 444:
    case 445: case 446: case 447: case 448:
        regs[0] = (uint64_t)blocked_syscall_return(nr);
        return;

    default:
        break;
    }

    regs[0] = (uint64_t)raw_svc6(nr, (long)regs[0], (long)regs[1],
                                 (long)regs[2], (long)regs[3],
                                 (long)regs[4], (long)regs[5]);
}

/* -------------------------------------------------------------------------- */
/* 7. AArch64 instruction encoder, icache flush, & svc #0 trampoline rewriter */
/* -------------------------------------------------------------------------- */

#define INSN_SVC0       0xd4000001U
#define INSN_MOV_X8_139 0xd2801168U
#define INSN_MOV_W8_139 0x52801168U

static inline uint32_t enc_b(uint64_t pc, uint64_t target) {
    int64_t delta = (int64_t)(target - pc);
    return 0x14000000U | ((uint32_t)(delta >> 2) & 0x03ffffffU);
}

static inline uint32_t enc_bl(uint64_t pc, uint64_t target) {
    int64_t delta = (int64_t)(target - pc);
    return 0x94000000U | ((uint32_t)(delta >> 2) & 0x03ffffffU);
}

static inline uint32_t enc_cmp_x8_imm(uint32_t imm12) {
    return 0xf100011fU | ((imm12 & 0xfffU) << 10);
}

static inline uint32_t enc_beq(int64_t delta_bytes) {
    return 0x54000000U | (((uint32_t)(delta_bytes >> 2) & 0x7ffffU) << 5);
}

static inline uint32_t enc_stp_sp(uint32_t rt, uint32_t rt2, uint32_t off) {
    return 0xa90003e0U | (((off / 8U) & 0x7fU) << 15) | (rt2 << 10) | rt;
}

static inline uint32_t enc_ldp_sp(uint32_t rt, uint32_t rt2, uint32_t off) {
    return 0xa94003e0U | (((off / 8U) & 0x7fU) << 15) | (rt2 << 10) | rt;
}

static inline uint32_t enc_ldr_x16_lit(int64_t delta_bytes) {
    return 0x58000010U | (((uint32_t)(delta_bytes >> 2) & 0x7ffffU) << 5);
}

static inline int branch_in_range(uint64_t from, uint64_t to) {
    int64_t d = (int64_t)(to - from);
    return d >= -(1LL << 27) + 4096 && d < (1LL << 27) - 4096;
}

static void flush_icache(uint64_t start, uint64_t end) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t dline = 4ULL << ((ctr >> 16) & 0xf);
    uint64_t iline = 4ULL << (ctr & 0xf);
    for (uint64_t p = start & ~(dline - 1); p < end; p += dline)
        __asm__ volatile("dc cvau, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uint64_t p = start & ~(iline - 1); p < end; p += iline)
        __asm__ volatile("ic ivau, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb ish; isb" ::: "memory");
}

static void emit_tramp_common(uint8_t *tramp_base) {
    uint32_t *w = (uint32_t *)tramp_base;
    int k = 0;
    w[k++] = 0xd102c3ffU;              /* sub sp, sp, #176 */
    w[k++] = enc_stp_sp(0, 1, 0);
    w[k++] = enc_stp_sp(2, 3, 16);
    w[k++] = enc_stp_sp(4, 5, 32);
    w[k++] = enc_stp_sp(6, 7, 48);
    w[k++] = enc_stp_sp(8, 9, 64);
    w[k++] = enc_stp_sp(10, 11, 80);
    w[k++] = enc_stp_sp(12, 13, 96);
    w[k++] = enc_stp_sp(14, 15, 112);
    w[k++] = enc_stp_sp(16, 17, 128);
    w[k++] = enc_stp_sp(18, 30, 144);
    w[k++] = 0x910003e0U;              /* mov x0, sp */
    w[k++] = enc_ldr_x16_lit(104 - 48);/* ldr x16, [pc, #56] -> tramp_base + 104 */
    w[k++] = 0xd63f0200U;              /* blr x16 */
    w[k++] = enc_ldp_sp(18, 30, 144);
    w[k++] = enc_ldp_sp(16, 17, 128);
    w[k++] = enc_ldp_sp(14, 15, 112);
    w[k++] = enc_ldp_sp(12, 13, 96);
    w[k++] = enc_ldp_sp(10, 11, 80);
    w[k++] = enc_ldp_sp(8, 9, 64);
    w[k++] = enc_ldp_sp(6, 7, 48);
    w[k++] = enc_ldp_sp(4, 5, 32);
    w[k++] = enc_ldp_sp(2, 3, 16);
    w[k++] = enc_ldp_sp(0, 1, 0);
    w[k++] = 0x9102c3ffU;              /* add sp, sp, #176 */
    w[k++] = 0xd65f03c0U;              /* ret */
    /* k == 26 => byte offset 104 */
    uint64_t fn_addr = (uint64_t)(uintptr_t)static_svc_dispatch;
    ao_memcpy(tramp_base + 104, &fn_addr, sizeof(fn_addr));

    /* Post-SYS_clone trampoline at tramp_base + 128 (entered ONLY when parent x0 > 0):
     * preserves caller registers and calls reclaim_vfork_slot(x0). */
    uint32_t *c = (uint32_t *)(tramp_base + 128);
    int ck = 0;
    c[ck++] = 0xd102c3ffU;             /* sub sp, sp, #176 */
    c[ck++] = enc_stp_sp(0, 1, 0);
    c[ck++] = enc_stp_sp(2, 3, 16);
    c[ck++] = enc_stp_sp(4, 5, 32);
    c[ck++] = enc_stp_sp(6, 7, 48);
    c[ck++] = enc_stp_sp(8, 9, 64);
    c[ck++] = enc_stp_sp(10, 11, 80);
    c[ck++] = enc_stp_sp(12, 13, 96);
    c[ck++] = enc_stp_sp(14, 15, 112);
    c[ck++] = enc_stp_sp(16, 17, 128);
    c[ck++] = enc_stp_sp(18, 30, 144);
    c[ck++] = enc_ldr_x16_lit(112 - 44); /* ldr x16, [pc, #68] -> tramp_base + 240 */
    c[ck++] = 0xd63f0200U;             /* blr x16 (reclaim_vfork_slot(x0)) */
    c[ck++] = enc_ldp_sp(18, 30, 144);
    c[ck++] = enc_ldp_sp(16, 17, 128);
    c[ck++] = enc_ldp_sp(14, 15, 112);
    c[ck++] = enc_ldp_sp(12, 13, 96);
    c[ck++] = enc_ldp_sp(10, 11, 80);
    c[ck++] = enc_ldp_sp(8, 9, 64);
    c[ck++] = enc_ldp_sp(6, 7, 48);
    c[ck++] = enc_ldp_sp(4, 5, 32);
    c[ck++] = enc_ldp_sp(2, 3, 16);
    c[ck++] = enc_ldp_sp(0, 1, 0);
    c[ck++] = 0x9102c3ffU;             /* add sp, sp, #176 */
    c[ck++] = 0xd65f03c0U;             /* ret */
    uint64_t reclaim_addr = (uint64_t)(uintptr_t)reclaim_vfork_slot;
    ao_memcpy(tramp_base + 240, &reclaim_addr, sizeof(reclaim_addr));
}

/* Emit 80-byte (20-insn) per-site stub at `stub_addr` for `svc #0` at `orig_pc`.
 * Skips a 128-byte red-zone below caller's sp (`sub sp, sp, #144`) so Go's
 * runtime.clone child-stack storage at [sp, #-8..-32] is never clobbered!
 * SYS_clone (220) runs raw on caller's stack and reclaims any leaked vfork scratch slot
 * in the parent when x0 > 0 (zero stack touched in child when x0 == 0). */
static void emit_site_stub(uint64_t tramp_base, uint64_t stub_addr, uint64_t orig_pc) {
    uint32_t *w = (uint32_t *)(uintptr_t)stub_addr;
    w[0]  = enc_cmp_x8_imm(220);                    /* cmp x8, #220 (SYS_clone) */
    w[1]  = enc_beq(40);                            /* b.eq +40 (.Lclone at w[11]) */
    w[2]  = enc_cmp_x8_imm(139);                    /* cmp x8, #139 (SYS_rt_sigreturn) */
    w[3]  = enc_beq(28);                            /* b.eq +28 (.Lraw at w[10]) */
    w[4]  = 0xd10243ffU;                            /* sub sp, sp, #144 */
    w[5]  = enc_stp_sp(29, 30, 0);                  /* stp x29, x30, [sp, #0] */
    w[6]  = enc_bl(stub_addr + 24, tramp_base);     /* bl tramp_common */
    w[7]  = enc_ldp_sp(29, 30, 0);                  /* ldp x29, x30, [sp, #0] */
    w[8]  = 0x910243ffU;                            /* add sp, sp, #144 */
    w[9]  = enc_b(stub_addr + 36, orig_pc + 4);     /* b orig_pc + 4 */
    w[10] = INSN_SVC0;                              /* .Lraw (rt_sigreturn): svc #0 */
    w[11] = INSN_SVC0;                              /* .Lclone: svc #0 */
    w[12] = 0xb40000e0U;                            /* cbz x0, +28 (w[19] -> child returns untouched) */
    w[13] = 0xb7f800c0U;                            /* tbnz x0, #63, +24 (w[19] -> err < 0) */
    w[14] = 0xd10243ffU;                            /* sub sp, sp, #144 */
    w[15] = enc_stp_sp(29, 30, 0);                  /* stp x29, x30, [sp, #0] */
    w[16] = enc_bl(stub_addr + 64, tramp_base + 128); /* bl tramp_clone_reclaim */
    w[17] = enc_ldp_sp(29, 30, 0);                  /* ldp x29, x30, [sp, #0] */
    w[18] = 0x910243ffU;                            /* add sp, sp, #144 */
    w[19] = enc_b(stub_addr + 76, orig_pc + 4);     /* b orig_pc + 4 */
}

/* Minimal ELF64 structs */
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} Elf64_Shdr;

#define PT_LOAD        1
#define PT_PHDR        6
#define PF_X           1
#define PF_W           2
#define SHF_EXECINSTR  4

typedef struct {
    uint64_t start;
    uint64_t end;
} addr_range_t;

#define MAX_EXEC_RANGES 64

static int load_exec_section_ranges(uint64_t slide, addr_range_t *out, int max_out) {
    const char exe_path[] = "/proc/self/exe";
    long fd = raw_svc4(56 /* openat */, -100 /* AT_FDCWD */,
                       (long)(uintptr_t)exe_path, 0 /* O_RDONLY */, 0);
    if (fd < 0) return 0;

    Elf64_Ehdr eh;
    long n = raw_svc4(67 /* pread64 */, fd, (long)(uintptr_t)&eh, sizeof(eh), 0);
    if (n != (long)sizeof(eh) || eh.e_shoff == 0 || eh.e_shnum == 0 ||
        eh.e_shentsize < sizeof(Elf64_Shdr) || eh.e_shnum > 2048) {
        raw_svc3(57 /* close */, fd, 0, 0);
        return 0;
    }

    int cnt = 0;
    for (uint16_t i = 0; i < eh.e_shnum && cnt < max_out; i++) {
        Elf64_Shdr sh;
        long off = (long)(eh.e_shoff + (uint64_t)i * eh.e_shentsize);
        if (raw_svc4(67, fd, (long)(uintptr_t)&sh, sizeof(sh), off) != (long)sizeof(sh))
            break;
        if ((sh.sh_flags & SHF_EXECINSTR) && sh.sh_size >= 4 && sh.sh_addr != 0) {
            out[cnt].start = (sh.sh_addr + slide + 3ULL) & ~3ULL;
            out[cnt].end   = (sh.sh_addr + slide + sh.sh_size) & ~3ULL;
            if (out[cnt].end > out[cnt].start) cnt++;
        }
    }
    raw_svc3(57 /* close */, fd, 0, 0);
    return cnt;
}

static int is_patchable_svc(const uint32_t *insns, size_t idx) {
    if (insns[idx] != INSN_SVC0) return 0;
    /* Never rewrite inline rt_sigreturn trampolines (`mov x8, #139; svc #0`) */
    if (idx > 0 && (insns[idx - 1] == INSN_MOV_X8_139 || insns[idx - 1] == INSN_MOV_W8_139))
        return 0;
    return 1;
}

static uint64_t alloc_near_trampoline(uint64_t min_code, uint64_t max_code,
                                      uint64_t max_load_end, size_t tramp_sz) {
    /* Try MAP_FIXED_NOREPLACE (0x100000) scanning upward from max_load_end,
     * then downward below min_code, keeping within ±120 MiB of all code. */
    uint64_t start_up = (max_load_end + 0xffffULL) & ~0xffffULL;
    for (uint64_t step = 0; step < 1536; step++) {
        uint64_t cand = start_up + step * 0x10000ULL;
        if (!branch_in_range(min_code, cand + tramp_sz)) break;
        long m = raw_svc6(222 /* mmap */, (long)cand, (long)tramp_sz,
                          3 /* RW */, 0x100022 /* MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE */,
                          -1, 0);
        if (m == (long)cand) return cand;
    }

    if (min_code > tramp_sz + 0x20000ULL) {
        uint64_t start_dn = ((min_code - tramp_sz) & ~0xffffULL);
        for (uint64_t step = 0; step < 1536 && start_dn >= step * 0x10000ULL + 0x10000ULL; step++) {
            uint64_t cand = start_dn - step * 0x10000ULL;
            if (!branch_in_range(max_code, cand)) break;
            long m = raw_svc6(222, (long)cand, (long)tramp_sz, 3, 0x100022, -1, 0);
            if (m == (long)cand) return cand;
        }
    }
    return 0;
}

static void rewrite_static_binary(const Elf64_Phdr *phdrs, uint64_t phnum,
                                  uint64_t at_phdr, uint64_t page_sz) {
    if (!phdrs || phnum == 0) return;
    if (page_sz == 0) page_sz = 4096;

    /* Compute ASLR slide (0 for ET_EXEC; non-zero for ET_DYN static-PIE) */
    uint64_t slide = 0;
    int found_slide = 0;
    for (uint64_t i = 0; i < phnum; i++) {
        if (phdrs[i].p_type == PT_PHDR) {
            slide = at_phdr - phdrs[i].p_vaddr;
            found_slide = 1;
            break;
        }
    }
    if (!found_slide) {
        /* Fallback: compute slide from first PT_LOAD containing e_phoff */
        for (uint64_t i = 0; i < phnum; i++) {
            if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_offset == 0) {
                if (at_phdr >= phdrs[i].p_vaddr && at_phdr < phdrs[i].p_vaddr + phdrs[i].p_filesz)
                    slide = 0;
                break;
            }
        }
    }

    /* Collect executable section ranges from /proc/self/exe so we never scan .rodata */
    addr_range_t ranges[MAX_EXEC_RANGES];
    int nranges = load_exec_section_ranges(slide, ranges, MAX_EXEC_RANGES);

    uint64_t min_code = ~0ULL, max_code = 0, max_load_end = 0;
    for (uint64_t i = 0; i < phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        uint64_t lend = (phdrs[i].p_vaddr + slide + phdrs[i].p_memsz + page_sz - 1) & ~(page_sz - 1);
        if (lend > max_load_end) max_load_end = lend;
        if (nranges == 0 && (phdrs[i].p_flags & PF_X)) {
            if (nranges < MAX_EXEC_RANGES) {
                ranges[nranges].start = (phdrs[i].p_vaddr + slide + 3ULL) & ~3ULL;
                ranges[nranges].end   = (phdrs[i].p_vaddr + slide + phdrs[i].p_filesz) & ~3ULL;
                if (ranges[nranges].end > ranges[nranges].start) nranges++;
            }
        }
    }
    if (nranges == 0) return;

    /* Count svc #0 sites across executable ranges */
    size_t total_svcs = 0;
    for (int r = 0; r < nranges; r++) {
        if (ranges[r].start < min_code) min_code = ranges[r].start;
        if (ranges[r].end   > max_code) max_code = ranges[r].end;
        const uint32_t *insns = (const uint32_t *)(uintptr_t)ranges[r].start;
        size_t ninsns = (size_t)((ranges[r].end - ranges[r].start) / 4);
        for (size_t j = 0; j < ninsns; j++) {
            if (is_patchable_svc(insns, j)) total_svcs++;
        }
    }
    if (total_svcs == 0) return;

    size_t tramp_sz = (256 + total_svcs * 80 + page_sz - 1) & ~(page_sz - 1);
    uint64_t tramp_base = alloc_near_trampoline(min_code, max_code, max_load_end, tramp_sz);
    if (!tramp_base) return;

    emit_tramp_common((uint8_t *)(uintptr_t)tramp_base);

    /* Remap each PF_X PT_LOAD segment containing patchable svc #0 sites into
     * anonymous MAP_FIXED memory, rewrite svc #0 -> b stub_i, flush icache, RX. */
    size_t stub_idx = 0;
    for (uint64_t i = 0; i < phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD || !(phdrs[i].p_flags & PF_X)) continue;
        uint64_t seg_start = (phdrs[i].p_vaddr + slide) & ~(page_sz - 1);
        uint64_t seg_end   = (phdrs[i].p_vaddr + slide + phdrs[i].p_memsz + page_sz - 1) & ~(page_sz - 1);
        uint64_t seg_len   = seg_end - seg_start;
        if (seg_len == 0) continue;

        /* Check if any executable range overlaps this segment and has svc #0 */
        int has_svc = 0;
        for (int r = 0; r < nranges && !has_svc; r++) {
            uint64_t rs = ranges[r].start > seg_start ? ranges[r].start : seg_start;
            uint64_t re = ranges[r].end   < seg_end   ? ranges[r].end   : seg_end;
            if (re <= rs) continue;
            const uint32_t *insns = (const uint32_t *)(uintptr_t)rs;
            size_t ninsns = (size_t)((re - rs) / 4);
            for (size_t j = 0; j < ninsns; j++) {
                if (is_patchable_svc(insns, j)) { has_svc = 1; break; }
            }
        }
        if (!has_svc) continue;

        /* Copy file-backed executable segment into temp anonymous buffer, then
         * replace the VMA with anonymous MAP_FIXED so mprotect(RX) succeeds on OHOS. */
        long tmp = raw_svc6(222, 0, (long)seg_len, 3 /* RW */, 0x22, -1, 0);
        if (tmp < 0 && tmp >= -4095) continue;
        ao_memcpy((void *)(uintptr_t)tmp, (const void *)(uintptr_t)seg_start, (size_t)seg_len);

        long remapped = raw_svc6(222, (long)seg_start, (long)seg_len, 3 /* RW */,
                                 0x32 /* MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED */, -1, 0);
        if (remapped != (long)seg_start) {
            raw_svc3(215 /* munmap */, tmp, (long)seg_len, 0);
            continue;
        }
        ao_memcpy((void *)(uintptr_t)seg_start, (const void *)(uintptr_t)tmp, (size_t)seg_len);
        raw_svc3(215 /* munmap */, tmp, (long)seg_len, 0);

        /* Rewrite every svc #0 inside executable sections overlapping this segment */
        for (int r = 0; r < nranges; r++) {
            uint64_t rs = ranges[r].start > seg_start ? ranges[r].start : seg_start;
            uint64_t re = ranges[r].end   < seg_end   ? ranges[r].end   : seg_end;
            if (re <= rs) continue;
            uint32_t *insns = (uint32_t *)(uintptr_t)rs;
            size_t ninsns = (size_t)((re - rs) / 4);
            for (size_t j = 0; j < ninsns; j++) {
                if (!is_patchable_svc(insns, j)) continue;
                if (stub_idx >= total_svcs) break;
                uint64_t orig_pc = rs + j * 4ULL;
                uint64_t stub_addr = tramp_base + 256ULL + stub_idx * 80ULL;
                if (!branch_in_range(orig_pc, stub_addr) ||
                    !branch_in_range(stub_addr + 76, orig_pc + 4) ||
                    !branch_in_range(stub_addr + 24, tramp_base) ||
                    !branch_in_range(stub_addr + 64, tramp_base + 128)) {
                    continue;
                }
                emit_site_stub(tramp_base, stub_addr, orig_pc);
                insns[j] = enc_b(orig_pc, stub_addr);
                stub_idx++;
            }
        }

        flush_icache(seg_start, seg_end);
        long prot = (phdrs[i].p_flags & PF_W) ? 7 /* RWX */ : 5 /* RX */;
        raw_svc3(226 /* mprotect */, (long)seg_start, (long)seg_len, prot);
    }

    flush_icache(tramp_base, tramp_base + tramp_sz);
    raw_svc3(226 /* mprotect */, (long)tramp_base, (long)tramp_sz, 5 /* RX */);
}

/* -------------------------------------------------------------------------- */
/* 8. Bootstrap entry point                                                   */
/* -------------------------------------------------------------------------- */

static int env_is_sigsys_only(char **envp) {
    const char key[] = "APT_OHOS_STATIC_MODE=sigsys";
    for (; envp && *envp; envp++) {
        if (ao_strcmp(*envp, key) == 0) return 1;
    }
    return 0;
}

static int ao_parse_u32(const char *s, uint32_t *out) {
    if (!s || *s < '0' || *s > '9') return 0;
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10U + (uint32_t)(*s - '0'); s++; }
    if (*s != '\0') return 0;
    *out = v;
    return 1;
}

static void init_ids_from_env(char **envp) {
    uint32_t uid = 1000U, gid = 1000U;
    int has_uid = 0, has_gid = 0;
    const char k_uid[] = "APT_OHOS_UID=";
    const char k_gid[] = "APT_OHOS_GID=";
    for (; envp && *envp; envp++) {
        if (ao_strncmp(*envp, k_uid, 13) == 0) {
            if (ao_parse_u32(*envp + 13, &uid)) has_uid = 1;
        } else if (ao_strncmp(*envp, k_gid, 13) == 0) {
            if (ao_parse_u32(*envp + 13, &gid)) has_gid = 1;
        }
    }
    if (has_uid && !has_gid) gid = uid;
    g_ruid = g_euid = g_suid = uid;
    g_rgid = g_egid = g_sgid = gid;
    if (uid == 0) {
        g_ngroups = 1;
        g_groups[0] = gid;
    } else if (gid == 1000U) {
        g_ngroups = 2;
        g_groups[0] = 1000U;
        g_groups[1] = 27U;
    } else {
        g_ngroups = 1;
        g_groups[0] = gid;
    }
}

uint64_t ld_static_bootstrap(uint64_t *sp) {
    uint64_t argc = sp[0];
    char **envp = (char **)(sp + 1 + argc + 1);
    uint64_t *p = (uint64_t *)envp;
    while (*p) p++;
    p++; /* auxv */

    uint64_t at_phdr = 0, at_phnum = 0, at_entry = 0, at_pagesz = 4096;
    int active = root_is_active(get_root());
    if (active) init_ids_from_env(envp);
    for (; p[0] != 0; p += 2) {
        switch (p[0]) {
        case 3:  at_phdr   = p[1]; break; /* AT_PHDR */
        case 5:  at_phnum  = p[1]; break; /* AT_PHNUM */
        case 6:  at_pagesz = p[1]; break; /* AT_PAGESZ */
        case 7:  p[1] = 0;         break; /* AT_BASE = 0 (static binary view) */
        case 9:  at_entry  = p[1]; break; /* AT_ENTRY */
        case 11: if (active) p[1] = g_ruid; break; /* AT_UID */
        case 12: if (active) p[1] = g_euid; break; /* AT_EUID */
        case 13: if (active) p[1] = g_rgid; break; /* AT_GID */
        case 14: if (active) p[1] = g_egid; break; /* AT_EGID */
        case 23: if (active) p[1] = 0; break; /* AT_SECURE */
        default: break;
        }
    }

    /* Step 1: Always install SIGSYS fallback shield first */
    install_sigsys_shield();

    /* Step 2: Initialize scratch stack pool & rewrite svc #0 unless disabled */
    if (!env_is_sigsys_only(envp)) {
        init_scratch_pool();
        rewrite_static_binary((const Elf64_Phdr *)(uintptr_t)at_phdr,
                              at_phnum, at_phdr, at_pagesz);
    }

    return at_entry;
}

__asm__(
    ".text\n"
    ".global _start\n"
    ".align 2\n"
    "_start:\n"
    "  mov x19, sp\n"
    "  mov x0, sp\n"
    "  bl  ld_static_bootstrap\n"
    "  mov x16, x0\n"
    "  mov sp, x19\n"
    "  mov x0, #0\n"  /* rtld_fini = NULL (required by static glibc _start) */
    "  mov x1, #0\n"
    "  mov x2, #0\n"
    "  mov x3, #0\n"
    "  br  x16\n"
);
