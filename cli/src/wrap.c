#include "wrap.h"
#include "elf_reloc.h"
#include "path_map.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Resolve a potentially virtual FHS path (e.g. /tmp/foo, /usr/bin/...) into a
 * host path under `root`. Relative paths and passthrough paths stay unchanged. */
static void resolve_virtual_path(const char *root, const char *in,
                                 char *out, size_t out_sz) {
    if (in && in[0] == '/') {
        char mapped[4096];
        if (apt_ohos_translate_path(root, in, mapped, sizeof(mapped)) == 1) {
            snprintf(out, out_sz, "%s", mapped);
            return;
        }
    }
    snprintf(out, out_sz, "%s", in ? in : "");
}

/* Read `real=<path>` from the wrapper script file. Returns 0 on success. */
static int parse_wrapper_real(const char *script_path, char *out_real, size_t out_sz) {
    FILE *f = fopen(script_path, "r");
    if (!f) {
        fprintf(stderr, "apt-ohos wrap: cannot open wrapper %s: %s\n",
                script_path, strerror(errno));
        return -1;
    }
    char line[4096];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (strncmp(line, "real=", 5) == 0 && line[5] != '\0') {
            snprintf(out_real, out_sz, "%s", line + 5);
            found = 1;
            break;
        }
    }
    fclose(f);
    if (!found) {
        fprintf(stderr, "apt-ohos wrap: missing 'real=' directive in %s\n", script_path);
        return -1;
    }
    return 0;
}

/* Derive clean Linux argv[0] for the real binary (preserves basename for
 * multi-call binaries like LLVM lld / ld.lld). */
static const char *derive_argv0(const char *root, const char *script_path) {
    size_t rlen = strlen(root);
    if (rlen > 0 && strncmp(script_path, root, rlen) == 0 && script_path[rlen] == '/')
        return script_path + rlen;
    return script_path;
}

