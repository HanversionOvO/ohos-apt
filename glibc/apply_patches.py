#!/usr/bin/env python3
"""
Apply all apt-ohos patches to an extracted glibc-2.39 source tree:
  1. HarmonyOS HongMeng Kernel compatibility patches (glibc/ohos/*.patch + fchmodat2/close_range)
  2. apt-ohos FHS path translation patches (ld.so + libc syscall wrappers)
  3. apt-ohos virtualized root UID/GID & softened chown/xattr patches
"""
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent


def read_text(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def write_text(p: Path, s: str) -> None:
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(s, encoding="utf-8")


def replace_exact(p: Path, old: str, new: str) -> None:
    s = read_text(p)
    if old not in s:
        raise RuntimeError(f"Expected snippet not found in {p}:\n{old}")
    write_text(p, s.replace(old, new, 1))


def inject_include(p: Path, inc: str = "#include <apt_ohos_path.h>\n") -> None:
    s = read_text(p)
    if "<apt_ohos_path.h>" in s:
        return
    m = re.search(r"^(#include\s+[<\"].*?[>\"]\s*\n)", s, re.MULTILINE)
    if not m:
        write_text(p, inc + s)
    else:
        idx = m.start()
        write_text(p, s[:idx] + inc + s[idx:])


def remove_syscalls_list_entries(list_path: Path, names: set[str]) -> None:
    lines = read_text(list_path).splitlines(keepends=True)
    out = []
    removed = set()
    for line in lines:
        stripped = line.strip()
        if stripped and not stripped.startswith("#"):
            tok = stripped.split()[0]
            if tok in names:
                removed.add(tok)
                continue
        out.append(line)
    missing = names - removed
    if missing:
        raise RuntimeError(f"Entries not found in {list_path}: {missing}")
    write_text(list_path, "".join(out))


def apply_ohos_patches(src: Path) -> None:
    ohos_dir = SCRIPT_DIR / "ohos"
    patches = [
        "0001-ohos-ldso-mmap-exec-segments.patch",
        "0002-ohos-disable-rseq-by-default.patch",
        "0003-ohos-disable-clone3.patch",
        "0004-ohos-syscall-enosys-filter.patch",
        "0005-ohos-closefrom-no-close-range.patch",
        "0007-ohos-spawn-no-clone3.patch",
        "0008-ohos-epoll-pwait2.patch",
        "0009-ohos-epoll-oneshot-ghost.patch",
    ]
    for name in patches:
        pf = ohos_dir / name
        print(f"  [ohos] applying {name}")
        subprocess.run(
            ["patch", "-p1", "-i", str(pf)],
            cwd=str(src),
            check=True,
        )

    # Patch spawni.c: avoid close_range syscall (aarch64 436 -> SIGSYS on HongMeng Kernel)
    # and skip raw local_seteuid/local_setegid under POSIX_SPAWN_RESETIDS when apt-ohos
    # virtualized root is active (otherwise raw setresuid(0) returns EPERM in GNU make/cmake).
    spawni = src / "sysdeps/unix/sysv/linux/spawni.c"
    inject_include(spawni)
    replace_exact(
        spawni,
        """  /* Set the effective user and group IDs.  */
  if ((attr->__flags & POSIX_SPAWN_RESETIDS) != 0
      && (local_seteuid (__getuid ()) != 0
\t  || local_setegid (__getgid ()) != 0))
    goto fail;""",
        """  /* Set the effective user and group IDs.  */
  if ((attr->__flags & POSIX_SPAWN_RESETIDS) != 0
      && !__apt_ohos_active (__apt_ohos_get_root ())
      && (local_seteuid (__getuid ()) != 0
\t  || local_setegid (__getgid ()) != 0))
    goto fail;""",
    )
    replace_exact(
        spawni,
        """\t\tint lowfd = action->action.closefrom_action.from;
\t        int r = INLINE_SYSCALL_CALL (close_range, lowfd, ~0U, 0);
\t\tif (r != 0 && !__closefrom_fallback (lowfd, false))
\t\t  goto fail;""",
        """\t\tint lowfd = action->action.closefrom_action.from;
\t\t/* OHOS: close_range triggers SIGSYS; always use /proc fallback. */
\t\tif (!__closefrom_fallback (lowfd, false))
\t\t  goto fail;""",
    )

    # Patch fchmodat.c: avoid fchmodat2 syscall (aarch64 452 -> SIGSYS on HongMeng Kernel)
    # AND translate path!
    fchmodat = src / "sysdeps/unix/sysv/linux/fchmodat.c"
    inject_include(fchmodat)
    replace_exact(
        fchmodat,
        """int
fchmodat (int fd, const char *file, mode_t mode, int flag)
{
#if __ASSUME_FCHMODAT2
  return INLINE_SYSCALL_CALL (fchmodat2, fd, file, mode, flag);
#else
  if (flag == 0)
    return INLINE_SYSCALL_CALL (fchmodat, fd, file, mode);

  int r = INLINE_SYSCALL_CALL (fchmodat2, fd, file, mode, flag);
  if (r != 0 && errno == ENOSYS)
    return fchmodat_fallback (fd, file, mode, flag);
  return r;
#endif
}""",
        """int
fchmodat (int fd, const char *file, mode_t mode, int flag)
{
  APT_OHOS_TR (file, _ao_file);
  if (flag == 0)
    return INLINE_SYSCALL_CALL (fchmodat, fd, file, mode);
#ifdef AT_EMPTY_PATH
  if (flag == AT_EMPTY_PATH && (file == NULL || file[0] == '\\0'))
    return INLINE_SYSCALL_CALL (fchmod, fd, mode);
#endif
  /* OHOS: fchmodat2 (452) triggers SIGSYS; always use fallback. */
  return fchmodat_fallback (fd, file, mode, flag);
}""",
    )


def apply_path_translation_patches(src: Path) -> None:
    # 1. Copy shared headers & helper units into glibc tree
    shutil.copy2(SCRIPT_DIR / "prefix/apt_ohos_path.h", src / "include/apt_ohos_path.h")
    linux_dir = src / "sysdeps/unix/sysv/linux"
    shutil.copy2(SCRIPT_DIR / "prefix/apt_ohos_go_rewrite.c", linux_dir / "apt-ohos-go-rewrite.c")
    shutil.copy2(SCRIPT_DIR / "prefix/apt_ohos_shm.c", linux_dir / "apt-ohos-shm.c")

    # 1b. Patch elf/dl-load.c: auto-sign unsigned third-party .so / .node files
    #     (e.g. pip wheel C extensions, npm native addons) on PROT_EXEC mmap failure.
    dl_load = src / "elf/dl-load.c"
    inject_include(dl_load)
    replace_exact(
        dl_load,
        """    errstring = _dl_map_segments (l, fd, header, type, loadcmds, nloadcmds,
\t\t\t\t  maplength, has_holes, loader);
    if (__glibc_unlikely (errstring != NULL))
      {
\t/* Mappings can be in an inconsistent state: avoid unmap.  */
\tl->l_map_start = l->l_map_end = 0;
\tgoto lose;
      }""",
        """    errstring = _dl_map_segments (l, fd, header, type, loadcmds, nloadcmds,
\t\t\t\t  maplength, has_holes, loader);
    if (__glibc_unlikely (errstring != NULL))
      {
\t/* OHOS: unsigned .so/.node (pip wheel, npm addon, etc.) fails PROT_EXEC
\t   mmap with EPERM. Auto-sign once via apt-ohos, reopen fd, and retry. */
\tif (realname != NULL && realname[0] != '\\0'
\t    && __apt_ohos_run_tool ("sign", "--virtual", "--force", realname) == 0)
\t  {
\t    int new_fd = __open64_nocancel (realname, O_RDONLY | O_CLOEXEC);
\t    if (new_fd >= 0)
\t      {
\t\t__close_nocancel (fd);
\t\tfd = new_fd;
\t\tl->l_map_start = l->l_map_end = 0;
\t\terrstring = _dl_map_segments (l, fd, header, type, loadcmds,
\t\t\t\t\t      nloadcmds, maplength, has_holes,
\t\t\t\t\t      loader);
\t      }
\t  }
      }
    if (__glibc_unlikely (errstring != NULL))
      {
\t/* Mappings can be in an inconsistent state: avoid unmap.  */
\tl->l_map_start = l->l_map_end = 0;
\tgoto lose;
      }""",
    )

    # 2. Patch existing Linux C wrappers

    # open64.c
    p = linux_dir / "open64.c"
    inject_include(p)
    replace_exact(p, "#include <fcntl.h>\n", "#include <errno.h>\n#include <fcntl.h>\n")
    replace_exact(
        p,
        "  return SYSCALL_CANCEL (openat, AT_FDCWD, file, oflag | O_LARGEFILE,\n\t\t\t mode);",
        """  APT_OHOS_TR (file, _ao_file);
  if (((oflag & 3) != 0 || (oflag & (O_CREAT | O_TRUNC)) != 0)
      && __apt_ohos_deny_write (AT_FDCWD, file, (oflag & O_CREAT) ? 2 : 0))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);
  int _ao_fd = SYSCALL_CANCEL (openat, AT_FDCWD, file, oflag | O_LARGEFILE,
\t\t\t       mode);
  unsigned int _ao_smode = 0644;
  if (_ao_fd < 0 && (errno == EPERM || errno == ETXTBSY)
      && __apt_ohos_unlink_signed_for_trunc (AT_FDCWD, file, oflag, &_ao_smode))
    _ao_fd = SYSCALL_CANCEL (openat, AT_FDCWD, file,
\t\t\t     oflag | O_LARGEFILE | O_CREAT,
\t\t\t     (oflag & O_CREAT) ? mode : (int) _ao_smode);
  return _ao_fd;""",
    )

    # openat64.c
    p = linux_dir / "openat64.c"
    inject_include(p)
    replace_exact(p, "#include <fcntl.h>\n", "#include <errno.h>\n#include <fcntl.h>\n")
    replace_exact(
        p,
        "  return SYSCALL_CANCEL (openat, fd, file, oflag | O_LARGEFILE, mode);",
        """  APT_OHOS_TR (file, _ao_file);
  if (((oflag & 3) != 0 || (oflag & (O_CREAT | O_TRUNC)) != 0)
      && __apt_ohos_deny_write (fd, file, (oflag & O_CREAT) ? 2 : 0))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);
  int _ao_fd = SYSCALL_CANCEL (openat, fd, file, oflag | O_LARGEFILE, mode);
  unsigned int _ao_smode = 0644;
  if (_ao_fd < 0 && (errno == EPERM || errno == ETXTBSY)
      && __apt_ohos_unlink_signed_for_trunc (fd, file, oflag, &_ao_smode))
    _ao_fd = SYSCALL_CANCEL (openat, fd, file, oflag | O_LARGEFILE | O_CREAT,
\t\t\t     (oflag & O_CREAT) ? mode : (int) _ao_smode);
  return _ao_fd;""",
    )

    # open64_nocancel.c
    p = linux_dir / "open64_nocancel.c"
    inject_include(p)
    replace_exact(p, "#include <fcntl.h>\n", "#include <errno.h>\n#include <fcntl.h>\n")
    replace_exact(
        p,
        "  return INLINE_SYSCALL_CALL (openat, AT_FDCWD, file, oflag | O_LARGEFILE,\n\t\t\t      mode);",
        """  APT_OHOS_TR (file, _ao_file);
  if (((oflag & 3) != 0 || (oflag & (O_CREAT | O_TRUNC)) != 0)
      && __apt_ohos_deny_write (AT_FDCWD, file, (oflag & O_CREAT) ? 2 : 0))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);
  int _ao_fd = INLINE_SYSCALL_CALL (openat, AT_FDCWD, file, oflag | O_LARGEFILE,
\t\t\t\t    mode);
  unsigned int _ao_smode = 0644;
  if (_ao_fd < 0 && (errno == EPERM || errno == ETXTBSY)
      && __apt_ohos_unlink_signed_for_trunc (AT_FDCWD, file, oflag, &_ao_smode))
    _ao_fd = INLINE_SYSCALL_CALL (openat, AT_FDCWD, file,
\t\t\t\t  oflag | O_LARGEFILE | O_CREAT,
\t\t\t\t  (oflag & O_CREAT) ? mode : (int) _ao_smode);
  return _ao_fd;""",
    )

    # openat64_nocancel.c
    p = linux_dir / "openat64_nocancel.c"
    inject_include(p)
    replace_exact(p, "#include <fcntl.h>\n", "#include <errno.h>\n#include <fcntl.h>\n")
    replace_exact(
        p,
        "  return INLINE_SYSCALL_CALL (openat, fd, file, oflag | O_LARGEFILE,\n\t\t\t      mode);",
        """  APT_OHOS_TR (file, _ao_file);
  if (((oflag & 3) != 0 || (oflag & (O_CREAT | O_TRUNC)) != 0)
      && __apt_ohos_deny_write (fd, file, (oflag & O_CREAT) ? 2 : 0))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);
  int _ao_fd = INLINE_SYSCALL_CALL (openat, fd, file, oflag | O_LARGEFILE, mode);
  unsigned int _ao_smode = 0644;
  if (_ao_fd < 0 && (errno == EPERM || errno == ETXTBSY)
      && __apt_ohos_unlink_signed_for_trunc (fd, file, oflag, &_ao_smode))
    _ao_fd = INLINE_SYSCALL_CALL (openat, fd, file, oflag | O_LARGEFILE | O_CREAT,
\t\t\t\t  (oflag & O_CREAT) ? mode : (int) _ao_smode);
  return _ao_fd;""",
    )

    # dl-openat64.c (used inside ld.so!)
    p = linux_dir / "dl-openat64.c"
    inject_include(p)
    replace_exact(
        p,
        "  return INLINE_SYSCALL (openat, 3, dfd, file, oflag | O_LARGEFILE);",
        "  APT_OHOS_TR (file, _ao_file);\n  return INLINE_SYSCALL (openat, 3, dfd, file, oflag | O_LARGEFILE);",
    )

    # dl-execve.h (used by ld.so direct invocation)
    p = linux_dir / "dl-execve.h"
    inject_include(p)
    replace_exact(
        p,
        "  return -INTERNAL_SYSCALL_CALL (execve, path, argv, envp);",
        "  APT_OHOS_TR (path, _ao_path);\n  return -INTERNAL_SYSCALL_CALL (execve, path, argv, envp);",
    )

    # fstatat64.c
    p = linux_dir / "fstatat64.c"
    inject_include(p)
    replace_exact(
        p,
        "__fstatat64_time64 (int fd, const char *file, struct __stat64_t64 *buf,\n\t\t    int flag)\n{\n  int r;",
        "__fstatat64_time64 (int fd, const char *file, struct __stat64_t64 *buf,\n\t\t    int flag)\n{\n  int r;\n  file = __apt_ohos_clamp_root_dotdot (fd, file);\n  APT_OHOS_TR (file, _ao_file);",
    )
    replace_exact(
        p,
        "  return INTERNAL_SYSCALL_ERROR_P (r)\n\t ? INLINE_SYSCALL_ERROR_RETURN_VALUE (-r)\n\t : 0;",
        "  if (INTERNAL_SYSCALL_ERROR_P (r))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (-r);\n  if (buf != NULL)\n    {\n      uint32_t _ao_ogid = buf->st_gid;\n      __apt_ohos_fix_stat_mode (file, _ao_ogid, &buf->st_mode);\n      __apt_ohos_fix_stat_ids_at (fd, file, &buf->st_uid, &buf->st_gid);\n    }\n  return 0;",
    )

    # fstat64.c
    p = linux_dir / "fstat64.c"
    inject_include(p)
    replace_exact(
        p,
        "  return INLINE_SYSCALL_CALL (fstat, fd, buf);",
        "  int _ao_r = INLINE_SYSCALL_CALL (fstat, fd, buf);\n  if (_ao_r == 0 && buf != NULL)\n    {\n      uint32_t _ao_ogid = buf->st_gid;\n      __apt_ohos_fix_fstat_mode (fd, _ao_ogid, &buf->st_mode);\n      __apt_ohos_fix_fstat_ids (fd, &buf->st_uid, &buf->st_gid);\n    }\n  return _ao_r;",
    )

    # fxstatat64.c (also included by dl-fxstatat64.c!)
    p = linux_dir / "fxstatat64.c"
    inject_include(p)
    replace_exact(
        p,
        "__fxstatat64 (int vers, int fd, const char *file, struct stat64 *st, int flag)\n{",
        "__fxstatat64 (int vers, int fd, const char *file, struct stat64 *st, int flag)\n{\n  APT_OHOS_TR (file, _ao_file);",
    )
    replace_exact(
        p,
        "  if (vers == _STAT_VER_KERNEL || vers == _STAT_VER_LINUX)\n    return INLINE_SYSCALL_CALL (newfstatat, fd, file, st, flag);",
        """  if (vers == _STAT_VER_KERNEL || vers == _STAT_VER_LINUX)
    {
      int _ao_r = INLINE_SYSCALL_CALL (newfstatat, fd, file, st, flag);
      if (_ao_r == 0 && st != NULL)
        {
          uint32_t _ao_ogid = st->st_gid;
          __apt_ohos_fix_stat_mode (file, _ao_ogid, &st->st_mode);
          __apt_ohos_fix_stat_ids_at (fd, file, &st->st_uid, &st->st_gid);
        }
      return _ao_r;
    }""",
    )

    # xstat64.c (GLIBC_2.17 compat __xstat64 / __xstat used by Chrome, Electron, older ELFs)
    p = linux_dir / "xstat64.c"
    inject_include(p)
    replace_exact(
        p,
        "___xstat64 (int vers, const char *name, struct stat64 *buf)\n{",
        "___xstat64 (int vers, const char *name, struct stat64 *buf)\n{\n  APT_OHOS_TR (name, _ao_name);",
    )
    replace_exact(
        p,
        "  if (vers == _STAT_VER_KERNEL)\n    return INLINE_SYSCALL_CALL (newfstatat, AT_FDCWD, name, buf, 0);",
        """  if (vers == _STAT_VER_KERNEL)
    {
      int _ao_r = INLINE_SYSCALL_CALL (newfstatat, AT_FDCWD, name, buf, 0);
      if (_ao_r == 0 && buf != NULL)
        {
          uint32_t _ao_ogid = buf->st_gid;
          __apt_ohos_fix_stat_mode (name, _ao_ogid, &buf->st_mode);
          __apt_ohos_fix_stat_ids_at (AT_FDCWD, name, &buf->st_uid, &buf->st_gid);
        }
      return _ao_r;
    }""",
    )

    # lxstat64.c (GLIBC_2.17 compat __lxstat64 / __lxstat)
    p = linux_dir / "lxstat64.c"
    inject_include(p)
    replace_exact(
        p,
        "___lxstat64 (int vers, const char *name, struct stat64 *buf)\n{",
        "___lxstat64 (int vers, const char *name, struct stat64 *buf)\n{\n  APT_OHOS_TR (name, _ao_name);",
    )
    replace_exact(
        p,
        "  if (vers == _STAT_VER_KERNEL)\n    return INLINE_SYSCALL_CALL (newfstatat, AT_FDCWD, name, buf,\n\t\t\t\tAT_SYMLINK_NOFOLLOW);",
        """  if (vers == _STAT_VER_KERNEL)
    {
      int _ao_r = INLINE_SYSCALL_CALL (newfstatat, AT_FDCWD, name, buf,
\t\t\t\t       AT_SYMLINK_NOFOLLOW);
      if (_ao_r == 0 && buf != NULL)
        {
          uint32_t _ao_ogid = buf->st_gid;
          __apt_ohos_fix_stat_mode (name, _ao_ogid, &buf->st_mode);
          __apt_ohos_fix_stat_ids_at (AT_FDCWD, name, &buf->st_uid, &buf->st_gid);
        }
      return _ao_r;
    }""",
    )

    # fxstat64.c (GLIBC_2.17 compat __fxstat64 / __fxstat)
    p = linux_dir / "fxstat64.c"
    inject_include(p)
    replace_exact(
        p,
        "  if (vers == _STAT_VER_KERNEL || vers == _STAT_VER_LINUX)\n    return INLINE_SYSCALL_CALL (fstat, fd, buf);",
        """  if (vers == _STAT_VER_KERNEL || vers == _STAT_VER_LINUX)
    {
      int _ao_r = INLINE_SYSCALL_CALL (fstat, fd, buf);
      if (_ao_r == 0 && buf != NULL)
        {
          uint32_t _ao_ogid = buf->st_gid;
          __apt_ohos_fix_fstat_mode (fd, _ao_ogid, &buf->st_mode);
          __apt_ohos_fix_fstat_ids (fd, &buf->st_uid, &buf->st_gid);
        }
      return _ao_r;
    }""",
    )

    # statx.c
    p = linux_dir / "statx.c"
    inject_include(p)
    replace_exact(
        p,
        "  int ret = INLINE_SYSCALL_CALL (statx, fd, path, flags, mask, buf);",
        "  path = __apt_ohos_clamp_root_dotdot (fd, path);\n  APT_OHOS_TR (path, _ao_path);\n  int ret = INLINE_SYSCALL_CALL (statx, fd, path, flags, mask, buf);\n  if (ret == 0 && buf != NULL)\n    {\n      uint32_t _ao_ogid = buf->stx_gid;\n      __apt_ohos_fix_stat_mode_u16 (path, _ao_ogid, &buf->stx_mode);\n      __apt_ohos_fix_stat_ids_at (fd, path, &buf->stx_uid, &buf->stx_gid);\n    }",
    )

    # access.c
    p = linux_dir / "access.c"
    inject_include(p, "#include <errno.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "__access (const char *file, int type)\n{",
        "__access (const char *file, int type)\n{\n  APT_OHOS_TR (file, _ao_file);\n  if ((type & W_OK) != 0 && __apt_ohos_deny_write (AT_FDCWD, file, 0))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    # faccessat.c
    p = linux_dir / "faccessat.c"
    inject_include(p, "#include <errno.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "__faccessat (int fd, const char *file, int mode, int flag)\n{",
        "__faccessat (int fd, const char *file, int mode, int flag)\n{\n  APT_OHOS_TR (file, _ao_file);\n  if ((mode & W_OK) != 0 && __apt_ohos_deny_write (fd, file, 0))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    # chmod.c
    p = linux_dir / "chmod.c"
    inject_include(p)
    replace_exact(
        p,
        "__chmod (const char *file, mode_t mode)\n{",
        "__chmod (const char *file, mode_t mode)\n{\n  APT_OHOS_TR (file, _ao_file);",
    )

    # mkdir.c
    p = linux_dir / "mkdir.c"
    inject_include(p, "#include <errno.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "__mkdir (const char *path, mode_t mode)\n{",
        "__mkdir (const char *path, mode_t mode)\n{\n  APT_OHOS_TR (path, _ao_path);\n  if (__apt_ohos_deny_write (AT_FDCWD, path, 1))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    # rmdir.c
    p = linux_dir / "rmdir.c"
    inject_include(p, "#include <errno.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "__rmdir (const char *path)\n{",
        "__rmdir (const char *path)\n{\n  APT_OHOS_TR (path, _ao_path);\n  if (__apt_ohos_deny_write (AT_FDCWD, path, 1))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    # unlink.c
    p = linux_dir / "unlink.c"
    inject_include(p, "#include <errno.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "__unlink (const char *name)\n{",
        "__unlink (const char *name)\n{\n  APT_OHOS_TR (name, _ao_name);\n  if (__apt_ohos_deny_write (AT_FDCWD, name, 1))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    # link.c
    p = linux_dir / "link.c"
    inject_include(p)
    replace_exact(
        p,
        "__link (const char *from, const char *to)\n{",
        "__link (const char *from, const char *to)\n{\n  APT_OHOS_TR (from, _ao_from);\n  APT_OHOS_TR (to, _ao_to);",
    )

    # symlink.c — translate BOTH target (from) and linkpath (to)
    p = linux_dir / "symlink.c"
    inject_include(p)
    replace_exact(
        p,
        "__symlink (const char *from, const char *to)\n{",
        "__symlink (const char *from, const char *to)\n{\n  APT_OHOS_TR (from, _ao_from);\n  APT_OHOS_TR (to, _ao_to);",
    )

    # readlink.c — translate path and reverse-translate FHS symlink target
    p = linux_dir / "readlink.c"
    inject_include(p)
    replace_exact(
        p,
        """__readlink (const char *path, char *buf, size_t len)
{
#ifdef __NR_readlink
  return INLINE_SYSCALL_CALL (readlink, path, buf, len);
#else
  return INLINE_SYSCALL_CALL (readlinkat, AT_FDCWD, path, buf, len);
#endif
}""",
        """__readlink (const char *path, char *buf, size_t len)
{
  const char *orig_path = path;
  APT_OHOS_TR (path, _ao_path);
#ifdef __NR_readlink
  ssize_t r = INLINE_SYSCALL_CALL (readlink, path, buf, len);
#else
  ssize_t r = INLINE_SYSCALL_CALL (readlinkat, AT_FDCWD, path, buf, len);
#endif
  return __apt_ohos_untranslate_link (orig_path, buf, r);
}""",
    )

    # rename.c, renameat.c, renameat2.c
    p = linux_dir / "rename.c"
    inject_include(p, "#include <errno.h>\n#include <fcntl.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "rename (const char *old, const char *new)\n{",
        "rename (const char *old, const char *new)\n{\n  APT_OHOS_TR (old, _ao_old);\n  APT_OHOS_TR (new, _ao_new);\n  if (__apt_ohos_deny_write (AT_FDCWD, old, 1) || __apt_ohos_deny_write (AT_FDCWD, new, 1))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    p = linux_dir / "renameat.c"
    inject_include(p, "#include <errno.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "__renameat (int oldfd, const char *old, int newfd, const char *new)\n{",
        "__renameat (int oldfd, const char *old, int newfd, const char *new)\n{\n  APT_OHOS_TR (old, _ao_old);\n  APT_OHOS_TR (new, _ao_new);\n  if (__apt_ohos_deny_write (oldfd, old, 1) || __apt_ohos_deny_write (newfd, new, 1))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    p = linux_dir / "renameat2.c"
    inject_include(p, "#include <errno.h>\n#include <apt_ohos_path.h>\n")
    replace_exact(
        p,
        "__renameat2 (int oldfd, const char *old, int newfd, const char *new,\n           unsigned int flags)\n{",
        "__renameat2 (int oldfd, const char *old, int newfd, const char *new,\n           unsigned int flags)\n{\n  APT_OHOS_TR (old, _ao_old);\n  APT_OHOS_TR (new, _ao_new);\n  if (__apt_ohos_deny_write (oldfd, old, 1) || __apt_ohos_deny_write (newfd, new, 1))\n    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);",
    )

    # utimensat.c
    p = linux_dir / "utimensat.c"
    inject_include(p)
    replace_exact(
        p,
        "__utimensat64_helper (int fd, const char *file,\n                      const struct __timespec64 tsp64[2], int flags)\n{",
        "__utimensat64_helper (int fd, const char *file,\n                      const struct __timespec64 tsp64[2], int flags)\n{\n  APT_OHOS_TR (file, _ao_file);",
    )

    # truncate64.c
    p = linux_dir / "truncate64.c"
    inject_include(p)
    replace_exact(
        p,
        "__truncate64 (const char *path, off64_t length)\n{",
        "__truncate64 (const char *path, off64_t length)\n{\n  APT_OHOS_TR (path, _ao_path);",
    )

    # statfs64.c
    p = linux_dir / "statfs64.c"
    inject_include(p)
    replace_exact(
        p,
        "__statfs64 (const char *file, struct statfs64 *buf)\n{",
        "__statfs64 (const char *file, struct statfs64 *buf)\n{\n  APT_OHOS_TR (file, _ao_file);",
    )

    # mknodat.c
    p = linux_dir / "mknodat.c"
    inject_include(p)
    replace_exact(
        p,
        "__mknodat (int fd, const char *path, mode_t mode, dev_t dev)\n{",
        "__mknodat (int fd, const char *path, mode_t mode, dev_t dev)\n{\n  APT_OHOS_TR (path, _ao_path);",
    )

    # execveat.c
    p = linux_dir / "execveat.c"
    inject_include(p)
    replace_exact(
        p,
        "execveat (int dirfd, const char *path, char *const argv[], char *const envp[],\n          int flags)\n{",
        "execveat (int dirfd, const char *path, char *const argv[], char *const envp[],\n          int flags)\n{\n  APT_OHOS_TR (path, _ao_path);",
    )

    # chown.c & lchown.c — translate + soften EPERM when active
    p = linux_dir / "chown.c"
    inject_include(p)
    replace_exact(
        p,
        """__chown (const char *file, uid_t owner, gid_t group)
{
#ifdef __NR_chown
  return INLINE_SYSCALL_CALL (chown, file, owner, groups);
#else
  return INLINE_SYSCALL_CALL (fchownat, AT_FDCWD, file, owner, group, 0);
#endif
}""",
        """__chown (const char *file, uid_t owner, gid_t group)
{
  APT_OHOS_TR (file, _ao_file);
#ifdef __NR_chown
  int r = INLINE_SYSCALL_CALL (chown, file, owner, group);
#else
  int r = INLINE_SYSCALL_CALL (fchownat, AT_FDCWD, file, owner, group, 0);
#endif
  if (r < 0 && errno == EPERM && __apt_ohos_allow_chown_eperm (owner, group))
    return 0;
  return r;
}""",
    )

    p = linux_dir / "lchown.c"
    inject_include(p)
    replace_exact(
        p,
        """__lchown (const char *file, uid_t owner, gid_t group)
{
#ifdef __NR_lchown
  return INLINE_SYSCALL_CALL (lchown, file, owner, group);
#else
  return INLINE_SYSCALL_CALL (fchownat, AT_FDCWD, file, owner, group,
\t\t\t      AT_SYMLINK_NOFOLLOW);
#endif
}""",
        """__lchown (const char *file, uid_t owner, gid_t group)
{
  APT_OHOS_TR (file, _ao_file);
#ifdef __NR_lchown
  int r = INLINE_SYSCALL_CALL (lchown, file, owner, group);
#else
  int r = INLINE_SYSCALL_CALL (fchownat, AT_FDCWD, file, owner, group,
\t\t\t       AT_SYMLINK_NOFOLLOW);
#endif
  if (r < 0 && errno == EPERM && __apt_ohos_allow_chown_eperm (owner, group))
    return 0;
  return r;
}""",
    )

    # bind.c & connect.c — translate AF_UNIX paths
    for fname, sym_call in [
        ("bind.c", "INLINE_SYSCALL_CALL (bind, fd, sa, len)"),
        ("connect.c", "SYSCALL_CANCEL (connect, fd, sa, len)"),
    ]:
        p = linux_dir / fname
        s = read_text(p)
        s = "#include <apt_ohos_path.h>\n#include <errno.h>\n#include <sys/un.h>\n#include <string.h>\n" + s
        if fname == "bind.c":
            s = s.replace(
                "  return INLINE_SYSCALL_CALL (bind, fd, addr.__sockaddr__, len);",
                """  const struct sockaddr *sa = addr.__sockaddr__;
  struct sockaddr_un un_copy;
  if (sa != NULL && sa->sa_family == AF_UNIX && len > offsetof (struct sockaddr_un, sun_path))
    {
      const struct sockaddr_un *orig = (const struct sockaddr_un *) sa;
      if (orig->sun_path[0] == '/')
        {
          char pbuf[sizeof (un_copy.sun_path)];
          size_t maxp = len - offsetof (struct sockaddr_un, sun_path);
          if (maxp >= sizeof (pbuf)) maxp = sizeof (pbuf) - 1;
          __ao_memcpy (pbuf, orig->sun_path, maxp);
          pbuf[maxp] = '\\0';
          char trbuf[4096];
          const char *tr = __apt_ohos_translate (pbuf, trbuf, sizeof (trbuf));
          size_t trlen = __ao_strlen (tr);
          if (tr != pbuf && trlen < sizeof (un_copy.sun_path))
            {
              un_copy.sun_family = AF_UNIX;
              __ao_memcpy (un_copy.sun_path, tr, trlen + 1);
              sa = (const struct sockaddr *) &un_copy;
              len = (socklen_t) (offsetof (struct sockaddr_un, sun_path) + trlen + 1);
            }
        }
    }
  return INLINE_SYSCALL_CALL (bind, fd, sa, len);""",
            )
        else:
            s = s.replace(
                "  return SYSCALL_CANCEL (connect, fd, addr.__sockaddr__, len);",
                """  const struct sockaddr *sa = addr.__sockaddr__;
  struct sockaddr_un un_copy;
  const char *autostart_svc = NULL;
  if (sa != NULL && sa->sa_family == AF_UNIX && len > offsetof (struct sockaddr_un, sun_path))
    {
      const struct sockaddr_un *orig = (const struct sockaddr_un *) sa;
      if (orig->sun_path[0] == '/')
        {
          char pbuf[sizeof (un_copy.sun_path)];
          size_t maxp = len - offsetof (struct sockaddr_un, sun_path);
          if (maxp >= sizeof (pbuf)) maxp = sizeof (pbuf) - 1;
          __ao_memcpy (pbuf, orig->sun_path, maxp);
          pbuf[maxp] = '\\0';
          if (strcmp (pbuf, "/tmp/.X11-unix/X1") == 0)
            autostart_svc = "apt-ohos-gui";
          else if (strcmp (pbuf, "/tmp/.virgl_test") == 0)
            autostart_svc = "apt-ohos-gpu";
          char trbuf[4096];
          const char *tr = __apt_ohos_translate (pbuf, trbuf, sizeof (trbuf));
          size_t trlen = __ao_strlen (tr);
          if (tr != pbuf && trlen < sizeof (un_copy.sun_path))
            {
              un_copy.sun_family = AF_UNIX;
              __ao_memcpy (un_copy.sun_path, tr, trlen + 1);
              sa = (const struct sockaddr *) &un_copy;
              len = (socklen_t) (offsetof (struct sockaddr_un, sun_path) + trlen + 1);
            }
        }
    }
  int r = SYSCALL_CANCEL (connect, fd, sa, len);
  if (r < 0 && autostart_svc != NULL && (errno == ENOENT || errno == ECONNREFUSED))
    {
      static int _ao_gui_woke = 0;
      if (!_ao_gui_woke)
        {
          _ao_gui_woke = 1;
          if (__apt_ohos_autostart_service (autostart_svc) == 0)
            {
              for (int _t = 0; _t < 30; _t++)
                {
                  r = SYSCALL_CANCEL (connect, fd, sa, len);
                  if (r == 0 || (errno != ENOENT && errno != ECONNREFUSED))
                    break;
                  struct { long tv_sec; long tv_nsec; } _ts = { 0, 100000000L };
                  __ao_raw_svc6 (101 /* nanosleep */, (long) (uintptr_t) &_ts, 0, 0, 0, 0, 0);
                }
            }
        }
    }
  return r;""",
            )
        write_text(p, s)

    # getsockopt.c — normalize SO_PEERCRED uid/gid to virtual root (fixes D-Bus EXTERNAL auth,
    # PostgreSQL peer auth, PulseAudio, PipeWire, etc. natively without workarounds)
    p = linux_dir / "getsockopt.c"
    inject_include(p)
    replace_exact(
        p,
        "#endif\n\n return r;\n}",
        """#endif

  if (r == 0 && level == SOL_SOCKET && optname == SO_PEERCRED
      && optval != NULL && len != NULL && *len >= 12)
    {
      struct { int32_t pid; uid_t uid; gid_t gid; } *uc = optval;
      __apt_ohos_fix_peercred_ids (&uc->uid, &uc->gid);
    }
  return r;
}""",
    )

    # recvmsg.c — normalize SCM_CREDENTIALS uid/gid in ancillary control messages
    p = linux_dir / "recvmsg.c"
    inject_include(p)
    replace_exact(
        p,
        "  return r;\n}\n#if __TIMESIZE != 64",
        """  if (r >= 0 && msg != NULL && msg->msg_control != NULL
      && msg->msg_controllen >= sizeof (struct cmsghdr))
    {
      for (struct cmsghdr *cm = CMSG_FIRSTHDR (msg); cm != NULL;
           cm = CMSG_NXTHDR (msg, cm))
        {
          if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == 2 /* SCM_CREDENTIALS */
              && cm->cmsg_len >= CMSG_LEN (12))
            {
              struct { int32_t pid; uid_t uid; gid_t gid; } *uc = (void *) CMSG_DATA (cm);
              __apt_ohos_fix_peercred_ids (&uc->uid, &uc->gid);
            }
        }
    }
  return r;
}
#if __TIMESIZE != 64""",
    )

    # sendto.c & sendmsg.c — translate AF_UNIX paths for DGRAM sockets (syslog, sd_notify, etc.)
    p = linux_dir / "sendto.c"
    s = "#include <apt_ohos_path.h>\n#include <sys/un.h>\n#include <stddef.h>\n" + read_text(p)
    s = s.replace(
        "  return SYSCALL_CANCEL (sendto, fd, buf, len, flags, addr.__sockaddr__,\n                         addrlen);",
        """  const struct sockaddr *sa = addr.__sockaddr__;
  struct sockaddr_un un_copy;
  if (sa != NULL && sa->sa_family == AF_UNIX && addrlen > offsetof (struct sockaddr_un, sun_path))
    {
      const struct sockaddr_un *orig = (const struct sockaddr_un *) sa;
      if (orig->sun_path[0] == '/')
        {
          char pbuf[sizeof (un_copy.sun_path)];
          size_t maxp = addrlen - offsetof (struct sockaddr_un, sun_path);
          if (maxp >= sizeof (pbuf)) maxp = sizeof (pbuf) - 1;
          __ao_memcpy (pbuf, orig->sun_path, maxp);
          pbuf[maxp] = '\\0';
          char trbuf[4096];
          const char *tr = __apt_ohos_translate (pbuf, trbuf, sizeof (trbuf));
          size_t trlen = __ao_strlen (tr);
          if (tr != pbuf && trlen < sizeof (un_copy.sun_path))
            {
              un_copy.sun_family = AF_UNIX;
              __ao_memcpy (un_copy.sun_path, tr, trlen + 1);
              sa = (const struct sockaddr *) &un_copy;
              addrlen = (socklen_t) (offsetof (struct sockaddr_un, sun_path) + trlen + 1);
            }
        }
    }
  return SYSCALL_CANCEL (sendto, fd, buf, len, flags, sa, addrlen);""",
    )
    write_text(p, s)

    p = linux_dir / "sendmsg.c"
    s = "#include <apt_ohos_path.h>\n#include <sys/un.h>\n#include <stddef.h>\n" + read_text(p)
    s = s.replace(
        "  return SYSCALL_CANCEL (sendmsg, fd, msg, flags);",
        """  struct msghdr msg_copy;
  struct sockaddr_un un_copy;
  if (msg != NULL && msg->msg_name != NULL
      && msg->msg_namelen > offsetof (struct sockaddr_un, sun_path))
    {
      const struct sockaddr *sa = (const struct sockaddr *) msg->msg_name;
      if (sa->sa_family == AF_UNIX)
        {
          const struct sockaddr_un *orig = (const struct sockaddr_un *) sa;
          if (orig->sun_path[0] == '/')
            {
              char pbuf[sizeof (un_copy.sun_path)];
              size_t maxp = msg->msg_namelen - offsetof (struct sockaddr_un, sun_path);
              if (maxp >= sizeof (pbuf)) maxp = sizeof (pbuf) - 1;
              __ao_memcpy (pbuf, orig->sun_path, maxp);
              pbuf[maxp] = '\\0';
              char trbuf[4096];
              const char *tr = __apt_ohos_translate (pbuf, trbuf, sizeof (trbuf));
              size_t trlen = __ao_strlen (tr);
              if (tr != pbuf && trlen < sizeof (un_copy.sun_path))
                {
                  un_copy.sun_family = AF_UNIX;
                  __ao_memcpy (un_copy.sun_path, tr, trlen + 1);
                  msg_copy = *msg;
                  msg_copy.msg_name = &un_copy;
                  msg_copy.msg_namelen = (socklen_t) (offsetof (struct sockaddr_un, sun_path) + trlen + 1);
                  msg = &msg_copy;
                }
            }
        }
    }
  char cbuf_copy[512];
  if (msg != NULL && msg->msg_control != NULL && msg->msg_controllen > 0
      && msg->msg_controllen <= sizeof (cbuf_copy)
      && __apt_ohos_active (__apt_ohos_get_root ()))
    {
      int has_cred = 0;
      for (struct cmsghdr *cm = CMSG_FIRSTHDR (msg); cm != NULL;
           cm = CMSG_NXTHDR ((struct msghdr *) msg, cm))
        {
          if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == 2 /* SCM_CREDENTIALS */
              && cm->cmsg_len >= CMSG_LEN (12))
            {
              has_cred = 1;
              break;
            }
        }
      if (has_cred)
        {
          __ao_memcpy (cbuf_copy, msg->msg_control, msg->msg_controllen);
          if (msg != &msg_copy)
            msg_copy = *msg;
          msg_copy.msg_control = cbuf_copy;
          msg = &msg_copy;
          uint32_t real_uid = (uint32_t) __ao_raw_svc6 (174 /* getuid */, 0, 0, 0, 0, 0, 0);
          uint32_t real_gid = (uint32_t) __ao_raw_svc6 (176 /* getgid */, 0, 0, 0, 0, 0, 0);
          for (struct cmsghdr *cm = CMSG_FIRSTHDR (&msg_copy); cm != NULL;
               cm = CMSG_NXTHDR (&msg_copy, cm))
            {
              if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == 2 /* SCM_CREDENTIALS */
                  && cm->cmsg_len >= CMSG_LEN (12))
                {
                  struct { int32_t pid; uint32_t uid; uint32_t gid; } *uc =
                    (void *) CMSG_DATA (cm);
                  if (uc->uid == 0) uc->uid = real_uid;
                  if (uc->gid == 0) uc->gid = real_gid;
                }
            }
        }
    }
  return SYSCALL_CANCEL (sendmsg, fd, msg, flags);""",
    )
    write_text(p, s)

    # getcwd.c — reverse-translate mapped FHS paths under <root> back to canonical FHS
    p = linux_dir / "getcwd.c"
    inject_include(p)
    replace_exact(
        p,
        "  retval = INLINE_SYSCALL (getcwd, 2, path, alloc_size);\n  if (retval > 0 && path[0] == '/')\n    {",
        "  retval = INLINE_SYSCALL (getcwd, 2, path, alloc_size);\n  if (retval > 0 && path[0] == '/')\n    {\n      retval = (int) (__apt_ohos_untranslate_cwd (path, (size_t) (retval - 1)) + 1);",
    )

    # csu/libc-start.c — fallback Chromium/Electron/CEF --no-sandbox injection when
    # launched directly from HarmonyOS host musl without going through glibc execve
    p = src / "csu/libc-start.c"
    inject_include(p)
    replace_exact(
        p,
        "  __libc_start_call_main (main, argc, argv MAIN_AUXVEC_PARAM);",
        """#ifdef SHARED
  {
    static char *_ao_ns_argv[1024];
    if (argc > 0 && argc < 1020 && argv != NULL)
      {
        char _ao_exe[4096];
        long _ao_en = __ao_raw_svc6 (78 /* readlinkat */, -100,
                                     (long) (uintptr_t) "/proc/self/exe",
                                     (long) (uintptr_t) _ao_exe,
                                     (long) (sizeof (_ao_exe) - 1), 0, 0);
        if (_ao_en > 0)
          {
            _ao_exe[_ao_en] = '\\0';
            if (__apt_ohos_needs_no_sandbox (_ao_exe, argv))
              {
                _ao_ns_argv[0] = argv[0];
                _ao_ns_argv[1] = (char *) "--no-sandbox";
                for (int _i = 1; _i < argc; _i++)
                  _ao_ns_argv[_i + 1] = argv[_i];
                _ao_ns_argv[argc + 1] = NULL;
                argc += 1;
                argv = _ao_ns_argv;
              }
          }
      }
  }
#endif
  __libc_start_call_main (main, argc, argv MAIN_AUXVEC_PARAM);""",
    )

    # 3. Remove shadowed entries from syscalls.list files and write C wrappers
    remove_syscalls_list_entries(
        src / "sysdeps/unix/sysv/linux/syscalls.list",
        {
            "execve",
            "getegid",
            "geteuid",
            "getresuid",
            "getresgid",
            "fchownat",
            "inotify_add_watch",
            "linkat",
            "mkdirat",
            "readlinkat",
            "symlinkat",
            "unlinkat",
            "setxattr",
            "lsetxattr",
            "getxattr",
            "lgetxattr",
            "listxattr",
            "llistxattr",
            "removexattr",
            "lremovexattr",
            "close_range",
            "setfsuid",
            "setfsgid",
            "name_to_handle_at",
            "unshare",
            "setns",
            "mount",
            "pivot_root",
            "fanotify_init",
            "pkey_alloc",
            "pkey_free",
            "delete_module",
            "init_module",
            "fsconfig",
            "fsmount",
            "fsopen",
            "fspick",
            "mount_setattr",
            "move_mount",
            "open_tree",
            "process_mrelease",
            "remap_file_pages",
            "swapon",
            "swapoff",
        },
    )
    remove_syscalls_list_entries(
        src / "sysdeps/unix/syscalls.list",
        {
            "chdir",
            "chroot",
            "fchown",
            "getgid",
            "getgroups",
            "getuid",
            "uname",
            "acct",
            "setdomain",
            "swapon",
            "swapoff",
            "vhangup",
        },
    )

    # New C wrappers replacing removed syscalls.list entries
    new_files: dict[str, str] = {}

    new_files["execve.c"] = """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <sysdep.h>

int
__execve (const char *path, char *const argv[], char *const envp[])
{
  long r = __apt_ohos_execve_raw (path, argv, envp);
  if (r < 0)
    return INLINE_SYSCALL_ERROR_RETURN_VALUE ((int) (-r));
  return (int) r;
}
weak_alias (__execve, execve)
"""

    new_files["chdir.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

int
__chdir (const char *path)
{
  APT_OHOS_TR (path, _ao_path);
  return INLINE_SYSCALL_CALL (chdir, path);
}
weak_alias (__chdir, chdir)
"""

    new_files["chroot.c"] = """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <sysdep.h>

int
chroot (const char *path)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid != 0)
        return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
      if (path == NULL)
        return INLINE_SYSCALL_ERROR_RETURN_VALUE (EFAULT);
      return 0;
    }
  return INLINE_SYSCALL_CALL (chroot, path);
}
"""

    new_files["inotify_add_watch.c"] = """#include <apt_ohos_path.h>
#include <sys/inotify.h>
#include <sysdep.h>

int
inotify_add_watch (int fd, const char *name, uint32_t mask)
{
  APT_OHOS_TR (name, _ao_name);
  return INLINE_SYSCALL_CALL (inotify_add_watch, fd, name, mask);
}
"""

    new_files["mkdirat.c"] = """#include <errno.h>
#include <apt_ohos_path.h>
#include <sys/stat.h>
#include <sysdep.h>

int
__mkdirat (int fd, const char *path, mode_t mode)
{
  APT_OHOS_TR (path, _ao_path);
  if (__apt_ohos_deny_write (fd, path, 1))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);
  return INLINE_SYSCALL_CALL (mkdirat, fd, path, mode);
}
weak_alias (__mkdirat, mkdirat)
"""

    new_files["unlinkat.c"] = """#include <errno.h>
#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

int
__unlinkat (int fd, const char *name, int flag)
{
  APT_OHOS_TR (name, _ao_name);
  if (__apt_ohos_deny_write (fd, name, 1))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EACCES);
  return INLINE_SYSCALL_CALL (unlinkat, fd, name, flag);
}
weak_alias (__unlinkat, unlinkat)
"""

    new_files["linkat.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

int
linkat (int fromfd, const char *from, int tofd, const char *to, int flags)
{
  APT_OHOS_TR (from, _ao_from);
  APT_OHOS_TR (to, _ao_to);
  return INLINE_SYSCALL_CALL (linkat, fromfd, from, tofd, to, flags);
}
"""

    new_files["symlinkat.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

int
__symlinkat (const char *from, int fd, const char *to)
{
  APT_OHOS_TR (from, _ao_from);
  APT_OHOS_TR (to, _ao_to);
  return INLINE_SYSCALL_CALL (symlinkat, from, fd, to);
}
weak_alias (__symlinkat, symlinkat)
"""

    new_files["readlinkat.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

ssize_t
__readlinkat (int fd, const char *path, char *buf, size_t len)
{
  const char *orig_path = path;
  APT_OHOS_TR (path, _ao_path);
  ssize_t r = INLINE_SYSCALL_CALL (readlinkat, fd, path, buf, len);
  return __apt_ohos_untranslate_link (orig_path, buf, r);
}
weak_alias (__readlinkat, readlinkat)
libc_hidden_weak (readlinkat)
"""

    new_files["fchown.c"] = """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <sysdep.h>

int
__fchown (int fd, uid_t owner, gid_t group)
{
  int r = INLINE_SYSCALL_CALL (fchown, fd, owner, group);
  if (r < 0 && errno == EPERM && __apt_ohos_allow_chown_eperm (owner, group))
    return 0;
  return r;
}
weak_alias (__fchown, fchown)
"""

    new_files["fchownat.c"] = """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <sysdep.h>

int
__fchownat (int fd, const char *file, uid_t owner, gid_t group, int flag)
{
  APT_OHOS_TR (file, _ao_file);
  int r = INLINE_SYSCALL_CALL (fchownat, fd, file, owner, group, flag);
  if (r < 0 && errno == EPERM && __apt_ohos_allow_chown_eperm (owner, group))
    return 0;
  return r;
}
weak_alias (__fchownat, fchownat)
"""

    new_files["close_range.c"] = """#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <not-cancel.h>
#include <stdlib.h>
#include <unistd.h>
#include <sysdep.h>

/*
 * OHOS: close_range (aarch64 436) triggers SIGSYS on HongMeng Kernel.
 * Implement close_range in userspace via /proc/self/fd.
 */
int
__close_range (unsigned int lowfd, unsigned int highfd, int flags)
{
  if (lowfd > highfd)
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EINVAL);
  if (flags & ~(CLOSE_RANGE_CLOEXEC | CLOSE_RANGE_UNSHARE))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EINVAL);

  int dirfd = __open64_nocancel ("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dirfd < 0)
    {
      unsigned int cap = highfd < 1024 ? highfd : 1024;
      for (unsigned int fd = lowfd; fd <= cap; fd++)
        {
          if (flags & CLOSE_RANGE_CLOEXEC)
            __fcntl64_nocancel ((int) fd, F_SETFD, FD_CLOEXEC);
          else
            __close_nocancel ((int) fd);
        }
      return 0;
    }

  char buf[4096];
  for (;;)
    {
      ssize_t nread = INLINE_SYSCALL_CALL (getdents64, dirfd, buf, sizeof (buf));
      if (nread <= 0)
        break;
      ssize_t pos = 0;
      while (pos < nread)
        {
          struct dirent64 *d = (struct dirent64 *) (buf + pos);
          pos += d->d_reclen;
          if (d->d_name[0] < '0' || d->d_name[0] > '9')
            continue;
          unsigned long val = 0;
          int ok = 1;
          for (const char *p = d->d_name; *p; p++)
            {
              if (*p < '0' || *p > '9') { ok = 0; break; }
              val = val * 10 + (unsigned long) (*p - '0');
            }
          if (!ok || (int) val == dirfd)
            continue;
          if (val >= lowfd && val <= highfd)
            {
              if (flags & CLOSE_RANGE_CLOEXEC)
                __fcntl64_nocancel ((int) val, F_SETFD, FD_CLOEXEC);
              else
                __close_nocancel ((int) val);
            }
        }
    }
  __close_nocancel (dirfd);
  return 0;
}
libc_hidden_def (__close_range)
weak_alias (__close_range, close_range)
"""

    # xattr wrappers
    new_files["getxattr.c"] = """#include <apt_ohos_path.h>
#include <sys/xattr.h>
#include <sysdep.h>

ssize_t
getxattr (const char *path, const char *name, void *value, size_t size)
{
  APT_OHOS_TR (path, _ao_path);
  return INLINE_SYSCALL_CALL (getxattr, path, name, value, size);
}
"""
    new_files["lgetxattr.c"] = """#include <apt_ohos_path.h>
#include <sys/xattr.h>
#include <sysdep.h>

ssize_t
lgetxattr (const char *path, const char *name, void *value, size_t size)
{
  APT_OHOS_TR (path, _ao_path);
  return INLINE_SYSCALL_CALL (lgetxattr, path, name, value, size);
}
"""
    new_files["setxattr.c"] = """#include <apt_ohos_path.h>
#include <errno.h>
#include <sys/xattr.h>
#include <sysdep.h>

int
setxattr (const char *path, const char *name, const void *value, size_t size, int flags)
{
  APT_OHOS_TR (path, _ao_path);
  int r = INLINE_SYSCALL_CALL (setxattr, path, name, value, size, flags);
  if (r < 0 && errno == EPERM && __apt_ohos_active (__apt_ohos_get_root ()))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EOPNOTSUPP);
  return r;
}
"""
    new_files["lsetxattr.c"] = """#include <apt_ohos_path.h>
#include <errno.h>
#include <sys/xattr.h>
#include <sysdep.h>

int
lsetxattr (const char *path, const char *name, const void *value, size_t size, int flags)
{
  APT_OHOS_TR (path, _ao_path);
  int r = INLINE_SYSCALL_CALL (lsetxattr, path, name, value, size, flags);
  if (r < 0 && errno == EPERM && __apt_ohos_active (__apt_ohos_get_root ()))
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EOPNOTSUPP);
  return r;
}
"""
    new_files["listxattr.c"] = """#include <apt_ohos_path.h>
#include <sys/xattr.h>
#include <sysdep.h>

ssize_t
listxattr (const char *path, char *list, size_t size)
{
  APT_OHOS_TR (path, _ao_path);
  return INLINE_SYSCALL_CALL (listxattr, path, list, size);
}
"""
    new_files["llistxattr.c"] = """#include <apt_ohos_path.h>
#include <sys/xattr.h>
#include <sysdep.h>

ssize_t
llistxattr (const char *path, char *list, size_t size)
{
  APT_OHOS_TR (path, _ao_path);
  return INLINE_SYSCALL_CALL (llistxattr, path, list, size);
}
"""
    new_files["removexattr.c"] = """#include <apt_ohos_path.h>
#include <sys/xattr.h>
#include <sysdep.h>

int
removexattr (const char *path, const char *name)
{
  APT_OHOS_TR (path, _ao_path);
  return INLINE_SYSCALL_CALL (removexattr, path, name);
}
"""
    new_files["lremovexattr.c"] = """#include <apt_ohos_path.h>
#include <sys/xattr.h>
#include <sysdep.h>

int
lremovexattr (const char *path, const char *name)
{
  APT_OHOS_TR (path, _ao_path);
  return INLINE_SYSCALL_CALL (lremovexattr, path, name);
}
"""

    # Virtualized UID/GID getters (state lives in setuid.c)
    new_files["getuid.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

uid_t
__getuid (void)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    return __apt_ohos_ids.ruid;
  return INTERNAL_SYSCALL_CALL (getuid);
}
weak_alias (__getuid, getuid)
"""
    new_files["geteuid.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

uid_t
__geteuid (void)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    return __apt_ohos_ids.euid;
  return INTERNAL_SYSCALL_CALL (geteuid);
}
weak_alias (__geteuid, geteuid)
"""
    new_files["getgid.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

gid_t
__getgid (void)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    return __apt_ohos_ids.rgid;
  return INTERNAL_SYSCALL_CALL (getgid);
}
weak_alias (__getgid, getgid)
"""
    new_files["getegid.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

gid_t
__getegid (void)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    return __apt_ohos_ids.egid;
  return INTERNAL_SYSCALL_CALL (getegid);
}
weak_alias (__getegid, getegid)
"""
    new_files["getresuid.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

int
__getresuid (uid_t *ruid, uid_t *euid, uid_t *suid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (ruid) *ruid = __apt_ohos_ids.ruid;
      if (euid) *euid = __apt_ohos_ids.euid;
      if (suid) *suid = __apt_ohos_ids.suid;
      return 0;
    }
  return INLINE_SYSCALL_CALL (getresuid, ruid, euid, suid);
}
libc_hidden_def (__getresuid)
weak_alias (__getresuid, getresuid)
"""
    new_files["getresgid.c"] = """#include <apt_ohos_path.h>
#include <unistd.h>
#include <sysdep.h>

int
__getresgid (gid_t *rgid, gid_t *egid, gid_t *sgid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (rgid) *rgid = __apt_ohos_ids.rgid;
      if (egid) *egid = __apt_ohos_ids.egid;
      if (sgid) *sgid = __apt_ohos_ids.sgid;
      return 0;
    }
  return INLINE_SYSCALL_CALL (getresgid, rgid, egid, sgid);
}
libc_hidden_def (__getresgid)
weak_alias (__getresgid, getresgid)
"""
    new_files["getgroups.c"] = """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <sysdep.h>

int
__getgroups (int size, gid_t list[])
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      int n = __apt_ohos_ids.ngroups;
      if (size == 0)
        return n;
      if (size < n)
        return INLINE_SYSCALL_ERROR_RETURN_VALUE (EINVAL);
      for (int i = 0; i < n; i++)
        list[i] = __apt_ohos_ids.groups[i];
      return n;
    }
  return INLINE_SYSCALL_CALL (getgroups, size, list);
}
weak_alias (__getgroups, getgroups)
"""

    # OHOS: HongMeng Kernel kills setfsuid(151)/setfsgid(152) and privileged/namespace
    # syscalls with SIGSYS instead of returning ENOSYS/EPERM.
    # ncurses/libtinfo calls setfsuid/setfsgid (breaking clear/tput/vim/less/htop).
    new_files["setfsuid.c"] = """#include <apt_ohos_path.h>
#include <sys/fsuid.h>
#include <sysdep.h>

int
setfsuid (uid_t uid)
{
  (void) uid;
  return (int) __apt_ohos_ids.euid;
}
"""
    new_files["setfsgid.c"] = """#include <apt_ohos_path.h>
#include <sys/fsuid.h>
#include <sysdep.h>

int
setfsgid (gid_t gid)
{
  (void) gid;
  return (int) __apt_ohos_ids.egid;
}
"""
    new_files["name_to_handle_at.c"] = """#include <errno.h>
#include <fcntl.h>
#include <sysdep.h>

int
name_to_handle_at (int dfd, const char *name, struct file_handle *handle,
                   int *mnt_id, int flags)
{
  (void) dfd; (void) name; (void) handle; (void) mnt_id; (void) flags;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);
}
"""
    new_files["unshare.c"] = """#include <errno.h>
#include <sched.h>
#include <sysdep.h>

int
unshare (int flags)
{
  (void) flags;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);
}
"""
    new_files["setns.c"] = """#include <errno.h>
#include <sched.h>
#include <sysdep.h>

int
setns (int fd, int nstype)
{
  (void) fd; (void) nstype;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);
}
"""
    new_files["mount.c"] = """#include <errno.h>
#include <sys/mount.h>
#include <sysdep.h>

int
__mount (const char *special_file, const char *dir, const char *fstype,
         unsigned long int rwflag, const void *data)
{
  (void) special_file; (void) dir; (void) fstype; (void) rwflag; (void) data;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
}
weak_alias (__mount, mount)
"""
    new_files["pivot_root.c"] = """#include <errno.h>
#include <sysdep.h>

int
pivot_root (const char *new_root, const char *put_old)
{
  (void) new_root; (void) put_old;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
}
"""
    new_files["fanotify_init.c"] = """#include <errno.h>
#include <sys/fanotify.h>
#include <sysdep.h>

int
fanotify_init (unsigned int flags, unsigned int event_f_flags)
{
  (void) flags; (void) event_f_flags;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);
}
"""
    new_files["pkey_alloc.c"] = """#include <errno.h>
#include <sys/mman.h>
#include <sysdep.h>

int
pkey_alloc (unsigned int flags, unsigned int access_rights)
{
  (void) flags; (void) access_rights;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);
}
"""
    new_files["pkey_free.c"] = """#include <errno.h>
#include <sys/mman.h>
#include <sysdep.h>

int
pkey_free (int key)
{
  (void) key;
  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);
}
"""
    # OHOS: virtualize uname() so Linux tools (neofetch, configure, pip, cmake,
    # python platform.system(), etc.) see Linux + valid semver release instead of
    # "HarmonyOS" / "HongMeng Kernel 1.13.0".
    new_files["uname.c"] = """#include <apt_ohos_path.h>
#include <sys/utsname.h>
#include <sysdep.h>

int
__uname (struct utsname *name)
{
  int r = INLINE_SYSCALL_CALL (uname, name);
  if (r == 0 && name != NULL && __apt_ohos_active (__apt_ohos_get_root ()))
    {
      static const char sysn[] = "Linux";
      static const char rel[]  = "6.8.0-45-generic";
      __ao_memcpy (name->sysname, sysn, sizeof (sysn));
      __ao_memcpy (name->release, rel, sizeof (rel));
    }
  return r;
}
libc_hidden_def (__uname)
weak_alias (__uname, uname)
libc_hidden_weak (uname)
"""

    # Remaining SIGSYS-blocked syscalls removed from syscalls.list -> ENOSYS/EPERM
    new_files["fsopen.c"] = "#include <errno.h>\n#include <sys/mount.h>\n#include <sysdep.h>\nint fsopen (const char *f, unsigned int fl) { (void)f; (void)fl; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["fsconfig.c"] = "#include <errno.h>\n#include <sys/mount.h>\n#include <sysdep.h>\nint fsconfig (int fd, unsigned int c, const char *k, const void *v, int a) { (void)fd;(void)c;(void)k;(void)v;(void)a; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["fsmount.c"] = "#include <errno.h>\n#include <sys/mount.h>\n#include <sysdep.h>\nint fsmount (int fd, unsigned int fl, unsigned int a) { (void)fd;(void)fl;(void)a; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["fspick.c"] = "#include <errno.h>\n#include <sys/mount.h>\n#include <sysdep.h>\nint fspick (int dfd, const char *p, unsigned int fl) { (void)dfd;(void)p;(void)fl; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["open_tree.c"] = "#include <errno.h>\n#include <sys/mount.h>\n#include <sysdep.h>\nint open_tree (int dfd, const char *p, unsigned int fl) { (void)dfd;(void)p;(void)fl; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["move_mount.c"] = "#include <errno.h>\n#include <sys/mount.h>\n#include <sysdep.h>\nint move_mount (int fdfd, const char *fp, int tdfd, const char *tp, unsigned int fl) { (void)fdfd;(void)fp;(void)tdfd;(void)tp;(void)fl; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["mount_setattr.c"] = "#include <errno.h>\n#include <sys/mount.h>\n#include <sysdep.h>\nint mount_setattr (int dfd, const char *p, unsigned int fl, struct mount_attr *a, size_t sz) { (void)dfd;(void)p;(void)fl;(void)a;(void)sz; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["process_mrelease.c"] = "#include <errno.h>\n#include <sys/mman.h>\n#include <sysdep.h>\nint process_mrelease (int pfd, unsigned int fl) { (void)pfd;(void)fl; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\n"
    new_files["remap_file_pages.c"] = "#include <errno.h>\n#include <sys/mman.h>\n#include <sysdep.h>\nint __remap_file_pages (void *a, size_t s, int p, size_t pg, int fl) { (void)a;(void)s;(void)p;(void)pg;(void)fl; return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS); }\nweak_alias (__remap_file_pages, remap_file_pages)\n"
    new_files["swapon.c"] = "#include <errno.h>\n#include <sys/swap.h>\n#include <sysdep.h>\nint __swapon (const char *p, int fl) { (void)p;(void)fl; return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM); }\nweak_alias (__swapon, swapon)\n"
    new_files["swapoff.c"] = "#include <errno.h>\n#include <sys/swap.h>\n#include <sysdep.h>\nint __swapoff (const char *p) { (void)p; return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM); }\nweak_alias (__swapoff, swapoff)\n"
    new_files["acct.c"] = "#include <errno.h>\n#include <unistd.h>\n#include <sysdep.h>\nint acct (const char *p) { (void)p; return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM); }\n"
    new_files["setdomain.c"] = "#include <errno.h>\n#include <unistd.h>\n#include <sysdep.h>\nint setdomainname (const char *n, size_t l) { (void)n;(void)l; return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM); }\n"
    new_files["vhangup.c"] = "#include <errno.h>\n#include <unistd.h>\n#include <sysdep.h>\nint vhangup (void) { return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM); }\n"
    new_files["init_module.c"] = "#include <errno.h>\n#include <sysdep.h>\nint init_module (void *a, unsigned long b, const char *c) { (void)a;(void)b;(void)c; return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM); }\n"
    new_files["delete_module.c"] = "#include <errno.h>\n#include <sysdep.h>\nint delete_module (const char *a, unsigned int b) { (void)a;(void)b; return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM); }\n"

    for fname, content in new_files.items():
        write_text(linux_dir / fname, content)

    # OHOS: HongMeng Kernel denies NETLINK_AUDIT (9) with EACCES instead of
    # EPROTONOSUPPORT, causing libaudit / shadow (groupadd/useradd/adduser) to
    # abort package postinst scripts (e.g. dbus, openssh-server, nginx).
    p = linux_dir / "socket.c"
    inject_include(p)
    replace_exact(
        p,
        "__socket (int fd, int type, int domain)\n{",
        "__socket (int fd, int type, int domain)\n{\n"
        "  /* fd=domain(AF_NETLINK=16), domain=protocol(NETLINK_AUDIT=9) */\n"
        "  if (fd == AF_NETLINK && domain == 9\n"
        "      && __apt_ohos_active (__apt_ohos_get_root ()))\n"
        "    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPROTONOSUPPORT);",
    )

    # Register EXTRA syscalls & apt-ohos helper units in sysdep_routines
    replace_exact(
        linux_dir / "Makefile",
        "  ohos-epoll-oneshot \\\n",
        "  ohos-epoll-oneshot \\\n"
        "  apt-ohos-go-rewrite \\\n"
        "  apt-ohos-shm \\\n"
        "  inotify_add_watch \\\n"
        "  mount \\\n"
        "  pivot_root \\\n"
        "  unshare \\\n"
        "  setns \\\n"
        "  name_to_handle_at \\\n"
        "  fanotify_init \\\n"
        "  pkey_alloc \\\n"
        "  pkey_free \\\n"
        "  delete_module \\\n"
        "  init_module \\\n"
        "  fsconfig \\\n"
        "  fsmount \\\n"
        "  fsopen \\\n"
        "  fspick \\\n"
        "  mount_setattr \\\n"
        "  move_mount \\\n"
        "  open_tree \\\n"
        "  process_mrelease \\\n",
    )
    replace_exact(
        linux_dir / "Makefile",
        "ifeq ($(subdir),misc)\n",
        "ifeq ($(subdir),misc)\nCFLAGS-apt-ohos-go-rewrite.c += -mgeneral-regs-only\n",
    )

    # Also shield existing C wrappers for SIGSYS-blocked syscalls
    replace_exact(
        linux_dir / "open_by_handle_at.c",
        "  return SYSCALL_CANCEL (open_by_handle_at, mount_fd, handle, flags);",
        "  (void) mount_fd; (void) handle; (void) flags;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "umount2.c",
        "  return INLINE_SYSCALL_CALL (umount2, special_file, flags);",
        "  (void) special_file; (void) flags;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);",
    )
    replace_exact(
        linux_dir / "fanotify_mark.c",
        "  return INLINE_SYSCALL_CALL (fanotify_mark, fd, flags, SYSCALL_LL64 (mask),\n\t\t\t      dirfd, pathname);",
        "  (void) fd; (void) flags; (void) mask; (void) dirfd; (void) pathname;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "pkey_mprotect.c",
        "  return INLINE_SYSCALL_CALL (pkey_mprotect, addr, len, prot, pkey);",
        "  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )

    # Shield remaining SIGSYS-blocked C wrappers (POSIX MQ, SysV IPC, clock_set/adj, reboot)
    replace_exact(
        linux_dir / "clock_adjtime.c",
        "__clock_adjtime64 (const clockid_t clock_id, struct __timex64 *tx64)\n{",
        "__clock_adjtime64 (const clockid_t clock_id, struct __timex64 *tx64)\n{\n  (void) clock_id; (void) tx64;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);",
    )
    replace_exact(
        linux_dir / "clock_settime.c",
        "__clock_settime64 (clockid_t clock_id, const struct __timespec64 *tp)\n{",
        "__clock_settime64 (clockid_t clock_id, const struct __timespec64 *tp)\n{\n  (void) clock_id; (void) tp;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);",
    )
    replace_exact(
        linux_dir / "reboot.c",
        "  return INLINE_SYSCALL (reboot, 3, (int) 0xfee1dead, 672274793, howto);",
        "  (void) howto;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);",
    )
    replace_exact(
        linux_dir / "mq_open.c",
        "  return INLINE_SYSCALL (mq_open, 4, name + 1, oflag, mode, attr);",
        "  (void) mode; (void) attr;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "mq_unlink.c",
        "  int ret = INTERNAL_SYSCALL_CALL (mq_unlink, name + 1);",
        "  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);\n  int ret = 0;",
    )
    replace_exact(
        linux_dir / "mq_notify.c",
        "  int retval = INLINE_SYSCALL (mq_notify, 2, mqdes, &se);",
        "  (void) mqdes;\n  int retval = INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "mq_timedsend.c",
        "___mq_timedsend_time64 (mqd_t mqdes, const char *msg_ptr, size_t msg_len,\n\t\t\tunsigned int msg_prio,\n\t\t\tconst struct __timespec64 *abs_timeout)\n{",
        "___mq_timedsend_time64 (mqd_t mqdes, const char *msg_ptr, size_t msg_len,\n\t\t\tunsigned int msg_prio,\n\t\t\tconst struct __timespec64 *abs_timeout)\n{\n  (void) mqdes; (void) msg_ptr; (void) msg_len; (void) msg_prio; (void) abs_timeout;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "mq_timedreceive.c",
        "___mq_timedreceive_time64 (mqd_t mqdes, char *__restrict msg_ptr, size_t msg_len,\n                          unsigned int *__restrict msg_prio,\n                          const struct __timespec64 *__restrict abs_timeout)\n{",
        "___mq_timedreceive_time64 (mqd_t mqdes, char *__restrict msg_ptr, size_t msg_len,\n                          unsigned int *__restrict msg_prio,\n                          const struct __timespec64 *__restrict abs_timeout)\n{\n  (void) mqdes; (void) msg_ptr; (void) msg_len; (void) msg_prio; (void) abs_timeout;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "mq_setattr.c",
        "  return INLINE_SYSCALL_CALL (mq_getsetattr, mqdes, mqstat, omqstat);",
        "  (void) mqdes; (void) mqstat; (void) omqstat;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "msgget.c",
        "  return INLINE_SYSCALL_CALL (msgget, key, msgflg);",
        "  (void) key; (void) msgflg;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "msgrcv.c",
        "  return SYSCALL_CANCEL (msgrcv, msqid, msgp, msgsz, msgtyp, msgflg);",
        "  (void) msqid; (void) msgp; (void) msgsz; (void) msgtyp; (void) msgflg;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "msgsnd.c",
        "  return SYSCALL_CANCEL (msgsnd, msqid, msgp, msgsz, msgflg);",
        "  (void) msqid; (void) msgp; (void) msgsz; (void) msgflg;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "semget.c",
        "  return INLINE_SYSCALL_CALL (semget, key, nsems, semflg);",
        "  (void) key; (void) nsems; (void) semflg;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    replace_exact(
        linux_dir / "semtimedop.c",
        "semtimedop_syscall (int semid, struct sembuf *sops, size_t nsops,\n\t\t    const struct __timespec64 *timeout)\n{",
        "semtimedop_syscall (int semid, struct sembuf *sops, size_t nsops,\n\t\t    const struct __timespec64 *timeout)\n{\n  (void) semid; (void) sops; (void) nsops; (void) timeout;\n  return INLINE_SYSCALL_ERROR_RETURN_VALUE (ENOSYS);",
    )
    # Wire indirect syscall(nr, ...) through __apt_ohos_syscall_c so libraries
    # using syscall(SYS_statx/openat2/renameat2/...) like libuv (Node/Electron/Neovim)
    # and Rust std get full FHS path translation, stat normalization, and SIGSYS shielding.
    write_text(
        linux_dir / "aarch64/syscall.S",
        """#include <sysdep.h>

ENTRY (syscall)
\tb\t__apt_ohos_syscall_c
PSEUDO_END (syscall)
""",
    )

    # Wire SysV Shared Memory (shmget/shmat/shmdt/shmctl) to real file-backed
    # user-space MAP_SHARED emulation in apt-ohos-shm.c (P2 #8).
    replace_exact(
        linux_dir / "shmget.c",
        "  return INLINE_SYSCALL_CALL (shmget, key, size, shmflg, NULL);",
        "  extern int __apt_ohos_shmget (key_t, size_t, int) attribute_hidden;\n  return __apt_ohos_shmget (key, size, shmflg);",
    )
    replace_exact(
        linux_dir / "shmat.c",
        "  return (void*) INLINE_SYSCALL_CALL (shmat, shmid, shmaddr, shmflg);",
        "  extern void *__apt_ohos_shmat (int, const void *, int) attribute_hidden;\n  return __apt_ohos_shmat (shmid, shmaddr, shmflg);",
    )
    replace_exact(
        linux_dir / "shmdt.c",
        "  return INLINE_SYSCALL_CALL (shmdt, shmaddr);",
        "  extern int __apt_ohos_shmdt (const void *) attribute_hidden;\n  return __apt_ohos_shmdt (shmaddr);",
    )
    replace_exact(
        linux_dir / "shmctl.c",
        "  return INLINE_SYSCALL_CALL (shmctl, shmid, cmd | __IPC_64, buf);",
        "  extern int __apt_ohos_shmctl (int, int, struct shmid_ds *) attribute_hidden;\n  return __apt_ohos_shmctl (shmid, cmd, (struct shmid_ds *) buf);",
    )

    # 4. Patch setuid/seteuid/setreuid/setresuid/setgid/setegid/setregid/setresgid/setgroups
    # Default virtual identity is standard Linux user `harmonyos` (1000:1000, groups {1000, 27(sudo)}).
    # `sudo` / `su` / system tools pass `APT_OHOS_UID=0` (and optional `APT_OHOS_GID=0`) in envp,
    # parsed once at process startup in `csu/init-first.c` before constructors & main().
    write_text(
        linux_dir / "setuid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

struct __apt_ohos_id_state_t __apt_ohos_ids attribute_hidden = {
  .ruid = 1000, .euid = 1000, .suid = 1000,
  .rgid = 1000, .egid = 1000, .sgid = 1000,
  .ngroups = 2,
  .groups = { 1000, 27 },
};

int
__setuid (uid_t uid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid == 0)
        {
          __apt_ohos_ids.ruid = uid;
          __apt_ohos_ids.euid = uid;
          __apt_ohos_ids.suid = uid;
          return 0;
        }
      if (uid == __apt_ohos_ids.ruid || uid == __apt_ohos_ids.euid
          || uid == __apt_ohos_ids.suid)
        {
          __apt_ohos_ids.euid = uid;
          return 0;
        }
      return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
    }
  return INLINE_SETXID_SYSCALL (setuid, 1, uid);
}
#ifndef __setuid
weak_alias (__setuid, setuid)
#endif
""",
    )

    write_text(
        linux_dir / "seteuid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

int
seteuid (uid_t uid)
{
  if (uid == (uid_t) ~0)
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EINVAL);
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid == 0 || uid == __apt_ohos_ids.ruid
          || uid == __apt_ohos_ids.euid || uid == __apt_ohos_ids.suid)
        {
          __apt_ohos_ids.euid = uid;
          return 0;
        }
      return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
    }
  return INLINE_SETXID_SYSCALL (setresuid, 3, -1, uid, -1);
}
libc_hidden_def (seteuid)
""",
    )

    write_text(
        linux_dir / "setreuid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

int
__setreuid (uid_t ruid, uid_t euid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid != 0)
        {
          if (ruid != (uid_t) -1 && ruid != __apt_ohos_ids.ruid
              && ruid != __apt_ohos_ids.euid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
          if (euid != (uid_t) -1 && euid != __apt_ohos_ids.ruid
              && euid != __apt_ohos_ids.euid && euid != __apt_ohos_ids.suid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
        }
      if (ruid != (uid_t) -1) __apt_ohos_ids.ruid = ruid;
      if (euid != (uid_t) -1) __apt_ohos_ids.euid = euid;
      return 0;
    }
  return INLINE_SETXID_SYSCALL (setreuid, 2, ruid, euid);
}
#ifndef __setreuid
weak_alias (__setreuid, setreuid)
#endif
""",
    )

    write_text(
        linux_dir / "setresuid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

int
__setresuid (uid_t ruid, uid_t euid, uid_t suid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid != 0)
        {
          if (ruid != (uid_t) -1 && ruid != __apt_ohos_ids.ruid
              && ruid != __apt_ohos_ids.euid && ruid != __apt_ohos_ids.suid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
          if (euid != (uid_t) -1 && euid != __apt_ohos_ids.ruid
              && euid != __apt_ohos_ids.euid && euid != __apt_ohos_ids.suid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
          if (suid != (uid_t) -1 && suid != __apt_ohos_ids.ruid
              && suid != __apt_ohos_ids.euid && suid != __apt_ohos_ids.suid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
        }
      if (ruid != (uid_t) -1) __apt_ohos_ids.ruid = ruid;
      if (euid != (uid_t) -1) __apt_ohos_ids.euid = euid;
      if (suid != (uid_t) -1) __apt_ohos_ids.suid = suid;
      return 0;
    }
  return INLINE_SETXID_SYSCALL (setresuid, 3, ruid, euid, suid);
}
libc_hidden_def (__setresuid)
#ifndef __setresuid
weak_alias (__setresuid, setresuid)
#endif
""",
    )

    write_text(
        linux_dir / "setgid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

int
__setgid (gid_t gid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid == 0)
        {
          __apt_ohos_ids.rgid = gid;
          __apt_ohos_ids.egid = gid;
          __apt_ohos_ids.sgid = gid;
          return 0;
        }
      if (gid == __apt_ohos_ids.rgid || gid == __apt_ohos_ids.egid
          || gid == __apt_ohos_ids.sgid)
        {
          __apt_ohos_ids.egid = gid;
          return 0;
        }
      return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
    }
  return INLINE_SETXID_SYSCALL (setgid, 1, gid);
}
#ifndef __setgid
weak_alias (__setgid, setgid)
#endif
""",
    )

    write_text(
        linux_dir / "setegid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

int
setegid (gid_t gid)
{
  if (gid == (gid_t) ~0)
    return INLINE_SYSCALL_ERROR_RETURN_VALUE (EINVAL);
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid == 0 || gid == __apt_ohos_ids.rgid
          || gid == __apt_ohos_ids.egid || gid == __apt_ohos_ids.sgid)
        {
          __apt_ohos_ids.egid = gid;
          return 0;
        }
      return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
    }
  return INLINE_SETXID_SYSCALL (setresgid, 3, -1, gid, -1);
}
libc_hidden_def (setegid)
""",
    )

    write_text(
        linux_dir / "setregid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

int
__setregid (gid_t rgid, gid_t egid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid != 0)
        {
          if (rgid != (gid_t) -1 && rgid != __apt_ohos_ids.rgid
              && rgid != __apt_ohos_ids.egid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
          if (egid != (gid_t) -1 && egid != __apt_ohos_ids.rgid
              && egid != __apt_ohos_ids.egid && egid != __apt_ohos_ids.sgid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
        }
      if (rgid != (gid_t) -1) __apt_ohos_ids.rgid = rgid;
      if (egid != (gid_t) -1) __apt_ohos_ids.egid = egid;
      return 0;
    }
  return INLINE_SETXID_SYSCALL (setregid, 2, rgid, egid);
}
#ifndef __setregid
weak_alias (__setregid, setregid)
#endif
""",
    )

    write_text(
        linux_dir / "setresgid.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <unistd.h>
#include <setxid.h>

int
__setresgid (gid_t rgid, gid_t egid, gid_t sgid)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid != 0)
        {
          if (rgid != (gid_t) -1 && rgid != __apt_ohos_ids.rgid
              && rgid != __apt_ohos_ids.egid && rgid != __apt_ohos_ids.sgid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
          if (egid != (gid_t) -1 && egid != __apt_ohos_ids.rgid
              && egid != __apt_ohos_ids.egid && egid != __apt_ohos_ids.sgid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
          if (sgid != (gid_t) -1 && sgid != __apt_ohos_ids.rgid
              && sgid != __apt_ohos_ids.egid && sgid != __apt_ohos_ids.sgid)
            return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
        }
      if (rgid != (gid_t) -1) __apt_ohos_ids.rgid = rgid;
      if (egid != (gid_t) -1) __apt_ohos_ids.egid = egid;
      if (sgid != (gid_t) -1) __apt_ohos_ids.sgid = sgid;
      return 0;
    }
  return INLINE_SETXID_SYSCALL (setresgid, 3, rgid, egid, sgid);
}
libc_hidden_def (__setresgid)
#ifndef __setresgid
weak_alias (__setresgid, setresgid)
#endif
""",
    )

    write_text(
        linux_dir / "setgroups.c",
        """#include <apt_ohos_path.h>
