/*
 * apt-ohos user-space SysV Shared Memory emulation (P2 #8).
 *
 * HongMeng Kernel blocks kernel SysV IPC syscalls (shmget/shmat/shmdt/shmctl)
 * with SIGSYS. This module implements real, cross-process MAP_SHARED SysV SHM
 * backed by files under `<root>/tmp/.apt-ohos-shm/` so PostgreSQL and other
 * SysV SHM applications work seamlessly across fork() and unrelated processes.
 */

#include <apt_ohos_path.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sysdep.h>
#include <unistd.h>

#define AO_SHM_MAX_ATTACH 1024

struct ao_shm_meta
{
  key_t key;
  pid_t cpid;
  size_t orig_size;
  size_t mapped_size;
  mode_t mode;
  int removed;
  uid_t uid;
  gid_t gid;
};

struct ao_shm_att
{
  void *addr;
  size_t size;
  int shmid;
};

static volatile int g_shm_lock = 0;
static unsigned int g_shm_seq = 1;
static struct ao_shm_att g_shm_atts[AO_SHM_MAX_ATTACH];

static inline void
shm_lock (void)
{
  while (__atomic_exchange_n (&g_shm_lock, 1, __ATOMIC_ACQUIRE))
    __ao_raw_svc6 (124 /* sched_yield */, 0, 0, 0, 0, 0, 0);
}

static inline void
shm_unlock (void)
{
  __atomic_store_n (&g_shm_lock, 0, __ATOMIC_RELEASE);
}

static size_t
u64_to_dec (char *dst, uint64_t v)
{
  char tmp[24];
  size_t n = 0;
  do { tmp[n++] = (char) ('0' + (v % 10ULL)); v /= 10ULL; } while (v > 0);
  for (size_t i = 0; i < n; i++) dst[i] = tmp[n - 1 - i];
  dst[n] = '\0';
  return n;
}

static size_t
u32_to_hex (char *dst, uint32_t v)
{
  static const char hex[] = "0123456789abcdef";
  for (int i = 7; i >= 0; i--)
    dst[7 - i] = hex[(v >> (i * 4)) & 0xfU];
  dst[8] = '\0';
  return 8;
}

static int
shm_ensure_dir (char *dir_out, size_t dir_sz)
{
  const char *root = __apt_ohos_get_root ();
  const char *base = __apt_ohos_active (root) ? root : "";
  static const char sub[] = "/tmp/.apt-ohos-shm";
  size_t blen = __ao_strlen (base);
  if (blen + sizeof (sub) > dir_sz)
    return -1;
  __ao_memcpy (dir_out, base, blen);
  __ao_memcpy (dir_out + blen, sub, sizeof (sub));
  __ao_raw_svc6 (34 /* mkdirat */, -100, (long) (uintptr_t) dir_out, 0777, 0, 0, 0);
  return 0;
}

static void
shm_make_id_path (const char *dir, const char *prefix, int shmid,
		  char *out, size_t out_sz)
{
  size_t dlen = __ao_strlen (dir);
  size_t plen = __ao_strlen (prefix);
  if (dlen + 1 + plen + 24 > out_sz)
    {
      out[0] = '\0';
      return;
    }
  __ao_memcpy (out, dir, dlen);
  out[dlen] = '/';
  __ao_memcpy (out + dlen + 1, prefix, plen);
  u64_to_dec (out + dlen + 1 + plen, (uint64_t) (uint32_t) shmid);
}

static void
shm_make_key_path (const char *dir, key_t key, char *out, size_t out_sz)
{
  size_t dlen = __ao_strlen (dir);
  if (dlen + 16 > out_sz)
    {
      out[0] = '\0';
      return;
    }
  __ao_memcpy (out, dir, dlen);
  __ao_memcpy (out + dlen, "/key.", 5);
  u32_to_hex (out + dlen + 5, (uint32_t) key);
}

static int
shm_read_meta (const char *dir, int shmid, struct ao_shm_meta *meta)
{
  char mpath[512];
  shm_make_id_path (dir, "meta.", shmid, mpath, sizeof (mpath));
  long fd = __ao_raw_svc6 (56 /* openat */, -100, (long) (uintptr_t) mpath,
			   O_RDONLY | O_CLOEXEC, 0, 0, 0);
  if (fd < 0)
    return -1;
  long n = __ao_raw_svc6 (63 /* read */, fd, (long) (uintptr_t) meta,
			  (long) sizeof (*meta), 0, 0, 0);
  __ao_raw_svc6 (57 /* close */, fd, 0, 0, 0, 0, 0);
  return (n == (long) sizeof (*meta)) ? 0 : -1;
}

