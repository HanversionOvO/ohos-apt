/*
 * apt-ohos dynamic Go (cgo) binary `svc #0` trampoline rewriter (P1 #4).
 *
 * Compiled into libc.so.6 with `-mgeneral-regs-only` so the syscall dispatcher
 * never touches FP/SIMD registers (v0..v31).
 *
 * Called once during libc initialization (__libc_init_first / _init_first).
 * Fast path for non-Go binaries (~5 us): checks /proc/self/exe for Go sections
 * (`.gopclntab`, `.note.go.buildid`, `.go.buildinfo`) and immediately returns
 * if absent.
 *
 * For dynamically-linked Go binaries (e.g. fzf, gh, kubectl, docker-cli),
 * remaps ONLY the main executable's PF_X PT_LOAD segments (never libc.so.6!)
 * and redirects Go runtime's direct `svc #0` instructions to a 128B-red-zone-safe
 * trampoline backed by our lock-free 32 KiB scratch stack pool, providing full
 * FHS path translation, getcwd reverse-mapping, smart execve, virtual root,
 * uname("Linux 6.8.0-ohos"), stat UID/GID + hmdfs .ssh mode normalization,
 * NETLINK_AUDIT fix, and blocked-syscall shielding.
 */

#include <apt_ohos_path.h>
#include <elf.h>
#include <ldsodefs.h>
#include <stddef.h>
#include <stdint.h>

#define GO_INSN_SVC0       0xd4000001U
#define GO_INSN_MOV_X8_139 0xd2801168U
#define GO_INSN_MOV_W8_139 0x52801168U

#define GO_SCRATCH_SLOTS   64
#define GO_SCRATCH_SIZE    32768
#define GO_MAX_EXEC_RANGES 64

static uint8_t *g_go_scratch_pool = NULL;
static volatile int g_go_scratch_busy[GO_SCRATCH_SLOTS];

extern void __apt_ohos_go_call_on_stack (void *new_sp,
					 void (*fn) (uint64_t *),
					 uint64_t *regs) attribute_hidden;