#include <errno.h>
#include <grp.h>
#include <setxid.h>
#include <sysdep.h>

int
setgroups (size_t n, const gid_t *groups)
{
  if (__apt_ohos_active (__apt_ohos_get_root ()))
    {
      if (__apt_ohos_ids.euid != 0)
        return INLINE_SYSCALL_ERROR_RETURN_VALUE (EPERM);
      size_t cap = sizeof (__apt_ohos_ids.groups) / sizeof (__apt_ohos_ids.groups[0]);
      if (n > cap) n = cap;
      __apt_ohos_ids.ngroups = (int) n;
      for (size_t i = 0; i < n; i++)
        __apt_ohos_ids.groups[i] = groups[i];
      return 0;
    }
  return INLINE_SETXID_SYSCALL (setgroups, 2, n, groups);
}
libc_hidden_def (setgroups)
""",
    )

    # 5. Install default SIGSYS fallback shield in csu/init-first.c so even direct
    #    inline-asm `svc #0` or raw syscall() calls in dynamic binaries/extensions
    #    (e.g. Rust crates, Go cgo, Node/Python native addons) cleanly receive
    #    -ENOSYS/-EPERM/0 instead of crashing with SIGSYS on HongMeng Kernel.
    init_first = src / "csu/init-first.c"
    replace_exact(
        init_first,
        "#include <ldsodefs.h>\n",
        """#include <ldsodefs.h>
