/*
 * apt-ohos FHS path translation, privilege virtualization, smart execve,
 * dlopen auto-sign helper, and hmdfs .ssh/.gnupg mode normalization header.
 *
 * Included by glibc syscall wrappers and ld.so (rtld).
 * Design constraints:
 *   - Zero external libc/PLT calls (safe in early ld.so bootstrap)
 *   - Async-signal-safe, lock-free, stack buffers only
 *   - Identical FHS mapping & passthrough tables to cli/src/path_map.c
 *   - Root prefix embedded in mutable .data placeholder (256 bytes) with
 *     compiler barrier so GCC never constant-folds its length or contents.
 */
#ifndef _APT_OHOS_PATH_H
#define _APT_OHOS_PATH_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define _APT_OHOS_PLACEHOLDER_PFX "/.apt-ohos-root-placeholder-"
#define _APT_OHOS_PLACEHOLDER_PFX_LEN 28

/*
 * 255-byte placeholder + NUL = 256 bytes.
 * Rewritten in-place in libc.so.6 and ld-linux-aarch64.so.1 by
 * `apt-ohos relocate --root <dir>`.
 */
static char __apt_ohos_root_slot[256] __attribute__ ((used, aligned (8))) =
  "/.apt-ohos-root-placeholder-"
  "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
  "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
  "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
  "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";

static inline const char *
__apt_ohos_get_root (void)
{
  const char *p = __apt_ohos_root_slot;
  __asm__ volatile ("" : "+r" (p) :: "memory");
  return p;
}

static inline size_t
__ao_strlen (const char *s)
{
  size_t n = 0;
  while (s[n] != '\0')
    n++;
  return n;
}

static inline int
__ao_match_pfx (const char *path, const char *pfx)
{
  size_t i = 0;
  while (pfx[i] != '\0')
    {
      if (path[i] != pfx[i])
	return 0;
      i++;
    }
  return path[i] == '\0' || path[i] == '/';
}

static inline void
__ao_memcpy (char *dst, const char *src, size_t n)
{
  for (size_t i = 0; i < n; i++)
    dst[i] = src[i];
}

static inline int
__apt_ohos_active (const char *root)
{
  if (root[0] != '/' || root[1] == '\0')
    return 0;
  /* Inactive while still containing the unpatched placeholder */
  const char *pfx = _APT_OHOS_PLACEHOLDER_PFX;
  for (size_t i = 0; i < _APT_OHOS_PLACEHOLDER_PFX_LEN; i++)
    {
      if (root[i] != pfx[i])
	return 1;
    }
  return 0;
}

static inline int
__ao_streq (const char *a, const char *b)
{
  size_t i = 0;
  while (a[i] != '\0' && a[i] == b[i])
    i++;
  return a[i] == b[i];
}

static inline int
__ao_is_passthrough (const char *path)
{
  static const char *const pts[] = {
    "/proc",
    "/sys",
    "/dev",
    "/selinux",
    "/storage",
    "/mnt",
    "/media",
  };
  for (size_t i = 0; i < sizeof (pts) / sizeof (pts[0]); i++)
    if (__ao_match_pfx (path, pts[i]))
      return 1;
  return 0;
}

static inline int
__ao_match_mapped_pfx (const char *path, const char *pfx)
{
  size_t i = 0;
  while (pfx[i] != '\0')
    {
      if (path[i] != pfx[i])
	return 0;
      i++;
    }
  /* Match exact dir, subpath ("/..."), or top-level staging suffix (".dpkg-new", ".dpkg-tmp") */
  return path[i] == '\0' || path[i] == '/' || path[i] == '.';
}