__asm__ (
    ".text\n"
    ".hidden __apt_ohos_go_call_on_stack\n"
    ".align 2\n"
    "__apt_ohos_go_call_on_stack:\n"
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

static int
go_strcmp (const char *a, const char *b)
{
  while (*a && *a == *b) { a++; b++; }
  return (unsigned char) *a - (unsigned char) *b;
}

static int
go_strncmp (const char *a, const char *b, size_t n)
{
  for (size_t i = 0; i < n; i++)
    {
      if (a[i] != b[i] || a[i] == '\0')
	return (unsigned char) a[i] - (unsigned char) b[i];
    }
  return 0;
}

static long
go_blocked_ret (long nr)
{
  switch (nr)
    {
    case 39:  case 40:  case 41:  case 58:  case 89:
    case 104: case 105: case 106: case 112: case 142:
    case 161: case 162: case 171: case 224: case 225:
    case 266: case 273:
      return -1; /* -EPERM */
    default:
      return -38; /* -ENOSYS */
    }
}

static __attribute__ ((noinline)) void
go_run_on_scratch (void (*fn) (uint64_t *), uint64_t *regs)
{
  if (g_go_scratch_pool == NULL)
    {
      fn (regs);
      return;
    }
  int slot = -1;
  for (int spins = 0; spins < 1000000; spins++)
    {
      for (int i = 0; i < GO_SCRATCH_SLOTS; i++)
	{
	  if (!__atomic_exchange_n (&g_go_scratch_busy[i], 1, __ATOMIC_ACQUIRE))
	    {
	      slot = i;
	      break;
	    }
	}
      if (slot >= 0)
	break;
      __ao_raw_svc6 (124 /* sched_yield */, 0, 0, 0, 0, 0, 0);
    }
  if (slot < 0)
    {
      fn (regs);
      return;
    }
  void *top = g_go_scratch_pool + (size_t) (slot + 1) * GO_SCRATCH_SIZE - 16;
  __apt_ohos_go_call_on_stack (top, fn, regs);
  __atomic_store_n (&g_go_scratch_busy[slot], 0, __ATOMIC_RELEASE);
}

struct go_sockaddr_un
{
  uint16_t sun_family;
  char sun_path[108];
};

static __attribute__ ((noinline)) void
go_path_dispatch (uint64_t *regs)
{
  long nr = (long) regs[8];
  char b1[4096];
  char b2[4096];
  long r;

  switch (nr)
    {
    case 56:  /* openat */
    case 437: /* openat2 */
    case 48:  /* faccessat */
    case 439: /* faccessat2 */
    case 34:  /* mkdirat */
    case 33:  /* mknodat */
    case 35:  /* unlinkat */
    case 53:  /* fchmodat */
    case 88:  /* utimensat */
    case 281: /* execveat */
      {
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) regs[1],
					      b1, sizeof (b1));
	regs[0] = (uint64_t) __ao_raw_svc6 (nr, (long) regs[0],
					    (long) (uintptr_t) p,
					    (long) regs[2], (long) regs[3],
					    (long) regs[4], (long) regs[5]);
	return;
      }

    case 452: /* fchmodat2 */
      if (regs[3] == 0)
	{
	  const char *p = __apt_ohos_translate ((const char *) (uintptr_t) regs[1],
						b1, sizeof (b1));
	  regs[0] = (uint64_t) __ao_raw_svc6 (53, (long) regs[0],
					      (long) (uintptr_t) p,
					      (long) regs[2], 0, 0, 0);
	}
      else
	regs[0] = (uint64_t) (-38L);
      return;

    case 54: /* fchownat */
      {
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) regs[1],
					      b1, sizeof (b1));
	r = __ao_raw_svc6 (54, (long) regs[0], (long) (uintptr_t) p,
			   (long) regs[2], (long) regs[3], (long) regs[4], 0);
	if (r == -1 && __apt_ohos_allow_chown_eperm ((uid_t) regs[2], (gid_t) regs[3]))
	  r = 0;
	regs[0] = (uint64_t) r;
	return;
      }

    case 79: /* newfstatat */
      {
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) regs[1],
					      b1, sizeof (b1));
	r = __ao_raw_svc6 (79, (long) regs[0], (long) (uintptr_t) p,
			   (long) regs[2], (long) regs[3], 0, 0);
	if (r == 0 && regs[2] != 0)
	  {
	    uint8_t *st = (uint8_t *) (uintptr_t) regs[2];
	    uint32_t ogid = *(uint32_t *) (st + 28);
	    __apt_ohos_fix_stat_mode (p, ogid, (mode_t *) (st + 16));
	    __apt_ohos_fix_stat_ids_at ((int) regs[0], p,
					(uid_t *) (st + 24), (gid_t *) (st + 28));
	  }
	regs[0] = (uint64_t) r;
	return;
      }

    case 291: /* statx */
      {
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) regs[1],
					      b1, sizeof (b1));
	r = __ao_raw_svc6 (291, (long) regs[0], (long) (uintptr_t) p,
			   (long) regs[2], (long) regs[3], (long) regs[4], 0);
	if (r == 0 && regs[4] != 0)
	  {
	    uint8_t *stx = (uint8_t *) (uintptr_t) regs[4];
	    uint32_t ogid = *(uint32_t *) (stx + 24);
	    __apt_ohos_fix_stat_mode_u16 (p, ogid, (uint16_t *) (stx + 28));
	    __apt_ohos_fix_stat_ids_at ((int) regs[0], p,
					(uid_t *) (stx + 20), (gid_t *) (stx + 24));
	  }
	regs[0] = (uint64_t) r;
	return;
      }

    case 78: /* readlinkat */
      {
	const char *orig = (const char *) (uintptr_t) regs[1];
	const char *p = __apt_ohos_translate (orig, b1, sizeof (b1));
	r = __ao_raw_svc6 (78, (long) regs[0], (long) (uintptr_t) p,
			   (long) regs[2], (long) regs[3], 0, 0);
	r = (long) __apt_ohos_untranslate_link (orig, (char *) (uintptr_t) regs[2],
						(ssize_t) r);
	regs[0] = (uint64_t) r;
	return;
      }

    case 38:  /* renameat */
    case 276: /* renameat2 */
    case 37:  /* linkat */
      {
	const char *p1 = __apt_ohos_translate ((const char *) (uintptr_t) regs[1],
					       b1, sizeof (b1));
	const char *p2 = __apt_ohos_translate ((const char *) (uintptr_t) regs[3],
					       b2, sizeof (b2));
	regs[0] = (uint64_t) __ao_raw_svc6 (nr, (long) regs[0],
					    (long) (uintptr_t) p1,
					    (long) regs[2],
					    (long) (uintptr_t) p2,
					    (long) regs[4], (long) regs[5]);
	return;
      }

    case 36: /* symlinkat */
      {
	const char *p1 = __apt_ohos_translate ((const char *) (uintptr_t) regs[0],
					       b1, sizeof (b1));
	const char *p2 = __apt_ohos_translate ((const char *) (uintptr_t) regs[2],
					       b2, sizeof (b2));
	regs[0] = (uint64_t) __ao_raw_svc6 (36, (long) (uintptr_t) p1,
					    (long) regs[1],
					    (long) (uintptr_t) p2, 0, 0, 0);
	return;
      }

    case 221: /* execve (with shebang + auto-relocate!) */
      regs[0] = (uint64_t) __apt_ohos_execve_raw (
	  (const char *) (uintptr_t) regs[0],
	  (char *const *) (uintptr_t) regs[1],
	  (char *const *) (uintptr_t) regs[2]);
      return;

    case 49:  /* chdir */
    case 45:  /* truncate */
    case 43:  /* statfs */
    case 8:   case 9:   case 11:  case 12:  case 14:  case 15:
      {
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) regs[0],
					      b1, sizeof (b1));
	regs[0] = (uint64_t) __ao_raw_svc6 (nr, (long) (uintptr_t) p,
					    (long) regs[1], (long) regs[2],
					    (long) regs[3], (long) regs[4],
					    (long) regs[5]);
	return;
      }

    case 5: /* setxattr */
    case 6: /* lsetxattr */
      {
	const char *p = __apt_ohos_translate ((const char *) (uintptr_t) regs[0],
					      b1, sizeof (b1));
	r = __ao_raw_svc6 (nr, (long) (uintptr_t) p, (long) regs[1],
			   (long) regs[2], (long) regs[3], (long) regs[4], 0);
	if (r == -1 && __apt_ohos_active (__apt_ohos_get_root ()))
	  r = -95; /* -EOPNOTSUPP */
	regs[0] = (uint64_t) r;
	return;
      }

    case 17: /* getcwd */
      r = __ao_raw_svc6 (17, (long) regs[0], (long) regs[1], 0, 0, 0, 0);
      if (r > 0 && regs[0] != 0)
	{
	  const char *root = __apt_ohos_get_root ();
	  if (__apt_ohos_active (root))
	    {
	      char *out = (char *) (uintptr_t) regs[0];
	      size_t rlen = __ao_strlen (root);
	      if (go_strcmp (out, root) == 0)
		{
		  if (regs[1] >= 2)
		    {
		      out[0] = '/';
		      out[1] = '\0';
		      r = 2;
		    }
		}
	      else if (go_strncmp (out, root, rlen) == 0 && out[rlen] == '/'
		       && __ao_is_mapped (out + rlen))
		{
		  size_t rem = __ao_strlen (out + rlen);
		  for (size_t i = 0; i <= rem; i++)
		    out[i] = out[rlen + i];
		  r = (long) (rem + 1);
		}
	    }
	}
      regs[0] = (uint64_t) r;
      return;

    case 200: /* bind */
    case 203: /* connect */
      {
	long addr_ptr = (long) regs[1];
	long addr_len = (long) regs[2];
	struct go_sockaddr_un un_copy;
	if (addr_ptr != 0 && addr_len > 2)
	  {
	    const struct go_sockaddr_un *orig
	      = (const struct go_sockaddr_un *) (uintptr_t) addr_ptr;
	    if (orig->sun_family == 1 && orig->sun_path[0] == '/')
	      {
		size_t maxp = (size_t) (addr_len - 2);
		if (maxp >= sizeof (un_copy.sun_path))
		  maxp = sizeof (un_copy.sun_path) - 1;
		char pbuf[108];
		__ao_memcpy (pbuf, orig->sun_path, maxp);
		pbuf[maxp] = '\0';
		const char *tr = __apt_ohos_translate (pbuf, b1, sizeof (b1));
		size_t trlen = __ao_strlen (tr);
		if (tr != pbuf && trlen < sizeof (un_copy.sun_path))
		  {
		    un_copy.sun_family = 1;
		    __ao_memcpy (un_copy.sun_path, tr, trlen + 1);
		    addr_ptr = (long) (uintptr_t) &un_copy;
		    addr_len = (long) (2 + trlen + 1);
		  }
	      }
	  }
	regs[0] = (uint64_t) __ao_raw_svc6 (nr, (long) regs[0], addr_ptr,
					    addr_len, 0, 0, 0);
	return;
      }

    case 80: /* fstat */
      r = __ao_raw_svc6 (80, (long) regs[0], (long) regs[1], 0, 0, 0, 0);
      if (r == 0 && regs[1] != 0)
	{
	  uint8_t *st = (uint8_t *) (uintptr_t) regs[1];
	  uint32_t ogid = *(uint32_t *) (st + 28);
	  __apt_ohos_fix_fstat_mode ((int) regs[0], ogid, (mode_t *) (st + 16));
	  __apt_ohos_fix_fstat_ids ((int) regs[0],
				    (uid_t *) (st + 24), (gid_t *) (st + 28));
	}
      regs[0] = (uint64_t) r;
      return;

    default:
      regs[0] = (uint64_t) __ao_raw_svc6 (nr, (long) regs[0], (long) regs[1],
					  (long) regs[2], (long) regs[3],
					  (long) regs[4], (long) regs[5]);
      return;
    }
}