#include <apt_ohos_path.h>
#include <errno.h>
#include <signal.h>
#include <ucontext.h>

static void
__apt_ohos_sigsys_handler (int sig, siginfo_t *si, void *uctx)
{
  (void) sig;
  if (uctx == NULL)
    return;
  ucontext_t *uc = (ucontext_t *) uctx;
  long nr = (long) uc->uc_mcontext.regs[8];
  if (nr <= 0 && si != NULL)
    nr = (long) si->si_syscall;

  if (nr == 151) /* setfsuid */
    {
      uc->uc_mcontext.regs[0] = (unsigned long long) __apt_ohos_ids.euid;
      return;
    }
  if (nr == 152) /* setfsgid */
    {
      uc->uc_mcontext.regs[0] = (unsigned long long) __apt_ohos_ids.egid;
      return;
    }
  if (nr == 452 && uc->uc_mcontext.regs[3] == 0) /* fchmodat2(flags=0) -> fchmodat */
    {
      const char *fp = (const char *) (uintptr_t) uc->uc_mcontext.regs[1];
      char fbuf[4096];
      fp = __apt_ohos_translate (fp, fbuf, sizeof (fbuf));
      long r = INTERNAL_SYSCALL_CALL (fchmodat,
                                      (int) uc->uc_mcontext.regs[0],
                                      fp,
                                      (mode_t) uc->uc_mcontext.regs[2]);
      uc->uc_mcontext.regs[0] = (unsigned long long) r;
      return;
    }

  switch (nr)
    {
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
      uc->uc_mcontext.regs[0] = (unsigned long long) (-EPERM);
      break;
    default:
      uc->uc_mcontext.regs[0] = (unsigned long long) (-ENOSYS);
      break;
    }
}