static int run_child(const char *exe, char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "apt-ohos wrap: fork failed: %s\n", strerror(errno));
        return 127;
    }
    if (pid == 0) {
        execv(exe, argv);
        fprintf(stderr, "apt-ohos wrap: execv(%s) failed: %s\n", exe, strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return 127;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

static int should_rewrite_loader(const char *val, const char *target_interp) {
    if (!val || !*val) return 0;
    if (strcmp(val, target_interp) == 0) return 0;
    if (strstr(val, "ld-musl") != NULL) return 0;
    if (strstr(val, "ld-linux") != NULL || strstr(val, "ld.so") != NULL)
        return 1;
    return 0;
}

typedef struct {
    char out_path[4096];
    int  has_explicit_out;
    int  expect_out_arg;
    int  is_relocatable;
} ld_scan_t;

static void ld_scan_token(const char *tok, const char *root, ld_scan_t *st, int depth);

/* Parse a GNU libiberty-style @response_file to find -o / --output / -r. */
static void ld_scan_response_file(const char *raw_path, const char *root,
                                  ld_scan_t *st, int depth) {
    if (depth > 8 || !raw_path || !*raw_path) return;

    char mapped[4096];
    resolve_virtual_path(root, raw_path, mapped, sizeof(mapped));

    FILE *f = fopen(mapped, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 32 * 1024 * 1024) { fclose(f); return; }
    rewind(f);

    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';

    char *tok = malloc(got + 1);
    if (!tok) { free(buf); return; }

    size_t i = 0;
    while (i < got) {
        while (i < got && isspace((unsigned char)buf[i])) i++;
        if (i >= got) break;

        size_t tlen = 0;
        int in_sq = 0, in_dq = 0;
        while (i < got) {
            char c = buf[i];
            if (!in_sq && !in_dq && isspace((unsigned char)c))
                break;
            if (in_sq) {
                if (c == '\'') { in_sq = 0; i++; continue; }
                tok[tlen++] = c;
                i++;
            } else if (in_dq) {
                if (c == '"') { in_dq = 0; i++; continue; }
                if (c == '\\' && i + 1 < got) {
                    tok[tlen++] = buf[i + 1];
                    i += 2;
                    continue;
                }
                tok[tlen++] = c;
                i++;
            } else {
                if (c == '\'') { in_sq = 1; i++; continue; }
                if (c == '"')  { in_dq = 1; i++; continue; }
                if (c == '\\' && i + 1 < got) {
                    tok[tlen++] = buf[i + 1];
                    i += 2;
                    continue;
                }
                tok[tlen++] = c;
                i++;
            }
        }
        tok[tlen] = '\0';
        if (tlen > 0)
            ld_scan_token(tok, root, st, depth);
    }

    free(tok);
    free(buf);
}

static int is_ld_dash_o_longopt(const char *tok) {
    /* GNU ld single-dash long options starting with "-o" that are NOT "-o<file>" */
    return strcmp(tok, "-oformat") == 0 ||
           strncmp(tok, "-oformat=", 9) == 0 ||
           strcmp(tok, "-omagic") == 0 ||
           strcmp(tok, "-orphan-handling") == 0 ||
           strncmp(tok, "-orphan-handling=", 17) == 0;
}

static void ld_scan_token(const char *tok, const char *root, ld_scan_t *st, int depth) {
    if (!tok) return;

    if (st->expect_out_arg) {
        snprintf(st->out_path, sizeof(st->out_path), "%s", tok);
        st->has_explicit_out = 1;
        st->expect_out_arg = 0;
        return;
    }

    if (tok[0] == '@' && tok[1] != '\0') {
        ld_scan_response_file(tok + 1, root, st, depth + 1);
        return;
    }

    if (strcmp(tok, "-o") == 0 || strcmp(tok, "--output") == 0) {
        st->expect_out_arg = 1;
    } else if (strncmp(tok, "--output=", 9) == 0) {
        snprintf(st->out_path, sizeof(st->out_path), "%s", tok + 9);
        st->has_explicit_out = 1;
    } else if (strncmp(tok, "-o=", 3) == 0) {
        snprintf(st->out_path, sizeof(st->out_path), "%s", tok + 3);
        st->has_explicit_out = 1;
    } else if (strncmp(tok, "-o", 2) == 0 && tok[2] != '\0' && !is_ld_dash_o_longopt(tok)) {
        snprintf(st->out_path, sizeof(st->out_path), "%s", tok + 2);
        st->has_explicit_out = 1;
    } else if (strcmp(tok, "-r") == 0 || strcmp(tok, "--relocatable") == 0) {
        st->is_relocatable = 1;
    }
}

int cmd_ld_wrap(const char *root, int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "apt-ohos ld-wrap: missing wrapper script path\n");
        return 2;
    }

    const char *script_path = argv[0];
    char raw_real[4096], real_exe[4096];
    if (parse_wrapper_real(script_path, raw_real, sizeof(raw_real)) != 0)
        return 127;
    resolve_virtual_path(root, raw_real, real_exe, sizeof(real_exe));

    const char *argv0 = derive_argv0(root, script_path);
    int nuser = argc - 1;
    char **user_args = argv + 1;

    /* Escape hatch for raw/cross linking without apt-ohos PT_INTERP or signing */
    const char *raw_env = getenv("APT_OHOS_LD_RAW");
    if (raw_env && strcmp(raw_env, "1") == 0) {
        char **pass = calloc((size_t)nuser + 2, sizeof(char *));
        if (!pass) return 127;
        pass[0] = (char *)argv0;
        for (int i = 0; i < nuser; i++) pass[i + 1] = user_args[i];
        pass[nuser + 1] = NULL;
        execv(real_exe, pass);
        fprintf(stderr, "apt-ohos ld-wrap: execv(%s) failed: %s\n",
                real_exe, strerror(errno));
        free(pass);
        return 127;
    }

    char target_interp[512];
    int ilen = snprintf(target_interp, sizeof(target_interp), "%s%s",
                        root, APT_OHOS_INTERP_RELPATH);
    if (ilen <= 0 || ilen > APT_OHOS_MAX_INTERP_LEN) {
        fprintf(stderr, "apt-ohos ld-wrap: interpreter path too long\n");
        return 1;
    }

    char eq_interp_flag[600];
    snprintf(eq_interp_flag, sizeof(eq_interp_flag), "--dynamic-linker=%s", target_interp);

    char **real_argv = calloc((size_t)nuser + 2, sizeof(char *));
    if (!real_argv) return 127;
    real_argv[0] = (char *)argv0;

    ld_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    snprintf(scan.out_path, sizeof(scan.out_path), "a.out");

    int expect_dl_arg = 0;
    for (int i = 0; i < nuser; i++) {
        char *arg = user_args[i];
        ld_scan_token(arg, root, &scan, 0);

        if (expect_dl_arg) {
            expect_dl_arg = 0;
            if (should_rewrite_loader(arg, target_interp)) {
                real_argv[i + 1] = target_interp;
            } else {
                real_argv[i + 1] = arg;
            }
            continue;
        }

        if (strcmp(arg, "-dynamic-linker") == 0 ||
            strcmp(arg, "--dynamic-linker") == 0 ||
            strcmp(arg, "-I") == 0) {
            real_argv[i + 1] = arg;
            expect_dl_arg = 1;
        } else if (strncmp(arg, "--dynamic-linker=", 17) == 0 &&
                   should_rewrite_loader(arg + 17, target_interp)) {
            real_argv[i + 1] = eq_interp_flag;
        } else if (strncmp(arg, "-dynamic-linker=", 16) == 0 &&
                   should_rewrite_loader(arg + 16, target_interp)) {
            real_argv[i + 1] = eq_interp_flag;
        } else if (strncmp(arg, "-I", 2) == 0 && arg[2] == '/' &&
                   should_rewrite_loader(arg + 2, target_interp)) {
            real_argv[i + 1] = eq_interp_flag;
        } else {
            real_argv[i + 1] = arg;
        }
    }
    real_argv[nuser + 1] = NULL;

    char mapped_out[4096];
    resolve_virtual_path(root, scan.out_path, mapped_out, sizeof(mapped_out));

    struct stat pre_st;
    int pre_exists = (!scan.is_relocatable && lstat(mapped_out, &pre_st) == 0);

    int rc = run_child(real_exe, real_argv);
    free(real_argv);
    if (rc != 0) return rc;

    if (!scan.is_relocatable) {
        struct stat post_st;
        if (lstat(mapped_out, &post_st) == 0 && S_ISREG(post_st.st_mode)) {
            int changed = scan.has_explicit_out || !pre_exists ||
                          pre_st.st_ino != post_st.st_ino ||
                          pre_st.st_size != post_st.st_size ||
                          pre_st.st_mtim.tv_sec != post_st.st_mtim.tv_sec ||
                          pre_st.st_mtim.tv_nsec != post_st.st_mtim.tv_nsec;
            if (changed) {
                reloc_opts_t opts = {0};
                if (elf_relocate_file(mapped_out, root, &opts) < 0)
                    return 1;
            }
        }
    }

    return 0;
}