static void
go_svc_dispatch (uint64_t *regs)
{
  long nr = (long) regs[8];

  switch (nr)
    {
    case 5:   case 6:   case 8:   case 9:   case 11:  case 12:
    case 14:  case 15:  case 17:  case 33:  case 34:  case 35:
    case 36:  case 37:  case 38:  case 43:  case 45:  case 48:
    case 49:  case 53:  case 54:  case 56:  case 78:  case 79:
    case 80:  case 88:  case 200: case 203: case 221: case 276:
    case 281: case 291: case 437: case 439: case 452:
      go_run_on_scratch (go_path_dispatch, regs);
      return;

    case 51: /* chroot */
      if (__apt_ohos_active (__apt_ohos_get_root ()))
	{
	  if (__apt_ohos_ids.euid != 0)
	    regs[0] = (uint64_t) (-1L); /* -EPERM */
	  else
	    regs[0] = (regs[0] == 0) ? (uint64_t) (-14L) : 0;
	  return;
	}
      break;

    case 55: /* fchown */
      {
	long r = __ao_raw_svc6 (55, (long) regs[0], (long) regs[1],
				(long) regs[2], 0, 0, 0);
	if (r == -1 && __apt_ohos_allow_chown_eperm ((uid_t) regs[1], (gid_t) regs[2]))
	  r = 0;
	regs[0] = (uint64_t) r;
	return;
      }

    case 160: /* uname */
      {
	long r = __ao_raw_svc6 (160, (long) regs[0], 0, 0, 0, 0, 0);
	if (r == 0 && regs[0] != 0 && __apt_ohos_active (__apt_ohos_get_root ()))
	  {
	    char *u = (char *) (uintptr_t) regs[0];
	    static const char sysn[] = "Linux";
	    static const char rel[]  = "6.8.0-45-generic";
	    __ao_memcpy (u + 0, sysn, sizeof (sysn));
	    __ao_memcpy (u + 130, rel, sizeof (rel));
	  }
	regs[0] = (uint64_t) r;
	return;
      }

    case 198: /* socket: NETLINK_AUDIT */
      if (regs[0] == 16 && regs[2] == 9
	  && __apt_ohos_active (__apt_ohos_get_root ()))
	{
	  regs[0] = (uint64_t) (-93L);
	  return;
	}
      break;

    case 174: if (__apt_ohos_active (__apt_ohos_get_root ())) { regs[0] = __apt_ohos_ids.ruid; return; } break;
    case 175: if (__apt_ohos_active (__apt_ohos_get_root ())) { regs[0] = __apt_ohos_ids.euid; return; } break;
    case 176: if (__apt_ohos_active (__apt_ohos_get_root ())) { regs[0] = __apt_ohos_ids.rgid; return; } break;
    case 177: if (__apt_ohos_active (__apt_ohos_get_root ())) { regs[0] = __apt_ohos_ids.egid; return; } break;
    case 151: regs[0] = __apt_ohos_ids.euid; return;
    case 152: regs[0] = __apt_ohos_ids.egid; return;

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
      regs[0] = (uint64_t) go_blocked_ret (nr);
      return;

    default:
      break;
    }

  regs[0] = (uint64_t) __ao_raw_svc6 (nr, (long) regs[0], (long) regs[1],
				      (long) regs[2], (long) regs[3],
				      (long) regs[4], (long) regs[5]);
}