static int
__ao_parse_u32 (const char *s, uint32_t *out)
{
  if (s == NULL || *s < '0' || *s > '9')
    return 0;
  uint32_t v = 0;
  while (*s >= '0' && *s <= '9')
    {
      v = v * 10U + (uint32_t) (*s - '0');
      s++;
    }
  if (*s != '\\0')
    return 0;
  *out = v;
  return 1;
}

static void
__apt_ohos_init_ids (char **envp)
{
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;
  uint32_t uid = 1000U;
  uint32_t gid = 1000U;
  int has_uid = 0;
  int has_gid = 0;
  if (envp != NULL)
    {
      for (size_t i = 0; envp[i] != NULL; i++)
        {
          if (__ao_starts_with (envp[i], "APT_OHOS_UID="))
            {
              if (__ao_parse_u32 (envp[i] + 13, &uid))
                has_uid = 1;
            }
          else if (__ao_starts_with (envp[i], "APT_OHOS_GID="))
            {
              if (__ao_parse_u32 (envp[i] + 13, &gid))
                has_gid = 1;
            }
        }
    }
  if (has_uid && !has_gid)
    gid = uid;
  __apt_ohos_ids.ruid = uid;
  __apt_ohos_ids.euid = uid;
  __apt_ohos_ids.suid = uid;
  __apt_ohos_ids.rgid = gid;
  __apt_ohos_ids.egid = gid;
  __apt_ohos_ids.sgid = gid;
  if (uid == 0)
    {
      __apt_ohos_ids.ngroups = 1;
      __apt_ohos_ids.groups[0] = gid;
    }
  else if (gid == 1000U)
    {
      __apt_ohos_ids.ngroups = 2;
      __apt_ohos_ids.groups[0] = 1000U;
      __apt_ohos_ids.groups[1] = 27U; /* sudo */
    }
  else
    {
      __apt_ohos_ids.ngroups = 1;
      __apt_ohos_ids.groups[0] = gid;
    }
}