static inline int
__ao_is_mapped (const char *path)
{
  /* Any top-level dotfile under "/" (e.g. /.package-cache-mutate, /.dockerenv,
     /.autorelabel) belongs to the Linux guest rootfs, never the read-only OHOS "/".
     Exclude "/." and "/.." themselves. */
  if (path[0] == '/' && path[1] == '.' && path[2] != '\0' && path[2] != '/'
      && !(path[2] == '.' && (path[3] == '\0' || path[3] == '/')))
    return 1;

  static const char *const maps[] = {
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
    /* Isolate HarmonyOS host system partitions so Linux tools never probe
       /system/bin/param, /data/service/hnp, /vendor, etc. and misidentify OS. */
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
  for (size_t i = 0; i < sizeof (maps) / sizeof (maps[0]); i++)
    if (__ao_match_mapped_pfx (path, maps[i]))
      return 1;
  return 0;
}

static inline const char *
__apt_ohos_translate (const char *path, char *buf, size_t buflen)
{
  if (path == NULL)
    return NULL;

  const char *root = __apt_ohos_get_root ();
  if (!__apt_ohos_active (root))
    return path;

  /* Rule 1: exact "/" -> root */
  if (path[0] == '/' && path[1] == '\0')
    {
      size_t rlen = __ao_strlen (root);
      if (rlen + 1 > buflen)
	return path;
      __ao_memcpy (buf, root, rlen + 1);
      return buf;
    }

  /* Rule 2: relative path -> unchanged */
  if (path[0] != '/')
    return path;

  /* Rule 3: already under root -> idempotent unchanged */
  if (__ao_match_pfx (path, root))
    return path;

  /* Rule 3a: keep narrow exact-match passthrough ONLY for /system/etc/resolv.conf
     so tools resolving realpath("/etc/resolv.conf") keep live host DNS while
     /system, /system/bin/param, /system/etc remain hidden (ENOENT). */
  if (__ao_streq (path, "/system/etc/resolv.conf"))
    return path;

  /* Rule 3b: map /dev/shm -> <root>/dev/shm (native hmfs) and hide
     /dev/__parameters__ (HarmonyOS param shared memory) -> <root>/dev/__parameters__
     (non-existent -> ENOENT) BEFORE passthrough /dev. */
  if (__ao_match_pfx (path, "/dev/shm")
      || __ao_match_pfx (path, "/dev/__parameters__"))
    {
      size_t rlen = __ao_strlen (root);
      size_t plen = __ao_strlen (path);
      if (rlen + plen + 1 > buflen)
	return path;
      __ao_memcpy (buf, root, rlen);
      __ao_memcpy (buf + rlen, path, plen + 1);
      return buf;
    }

  /* Rule 3c: HarmonyOS allows readdir(/sys/bus/pci/devices) but returns EACCES on
     .../vendor, causing libpci (Chrome/Electron/VSCode/Firefox/lspci) to call
     exit(1). Redirect /sys/bus/pci/devices to empty <root>/run/empty-pci. */
  if (__ao_match_pfx (path, "/sys/bus/pci/devices")
      && (path[20] == '\0' || (path[20] == '/' && path[21] == '\0')))
    {
      static const char epci[] = "/run/empty-pci";
      size_t rlen = __ao_strlen (root);
      if (rlen + sizeof (epci) <= buflen)
	{
	  __ao_memcpy (buf, root, rlen);
	  __ao_memcpy (buf + rlen, epci, sizeof (epci));
	  return buf;
	}
    }

  /* Rule 3d: virtualize /proc kernel identity files so tools never read
     "HarmonyOS" / "HongMeng Kernel 1.13.0" or hit EACCES on /proc/version. */
  if (path[1] == 'p' && path[2] == 'r' && path[3] == 'o' && path[4] == 'c'
      && path[5] == '/')
    {
      const char *vrel = NULL;
      size_t vlen = 0;
      static const char v_ostype[] = "/usr/share/apt-ohos/proc/ostype";
      static const char v_osrel[]  = "/usr/share/apt-ohos/proc/osrelease";
      static const char v_ver[]    = "/usr/share/apt-ohos/proc/version";
      if (__ao_streq (path, "/proc/sys/kernel/ostype"))
	{
	  vrel = v_ostype;
	  vlen = sizeof (v_ostype);
	}
      else if (__ao_streq (path, "/proc/sys/kernel/osrelease"))
	{
	  vrel = v_osrel;
	  vlen = sizeof (v_osrel);
	}
      else if (__ao_streq (path, "/proc/version"))
	{
	  vrel = v_ver;
	  vlen = sizeof (v_ver);
	}
      if (vrel != NULL)
	{
	  size_t rlen = __ao_strlen (root);
	  if (rlen + vlen <= buflen)
	    {
	      __ao_memcpy (buf, root, rlen);
	      __ao_memcpy (buf + rlen, vrel, vlen);
	      return buf;
	    }
	}
    }

  /* Rule 4: passthrough prefix -> unchanged */
  if (__ao_is_passthrough (path))
    return path;

  /* Rule 5: mapped FHS prefix -> root + path */
  if (__ao_is_mapped (path))
    {
      size_t rlen = __ao_strlen (root);
      size_t plen = __ao_strlen (path);
      if (rlen + plen + 1 > buflen)
	return path;
      __ao_memcpy (buf, root, rlen);
      __ao_memcpy (buf + rlen, path, plen + 1);
      return buf;
    }

  return path;
}

/*
 * Reverse-translate symlink target returned by readlink/readlinkat so tools
 * like update-alternatives and dpkg see canonical FHS paths (e.g.
 * "/etc/alternatives/awk") while kernel resolution follows "/opt/apt-ohos/...".
 * Never strips /proc links (like /proc/self/exe).
 */
static inline ssize_t
__apt_ohos_untranslate_link (const char *linkpath, char *buf, ssize_t n)
{
  if (n <= 0 || buf == NULL)
    return n;
  const char *root = __apt_ohos_get_root ();
  if (!__apt_ohos_active (root))
    return n;
  if (linkpath != NULL && __ao_match_pfx (linkpath, "/proc"))
    return n;

  size_t rlen = __ao_strlen (root);
  if ((size_t) n <= rlen)
    return n;
  for (size_t i = 0; i < rlen; i++)
    if (buf[i] != root[i])
      return n;
  if (buf[rlen] != '/')
    return n;

  /* Only strip when the suffix starts with a mapped FHS prefix */
  size_t rem = (size_t) n - rlen;
  char tmp[16];
  size_t check_n = rem < sizeof (tmp) - 1 ? rem : sizeof (tmp) - 1;
  __ao_memcpy (tmp, buf + rlen, check_n);
  tmp[check_n] = '\0';
  if (!__ao_is_mapped (tmp))
    return n;

  for (size_t i = 0; i < rem; i++)
    buf[i] = buf[rlen + i];
  return (ssize_t) rem;
}

/*
 * Reverse-translate getcwd() result when inside a mapped FHS directory under
 * <root> (e.g. "/opt/apt-ohos/root" -> "/root", "/opt/apt-ohos" -> "/") so
 * tools like mkdir -p, cmake, configure, and dpkg never leak or re-nest <root>.
 */
static inline size_t
__apt_ohos_untranslate_cwd (char *buf, size_t len)
{
  if (buf == NULL || len == 0)
    return len;
  const char *root = __apt_ohos_get_root ();
  if (!__apt_ohos_active (root))
    return len;
  size_t rlen = __ao_strlen (root);
  if (len < rlen)
    return len;
  for (size_t i = 0; i < rlen; i++)
    if (buf[i] != root[i])
      return len;
  if (len == rlen)
    {
      buf[0] = '/';
      buf[1] = '\0';
      return 1;
    }
  if (buf[rlen] != '/')
    return len;
  size_t rem = len - rlen;
  char tmp[16];
  size_t check_n = rem < sizeof (tmp) - 1 ? rem : sizeof (tmp) - 1;
  __ao_memcpy (tmp, buf + rlen, check_n);
  tmp[check_n] = '\0';
  if (!__ao_is_mapped (tmp) && !__ao_match_pfx (tmp, "/dev/shm"))
    return len;
  for (size_t i = 0; i <= rem; i++)
    buf[i] = buf[rlen + i];
  return rem;
}

#define APT_OHOS_TR(var, bname) \
  char bname[4096]; \
  var = __apt_ohos_translate ((var), bname, sizeof (bname))

/*
 * Self-contained raw AArch64 syscalls (safe in both ld.so and libc.so.6).
 */
static inline long
__ao_raw_svc6 (long nr, long a0, long a1, long a2, long a3, long a4, long a5)
{
  register long x8 __asm__ ("x8") = nr;
  register long x0 __asm__ ("x0") = a0;
  register long x1 __asm__ ("x1") = a1;
  register long x2 __asm__ ("x2") = a2;
  register long x3 __asm__ ("x3") = a3;
  register long x4 __asm__ ("x4") = a4;
  register long x5 __asm__ ("x5") = a5;
  __asm__ volatile ("svc #0"
		    : "+r" (x0)
		    : "r" (x8), "r" (x1), "r" (x2), "r" (x3), "r" (x4), "r" (x5)
		    : "memory");
  return x0;
}

/*
 * POSIX root invariant: stat("/") == stat("/..").
 * When a process opens "/" (translated to <root>) as `dfd` and queries ".."
 * relative to `dfd` (e.g. systemd chase(), git root walk, realpath), clamp
 * ".." to "." so <root> behaves as a true filesystem root instead of escaping
 * into HarmonyOS's /opt.
 */
static inline const char *
__apt_ohos_clamp_root_dotdot (int dfd, const char *path)
{
  if (path == NULL || path[0] != '.' || path[1] != '.' || path[2] != '\0')
    return path;
  if (dfd < 0 && dfd != -100 /* AT_FDCWD */)
    return path;
  const char *root = __apt_ohos_get_root ();
  if (!__apt_ohos_active (root))
    return path;

  uint64_t st_dot[16];
  uint64_t st_root[16];
  static const char dot_s[] = ".";
  if (__ao_raw_svc6 (79 /* newfstatat */, dfd, (long) (uintptr_t) dot_s,
		     (long) (uintptr_t) st_dot, 0, 0, 0) != 0)
    return path;
  if (__ao_raw_svc6 (79 /* newfstatat */, -100 /* AT_FDCWD */,
		     (long) (uintptr_t) root, (long) (uintptr_t) st_root, 0, 0, 0) != 0)
    return path;
  if (st_dot[0] == st_root[0] && st_dot[1] == st_root[1])
    return dot_s;
  return path;
}

/*
 * Detect paths inside ".ssh" or ".gnupg" directories so HarmonyOS hmdfs
 * (gid == 1006, forced mode 0660/0770) does not cause ssh/scp/git/gpg to
 * reject private keys with "UNPROTECTED PRIVATE KEY FILE".
 */
static inline int
__ao_is_sensitive_dotdir (const char *path)
{
  if (path == NULL)
    return 0;
  for (size_t i = 0; path[i] != '\0'; i++)
    {
      if (i == 0 || path[i - 1] == '/')
	{
	  if (path[i] == '.' && path[i + 1] == 's' && path[i + 2] == 's'
	      && path[i + 3] == 'h'
	      && (path[i + 4] == '\0' || path[i + 4] == '/'))
	    return 1;
	  if (path[i] == '.' && path[i + 1] == 'g' && path[i + 2] == 'n'
	      && path[i + 3] == 'u' && path[i + 4] == 'p' && path[i + 5] == 'g'
	      && (path[i + 6] == '\0' || path[i + 6] == '/'))
	    return 1;
	}
    }
  return 0;
}

static inline void
__apt_ohos_fix_stat_mode (const char *path, uint32_t orig_gid, mode_t *modep)
{
  if (modep == NULL || orig_gid != 1006U)
    return;
  if ((*modep & 0077U) == 0)
    return;
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;
  if (__ao_is_sensitive_dotdir (path))
    *modep &= ~(mode_t) 0077U;
}

static inline void
__apt_ohos_fix_stat_mode_u16 (const char *path, uint32_t orig_gid, uint16_t *modep)
{
  if (modep == NULL || orig_gid != 1006U)
    return;
  if ((*modep & 0077U) == 0)
    return;
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;
  if (__ao_is_sensitive_dotdir (path))
    *modep &= (uint16_t) ~0077U;
}

/* Process-global virtualized UID/GID state (defined in setuid.c) */
struct __apt_ohos_id_state_t
{
  uid_t ruid, euid, suid;
  gid_t rgid, egid, sgid;
  int ngroups;
  gid_t groups[64];
};
#if defined (IS_IN) && (IS_IN (libc) || IS_IN (rtld))
extern struct __apt_ohos_id_state_t __apt_ohos_ids attribute_hidden;
#endif
#if defined (IS_IN) && IS_IN (libc)
extern void __apt_ohos_maybe_rewrite_go_exe (void) attribute_hidden;
#endif

static inline long
__ao_readlink_fd (int fd, char *buf, size_t bufsz)
{
  if (fd < 0 || bufsz < 2)
    return -1;
  char fdpath[40];
  static const char pfx[] = "/proc/self/fd/";
  size_t pos = sizeof (pfx) - 1;
  __ao_memcpy (fdpath, pfx, pos);
  char digits[16];
  int nd = 0;
  unsigned int v = (unsigned int) fd;
  do { digits[nd++] = (char) ('0' + (v % 10U)); v /= 10U; } while (v > 0);
  while (nd > 0) fdpath[pos++] = digits[--nd];
  fdpath[pos] = '\0';

  long n = __ao_raw_svc6 (78 /* readlinkat */, -100 /* AT_FDCWD */,
			  (long) (uintptr_t) fdpath,
			  (long) (uintptr_t) buf, (long) (bufsz - 1),
			  0, 0);
  if (n > 0)
    buf[n] = '\0';
  return n;
}

static inline void
__apt_ohos_fix_fstat_mode (int fd, uint32_t orig_gid, mode_t *modep)
{
  if (fd < 0 || modep == NULL || orig_gid != 1006U || (*modep & 0077U) == 0)
    return;
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;
  char lbuf[4096];
  if (__ao_readlink_fd (fd, lbuf, sizeof (lbuf)) > 0
      && __ao_is_sensitive_dotdir (lbuf))
    *modep &= ~(mode_t) 0077U;
}

/*
 * Return 1 when a canonical virtual FHS path belongs to the default Linux user
 * `harmonyos` (uid=1000, gid=1000), and 0 when it belongs to `root` (0:0).
 */
static inline int
__ao_is_user_owned_vpath (const char *vpath)
{
  if (vpath == NULL || vpath[0] != '/')
    return 0;
  if (__ao_match_pfx (vpath, "/home/harmonyos")
      || __ao_match_pfx (vpath, "/storage")
      || __ao_match_pfx (vpath, "/mnt")
      || __ao_match_pfx (vpath, "/media")
      || __ao_match_pfx (vpath, "/run/apt-ohos-xdg"))
    return 1;
  /* Entries strictly inside world-writable temp/shm/lock dirs belong to user 1000 */
  if (__ao_match_pfx (vpath, "/tmp") && vpath[4] == '/' && vpath[5] != '\0')
    return 1;
  if (__ao_match_pfx (vpath, "/var/tmp") && vpath[8] == '/' && vpath[9] != '\0')
    return 1;
  if (__ao_match_pfx (vpath, "/run/lock") && vpath[9] == '/' && vpath[10] != '\0')
    return 1;
  if (__ao_match_pfx (vpath, "/dev/shm") && vpath[8] == '/' && vpath[9] != '\0')
    return 1;
  return 0;
}

/*
 * Resolve (dfd, path) to a canonical virtual FHS path (stripping <root> and
 * trailing slashes) without touching stdio or heap. Returns NULL for non-path
 * fds such as pipes or sockets.
 */
static inline const char *
__ao_resolve_vpath (int dfd, const char *path, char *out, size_t outsz)
{
  if (outsz < 4)
    return NULL;

  char absbuf[4096];
  const char *abs = NULL;

  if (path != NULL && path[0] == '/')
    {
      abs = path;
    }
  else
    {
      char base[4096];
      long bn = -1;
      if (dfd == -100 /* AT_FDCWD */)
	{
	  bn = __ao_raw_svc6 (17 /* getcwd */, (long) (uintptr_t) base,
			      (long) sizeof (base), 0, 0, 0, 0);
	  if (bn > 0)
	    bn -= 1; /* kernel getcwd includes NUL */
	}
      else if (dfd >= 0)
	{
	  bn = __ao_readlink_fd (dfd, base, sizeof (base));
	}
      if (bn <= 0 || base[0] != '/')
	return NULL;
      base[bn] = '\0';

      if (path == NULL || path[0] == '\0'
	  || (path[0] == '.' && path[1] == '\0'))
	{
	  __ao_memcpy (absbuf, base, (size_t) bn + 1);
	  abs = absbuf;
	}
      else if (path[0] == '.' && path[1] == '.'
	       && (path[2] == '\0' || path[2] == '/'))
	{
	  /* Step up one directory from base */
	  size_t bl = (size_t) bn;
	  while (bl > 1 && base[bl - 1] == '/')
	    bl--;
	  while (bl > 1 && base[bl - 1] != '/')
	    bl--;
	  if (bl > 1)
	    bl--;
	  base[bl] = '\0';
	  const char *rest = path + 2;
	  size_t rsl = __ao_strlen (rest);
	  if (bl + rsl + 1 < sizeof (absbuf))
	    {
	      __ao_memcpy (absbuf, base, bl);
	      __ao_memcpy (absbuf + bl, rest, rsl + 1);
	      abs = absbuf;
	    }
	  else
	    return NULL;
	}
      else
	{
	  size_t bl = (size_t) bn;
	  while (bl > 1 && base[bl - 1] == '/')
	    bl--;
	  const char *rel = path;
	  if (rel[0] == '.' && rel[1] == '/')
	    rel += 2;
	  size_t rl = __ao_strlen (rel);
	  if (bl + 1 + rl + 1 >= sizeof (absbuf))
	    return NULL;
	  __ao_memcpy (absbuf, base, bl);
	  size_t pos = bl;
	  if (pos == 0 || absbuf[pos - 1] != '/')
	    absbuf[pos++] = '/';
	  __ao_memcpy (absbuf + pos, rel, rl + 1);
	  abs = absbuf;
	}
    }

  const char *root = __apt_ohos_get_root ();
  size_t rlen = __ao_strlen (root);
  const char *v = abs;
  if (__ao_match_pfx (abs, root))
    {
      if (abs[rlen] == '\0')
	{
	  out[0] = '/';
	  out[1] = '\0';
	  return out;
	}
      v = abs + rlen;
    }

  size_t vlen = __ao_strlen (v);
  while (vlen > 1 && v[vlen - 1] == '/')
    vlen--;
  if (vlen + 1 > outsz)
    return NULL;
  __ao_memcpy (out, v, vlen);
  out[vlen] = '\0';
  return out;
}

/*
 * Normalize HarmonyOS app/user UIDs (>= 20000000) and expert/file_manager
 * GIDs (1006/1076) reported by stat/fstat/statx to authentic Linux ownership:
 *   - User home (/home/harmonyos), /storage, /tmp/<entry>, /run/apt-ohos-xdg -> 1000:1000
 *   - System paths (/usr, /etc, /var, /root, /, /tmp, ...)                   -> 0:0
 *   - Non-filesystem fds (pipes/sockets)                                     -> caller euid:egid
 */
static inline void
__apt_ohos_fix_stat_ids_at (int dfd, const char *path, uid_t *uidp, gid_t *gidp)
{
  int fix_u = (uidp != NULL && *uidp >= 20000000U);
  int fix_g = (gidp != NULL && (*gidp >= 20000000U || *gidp == 1006U || *gidp == 1076U));
  if (!fix_u && !fix_g)
    return;
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;

  char vbuf[4096];
  const char *vpath = __ao_resolve_vpath (dfd, path, vbuf, sizeof (vbuf));
  uid_t target_u;
  gid_t target_g;
  if (vpath != NULL)
    {
      int is_user = __ao_is_user_owned_vpath (vpath);
      target_u = is_user ? 1000U : 0U;
      target_g = is_user ? 1000U : 0U;
    }
  else
    {
#if defined (IS_IN) && IS_IN (libc)
      target_u = __apt_ohos_ids.euid;
      target_g = __apt_ohos_ids.egid;
#else
      target_u = 1000U;
      target_g = 1000U;
#endif
    }
  if (fix_u)
    *uidp = target_u;
  if (fix_g)
    *gidp = target_g;
}

static inline void
__apt_ohos_fix_fstat_ids (int fd, uid_t *uidp, gid_t *gidp)
{
  __apt_ohos_fix_stat_ids_at (fd, "", uidp, gidp);
}

static inline void
__apt_ohos_fix_peercred_ids (uid_t *uidp, gid_t *gidp)
{
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;
#if defined (IS_IN) && IS_IN (libc)
  if (uidp != NULL && *uidp >= 20000000U)
    *uidp = __apt_ohos_ids.euid;
  if (gidp != NULL && (*gidp >= 20000000U || *gidp == 1006U || *gidp == 1076U))
    *gidp = __apt_ohos_ids.egid;
#else
  if (uidp != NULL && *uidp >= 20000000U)
    *uidp = 1000U;
  if (gidp != NULL && (*gidp >= 20000000U || *gidp == 1006U || *gidp == 1076U))
    *gidp = 1000U;
#endif
}

static inline int
__apt_ohos_allow_chown_eperm (uid_t owner, gid_t group)
{
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return 0;
#if defined (IS_IN) && IS_IN (libc)
  if (__apt_ohos_ids.euid == 0)
    return 1;
  if ((owner == (uid_t) -1 || owner == __apt_ohos_ids.euid)
      && (group == (gid_t) -1 || group == __apt_ohos_ids.egid))
    return 1;
  return 0;
#else
  (void) owner;
  (void) group;
  return 1;
#endif
}

/*
 * Virtual POSIX write DAC for non-root users (e.g. harmonyos uid=1000):
 * Since HarmonyOS hmfs stores all rootfs files under the single app UID, enforce
 * standard Linux write protection on root-owned system paths (/etc, /usr, /var,
 * /root, /bin, /lib, ...) so non-root `apt update`, `touch /etc/foo`, etc.
 * properly receive EACCES while `sudo` (virtual euid=0) has full access.
 *
 * op_kind:
 *   0 = open existing for write / access(W_OK) (no create)
 *   1 = dir mutation (mkdir / unlink / rmdir / rename): check parent dir
 *   2 = open with O_CREAT (check target if exists, else check parent dir)
 */
static inline int
__apt_ohos_deny_write (int dfd, const char *path, int op_kind)
{
#if defined (IS_IN) && IS_IN (libc)
  if (path == NULL || !__apt_ohos_active (__apt_ohos_get_root ()))
    return 0;
  if (__apt_ohos_ids.euid == 0)
    return 0;

  char vbuf[4096];
  const char *vpath = __ao_resolve_vpath (dfd, path, vbuf, sizeof (vbuf));
  if (vpath == NULL)
    return 0;

  /* Never interfere with /proc, /sys, or non-shm /dev nodes */
  if (__ao_match_pfx (vpath, "/proc") || __ao_match_pfx (vpath, "/sys")
      || (__ao_match_pfx (vpath, "/dev") && !__ao_match_pfx (vpath, "/dev/shm")))
    return 0;

  /* Fast allow for all user-owned paths */
  if (__ao_is_user_owned_vpath (vpath))
    return 0;

  if (op_kind != 1)
    {
      uint64_t st[16];
      if (__ao_raw_svc6 (79 /* newfstatat */, dfd, (long) (uintptr_t) path,
			 (long) (uintptr_t) st, 0, 0, 0) == 0)
	{
	  uint32_t mode = *(uint32_t *) ((uint8_t *) st + 16);
	  uint32_t ftype = mode & 0170000U;
	  if ((mode & 0002U) != 0 || ftype == 0020000U || ftype == 0010000U
	      || ftype == 0140000U)
	    return 0;
	  return 1;
	}
      if (op_kind == 0)
	return 0; /* let kernel report ENOENT */
    }

  /* Check parent directory of vpath */
  size_t vl = __ao_strlen (vpath);
  while (vl > 1 && vpath[vl - 1] == '/')
    vl--;
  while (vl > 1 && vpath[vl - 1] != '/')
    vl--;
  if (vl > 1)
    vl--;
  char pvbuf[4096];
  if (vl + 1 > sizeof (pvbuf))
    return 1;
  __ao_memcpy (pvbuf, vpath, vl);
  pvbuf[vl] = '\0';
  if (__ao_is_user_owned_vpath (pvbuf))
    return 0;
  char ptrbuf[4096];
  const char *ptr = __apt_ohos_translate (pvbuf, ptrbuf, sizeof (ptrbuf));
  uint64_t pst[16];
  if (__ao_raw_svc6 (79 /* newfstatat */, -100, (long) (uintptr_t) ptr,
		     (long) (uintptr_t) pst, 0, 0, 0) == 0)
    {
      uint32_t pmode = *(uint32_t *) ((uint8_t *) pst + 16);
      if ((pmode & 0002U) != 0)
	return 0;
      return 1;
    }
  return 0;
#else
  (void) dfd;
  (void) path;
  (void) op_kind;
  return 0;
#endif
}

/*
 * Silently invoke `<root>/usr/libexec/apt-ohos a1 [a2] [a3] [a4]` via raw
 * syscalls (clone + execve + wait4). Redirects child stdout/stderr to /dev/null
 * so automatic relocation/signing never pollutes application output.
 * Returns 0 on exit status 0, -1 otherwise.
 */
static inline int
__apt_ohos_run_tool (const char *a1, const char *a2, const char *a3, const char *a4)
{
  const char *root = __apt_ohos_get_root ();
  if (!__apt_ohos_active (root))
    return -1;

  char tool[512];
  static const char rel[] = "/usr/libexec/apt-ohos";
  size_t rlen = __ao_strlen (root);
  if (rlen + sizeof (rel) > sizeof (tool))
    return -1;
  __ao_memcpy (tool, root, rlen);
  __ao_memcpy (tool + rlen, rel, sizeof (rel));

  long pid = __ao_raw_svc6 (220 /* clone */, 17 /* SIGCHLD */, 0, 0, 0, 0, 0);
  if (pid < 0)
    return -1;

  if (pid == 0)
    {
      long devnull = __ao_raw_svc6 (56 /* openat */, -100,
				    (long) (uintptr_t) "/dev/null", 2 /* O_RDWR */,
				    0, 0, 0);
      if (devnull >= 0)
	{
	  __ao_raw_svc6 (24 /* dup3 */, devnull, 1, 0, 0, 0, 0);
	  __ao_raw_svc6 (24 /* dup3 */, devnull, 2, 0, 0, 0, 0);
	  if (devnull > 2)
	    __ao_raw_svc6 (57 /* close */, devnull, 0, 0, 0, 0, 0);
	}
      char *argv[6];
      int k = 0;
      argv[k++] = tool;
      if (a1) argv[k++] = (char *) a1;
      if (a2) argv[k++] = (char *) a2;
      if (a3) argv[k++] = (char *) a3;
      if (a4) argv[k++] = (char *) a4;
      argv[k] = NULL;
      char *envp[1] = { NULL };
      __ao_raw_svc6 (221 /* execve */, (long) (uintptr_t) tool,
		     (long) (uintptr_t) argv, (long) (uintptr_t) envp, 0, 0, 0);
      __ao_raw_svc6 (94 /* exit_group */, 127, 0, 0, 0, 0, 0);
      for (;;) {}
    }

  int status = 0;
  for (;;)
    {
      long wr = __ao_raw_svc6 (260 /* wait4 */, pid, (long) (uintptr_t) &status,
			       0, 0, 0, 0);
      if (wr == -4 /* -EINTR */)
	continue;
      if (wr < 0)
	return -1;
      break;
    }
  return ((status & 0x7f) == 0 && ((status >> 8) & 0xff) == 0) ? 0 : -1;
}

static inline int
__ao_ends_with (const char *s, const char *suf)
{
  size_t sl = __ao_strlen (s);
  size_t fl = __ao_strlen (suf);
  if (sl < fl)
    return 0;
  for (size_t i = 0; i < fl; i++)
    if (s[sl - fl + i] != suf[i])
      return 0;
  return 1;
}

static inline int
__ao_starts_with (const char *s, const char *pfx)
{
  size_t i = 0;
  while (pfx[i] != '\0')
    {
      if (s[i] != pfx[i])
	return 0;
      i++;
    }
  return 1;
}

static inline int
__ao_str_contains (const char *s, const char *sub)
{
  size_t sl = __ao_strlen (s);
  size_t fl = __ao_strlen (sub);
  if (fl == 0 || sl < fl)
    return 0;
  for (size_t i = 0; i + fl <= sl; i++)
    {
      size_t j = 0;
      while (j < fl && s[i + j] == sub[j])
	j++;
      if (j == fl)
	return 1;
    }
  return 0;
}

/*
 * Generically detect Chromium / Electron / CEF main executables (without any
 * app-specific name whitelist) via sibling icudtl.dat + (resources.pak or
 * v8_context_snapshot.bin) so HarmonyOS's blocked UserNS/Seccomp sandbox
 * never causes fatal crashes in Chrome, Chromium, VS Code, Electron, Brave,
 * Edge, Obsidian, Discord, etc.
 */
static inline int
__apt_ohos_needs_no_sandbox (const char *exe_path, char *const argv[])
{
  if (exe_path == NULL || exe_path[0] != '/' || argv == NULL || argv[0] == NULL)
    return 0;
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return 0;

  for (int i = 1; argv[i] != NULL && i < 1000; i++)
    {
      const char *a = argv[i];
      if (__ao_streq (a, "--no-sandbox")
	  || __ao_starts_with (a, "--type=")
	  || __ao_streq (a, "--monitor-self")
	  || __ao_starts_with (a, "--database=")
	  || __ao_streq (a, "--version")
	  || __ao_streq (a, "--product-version")
	  || __ao_streq (a, "--help")
	  || __ao_streq (a, "-h"))
	return 0;
    }

  size_t elen = __ao_strlen (exe_path);
  size_t slash = 0;
  for (size_t i = 0; i < elen; i++)
    if (exe_path[i] == '/')
      slash = i;
  if (slash == 0 || slash > 3800)
    return 0;
  const char *base = exe_path + slash + 1;

  if (__ao_str_contains (base, "crashpad")
      || __ao_str_contains (base, "sandbox")
      || __ao_str_contains (base, "nacl")
      || __ao_str_contains (base, "xdg")
      || __ao_str_contains (base, "management")
      || __ao_ends_with (base, ".sh"))
    return 0;

  char probe[4096];
  __ao_memcpy (probe, exe_path, slash + 1);

  static const char icu[] = "icudtl.dat";
  __ao_memcpy (probe + slash + 1, icu, sizeof (icu));
  if (__ao_raw_svc6 (48 /* faccessat */, -100, (long) (uintptr_t) probe,
		     0 /* F_OK */, 0, 0, 0) != 0)
    return 0;

  static const char pak[] = "resources.pak";
  __ao_memcpy (probe + slash + 1, pak, sizeof (pak));
  if (__ao_raw_svc6 (48 /* faccessat */, -100, (long) (uintptr_t) probe,
		     0 /* F_OK */, 0, 0, 0) == 0)
    return 1;

  static const char v8snap[] = "v8_context_snapshot.bin";
  __ao_memcpy (probe + slash + 1, v8snap, sizeof (v8snap));
  if (__ao_raw_svc6 (48 /* faccessat */, -100, (long) (uintptr_t) probe,
		     0 /* F_OK */, 0, 0, 0) == 0)
    return 1;

  return 0;
}

/*
 * HarmonyOS enforces fs-verity read-only protection on self-signed ELFs:
 * openat(O_TRUNC) over an existing signed file returns -EPERM even for its
 * owner, whereas unlinkat() + openat(O_CREAT) succeeds. Unlink only regular
 * files outside /proc|/sys|/dev when O_TRUNC is set without O_EXCL.
 */
static inline int
__apt_ohos_unlink_signed_for_trunc (int dfd, const char *path, int oflag,
				    unsigned int *saved_mode)
{
  if (path == NULL)
    return 0;
  if ((oflag & 01000 /* O_TRUNC */) == 0 || (oflag & 0200 /* O_EXCL */) != 0)
    return 0;
  if ((oflag & 3) == 0 /* O_RDONLY */)
    return 0;
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return 0;
  if (__ao_match_pfx (path, "/proc") || __ao_match_pfx (path, "/sys")
      || __ao_match_pfx (path, "/dev"))
    return 0;
  uint64_t st[16];
  if (__ao_raw_svc6 (79 /* newfstatat */, dfd, (long) (uintptr_t) path,
		     (long) (uintptr_t) st, 0x100 /* AT_SYMLINK_NOFOLLOW */, 0, 0) != 0)
    return 0;
  uint32_t mode = *(uint32_t *) ((uint8_t *) st + 16);
  if ((mode & 0170000U) != 0100000U) /* !S_ISREG */
    return 0;
  if (saved_mode != NULL)
    *saved_mode = mode & 0777U;
  return __ao_raw_svc6 (35 /* unlinkat */, dfd, (long) (uintptr_t) path,
			0, 0, 0, 0) == 0 ? 1 : 0;
}

static inline int
__ao_is_ohos_musl_elf (const char *path)
{
  long fd = __ao_raw_svc6 (56 /* openat */, -100, (long) (uintptr_t) path,
			   0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
  if (fd < 0)
    return 0;
  uint8_t eh[64];
  long n = __ao_raw_svc6 (63 /* read */, fd, (long) (uintptr_t) eh, 64, 0, 0, 0);
  if (n < 64 || eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F'
      || eh[4] != 2 || eh[5] != 1)
    {
      __ao_raw_svc6 (57 /* close */, fd, 0, 0, 0, 0, 0);
      return 0;
    }
  uint64_t phoff = *(uint64_t *) (eh + 32);
  uint16_t phent = *(uint16_t *) (eh + 54);
  uint16_t phnum = *(uint16_t *) (eh + 56);
  int res = 0;
  if (phoff && phent == 56 && phnum > 0 && phnum <= 64)
    {
      for (uint16_t i = 0; i < phnum; i++)
	{
	  uint8_t ph[56];
	  if (__ao_raw_svc6 (67 /* pread64 */, fd, (long) (uintptr_t) ph, 56,
			     (long) (phoff + (uint64_t) i * 56), 0, 0) != 56)
	    break;
	  if (*(uint32_t *) ph == 3 /* PT_INTERP */)
	    {
	      uint64_t ioff = *(uint64_t *) (ph + 8);
	      uint64_t isz  = *(uint64_t *) (ph + 32);
	      if (isz > 0 && isz < 256)
		{
		  char ibuf[256];
		  long rn = __ao_raw_svc6 (67 /* pread64 */, fd,
					   (long) (uintptr_t) ibuf,
					   (long) isz, (long) ioff, 0, 0);
		  if (rn > 0)
		    {
		      if (rn >= (long) sizeof (ibuf))
			rn = (long) sizeof (ibuf) - 1;
		      ibuf[rn] = '\0';
		      if (__ao_str_contains (ibuf, "ld-musl"))
			res = 1;
		    }
		}
	      break;
	    }
	}
    }
  __ao_raw_svc6 (57 /* close */, fd, 0, 0, 0, 0, 0);
  return res;
}

/*
 * When a Linux glibc process (e.g. an AppImage whose AppRun sets
 * LD_LIBRARY_PATH=$APPDIR/usr/lib) executes a HarmonyOS native musl binary
 * (such as hdc, codex, brew, zsh), strip Linux glibc paths from LD_LIBRARY_PATH
 * and LD_PRELOAD so HarmonyOS ld-musl never tries to load glibc .so files.
 */
static inline int
__ao_is_linux_lib_entry (const char *s, size_t len, const char *root)
{
  char tmp[512];
  if (len == 0)
    return 0;
  if (len >= sizeof (tmp))
    len = sizeof (tmp) - 1;
  __ao_memcpy (tmp, s, len);
  tmp[len] = '\0';
  if (__ao_match_pfx (tmp, root))
    return 1;
  if (__ao_str_contains (tmp, "appimage_extracted_")
      || __ao_str_contains (tmp, "/aarch64-linux-gnu")
      || __ao_match_pfx (tmp, "/usr/lib")
      || __ao_match_pfx (tmp, "/usr/local/lib")
      || __ao_match_pfx (tmp, "/lib")
      || __ao_match_pfx (tmp, "/lib64"))
    return 1;
  return 0;
}

static inline char *const *
__apt_ohos_sanitize_env_for_musl (const char *target_path, char *const envp[],
				  char **out_env, size_t max_env,
				  char *ld_buf, size_t ld_buf_sz)
{
  if (envp == NULL || !__apt_ohos_active (__apt_ohos_get_root ())
      || !__ao_is_ohos_musl_elf (target_path))
    return envp;

  int has_ld = 0;
  size_t count = 0;
  while (envp[count] != NULL && count < max_env - 1)
    {
      if (__ao_starts_with (envp[count], "LD_LIBRARY_PATH=")
	  || __ao_starts_with (envp[count], "LD_PRELOAD="))
	has_ld = 1;
      count++;
    }
  if (!has_ld || envp[count] != NULL)
    return envp;

  const char *root = __apt_ohos_get_root ();
  size_t k = 0;
  int built_ld = 0;
  for (size_t i = 0; i < count; i++)
    {
      if (__ao_starts_with (envp[i], "LD_PRELOAD="))
	continue;
      if (__ao_starts_with (envp[i], "LD_LIBRARY_PATH="))
	{
	  if (built_ld)
	    continue;
	  /* Keep only non-Linux (HarmonyOS host) entries if any exist */
	  const char *val = envp[i] + 16;
	  size_t pos = 0;
	  static const char pfx[] = "LD_LIBRARY_PATH=";
	  if (ld_buf_sz > sizeof (pfx))
	    {
	      __ao_memcpy (ld_buf, pfx, sizeof (pfx) - 1);
	      pos = sizeof (pfx) - 1;
	      size_t kept = 0;
	      const char *p = val;
	      while (*p != '\0')
		{
		  const char *q = p;
		  while (*q != '\0' && *q != ':')
		    q++;
		  size_t plen = (size_t) (q - p);
		  if (plen > 0 && !__ao_is_linux_lib_entry (p, plen, root)
		      && pos + plen + 2 < ld_buf_sz)
		    {
		      if (kept > 0)
			ld_buf[pos++] = ':';
		      __ao_memcpy (ld_buf + pos, p, plen);
		      pos += plen;
		      kept++;
		    }
		  p = (*q == ':') ? (q + 1) : q;
		}
	      if (kept > 0)
		{
		  ld_buf[pos] = '\0';
		  out_env[k++] = ld_buf;
		  built_ld = 1;
		}
	    }
	  continue;
	}
      out_env[k++] = envp[i];
    }
  out_env[k] = NULL;
  return out_env;
}

static inline int
__ao_is_aarch64_elf (const char *path)
{
  long fd = __ao_raw_svc6 (56 /* openat */, -100, (long) (uintptr_t) path,
			   0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
  if (fd < 0)
    return 0;
  uint8_t hdr[20];
  long n = __ao_raw_svc6 (63 /* read */, fd, (long) (uintptr_t) hdr, 20, 0, 0, 0);
  __ao_raw_svc6 (57 /* close */, fd, 0, 0, 0, 0, 0);
  if (n < 20)
    return 0;
  if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F')
    return 0;
  if (hdr[4] != 2 || hdr[5] != 1) /* ELFCLASS64, ELFDATA2LSB */
    return 0;
  uint16_t e_type = (uint16_t) (hdr[16] | ((uint16_t) hdr[17] << 8));
  uint16_t e_mach = (uint16_t) (hdr[18] | ((uint16_t) hdr[19] << 8));
  return (e_type == 2 || e_type == 3) && e_mach == 183;
}

/*
 * Smart execve() wrapper:
 *   1. Translates target path under apt-ohos root.
 *   2. For `#!` scripts whose interpreter is a Linux FHS path (e.g. `#!/bin/bash`
 *      or `#!/usr/bin/env python3`), transparently invokes the translated
 *      interpreter without modifying the script file on disk.
 *   3. If kernel execve returns -ENOENT/-EPERM/-EINVAL on an executable AArch64
 *      ELF (e.g. freshly downloaded binary, `go build`, `cargo build`), invokes
 *      `apt-ohos relocate --virtual --follow` once and retries execve.
 * Returns raw negative errno on failure (never returns on success).
 */
static inline long
__apt_ohos_execve_raw (const char *orig_path, char *const argv[], char *const envp[])
{
  if (orig_path == NULL)
    return __ao_raw_svc6 (221, 0, (long) (uintptr_t) argv,
			  (long) (uintptr_t) envp, 0, 0, 0);

  char tr_buf[4096];
  const char *tr_path = __apt_ohos_translate (orig_path, tr_buf, sizeof (tr_buf));

  /* 1. Transparent shebang interpreter translation (non-destructive) */
  if (__apt_ohos_active (__apt_ohos_get_root ())
      && __ao_raw_svc6 (48 /* faccessat */, -100, (long) (uintptr_t) tr_path,
			1 /* X_OK */, 0, 0, 0) == 0)
    {
      long fd = __ao_raw_svc6 (56 /* openat */, -100, (long) (uintptr_t) tr_path,
			       0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
      if (fd >= 0)
	{
	  char shdr[256];
	  long n = __ao_raw_svc6 (63 /* read */, fd, (long) (uintptr_t) shdr,
				  (long) (sizeof (shdr) - 1), 0, 0, 0);
	  __ao_raw_svc6 (57 /* close */, fd, 0, 0, 0, 0, 0);
	  if (n >= 4 && shdr[0] == '#' && shdr[1] == '!')
	    {
	      shdr[n] = '\0';
	      size_t line_end = 0;
	      while (line_end < (size_t) n && shdr[line_end] != '\n'
		     && shdr[line_end] != '\r')
		line_end++;
	      shdr[line_end] = '\0';

	      size_t p = 2;
	      while (p < line_end && (shdr[p] == ' ' || shdr[p] == '\t'))
		p++;
	      if (p < line_end && shdr[p] == '/')
		{
		  size_t istart = p;
		  while (p < line_end && shdr[p] != ' ' && shdr[p] != '\t')
		    p++;
		  char saved = shdr[p];
		  shdr[p] = '\0';
		  const char *interp = shdr + istart;

		  char mapped_interp_buf[4096];
		  const char *mapped_interp = __apt_ohos_translate (
		      interp, mapped_interp_buf, sizeof (mapped_interp_buf));
		  if (mapped_interp != interp)
		    {
		      /* Extract optional single argument (Linux binfmt_script rule) */
		      char *opt_arg = NULL;
		      if (saved != '\0')
			{
			  size_t astart = p + 1;
			  while (astart < line_end
				 && (shdr[astart] == ' ' || shdr[astart] == '\t'))
			    astart++;
			  size_t aend = line_end;
			  while (aend > astart
				 && (shdr[aend - 1] == ' ' || shdr[aend - 1] == '\t'))
			    aend--;
			  if (aend > astart)
			    {
			      shdr[aend] = '\0';
			      opt_arg = shdr + astart;
			    }
			}

		      int argc = 0;
		      if (argv != NULL)
			while (argv[argc] != NULL && argc < 1018)
			  argc++;
		      if (argv == NULL || argv[argc] == NULL)
			{
			  char *new_argv[1024];
			  int k = 0;
			  new_argv[k++] = (char *) mapped_interp;
			  if (opt_arg != NULL)
			    new_argv[k++] = opt_arg;
			  new_argv[k++] = (char *) orig_path;
			  for (int i = 1; i < argc; i++)
			    new_argv[k++] = argv[i];
			  new_argv[k] = NULL;
			  char *sh_envp[1024];
			  char sh_ldbuf[4096];
			  char *const *eff_sh_envp = __apt_ohos_sanitize_env_for_musl (
			      mapped_interp, envp, sh_envp, 1024,
			      sh_ldbuf, sizeof (sh_ldbuf));
			  long sr = __ao_raw_svc6 (221 /* execve */,
						   (long) (uintptr_t) mapped_interp,
						   (long) (uintptr_t) new_argv,
						   (long) (uintptr_t) eff_sh_envp,
						   0, 0, 0);
			  /* Fall through only if mapped_interp itself needed signing */
			  if (sr != -1 && sr != -2)
			    return sr;
			}
		    }
		}
	    }
	}
    }

  /* 2. Universal Chromium/Electron/CEF --no-sandbox injection + normal execve */
  char *ns_argv[1024];
  char *const *exec_argv = argv;
  if (__apt_ohos_needs_no_sandbox (tr_path, argv))
    {
      int argc = 0;
      while (argv[argc] != NULL && argc < 1020)
	argc++;
      if (argv[argc] == NULL)
	{
	  ns_argv[0] = argv[0];
	  ns_argv[1] = (char *) "--no-sandbox";
	  for (int i = 1; i < argc; i++)
	    ns_argv[i + 1] = argv[i];
	  ns_argv[argc + 1] = NULL;
	  exec_argv = ns_argv;
	}
    }

  char *musl_envp[1024];
  char musl_ldbuf[4096];
  char *const *exec_envp = __apt_ohos_sanitize_env_for_musl (
      tr_path, envp, musl_envp, 1024, musl_ldbuf, sizeof (musl_ldbuf));

  long r = __ao_raw_svc6 (221 /* execve */, (long) (uintptr_t) tr_path,
			  (long) (uintptr_t) exec_argv, (long) (uintptr_t) exec_envp,
			  0, 0, 0);

  /* 3. Auto-relocate & self-sign on first exec of external/unsigned AArch64 ELF */
  if ((r == -2 /* ENOENT */ || r == -1 /* EPERM */ || r == -13 /* EACCES */ || r == -22 /* EINVAL */)
      && __apt_ohos_active (__apt_ohos_get_root ())
      && !__ao_ends_with (tr_path, "/usr/libexec/apt-ohos")
      && !__ao_ends_with (tr_path, "/rt/bin/apt-ohos")
      && __ao_raw_svc6 (48 /* faccessat */, -100, (long) (uintptr_t) tr_path,
			1 /* X_OK */, 0, 0, 0) == 0
      && __ao_is_aarch64_elf (tr_path))
    {
      if (__apt_ohos_run_tool ("relocate", "--virtual", "--follow", tr_path) == 0)
	{
	  r = __ao_raw_svc6 (221 /* execve */, (long) (uintptr_t) tr_path,
			     (long) (uintptr_t) exec_argv, (long) (uintptr_t) exec_envp,
			     0, 0, 0);
	}
    }

  return r;
}

#if defined (IS_IN) && IS_IN (libc)
/*
 * On-demand auto-start for apt-ohos-gui / apt-ohos-gpu when any Linux app
 * connects to /tmp/.X11-unix/X1 or /tmp/.virgl_test before the service is up.
 * Runs systemctl with virtual APT_OHOS_UID=0 (like systemd socket activation),
 * and apt-ohos-gui.service drops to User=harmonyos (uid=1000).
 */
static inline int
__apt_ohos_autostart_service (const char *svc)
{
  const char *root = __apt_ohos_get_root ();
  if (!__apt_ohos_active (root))
    return -1;

  size_t rlen = __ao_strlen (root);
  static const char bash_rel[] = "/bin/bash";
  static const char sctl_rel[] = "/usr/bin/systemctl";
  if (rlen + sizeof (sctl_rel) >= 4096)
    return -1;

  char bash_path[4096];
  char sctl_path[4096];
  __ao_memcpy (bash_path, root, rlen);
  __ao_memcpy (bash_path + rlen, bash_rel, sizeof (bash_rel));
  __ao_memcpy (sctl_path, root, rlen);
  __ao_memcpy (sctl_path + rlen, sctl_rel, sizeof (sctl_rel));

  /* Skip if systemctl is not installed */
  if (__ao_raw_svc6 (48 /* faccessat */, -100, (long) (uintptr_t) sctl_path,
		     1 /* X_OK */, 0, 0, 0) != 0)
    return -1;

  long pid = __ao_raw_svc6 (220 /* clone */, 17 /* SIGCHLD */, 0, 0, 0, 0, 0);
  if (pid < 0)
    return -1;
  if (pid == 0)
    {
      long devnull = __ao_raw_svc6 (56 /* openat */, -100,
				    (long) (uintptr_t) "/dev/null", 2 /* O_RDWR */,
				    0, 0, 0);
      if (devnull >= 0)
	{
	  __ao_raw_svc6 (24 /* dup3 */, devnull, 0, 0, 0, 0, 0);
	  __ao_raw_svc6 (24 /* dup3 */, devnull, 1, 0, 0, 0, 0);
	  __ao_raw_svc6 (24 /* dup3 */, devnull, 2, 0, 0, 0, 0);
	  if (devnull > 2)
	    __ao_raw_svc6 (57 /* close */, devnull, 0, 0, 0, 0, 0);
	}
      char *argv[5];
      argv[0] = bash_path;
      argv[1] = sctl_path;
      argv[2] = (char *) "start";
      argv[3] = (char *) svc;
      argv[4] = NULL;
      extern char **__environ;
      char *svc_envp[512];
      size_t k = 0;
      if (__environ != NULL)
	{
	  for (size_t i = 0; __environ[i] != NULL && k < 508; i++)
	    {
	      if (__ao_starts_with (__environ[i], "APT_OHOS_UID=")
		  || __ao_starts_with (__environ[i], "APT_OHOS_GID="))
		continue;
	      svc_envp[k++] = __environ[i];
	    }
	}
      svc_envp[k++] = (char *) "APT_OHOS_UID=0";
      svc_envp[k++] = (char *) "APT_OHOS_GID=0";
      svc_envp[k] = NULL;
      __ao_raw_svc6 (221 /* execve */, (long) (uintptr_t) bash_path,
		     (long) (uintptr_t) argv, (long) (uintptr_t) svc_envp, 0, 0, 0);
      __ao_raw_svc6 (94 /* exit_group */, 127, 0, 0, 0, 0, 0);
      for (;;) {}
    }

  int status = 0;
  for (;;)
    {
      long wr = __ao_raw_svc6 (260 /* wait4 */, pid, (long) (uintptr_t) &status,
			       0, 0, 0, 0);
      if (wr == -4 /* -EINTR */)
	continue;
      break;
    }
  return 0;
}
#endif

#endif /* _APT_OHOS_PATH_H */