static inline uint32_t go_enc_b (uint64_t pc, uint64_t target)
{ return 0x14000000U | ((uint32_t) ((int64_t) (target - pc) >> 2) & 0x03ffffffU); }
static inline uint32_t go_enc_bl (uint64_t pc, uint64_t target)
{ return 0x94000000U | ((uint32_t) ((int64_t) (target - pc) >> 2) & 0x03ffffffU); }
static inline uint32_t go_enc_cmp_x8 (uint32_t imm12)
{ return 0xf100011fU | ((imm12 & 0xfffU) << 10); }
static inline uint32_t go_enc_beq (int64_t delta)
{ return 0x54000000U | (((uint32_t) (delta >> 2) & 0x7ffffU) << 5); }
static inline uint32_t go_enc_stp_sp (uint32_t rt, uint32_t rt2, uint32_t off)
{ return 0xa90003e0U | (((off / 8U) & 0x7fU) << 15) | (rt2 << 10) | rt; }
static inline uint32_t go_enc_ldp_sp (uint32_t rt, uint32_t rt2, uint32_t off)
{ return 0xa94003e0U | (((off / 8U) & 0x7fU) << 15) | (rt2 << 10) | rt; }
static inline uint32_t go_enc_ldr_x16 (int64_t delta)
{ return 0x58000010U | (((uint32_t) (delta >> 2) & 0x7ffffU) << 5); }

