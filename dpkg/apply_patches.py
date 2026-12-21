#!/usr/bin/env python3
"""
Apply apt-ohos unpack-time relocation, ldconfig refresh, and hardlink-fallback
patches to dpkg 1.22.x source tree.
"""
import sys
from pathlib import Path


def read_text(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def write_text(p: Path, s: str) -> None:
    p.write_text(s, encoding="utf-8")


def replace_exact(p: Path, old: str, new: str) -> None:
    s = read_text(p)
    if old not in s:
        raise RuntimeError(f"Expected snippet not found in {p}:\n{old}")
    write_text(p, s.replace(old, new, 1))


HELPER_H = r"""/* apt-ohos dpkg unpack hooks & hardlink fallback */
#ifndef APT_OHOS_DPKG_HOOK_H
#define APT_OHOS_DPKG_HOOK_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern int apt_ohos_ldconfig_dirty;

static inline int
apt_ohos_copy_file(const char *src, const char *dst)
{
  struct stat st;
  if (lstat(src, &st) != 0)
    return -1;
  int in_fd = open(src, O_RDONLY);
  if (in_fd < 0)
    return -1;
  int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 07777);
  if (out_fd < 0) {
    int saved = errno;
    close(in_fd);
    errno = saved;
    return -1;
  }
  char buf[32768];
  for (;;) {
    ssize_t r = read(in_fd, buf, sizeof(buf));
    if (r < 0) {
      if (errno == EINTR) continue;
      int saved = errno;
      close(in_fd); close(out_fd); unlink(dst);
      errno = saved;
      return -1;
    }
    if (r == 0) break;
    ssize_t off = 0;
    while (off < r) {
      ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
      if (w < 0) {
        if (errno == EINTR) continue;
        int saved = errno;
        close(in_fd); close(out_fd); unlink(dst);
        errno = saved;
        return -1;
      }
      off += w;
    }
  }
  close(in_fd);
  if (close(out_fd) != 0) {
    int saved = errno;
    unlink(dst);
    errno = saved;
    return -1;
  }
  chmod(dst, st.st_mode & 07777);
  return 0;
}

static inline int
apt_ohos_link_or_copy(const char *src, const char *dst)
{
  if (link(src, dst) == 0)
    return 0;
  /* HarmonyOS returns EACCES when link(2) is called on a verified signed ELF,
     and EPERM on hmdfs. Fall back to copying the file contents safely. */
  if (errno == EACCES || errno == EPERM || errno == EOPNOTSUPP ||
      errno == ENOSYS || errno == EXDEV)
    return apt_ohos_copy_file(src, dst);
  return -1;
}

static inline void
apt_ohos_run_relocate(const char *path)
{
  if (!path || !*path)
    return;
  if (access("/usr/libexec/apt-ohos", X_OK) != 0)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    execl("/usr/libexec/apt-ohos", "apt-ohos", "relocate", "--virtual", path, (char *)NULL);
    _exit(127);
  }
  if (pid > 0) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
      ;
  }
}

static inline void
apt_ohos_on_unpack_file(int is_regular, const char *final_name, const char *disk_path)
{
  if (!is_regular || !disk_path)
    return;

  if (final_name && strstr(final_name, ".so") != NULL)
    apt_ohos_ldconfig_dirty = 1;

  int fd = open(disk_path, O_RDONLY);
  if (fd < 0)
    return;
  uint8_t magic[4] = {0};
  ssize_t n = read(fd, magic, sizeof(magic));
  close(fd);

  if ((n >= 4 && memcmp(magic, "\x7f" "ELF", 4) == 0) ||
      (n >= 2 && magic[0] == '#' && magic[1] == '!')) {
    apt_ohos_run_relocate(disk_path);
  }
}

static inline void
apt_ohos_flush_ldconfig(void)
{
  if (!apt_ohos_ldconfig_dirty)
    return;
  apt_ohos_ldconfig_dirty = 0;
  const char *ldcfg = "/usr/sbin/ldconfig";
  if (access(ldcfg, X_OK) != 0)
    ldcfg = "/sbin/ldconfig";
  if (access(ldcfg, X_OK) != 0)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    execl(ldcfg, "ldconfig", (char *)NULL);
    _exit(127);
  }
  if (pid > 0) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
      ;
  }
}

#endif /* APT_OHOS_DPKG_HOOK_H */
"""


def main() -> None:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <dpkg-src-dir>", file=sys.stderr)
        sys.exit(2)
    src = Path(sys.argv[1]).resolve()

    # 1. Write shared hook header
    write_text(src / "src/main/apt_ohos_hook.h", HELPER_H)

    # 2. Patch src/main/archives.c
    archives = src / "src/main/archives.c"
    replace_exact(
        archives,
        '#include "main.h"\n#include "archives.h"',
        '#include "main.h"\n#include "archives.h"\n#include "apt_ohos_hook.h"\n\nint apt_ohos_ldconfig_dirty = 0;',
    )
    replace_exact(
        archives,
        "    if (link(hardlinkfn.buf, path))\n"
        '      ohshite(_("error creating hard link \'%.255s\'"), te->name);',
        "    if (apt_ohos_link_or_copy(hardlinkfn.buf, path))\n"
        '      ohshite(_("error creating hard link \'%.255s\'"), te->name);',
    )
    replace_exact(
        archives,
        "  tarobject_set_perms(ti, fnamenewvb.buf, &nodestat);\n"
        "  tarobject_set_mtime(ti, fnamenewvb.buf);\n"
        "  tarobject_set_se_context(fnamevb.buf, fnamenewvb.buf, nodestat.mode);",
        "  tarobject_set_perms(ti, fnamenewvb.buf, &nodestat);\n"
        "  tarobject_set_mtime(ti, fnamenewvb.buf);\n"
        "  tarobject_set_se_context(fnamevb.buf, fnamenewvb.buf, nodestat.mode);\n"
        "  apt_ohos_on_unpack_file(ti->type == TAR_FILETYPE_FILE, fnamevb.buf, fnamenewvb.buf);",
    )
    replace_exact(
        archives,
        "      if (link(fnamevb.buf,fnametmpvb.buf))\n"
        '        ohshite(_("unable to make backup link of \'%.255s\' before installing new version"),',
        "      if (apt_ohos_link_or_copy(fnamevb.buf,fnametmpvb.buf))\n"
        '        ohshite(_("unable to make backup link of \'%.255s\' before installing new version"),',
    )

    # 3. Patch src/main/unpack.c
    unpack = src / "src/main/unpack.c"
    replace_exact(
        unpack,
        '#include "main.h"\n#include "archives.h"',
        '#include "main.h"\n#include "archives.h"\n#include "apt_ohos_hook.h"',
    )
    replace_exact(
        unpack,
        '  subproc_reap(pid, BACKEND " --control", 0);',
        '  subproc_reap(pid, BACKEND " --control", 0);\n'
        '  /* apt-ohos: relocate maintainer scripts (preinst/postinst/prerm/postrm) */\n'
        '  {\n'
        '    char saved = cidirrest[-1];\n'
        '    cidirrest[-1] = \'\\0\';\n'
        '    apt_ohos_run_relocate(cidir);\n'
        '    cidirrest[-1] = saved;\n'
        '  }',
    )
    replace_exact(
        unpack,
        "  tar_deferred_extract(newfiles_queue.head, pkg);",
        "  tar_deferred_extract(newfiles_queue.head, pkg);\n"
        "  apt_ohos_flush_ldconfig();",
    )

    # 4. Patch src/main/main.c (ensure ldconfig flushed before exit)
    main_c = src / "src/main/main.c"
    replace_exact(
        main_c,
        '#include "main.h"',
        '#include "main.h"\n#include "apt_ohos_hook.h"',
    )
    replace_exact(
        main_c,
        "  ret = cipaction->action(argv);",
        "  ret = cipaction->action(argv);\n  apt_ohos_flush_ldconfig();",
    )

    # 5. Patch lib/dpkg/atomic-file.c and lib/dpkg/db-ctrl-upgrade.c for hmdfs hardlink fallback
    atomic = src / "lib/dpkg/atomic-file.c"
    replace_exact(
        atomic,
        "\tif (link(file->name, name_old) && errno != ENOENT)\n"
        '\t\tohshite(_("error creating new backup file \'%s\'"), name_old);',
        "\tif (link(file->name, name_old) && errno != ENOENT) {\n"
        "\t\tif (errno == EACCES || errno == EPERM || errno == EOPNOTSUPP || errno == ENOSYS || errno == EXDEV) {\n"
        "\t\t\tFILE *in = fopen(file->name, \"rb\");\n"
        "\t\t\tFILE *out = in ? fopen(name_old, \"wb\") : NULL;\n"
        "\t\t\tif (!in || !out) {\n"
        "\t\t\t\tif (in) fclose(in);\n"
        "\t\t\t\tif (out) fclose(out);\n"
        '\t\t\t\tohshite(_("error creating new backup file \'%s\'"), name_old);\n'
        "\t\t\t}\n"
        "\t\t\tchar cbuf[16384]; size_t cn;\n"
        "\t\t\twhile ((cn = fread(cbuf, 1, sizeof(cbuf), in)) > 0)\n"
        "\t\t\t\tfwrite(cbuf, 1, cn, out);\n"
        "\t\t\tfclose(in); fclose(out);\n"
        "\t\t} else {\n"
        '\t\t\tohshite(_("error creating new backup file \'%s\'"), name_old);\n'
        "\t\t}\n"
        "\t}",
    )

    print("==> All dpkg apt-ohos patches applied cleanly!")


if __name__ == "__main__":
    main()
