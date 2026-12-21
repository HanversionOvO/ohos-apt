//! Pure-Rust source patcher & artifact verifier (replaces Python scripts in
//! build-dpkg.sh, build-glibc.sh, and build-virgl.sh).

use std::fs;
use std::path::Path;

fn replace_exact(path: &Path, old: &str, new: &str) -> Result<(), String> {
    let s = fs::read_to_string(path).map_err(|e| format!("read {}: {}", path.display(), e))?;
    if !s.contains(old) {
        return Err(format!("Expected snippet not found in {}:\n{}", path.display(), old));
    }
    let updated = s.replacen(old, new, 1);
    fs::write(path, updated).map_err(|e| format!("write {}: {}", path.display(), e))
}

const DPKG_HELPER_H: &str = r#"/* apt-ohos dpkg unpack hooks & hardlink fallback */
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
"#;

pub fn patch_dpkg(src_dir: &Path) -> Result<(), String> {
    fs::write(src_dir.join("src/main/apt_ohos_hook.h"), DPKG_HELPER_H)
        .map_err(|e| format!("write apt_ohos_hook.h: {}", e))?;

    let archives = src_dir.join("src/main/archives.c");
    replace_exact(
        &archives,
        "#include \"main.h\"\n#include \"archives.h\"",
        "#include \"main.h\"\n#include \"archives.h\"\n#include \"apt_ohos_hook.h\"\n\nint apt_ohos_ldconfig_dirty = 0;",
    )?;
    replace_exact(
        &archives,
        "    if (link(hardlinkfn.buf, path))\n      ohshite(_(\"error creating hard link '%.255s'\"), te->name);",
        "    if (apt_ohos_link_or_copy(hardlinkfn.buf, path))\n      ohshite(_(\"error creating hard link '%.255s'\"), te->name);",
    )?;
    replace_exact(
        &archives,
        "  tarobject_set_perms(ti, fnamenewvb.buf, &nodestat);\n  tarobject_set_mtime(ti, fnamenewvb.buf);\n  tarobject_set_se_context(fnamevb.buf, fnamenewvb.buf, nodestat.mode);",
        "  tarobject_set_perms(ti, fnamenewvb.buf, &nodestat);\n  tarobject_set_mtime(ti, fnamenewvb.buf);\n  tarobject_set_se_context(fnamevb.buf, fnamenewvb.buf, nodestat.mode);\n  apt_ohos_on_unpack_file(ti->type == TAR_FILETYPE_FILE, fnamevb.buf, fnamenewvb.buf);",
    )?;
    replace_exact(
        &archives,
        "      if (link(fnamevb.buf,fnametmpvb.buf))\n        ohshite(_(\"unable to make backup link of '%.255s' before installing new version\"),",
        "      if (apt_ohos_link_or_copy(fnamevb.buf,fnametmpvb.buf))\n        ohshite(_(\"unable to make backup link of '%.255s' before installing new version\"),",
    )?;

    let unpack = src_dir.join("src/main/unpack.c");
    replace_exact(
        &unpack,
        "#include \"main.h\"\n#include \"archives.h\"",
        "#include \"main.h\"\n#include \"archives.h\"\n#include \"apt_ohos_hook.h\"",
    )?;
    replace_exact(
        &unpack,
        "  subproc_reap(pid, BACKEND \" --control\", 0);",
        "  subproc_reap(pid, BACKEND \" --control\", 0);\n  /* apt-ohos: relocate maintainer scripts (preinst/postinst/prerm/postrm) */\n  {\n    char saved = cidirrest[-1];\n    cidirrest[-1] = '\\0';\n    apt_ohos_run_relocate(cidir);\n    cidirrest[-1] = saved;\n  }",
    )?;
    replace_exact(
        &unpack,
        "  tar_deferred_extract(newfiles_queue.head, pkg);",
        "  tar_deferred_extract(newfiles_queue.head, pkg);\n  apt_ohos_flush_ldconfig();",
    )?;

    let main_c = src_dir.join("src/main/main.c");
    replace_exact(
        &main_c,
        "#include \"main.h\"",
        "#include \"main.h\"\n#include \"apt_ohos_hook.h\"",
    )?;
    replace_exact(
        &main_c,
        "  ret = cipaction->action(argv);",
        "  ret = cipaction->action(argv);\n  apt_ohos_flush_ldconfig();",
    )?;

    let atomic = src_dir.join("lib/dpkg/atomic-file.c");
    replace_exact(
        &atomic,
        "\tif (link(file->name, name_old) && errno != ENOENT)\n\t\tohshite(_(\"error creating new backup file '%s'\"), name_old);",
        "\tif (link(file->name, name_old) && errno != ENOENT) {\n\t\tif (errno == EACCES || errno == EPERM || errno == EOPNOTSUPP || errno == ENOSYS || errno == EXDEV) {\n\t\t\tFILE *in = fopen(file->name, \"rb\");\n\t\t\tFILE *out = in ? fopen(name_old, \"wb\") : NULL;\n\t\t\tif (!in || !out) {\n\t\t\t\tif (in) fclose(in);\n\t\t\t\tif (out) fclose(out);\n\t\t\t\tohshite(_(\"error creating new backup file '%s'\"), name_old);\n\t\t\t}\n\t\t\tchar cbuf[16384]; size_t cn;\n\t\t\twhile ((cn = fread(cbuf, 1, sizeof(cbuf), in)) > 0)\n\t\t\t\tfwrite(cbuf, 1, cn, out);\n\t\t\tfclose(in); fclose(out);\n\t\t} else {\n\t\t\tohshite(_(\"error creating new backup file '%s'\"), name_old);\n\t\t}\n\t}",
    )?;

    println!("==> All dpkg apt-ohos patches applied cleanly (Rust patcher)!");
    Ok(())
}

fn find_files_named(dir: &Path, name: &str, out: &mut Vec<std::path::PathBuf>) {
    if let Ok(rd) = fs::read_dir(dir) {
        for entry in rd.flatten() {
            let p = entry.path();
            if let Ok(meta) = fs::symlink_metadata(&p) {
                if meta.file_type().is_symlink() {
                    continue;
                }
                if meta.is_dir() {
                    find_files_named(&p, name, out);
                } else if meta.is_file() && entry.file_name() == name {
                    out.push(p);
                }
            }
        }
    }
}

pub fn verify_glibc_placeholders(out_dir: &Path) -> Result<(), String> {
    let mut pat = Vec::with_capacity(256);
    pat.extend_from_slice(b"/.apt-ohos-root-placeholder-");
    pat.extend_from_slice(&[b'A'; 227]);
    pat.push(0);

    for name in ["libc.so.6", "ld-linux-aarch64.so.1", "ldconfig"] {
        let mut matches = Vec::new();
        find_files_named(out_dir, name, &mut matches);
        if matches.is_empty() {
            return Err(format!("{} not found under {}", name, out_dir.display()));
        }
        for p in matches {
            let bytes = fs::read(&p).map_err(|e| format!("read {}: {}", p.display(), e))?;
            let cnt = bytes.windows(pat.len()).filter(|w| *w == pat.as_slice()).count();
            println!("  {}: placeholder count = {}", p.display(), cnt);
            if cnt == 0 {
                return Err(format!("placeholder missing from {}!", p.display()));
            }
        }
    }
    Ok(())
}