static inline int
go_branch_ok (uint64_t from, uint64_t to)
{
  int64_t d = (int64_t) (to - from);
  return d >= -(1LL << 27) + 4096 && d < (1LL << 27) - 4096;
}

static void
go_flush_icache (uint64_t start, uint64_t end)
{
  uint64_t ctr;
  __asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
  uint64_t dline = 4ULL << ((ctr >> 16) & 0xf);
  uint64_t iline = 4ULL << (ctr & 0xf);
  for (uint64_t p = start & ~(dline - 1); p < end; p += dline)
    __asm__ volatile ("dc cvau, %0" :: "r" (p) : "memory");
  __asm__ volatile ("dsb ish" ::: "memory");
  for (uint64_t p = start & ~(iline - 1); p < end; p += iline)
    __asm__ volatile ("ic ivau, %0" :: "r" (p) : "memory");
  __asm__ volatile ("dsb ish; isb" ::: "memory");
}

static void
go_emit_common (uint8_t *tramp_base)
{
  uint32_t *w = (uint32_t *) tramp_base;
  int k = 0;
  w[k++] = 0xd102c3ffU;
  w[k++] = go_enc_stp_sp (0, 1, 0);
  w[k++] = go_enc_stp_sp (2, 3, 16);
  w[k++] = go_enc_stp_sp (4, 5, 32);
  w[k++] = go_enc_stp_sp (6, 7, 48);
  w[k++] = go_enc_stp_sp (8, 9, 64);
  w[k++] = go_enc_stp_sp (10, 11, 80);
  w[k++] = go_enc_stp_sp (12, 13, 96);
  w[k++] = go_enc_stp_sp (14, 15, 112);
  w[k++] = go_enc_stp_sp (16, 17, 128);
  w[k++] = go_enc_stp_sp (18, 30, 144);
  w[k++] = 0x910003e0U;
  w[k++] = go_enc_ldr_x16 (104 - 48);
  w[k++] = 0xd63f0200U;
  w[k++] = go_enc_ldp_sp (18, 30, 144);
  w[k++] = go_enc_ldp_sp (16, 17, 128);
  w[k++] = go_enc_ldp_sp (14, 15, 112);
  w[k++] = go_enc_ldp_sp (12, 13, 96);
  w[k++] = go_enc_ldp_sp (10, 11, 80);
  w[k++] = go_enc_ldp_sp (8, 9, 64);
  w[k++] = go_enc_ldp_sp (6, 7, 48);
  w[k++] = go_enc_ldp_sp (4, 5, 32);
  w[k++] = go_enc_ldp_sp (2, 3, 16);
  w[k++] = go_enc_ldp_sp (0, 1, 0);
  w[k++] = 0x9102c3ffU;
  w[k++] = 0xd65f03c0U;
  uint64_t fn_addr = (uint64_t) (uintptr_t) go_svc_dispatch;
  __ao_memcpy ((char *) (tramp_base + 104), (const char *) &fn_addr, sizeof (fn_addr));
}