/*
 * On HarmonyOS, a self-signed ELF that has already been executed & verified by
 * the kernel becomes immutable (open(O_RDWR) returns EPERM). Refreshing its
 * inode via atomic copy + unlink + rename allows GNU strip to edit it in-place,
 * after which strip-wrap immediately re-signs the stripped binary.
 */
static void unlock_if_immutable_elf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 64)
        return;

    int rw = open(path, O_RDWR);
    if (rw >= 0) {
        close(rw);
        return;
    }
    if (errno != EPERM && errno != EACCES)
        return;

    int rd = open(path, O_RDONLY);
    if (rd < 0) return;

    size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz);
    if (!buf) { close(rd); return; }

    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(rd, buf + got, sz - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf); close(rd); return;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(rd);

    if (!elf_is_aarch64_exec_or_dyn(buf, got)) {
        free(buf);
        return;
    }

    char tmp[4096];
    int tn = snprintf(tmp, sizeof(tmp), "%s.apt-ohos-unlock.%ld.tmp",
                      path, (long)getpid());
    if (tn < 0 || (size_t)tn >= sizeof(tmp)) {
        free(buf);
        return;
    }

    unlink(tmp);
    mode_t mode = st.st_mode & 07777;
    int wr = open(tmp, O_WRONLY | O_CREAT | O_EXCL, mode ? mode : 0755);
    if (wr < 0) { free(buf); return; }

    size_t off = 0;
    int ok = 1;
    while (off < got) {
        ssize_t w = write(wr, buf + off, got - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = 0; break;
        }
        off += (size_t)w;
    }
    if (close(wr) != 0) ok = 0;
    free(buf);

    if (!ok) { unlink(tmp); return; }
    if (mode) chmod(tmp, mode);
    if (unlink(path) != 0 || rename(tmp, path) != 0)
        unlink(tmp);
}