static void
__apt_ohos_install_sigsys_shield (void)
{
  if (!__apt_ohos_active (__apt_ohos_get_root ()))
    return;
  struct sigaction old_sa;
  if (__sigaction (SIGSYS, NULL, &old_sa) == 0 && old_sa.sa_handler == SIG_DFL)
    {
      struct sigaction sa;
      for (size_t i = 0; i < sizeof (sa); i++)
        ((char *) &sa)[i] = 0;
      sa.sa_sigaction = __apt_ohos_sigsys_handler;
      sa.sa_flags = SA_SIGINFO;
      __sigaction (SIGSYS, &sa, NULL);
    }
}
""",
    )
    replace_exact(
        init_first,
        "  __init_misc (argc, argv, envp);\n}",
        "  __init_misc (argc, argv, envp);\n  __apt_ohos_init_ids (envp);\n  __apt_ohos_install_sigsys_shield ();\n  __apt_ohos_maybe_rewrite_go_exe ();\n}",
    )


def main() -> None:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <glibc-2.39-src-dir>", file=sys.stderr)
        sys.exit(2)
    src = Path(sys.argv[1]).resolve()
    print(f"==> Applying OHOS kernel patches to {src}")
    apply_ohos_patches(src)
    print(f"==> Applying apt-ohos prefix virtualization patches to {src}")
    apply_path_translation_patches(src)
    print("==> All glibc-2.39 patches applied cleanly!")


if __name__ == "__main__":
    main()