static void
go_emit_stub (uint64_t tramp_base, uint64_t stub_addr, uint64_t orig_pc)
{
  uint32_t *w = (uint32_t *) (uintptr_t) stub_addr;
  w[0]  = go_enc_cmp_x8 (220);
  w[1]  = go_enc_beq (36);
  w[2]  = go_enc_cmp_x8 (139);
  w[3]  = go_enc_beq (28);
  w[4]  = 0xd10243ffU; /* sub sp, sp, #144 (preserve 128B Go red-zone!) */
  w[5]  = go_enc_stp_sp (29, 30, 0);
  w[6]  = go_enc_bl (stub_addr + 24, tramp_base);
  w[7]  = go_enc_ldp_sp (29, 30, 0);
  w[8]  = 0x910243ffU; /* add sp, sp, #144 */
  w[9]  = go_enc_b (stub_addr + 36, orig_pc + 4);
  w[10] = GO_INSN_SVC0;
  w[11] = go_enc_b (stub_addr + 44, orig_pc + 4);
}

static int
go_is_patchable_svc (const uint32_t *insns, size_t idx)
{
  if (insns[idx] != GO_INSN_SVC0)
    return 0;
  if (idx > 0 && (insns[idx - 1] == GO_INSN_MOV_X8_139
		  || insns[idx - 1] == GO_INSN_MOV_W8_139))
    return 0;
  return 1;
}

static uint64_t
go_alloc_tramp (uint64_t min_code, uint64_t max_code,
		uint64_t max_load_end, size_t tramp_sz)
{
  uint64_t start_up = (max_load_end + 0xffffULL) & ~0xffffULL;
  for (uint64_t step = 0; step < 1536; step++)
    {
      uint64_t cand = start_up + step * 0x10000ULL;
      if (!go_branch_ok (min_code, cand + tramp_sz))
	break;
      long m = __ao_raw_svc6 (222, (long) cand, (long) tramp_sz, 3,
			      0x100022 /* MAP_PRIVATE|MAP_ANON|MAP_FIXED_NOREPLACE */,
			      -1, 0);
      if (m == (long) cand)
	return cand;
    }
  if (min_code > tramp_sz + 0x20000ULL)
    {
      uint64_t start_dn = (min_code - tramp_sz) & ~0xffffULL;
      for (uint64_t step = 0;
	   step < 1536 && start_dn >= step * 0x10000ULL + 0x10000ULL; step++)
	{
	  uint64_t cand = start_dn - step * 0x10000ULL;
	  if (!go_branch_ok (max_code, cand))
	    break;
	  long m = __ao_raw_svc6 (222, (long) cand, (long) tramp_sz, 3,
				  0x100022, -1, 0);
	  if (m == (long) cand)
	    return cand;
	}
    }
  return 0;
}

typedef struct { uint64_t start, end; } go_range_t;