static int
shm_write_meta (const char *dir, int shmid, const struct ao_shm_meta *meta)
{
  char mpath[512];
  shm_make_id_path (dir, "meta.", shmid, mpath, sizeof (mpath));
  long fd = __ao_raw_svc6 (56 /* openat */, -100, (long) (uintptr_t) mpath,
			   O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600, 0, 0);
  if (fd < 0)
    return -1;
  long n = __ao_raw_svc6 (64 /* write */, fd, (long) (uintptr_t) meta,
			  (long) sizeof (*meta), 0, 0, 0);
  __ao_raw_svc6 (57 /* close */, fd, 0, 0, 0, 0, 0);
  return (n == (long) sizeof (*meta)) ? 0 : -1;
}

static int
shm_unlink_id (const char *dir, int shmid)
{
  char dpath[512], mpath[512];
  shm_make_id_path (dir, "id.", shmid, dpath, sizeof (dpath));
  shm_make_id_path (dir, "meta.", shmid, mpath, sizeof (mpath));
  long ur = __ao_raw_svc6 (35, -100, (long) (uintptr_t) dpath, 0, 0, 0, 0);
  __ao_raw_svc6 (35, -100, (long) (uintptr_t) mpath, 0, 0, 0, 0);
  return (ur < 0 && ur != -ENOENT) ? (int) ur : 0;
}

struct ao_linux_dirent64
{
  uint64_t d_ino;
  int64_t d_off;
  uint16_t d_reclen;
  uint8_t d_type;
  char d_name[];
};

static int
parse_dec_int (const char *s)
{
  if (s == NULL || *s < '0' || *s > '9')
    return -1;
  uint64_t v = 0;
  while (*s >= '0' && *s <= '9')
    {
      v = v * 10ULL + (uint64_t) (*s - '0');
      if (v > 0x7fffffffULL)
	return -1;
      s++;
    }
  return (*s == '\0') ? (int) v : -1;
}