static int strip_opt_takes_arg(const char *arg) {
    return strcmp(arg, "-I") == 0 ||
           strcmp(arg, "-O") == 0 ||
           strcmp(arg, "-F") == 0 ||
           strcmp(arg, "-R") == 0 ||
           strcmp(arg, "-N") == 0 ||
           strcmp(arg, "-K") == 0 ||
           strcmp(arg, "--input-target") == 0 ||
           strcmp(arg, "--output-target") == 0 ||
           strcmp(arg, "--target") == 0 ||
           strcmp(arg, "--remove-section") == 0 ||
           strcmp(arg, "--remove-relocations") == 0 ||
           strcmp(arg, "--strip-symbol") == 0 ||
           strcmp(arg, "--keep-section") == 0 ||
           strcmp(arg, "--keep-symbol") == 0;
}

int cmd_strip_wrap(const char *root, int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "apt-ohos strip-wrap: missing wrapper script path\n");
        return 2;
    }

    const char *script_path = argv[0];
    char raw_real[4096], real_exe[4096];
    if (parse_wrapper_real(script_path, raw_real, sizeof(raw_real)) != 0)
        return 127;
    resolve_virtual_path(root, raw_real, real_exe, sizeof(real_exe));

    const char *argv0 = derive_argv0(root, script_path);
    int nuser = argc - 1;
    char **user_args = argv + 1;

    char **real_argv = calloc((size_t)nuser + 2, sizeof(char *));
    if (!real_argv) return 127;
    real_argv[0] = (char *)argv0;
    for (int i = 0; i < nuser; i++) real_argv[i + 1] = user_args[i];
    real_argv[nuser + 1] = NULL;

    const char *raw_env = getenv("APT_OHOS_LD_RAW");
    if (raw_env && strcmp(raw_env, "1") == 0) {
        execv(real_exe, real_argv);
        fprintf(stderr, "apt-ohos strip-wrap: execv(%s) failed: %s\n",
                real_exe, strerror(errno));
        free(real_argv);
        return 127;
    }

    const char *explicit_out = NULL;
    const char **in_files = calloc((size_t)(nuser > 0 ? nuser : 1), sizeof(char *));
    if (!in_files) { free(real_argv); return 127; }
    int n_in = 0;

    int end_of_opts = 0;
    for (int i = 0; i < nuser; i++) {
        const char *arg = user_args[i];
        if (!end_of_opts && strcmp(arg, "--") == 0) {
            end_of_opts = 1;
            continue;
        }
        if (!end_of_opts && arg[0] == '-' && arg[1] != '\0') {
            if (strcmp(arg, "-o") == 0) {
                if (i + 1 < nuser) explicit_out = user_args[++i];
            } else if (strncmp(arg, "-o", 2) == 0 && arg[2] != '\0') {
                explicit_out = arg + 2;
            } else if (strip_opt_takes_arg(arg)) {
                if (i + 1 < nuser) i++;
            }
            continue;
        }
        in_files[n_in++] = arg;
    }

    /* Unlock immutable verified ELFs before in-place stripping */
    if (!explicit_out) {
        for (int i = 0; i < n_in; i++) {
            char mapped[4096];
            resolve_virtual_path(root, in_files[i], mapped, sizeof(mapped));
            unlock_if_immutable_elf(mapped);
        }
    }

    int rc = run_child(real_exe, real_argv);
    free(real_argv);
    if (rc != 0) {
        free(in_files);
        return rc;
    }

    reloc_opts_t opts = {0};
    int failed = 0;
    if (explicit_out) {
        char mapped[4096];
        resolve_virtual_path(root, explicit_out, mapped, sizeof(mapped));
        if (elf_relocate_file(mapped, root, &opts) < 0)
            failed = 1;
    } else {
        for (int i = 0; i < n_in; i++) {
            char mapped[4096];
            resolve_virtual_path(root, in_files[i], mapped, sizeof(mapped));
            if (elf_relocate_file(mapped, root, &opts) < 0)
                failed = 1;
        }
    }

    free(in_files);
    return failed ? 1 : 0;
}