void
__apt_ohos_maybe_rewrite_go_exe (void)
{
#ifndef SHARED
  return;
#else
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;

  struct link_map *l = GL (dl_ns)[LM_ID_BASE]._ns_loaded;
  if (l == NULL || l->l_phdr == NULL || l->l_phnum == 0)
    return;
  const Elf64_Phdr *phdrs = (const Elf64_Phdr *) l->l_phdr;
  size_t phnum = l->l_phnum;
  uint64_t slide = (uint64_t) l->l_addr;
  size_t page_sz = GLRO (dl_pagesize);
  if (page_sz == 0)
    page_sz = 4096;

  /* Fast inspection of /proc/self/exe: check for Go sections (.gopclntab /
   * .note.go.buildid / .go.buildinfo). Non-Go binaries exit here in ~5 us. */
  long fd = __ao_raw_svc6 (56 /* openat */, -100,
			   (long) (uintptr_t) "/proc/self/exe",
			   0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
  if (fd < 0)
    return;

  Elf64_Ehdr eh;
  if (__ao_raw_svc6 (67 /* pread64 */, fd, (long) (uintptr_t) &eh,
		     sizeof (eh), 0, 0, 0) != (long) sizeof (eh)
      || eh.e_shoff == 0 || eh.e_shnum == 0 || eh.e_shnum > 2048
      || eh.e_shstrndx >= eh.e_shnum || eh.e_shentsize < sizeof (Elf64_Shdr))
    {
      __ao_raw_svc6 (57, fd, 0, 0, 0, 0, 0);
      return;
    }

  Elf64_Shdr shstr;
  if (__ao_raw_svc6 (67, fd, (long) (uintptr_t) &shstr, sizeof (shstr),
		     (long) (eh.e_shoff + (uint64_t) eh.e_shstrndx * eh.e_shentsize),
		     0, 0) != (long) sizeof (shstr)
      || shstr.sh_size == 0 || shstr.sh_size > 65536)
    {
      __ao_raw_svc6 (57, fd, 0, 0, 0, 0, 0);
      return;
    }

  /* Main executable's ASLR slide is already in `slide = (uint64_t) l->l_addr` */

  /* Scan section headers for Go marker & SHF_EXECINSTR ranges */
  int is_go = 0;
  go_range_t ranges[GO_MAX_EXEC_RANGES];
  int nranges = 0;

  for (uint16_t i = 0; i < eh.e_shnum; i++)
    {
      Elf64_Shdr sh;
      if (__ao_raw_svc6 (67, fd, (long) (uintptr_t) &sh, sizeof (sh),
			 (long) (eh.e_shoff + (uint64_t) i * eh.e_shentsize),
			 0, 0) != (long) sizeof (sh))
	break;

      if (!is_go && sh.sh_name < shstr.sh_size)
	{
	  char sname[32];
	  size_t rem = (size_t) (shstr.sh_size - sh.sh_name);
	  size_t rn = rem < sizeof (sname) - 1 ? rem : sizeof (sname) - 1;
	  long got = __ao_raw_svc6 (67, fd, (long) (uintptr_t) sname, (long) rn,
				    (long) (shstr.sh_offset + sh.sh_name), 0, 0);
	  if (got > 0)
	    {
	      sname[got] = '\0';
	      if (go_strcmp (sname, ".gopclntab") == 0
		  || go_strcmp (sname, ".note.go.buildid") == 0
		  || go_strcmp (sname, ".go.buildinfo") == 0)
		is_go = 1;
	    }
	}

      if ((sh.sh_flags & SHF_EXECINSTR) && sh.sh_size >= 4 && sh.sh_addr != 0
	  && nranges < GO_MAX_EXEC_RANGES)
	{
	  ranges[nranges].start = (sh.sh_addr + slide + 3ULL) & ~3ULL;
	  ranges[nranges].end   = (sh.sh_addr + slide + sh.sh_size) & ~3ULL;
	  if (ranges[nranges].end > ranges[nranges].start)
	    nranges++;
	}
    }
  __ao_raw_svc6 (57, fd, 0, 0, 0, 0, 0);

  if (!is_go || nranges == 0)
    return;

  /* Allocate scratch stack pool */
  long pool = __ao_raw_svc6 (222, 0, (long) GO_SCRATCH_SLOTS * GO_SCRATCH_SIZE,
			     3, 0x22, -1, 0);
  if (pool > 0 || pool < -4095)
    g_go_scratch_pool = (uint8_t *) (uintptr_t) pool;

  uint64_t min_code = ~0ULL, max_code = 0, max_load_end = 0;
  for (size_t i = 0; i < phnum; i++)
    {
      if (phdrs[i].p_type != PT_LOAD)
	continue;
      uint64_t lend = (phdrs[i].p_vaddr + slide + phdrs[i].p_memsz + page_sz - 1)
		      & ~(uint64_t) (page_sz - 1);
      if (lend > max_load_end)
	max_load_end = lend;
    }

  size_t total_svcs = 0;
  for (int r = 0; r < nranges; r++)
    {
      if (ranges[r].start < min_code) min_code = ranges[r].start;
      if (ranges[r].end   > max_code) max_code = ranges[r].end;
      const uint32_t *insns = (const uint32_t *) (uintptr_t) ranges[r].start;
      size_t ninsns = (size_t) ((ranges[r].end - ranges[r].start) / 4);
      for (size_t j = 0; j < ninsns; j++)
	if (go_is_patchable_svc (insns, j))
	  total_svcs++;
    }
  if (total_svcs == 0)
    return;

  size_t tramp_sz = (128 + total_svcs * 48 + page_sz - 1) & ~(page_sz - 1);
  uint64_t tramp_base = go_alloc_tramp (min_code, max_code, max_load_end, tramp_sz);
  if (tramp_base == 0)
    return;

  go_emit_common ((uint8_t *) (uintptr_t) tramp_base);

  size_t stub_idx = 0;
  for (size_t i = 0; i < phnum; i++)
    {
      if (phdrs[i].p_type != PT_LOAD || !(phdrs[i].p_flags & PF_X))
	continue;
      uint64_t seg_start = (phdrs[i].p_vaddr + slide) & ~(uint64_t) (page_sz - 1);
      uint64_t seg_end   = (phdrs[i].p_vaddr + slide + phdrs[i].p_memsz + page_sz - 1)
			   & ~(uint64_t) (page_sz - 1);
      uint64_t seg_len   = seg_end - seg_start;
      if (seg_len == 0)
	continue;

      int has_svc = 0;
      for (int r = 0; r < nranges && !has_svc; r++)
	{
	  uint64_t rs = ranges[r].start > seg_start ? ranges[r].start : seg_start;
	  uint64_t re = ranges[r].end   < seg_end   ? ranges[r].end   : seg_end;
	  if (re <= rs) continue;
	  const uint32_t *insns = (const uint32_t *) (uintptr_t) rs;
	  size_t ninsns = (size_t) ((re - rs) / 4);
	  for (size_t j = 0; j < ninsns; j++)
	    if (go_is_patchable_svc (insns, j)) { has_svc = 1; break; }
	}
      if (!has_svc)
	continue;

      long tmp = __ao_raw_svc6 (222, 0, (long) seg_len, 3, 0x22, -1, 0);
      if (tmp < 0 && tmp >= -4095)
	continue;
      __ao_memcpy ((char *) (uintptr_t) tmp, (const char *) (uintptr_t) seg_start,
		   (size_t) seg_len);

      long remapped = __ao_raw_svc6 (222, (long) seg_start, (long) seg_len, 3,
				     0x32, -1, 0);
      if (remapped != (long) seg_start)
	{
	  __ao_raw_svc6 (215, tmp, (long) seg_len, 0, 0, 0, 0);
	  continue;
	}
      __ao_memcpy ((char *) (uintptr_t) seg_start, (const char *) (uintptr_t) tmp,
		   (size_t) seg_len);
      __ao_raw_svc6 (215, tmp, (long) seg_len, 0, 0, 0, 0);

      for (int r = 0; r < nranges; r++)
	{
	  uint64_t rs = ranges[r].start > seg_start ? ranges[r].start : seg_start;
	  uint64_t re = ranges[r].end   < seg_end   ? ranges[r].end   : seg_end;
	  if (re <= rs) continue;
	  uint32_t *insns = (uint32_t *) (uintptr_t) rs;
	  size_t ninsns = (size_t) ((re - rs) / 4);
	  for (size_t j = 0; j < ninsns; j++)
	    {
	      if (!go_is_patchable_svc (insns, j) || stub_idx >= total_svcs)
		continue;
	      uint64_t orig_pc = rs + j * 4ULL;
	      uint64_t stub_addr = tramp_base + 128ULL + stub_idx * 48ULL;
	      if (!go_branch_ok (orig_pc, stub_addr)
		  || !go_branch_ok (stub_addr + 44, orig_pc + 4)
		  || !go_branch_ok (stub_addr + 24, tramp_base))
		continue;
	      go_emit_stub (tramp_base, stub_addr, orig_pc);
	      insns[j] = go_enc_b (orig_pc, stub_addr);
	      stub_idx++;
	    }
	}

      go_flush_icache (seg_start, seg_end);
      long prot = (phdrs[i].p_flags & PF_W) ? 7 : 5;
      __ao_raw_svc6 (226, (long) seg_start, (long) seg_len, prot, 0, 0, 0);
    }

  go_flush_icache (tramp_base, tramp_base + tramp_sz);
  __ao_raw_svc6 (226, (long) tramp_base, (long) tramp_sz, 5, 0, 0, 0);
#endif
}