static void
shm_gc_stale (const char *dir)
{
  long dfd = __ao_raw_svc6 (56 /* openat */, -100, (long) (uintptr_t) dir,
			    O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
  if (dfd < 0)
    return;
  char buf[2048];
  int cleaned = 0;
  for (int rounds = 0; rounds < 8 && cleaned < 64; rounds++)
    {
      long n = __ao_raw_svc6 (61 /* getdents64 */, dfd, (long) (uintptr_t) buf,
			      (long) sizeof (buf), 0, 0, 0);
      if (n <= 0)
	break;
      long pos = 0;
      while (pos < n)
	{
	  struct ao_linux_dirent64 *de = (struct ao_linux_dirent64 *) (buf + pos);
	  if (de->d_reclen == 0)
	    break;
	  pos += de->d_reclen;
	  if (de->d_name[0] == 'm' && de->d_name[1] == 'e' && de->d_name[2] == 't'
	      && de->d_name[3] == 'a' && de->d_name[4] == '.')
	    {
	      int id = parse_dec_int (de->d_name + 5);
	      if (id > 0)
		{
		  struct ao_shm_meta meta;
		  if (shm_read_meta (dir, id, &meta) == 0 && meta.removed != 0
		      && (meta.cpid <= 0
			  || __ao_raw_svc6 (129 /* kill */, meta.cpid, 0, 0, 0, 0, 0) == -ESRCH))
		    {
		      shm_unlink_id (dir, id);
		      cleaned++;
		    }
		}
	    }
	}
    }
  __ao_raw_svc6 (57 /* close */, dfd, 0, 0, 0, 0, 0);
}

attribute_hidden int
__apt_ohos_shmget (key_t key, size_t size, int shmflg)
{
  char dir[400];
  if (shm_ensure_dir (dir, sizeof (dir)) != 0)
    {
      __set_errno (ENOSPC);
      return -1;
    }

  if ((g_shm_seq & 31U) == 1U)
    shm_gc_stale (dir);

  if (key != IPC_PRIVATE)
    {
      char kpath[512];
      shm_make_key_path (dir, key, kpath, sizeof (kpath));
      long kfd = __ao_raw_svc6 (56, -100, (long) (uintptr_t) kpath,
				O_RDONLY | O_CLOEXEC, 0, 0, 0);
      if (kfd >= 0)
	{
	  int existing_id = -1;
	  long n = __ao_raw_svc6 (63, kfd, (long) (uintptr_t) &existing_id,
				  (long) sizeof (existing_id), 0, 0, 0);
	  __ao_raw_svc6 (57, kfd, 0, 0, 0, 0, 0);
	  if (n == (long) sizeof (existing_id) && existing_id > 0)
	    {
	      struct ao_shm_meta meta;
	      char dpath[512];
	      shm_make_id_path (dir, "id.", existing_id, dpath, sizeof (dpath));
	      if (shm_read_meta (dir, existing_id, &meta) == 0
		  && __ao_raw_svc6 (48 /* faccessat */, -100,
				    (long) (uintptr_t) dpath, 0, 0, 0, 0) == 0)
		{
		  if ((shmflg & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL))
		    {
		      __set_errno (EEXIST);
		      return -1;
		    }
		  if (size > meta.mapped_size)
		    {
		      __set_errno (EINVAL);
		      return -1;
		    }
		  return existing_id;
		}
	    }
	  /* Stale key file -> remove */
	  __ao_raw_svc6 (35 /* unlinkat */, -100, (long) (uintptr_t) kpath, 0, 0, 0, 0);
	}
      if (!(shmflg & IPC_CREAT))
	{
	  __set_errno (ENOENT);
	  return -1;
	}
    }

  if (size == 0)
    {
      __set_errno (EINVAL);
      return -1;
    }

  size_t mapped_sz = (size + 4095ULL) & ~4095ULL;
  mode_t mode = (mode_t) (shmflg & 0777);
  if (mode == 0)
    mode = 0600;

  long pid = __ao_raw_svc6 (172 /* getpid */, 0, 0, 0, 0, 0, 0);
  int shmid = -1;
  long fd = -1;
  char dpath[512];

  for (int tries = 0; tries < 256; tries++)
    {
      unsigned int seq = __atomic_fetch_add (&g_shm_seq, 1, __ATOMIC_RELAXED);
      int cand = (int) ((((unsigned int) pid & 0x3fffU) << 16)
			| (seq & 0xffffU)) + 0x10000;
      if (cand <= 0)
	cand = (int) (seq & 0x7fffffffU) + 1;
      shm_make_id_path (dir, "id.", cand, dpath, sizeof (dpath));
      fd = __ao_raw_svc6 (56, -100, (long) (uintptr_t) dpath,
			  O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
			  (long) (mode | 0600), 0, 0);
      if (fd >= 0)
	{
	  shmid = cand;
	  break;
	}
      if (fd != -EEXIST)
	{
	  __set_errno ((int) (-fd));
	  return -1;
	}
    }

  if (fd < 0 || shmid <= 0)
    {
      __set_errno (ENOSPC);
      return -1;
    }

  long tr = __ao_raw_svc6 (46 /* ftruncate */, fd, (long) mapped_sz, 0, 0, 0, 0);
  __ao_raw_svc6 (57, fd, 0, 0, 0, 0, 0);
  if (tr < 0)
    {
      __ao_raw_svc6 (35, -100, (long) (uintptr_t) dpath, 0, 0, 0, 0);
      __set_errno ((int) (-tr));
      return -1;
    }

  struct ao_shm_meta meta;
  meta.key = key;
  meta.cpid = (pid_t) pid;
  meta.orig_size = size;
  meta.mapped_size = mapped_sz;
  meta.mode = mode;
  meta.removed = 0;
#if defined (IS_IN) && IS_IN (libc)
  meta.uid = __apt_ohos_ids.euid;
  meta.gid = __apt_ohos_ids.egid;
#else
  meta.uid = 1000U;
  meta.gid = 1000U;
#endif
  shm_write_meta (dir, shmid, &meta);

  if (key != IPC_PRIVATE)
    {
      char kpath[512];
      shm_make_key_path (dir, key, kpath, sizeof (kpath));
      long kfd = __ao_raw_svc6 (56, -100, (long) (uintptr_t) kpath,
				O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
				0600, 0, 0);
      if (kfd >= 0)
	{
	  __ao_raw_svc6 (64, kfd, (long) (uintptr_t) &shmid,
			 (long) sizeof (shmid), 0, 0, 0);
	  __ao_raw_svc6 (57, kfd, 0, 0, 0, 0, 0);
	}
    }

  return shmid;
}

attribute_hidden void *
__apt_ohos_shmat (int shmid, const void *shmaddr, int shmflg)
{
  if (shmid <= 0)
    {
      __set_errno (EINVAL);
      return (void *) -1;
    }

  char dir[400];
  if (shm_ensure_dir (dir, sizeof (dir)) != 0)
    {
      __set_errno (EINVAL);
      return (void *) -1;
    }

  char dpath[512];
  shm_make_id_path (dir, "id.", shmid, dpath, sizeof (dpath));
  int oflag = ((shmflg & SHM_RDONLY) ? O_RDONLY : O_RDWR) | O_CLOEXEC;
  long fd = __ao_raw_svc6 (56, -100, (long) (uintptr_t) dpath, oflag, 0, 0, 0);
  if (fd < 0)
    {
      __set_errno (EINVAL);
      return (void *) -1;
    }

  struct stat st;
  long sr = __ao_raw_svc6 (80 /* fstat */, fd, (long) (uintptr_t) &st, 0, 0, 0, 0);
  if (sr < 0 || st.st_size <= 0)
    {
      __ao_raw_svc6 (57, fd, 0, 0, 0, 0, 0);
      __set_errno (EINVAL);
      return (void *) -1;
    }

  int prot = (shmflg & SHM_RDONLY) ? PROT_READ : (PROT_READ | PROT_WRITE);
  int mflags = MAP_SHARED;
  if (shmaddr != NULL && (shmflg & SHM_REMAP))
    mflags |= MAP_FIXED;

  long m = __ao_raw_svc6 (222 /* mmap */, (long) (uintptr_t) shmaddr,
			  (long) st.st_size, prot, mflags, fd, 0);
  __ao_raw_svc6 (57, fd, 0, 0, 0, 0, 0);
  if (m < 0 && m >= -4095)
    {
      __set_errno ((int) (-m));
      return (void *) -1;
    }

  void *addr = (void *) (uintptr_t) m;
  shm_lock ();
  for (int i = 0; i < AO_SHM_MAX_ATTACH; i++)
    {
      if (g_shm_atts[i].addr == NULL)
	{
	  g_shm_atts[i].addr = addr;
	  g_shm_atts[i].size = (size_t) st.st_size;
	  g_shm_atts[i].shmid = shmid;
	  break;
	}
    }
  shm_unlock ();
  return addr;
}

attribute_hidden int
__apt_ohos_shmdt (const void *shmaddr)
{
  if (shmaddr == NULL)
    {
      __set_errno (EINVAL);
      return -1;
    }

  size_t sz = 0;
  int detached_id = 0;
  unsigned int rem_local = 0;
  shm_lock ();
  for (int i = 0; i < AO_SHM_MAX_ATTACH; i++)
    {
      if (g_shm_atts[i].addr == shmaddr)
	{
	  sz = g_shm_atts[i].size;
	  detached_id = g_shm_atts[i].shmid;
	  g_shm_atts[i].addr = NULL;
	  g_shm_atts[i].size = 0;
	  g_shm_atts[i].shmid = 0;
	  break;
	}
    }
  if (detached_id > 0)
    {
      for (int i = 0; i < AO_SHM_MAX_ATTACH; i++)
	if (g_shm_atts[i].addr != NULL && g_shm_atts[i].shmid == detached_id)
	  rem_local++;
    }
  shm_unlock ();

  if (sz == 0)
    {
      __set_errno (EINVAL);
      return -1;
    }

  long ur = __ao_raw_svc6 (215 /* munmap */, (long) (uintptr_t) shmaddr,
			   (long) sz, 0, 0, 0, 0);
  if (ur < 0)
    {
      __set_errno ((int) (-ur));
      return -1;
    }

  /* Deferred IPC_RMID cleanup: if another process (e.g. Xtigervnc after XShmDetach)
     detaches or the creator has already exited, remove the backing files now. */
  if (detached_id > 0 && rem_local == 0)
    {
      char dir[400];
      struct ao_shm_meta meta;
      if (shm_ensure_dir (dir, sizeof (dir)) == 0
	  && shm_read_meta (dir, detached_id, &meta) == 0
	  && meta.removed != 0)
	{
	  long my_pid = __ao_raw_svc6 (172 /* getpid */, 0, 0, 0, 0, 0, 0);
	  if (meta.cpid <= 0 || meta.cpid != (pid_t) my_pid
	      || __ao_raw_svc6 (129 /* kill */, meta.cpid, 0, 0, 0, 0, 0) == -ESRCH)
	    shm_unlink_id (dir, detached_id);
	}
    }
  return 0;
}

attribute_hidden int
__apt_ohos_shmctl (int shmid, int cmd, struct shmid_ds *buf)
{
  cmd &= ~0x100; /* strip __IPC_64 */

  if (cmd == IPC_INFO || cmd == SHM_INFO)
    {
      if (buf != NULL)
	{
	  struct shminfo *si = (struct shminfo *) buf;
	  si->shmmax = 256UL * 1024UL * 1024UL;
	  si->shmmin = 1;
	  si->shmmni = 4096;
	  si->shmseg = 4096;
	  si->shmall = 65536;
	}
      return 0;
    }

  if (shmid <= 0)
    {
      __set_errno (EINVAL);
      return -1;
    }

  char dir[400];
  if (shm_ensure_dir (dir, sizeof (dir)) != 0)
    {
      __set_errno (EINVAL);
      return -1;
    }

  if (cmd == IPC_RMID)
    {
      /* Linux SysV SHM semantics (relied on by GTK3/GTK4/Cairo/Mesa/MIT-SHM):
         marking IPC_RMID immediately removes the key lookup entry, but keeps
         the shmid attachable until attached processes detach or creator exits! */
      struct ao_shm_meta meta;
      int have_meta = (shm_read_meta (dir, shmid, &meta) == 0);
      if (have_meta && meta.key != IPC_PRIVATE)
	{
	  char kpath[512];
	  shm_make_key_path (dir, meta.key, kpath, sizeof (kpath));
	  __ao_raw_svc6 (35, -100, (long) (uintptr_t) kpath, 0, 0, 0, 0);
	}
      unsigned int local_att = 0;
      shm_lock ();
      for (int i = 0; i < AO_SHM_MAX_ATTACH; i++)
	if (g_shm_atts[i].addr != NULL && g_shm_atts[i].shmid == shmid)
	  local_att++;
      shm_unlock ();

      int creator_alive = (have_meta && meta.cpid > 0
			   && __ao_raw_svc6 (129 /* kill */, meta.cpid, 0, 0, 0, 0, 0) == 0);
      if (have_meta && (local_att > 0 || creator_alive))
	{
	  meta.removed = 1;
	  shm_write_meta (dir, shmid, &meta);
	  return 0;
	}
      int ur = shm_unlink_id (dir, shmid);
      if (ur < 0)
	{
	  __set_errno (-ur);
	  return -1;
	}
      return 0;
    }

  if (cmd == IPC_SET || cmd == SHM_LOCK || cmd == SHM_UNLOCK)
    return 0;

  if (cmd == IPC_STAT || cmd == SHM_STAT || cmd == SHM_STAT_ANY)
    {
      if (buf == NULL)
	{
	  __set_errno (EFAULT);
	  return -1;
	}
      struct ao_shm_meta meta;
      int have_meta = (shm_read_meta (dir, shmid, &meta) == 0);
      unsigned int local_att = 0;
      size_t local_sz = 0;
      shm_lock ();
      for (int i = 0; i < AO_SHM_MAX_ATTACH; i++)
	{
	  if (g_shm_atts[i].addr != NULL && g_shm_atts[i].shmid == shmid)
	    {
	      local_att++;
	      local_sz = g_shm_atts[i].size;
	    }
	}
      shm_unlock ();

      if (!have_meta && local_att == 0)
	{
	  __set_errno (EINVAL);
	  return -1;
	}

      for (size_t i = 0; i < sizeof (*buf); i++)
	((char *) buf)[i] = 0;

#if defined (IS_IN) && IS_IN (libc)
      uid_t cur_uid = __apt_ohos_ids.euid;
      gid_t cur_gid = __apt_ohos_ids.egid;
#else
      uid_t cur_uid = 1000U;
      gid_t cur_gid = 1000U;
#endif
      buf->shm_perm.__key = have_meta ? meta.key : IPC_PRIVATE;
      buf->shm_perm.uid = have_meta ? meta.uid : cur_uid;
      buf->shm_perm.gid = have_meta ? meta.gid : cur_gid;
      buf->shm_perm.cuid = buf->shm_perm.uid;
      buf->shm_perm.cgid = buf->shm_perm.gid;
      buf->shm_perm.mode = (have_meta ? meta.mode : 0600)
			   | ((have_meta && meta.removed) ? 01000 /* SHM_DEST */ : 0);
      buf->shm_segsz = have_meta ? meta.orig_size : local_sz;
      buf->shm_cpid = have_meta ? meta.cpid : (pid_t) __ao_raw_svc6 (172, 0, 0, 0, 0, 0, 0);
      buf->shm_lpid = buf->shm_cpid;
      if (local_att > 0)
	buf->shm_nattch = local_att;
      else if (have_meta && meta.cpid > 0
	       && __ao_raw_svc6 (129 /* kill */, meta.cpid, 0, 0, 0, 0, 0) == 0)
	buf->shm_nattch = 1;
      else
	buf->shm_nattch = 0;
      return (cmd == SHM_STAT || cmd == SHM_STAT_ANY) ? shmid : 0;
    }

  __set_errno (EINVAL);
  return -1;
}

/*
 * Indirect syscall(nr, ...) dispatcher for AArch64 (called via tail-call from
 * sysdeps/unix/sysv/linux/aarch64/syscall.S with all 7 register args x0..x6).
 * Translates FHS paths (e.g. libuv/Node.js/Electron/Rust syscall(SYS_statx),
 * openat2, renameat2, faccessat2), normalizes stat/uid/gid, routes SysV SHM,
 * and shields HongMeng Kernel SIGSYS-blocked syscalls -> ENOSYS.
 */
static inline int
ao_is_sigsys_blocked (long nr)
{
  if (nr == 18 || nr == 51 || nr == 58 || nr == 89 || nr == 97 || nr == 100
      || nr == 112 || nr == 145 || nr == 162 || nr == 171 || nr == 234
      || nr == 268 || nr == 280)
    return 1;
  if ((nr >= 39 && nr <= 42) || (nr >= 104 && nr <= 106)
      || (nr >= 142 && nr <= 143) || (nr >= 180 && nr <= 186)
      || (nr >= 188 && nr <= 190) || (nr >= 192 && nr <= 193)
      || (nr >= 217 && nr <= 219) || (nr >= 224 && nr <= 225)
      || (nr >= 236 && nr <= 239) || (nr >= 244 && nr <= 259)
      || (nr >= 262 && nr <= 266) || (nr >= 272 && nr <= 273)
      || (nr >= 288 && nr <= 290) || (nr >= 292 && nr <= 423)
      || (nr >= 426 && nr <= 433) || (nr >= 435 && nr <= 437 && nr != 437)
      || (nr >= 441 && nr <= 470 && nr != 452))
    return 1;
  return 0;
}

static inline long
ao_ret (long r)
{
  if ((unsigned long) r >= (unsigned long) -4095L)
    {
      __set_errno ((int) (-r));
      return -1;
    }
  return r;
}

attribute_hidden long int
__apt_ohos_syscall_c (long int nr, long int a0, long int a1, long int a2,
		      long int a3, long int a4, long int a5)
{
  int active = __apt_ohos_active (__apt_ohos_get_root ());

  /* Virtualized UID/GID & SysV SHM */
  if (active)
    {
      switch (nr)
	{
	case 174: return (long) __apt_ohos_ids.ruid;
	case 175: return (long) __apt_ohos_ids.euid;
	case 176: return (long) __apt_ohos_ids.rgid;
	case 177: return (long) __apt_ohos_ids.egid;
	case 151: return (long) __apt_ohos_ids.euid;
	case 152: return (long) __apt_ohos_ids.egid;
	case 194: return (long) __apt_ohos_shmget ((key_t) a0, (size_t) a1, (int) a2);
	case 195: return (long) __apt_ohos_shmctl ((int) a0, (int) a1, (struct shmid_ds *) (uintptr_t) a2);
	case 196: return (long) (uintptr_t) __apt_ohos_shmat ((int) a0, (const void *) (uintptr_t) a1, (int) a2);
	case 197: return (long) __apt_ohos_shmdt ((const void *) (uintptr_t) a0);
	default: break;
	}
    }

  if (ao_is_sigsys_blocked (nr))
    {
      __set_errno (ENOSYS);
      return -1;
    }

  if (!active)
    return ao_ret (__ao_raw_svc6 (nr, a0, a1, a2, a3, a4, a5));

  /* Path-translating indirect syscalls */
  switch (nr)
    {
    case 291: /* statx */
      {
	const char *p = __apt_ohos_clamp_root_dotdot ((int) a0, (const char *) (uintptr_t) a1);
	char b1[4096];
	p = __apt_ohos_translate (p, b1, sizeof (b1));
	long r = __ao_raw_svc6 (291, a0, (long) (uintptr_t) p, a2, a3, a4, 0);
	if (r == 0 && a4 != 0)
	  {
	    uint8_t *stx = (uint8_t *) (uintptr_t) a4;
	    uint32_t ogid = *(uint32_t *) (stx + 24);
	    __apt_ohos_fix_stat_mode_u16 (p, ogid, (uint16_t *) (stx + 28));
	    __apt_ohos_fix_stat_ids_at ((int) a0, p,
					(uint32_t *) (stx + 20), (uint32_t *) (stx + 24));
	  }
	return ao_ret (r);
      }

    case 79: /* newfstatat */
      {
	const char *p = __apt_ohos_clamp_root_dotdot ((int) a0, (const char *) (uintptr_t) a1);
	char b1[4096];
	p = __apt_ohos_translate (p, b1, sizeof (b1));
	long r = __ao_raw_svc6 (79, a0, (long) (uintptr_t) p, a2, a3, 0, 0);
	if (r == 0 && a2 != 0)
	  {
	    uint8_t *st = (uint8_t *) (uintptr_t) a2;
	    uint32_t ogid = *(uint32_t *) (st + 28);
	    __apt_ohos_fix_stat_mode (p, ogid, (mode_t *) (st + 16));
	    __apt_ohos_fix_stat_ids_at ((int) a0, p,
					(uint32_t *) (st + 24), (uint32_t *) (st + 28));
	  }
	return ao_ret (r);
      }

    case 80: /* fstat */
      {
	long r = __ao_raw_svc6 (80, a0, a1, 0, 0, 0, 0);
	if (r == 0 && a1 != 0)
	  {
	    uint8_t *st = (uint8_t *) (uintptr_t) a1;
	    uint32_t ogid = *(uint32_t *) (st + 28);
	    __apt_ohos_fix_fstat_mode ((int) a0, ogid, (mode_t *) (st + 16));
	    __apt_ohos_fix_fstat_ids ((int) a0,
				      (uint32_t *) (st + 24), (uint32_t *) (st + 28));
	  }
	return ao_ret (r);
      }

    case 56: /* openat */
      {
	char b1[4096];
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) a1, b1, sizeof (b1));
	if (((a2 & 3) != 0 || (a2 & (O_CREAT | O_TRUNC)) != 0)
	    && __apt_ohos_deny_write ((int) a0, p, (a2 & O_CREAT) ? 2 : 0))
	  {
	    __set_errno (EACCES);
	    return -1;
	  }
	long r = __ao_raw_svc6 (56, a0, (long) (uintptr_t) p, a2, a3, 0, 0);
	unsigned int smode = 0644;
	if ((r == -EPERM || r == -ETXTBSY)
	    && __apt_ohos_unlink_signed_for_trunc ((int) a0, p, (int) a2, &smode))
	  {
	    long nflags = a2 | O_CREAT;
	    long nmode = (a2 & O_CREAT) ? a3 : (long) smode;
	    r = __ao_raw_svc6 (56, a0, (long) (uintptr_t) p, nflags, nmode, 0, 0);
	  }
	return ao_ret (r);
      }

    case 48:  /* faccessat */
    case 439: /* faccessat2 */
      {
	char b1[4096];
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) a1, b1, sizeof (b1));
	if ((a2 & 2 /* W_OK */) != 0 && __apt_ohos_deny_write ((int) a0, p, 0))
	  {
	    __set_errno (EACCES);
	    return -1;
	  }
	return ao_ret (__ao_raw_svc6 (nr, a0, (long) (uintptr_t) p, a2, a3, a4, a5));
      }

    case 34:  /* mkdirat */
    case 35:  /* unlinkat */
      {
	char b1[4096];
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) a1, b1, sizeof (b1));
	if (__apt_ohos_deny_write ((int) a0, p, 1))
	  {
	    __set_errno (EACCES);
	    return -1;
	  }
	return ao_ret (__ao_raw_svc6 (nr, a0, (long) (uintptr_t) p, a2, a3, a4, a5));
      }

    case 437: /* openat2 */
    case 33:  /* mknodat */
    case 53:  /* fchmodat */
    case 88:  /* utimensat */
    case 281: /* execveat */
      {
	char b1[4096];
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) a1, b1, sizeof (b1));
	long r = __ao_raw_svc6 (nr, a0, (long) (uintptr_t) p, a2, a3, a4, a5);
	return ao_ret (r);
      }

    case 452: /* fchmodat2 -> fallback to fchmodat when flags==0, else ENOSYS */
      if (a3 == 0)
	{
	  char b1[4096];
	  const char *p = __apt_ohos_translate ((const char *) (uintptr_t) a1, b1, sizeof (b1));
	  return ao_ret (__ao_raw_svc6 (53, a0, (long) (uintptr_t) p, a2, 0, 0, 0));
	}
      __set_errno (ENOSYS);
      return -1;

    case 54: /* fchownat */
      {
	char b1[4096];
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) a1, b1, sizeof (b1));
	long r = __ao_raw_svc6 (54, a0, (long) (uintptr_t) p, a2, a3, a4, 0);
	if (r == -EPERM && __apt_ohos_allow_chown_eperm ((uid_t) a2, (gid_t) a3))
	  return 0;
	return ao_ret (r);
      }

    case 78: /* readlinkat */
      {
	const char *orig = (const char *) (uintptr_t) a1;
	char b1[4096];
	const char *p = __apt_ohos_translate (orig, b1, sizeof (b1));
	long r = __ao_raw_svc6 (78, a0, (long) (uintptr_t) p, a2, a3, 0, 0);
	if (r > 0)
	  r = (long) __apt_ohos_untranslate_link (orig, (char *) (uintptr_t) a2, (ssize_t) r);
	return ao_ret (r);
      }

    case 38:  /* renameat */
    case 276: /* renameat2 */
    case 37:  /* linkat */
      {
	char b1[4096], b2[4096];
	const char *p1 = __apt_ohos_translate ((const char *) (uintptr_t) a1, b1, sizeof (b1));
	const char *p2 = __apt_ohos_translate ((const char *) (uintptr_t) a3, b2, sizeof (b2));
	if (((nr == 38 || nr == 276) && __apt_ohos_deny_write ((int) a0, p1, 1))
	    || __apt_ohos_deny_write ((int) a2, p2, 1))
	  {
	    __set_errno (EACCES);
	    return -1;
	  }
	return ao_ret (__ao_raw_svc6 (nr, a0, (long) (uintptr_t) p1, a2, (long) (uintptr_t) p2, a4, a5));
      }

    case 36: /* symlinkat */
      {
	char b1[4096], b2[4096];
	const char *p1 = __apt_ohos_translate ((const char *) (uintptr_t) a0, b1, sizeof (b1));
	const char *p2 = __apt_ohos_translate ((const char *) (uintptr_t) a2, b2, sizeof (b2));
	return ao_ret (__ao_raw_svc6 (36, (long) (uintptr_t) p1, a1, (long) (uintptr_t) p2, 0, 0, 0));
      }

    case 221: /* execve */
      return ao_ret (__apt_ohos_execve_raw ((const char *) (uintptr_t) a0,
					    (char *const *) (uintptr_t) a1,
					    (char *const *) (uintptr_t) a2));

    case 49:  /* chdir */
    case 45:  /* truncate */
    case 43:  /* statfs */
    case 5: case 6: case 8: case 9: case 11: case 12: case 14: case 15: /* *xattr */
      {
	char b1[4096];
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) a0, b1, sizeof (b1));
	long r = __ao_raw_svc6 (nr, (long) (uintptr_t) p, a1, a2, a3, a4, a5);
	if ((nr == 5 || nr == 6) && r == -EPERM)
	  r = -EOPNOTSUPP;
	return ao_ret (r);
      }

    case 17: /* getcwd */
      {
	long r = __ao_raw_svc6 (17, a0, a1, 0, 0, 0, 0);
	if (r > 1 && a0 != 0)
	  r = (long) (__apt_ohos_untranslate_cwd ((char *) (uintptr_t) a0, (size_t) (r - 1)) + 1);
	return ao_ret (r);
      }

    default:
      return ao_ret (__ao_raw_svc6 (nr, a0, a1, a2, a3, a4, a5));
    }
}
