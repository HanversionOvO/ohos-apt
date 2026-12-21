#include "elf_reloc.h"
#include "fs_reloc.h"
#include "path_map.h"
#include "selfsign.h"
#include "wrap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void usage(const char *prog) {
    fprintf(stderr,
        "apt-ohos — HarmonyOS Linux ARM64 APT runtime & ELF relocator\n\n"
        "Usage:\n"
        "  %s relocate [--root <dir>] [--virtual] [--follow] [-v] [--force-sign] [--no-sign] <path>...\n"
        "  %s prepare [--root <dir>] [--virtual] [--follow] <path>\n"
        "  %s sign [--root <dir>] [--virtual] [--force|--strip|--check] <elf>\n"
        "  %s translate [--root <dir>] <path>\n"
        "  %s info [--root <dir>]\n"
        "  %s ld-wrap <wrapper-script> [ld-args...]\n"
        "  %s strip-wrap <wrapper-script> [strip-args...]\n",
        prog, prog, prog, prog, prog, prog, prog);
}

static void detect_default_root(char *buf, size_t sz) {
    const char *env = getenv("APT_OHOS_ROOT");
    if (env && *env) {
        snprintf(buf, sz, "%s", env);
        return;
    }
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        const char *suffixes[] = {
            "/usr/libexec/apt-ohos",
            "/rt/bin/apt-ohos",
            NULL
        };
        for (int i = 0; suffixes[i]; i++) {
            size_t slen = strlen(suffixes[i]);
            if ((size_t)n > slen && strcmp(exe + n - slen, suffixes[i]) == 0) {
                exe[n - slen] = '\0';
                snprintf(buf, sz, "%s", exe);
                return;
            }
        }
    }
    snprintf(buf, sz, "%s", APT_OHOS_DEFAULT_ROOT);
}

static int cmd_relocate(int argc, char **argv) {
    char default_root[512];
    detect_default_root(default_root, sizeof(default_root));
    const char *raw_root = default_root;

    reloc_opts_t opts = {0};
    int virtual_paths = 0;
    int follow_links = 0;
    int first_path = -1;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            raw_root = argv[++i];
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            opts.verbose = 1;
        } else if (strcmp(argv[i], "--force-sign") == 0) {
            opts.force_sign = 1;
        } else if (strcmp(argv[i], "--no-sign") == 0) {
            opts.skip_sign = 1;
        } else if (strcmp(argv[i], "--virtual") == 0) {
            virtual_paths = 1;
        } else if (strcmp(argv[i], "--follow") == 0) {
            follow_links = 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "apt-ohos relocate: unknown option: %s\n", argv[i]);
            return 2;
        } else {
            first_path = i;
            break;
        }
    }

    if (first_path < 0) {
        fprintf(stderr, "apt-ohos relocate: missing <path>\n");
        return 2;
    }

    char root[512];
    if (apt_ohos_normalize_root(raw_root, root, sizeof(root)) != 0) {
        fprintf(stderr, "apt-ohos relocate: invalid or too-long root (%s, max %d bytes)\n",
                raw_root, APT_OHOS_MAX_ROOT_LEN);
        return 2;
    }

    reloc_stats_t stats = {0};
    int failed = 0;
    for (int i = first_path; i < argc; i++) {
        const char *target = argv[i];
        char mapped[4096];
        char resolved[4096];
        if (virtual_paths &&
            apt_ohos_translate_path(root, target, mapped, sizeof(mapped)) == 1) {
            target = mapped;
        }
        if (follow_links && realpath(target, resolved) != NULL) {
            target = resolved;
        }
        if (fs_relocate_path(target, root, &opts, &stats) < 0)
            failed = 1;
    }

    if (opts.verbose) {
        printf("summary: elf=%zu shebang=%zu symlink=%zu errors=%zu\n",
               stats.elf_count, stats.shebang_count, stats.symlink_count, stats.error_count);
    }
    return (failed || stats.error_count > 0) ? 1 : 0;
}

static int cmd_prepare(int argc, char **argv) {
    char default_root[512];
    detect_default_root(default_root, sizeof(default_root));
    const char *raw_root = default_root;
    int virtual_paths = 0, follow_links = 0;
    const char *target = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) raw_root = argv[++i];
        else if (strcmp(argv[i], "--virtual") == 0) virtual_paths = 1;
        else if (strcmp(argv[i], "--follow") == 0) follow_links = 1;
        else if (!target) target = argv[i];
    }
    if (!target) return 2;

    char root[512], mapped[4096], resolved[4096];
    if (apt_ohos_normalize_root(raw_root, root, sizeof(root)) != 0)
        return 2;
    if (virtual_paths &&
        apt_ohos_translate_path(root, target, mapped, sizeof(mapped)) == 1) {
        target = mapped;
    }
    if (follow_links && realpath(target, resolved) != NULL) {
        target = resolved;
    }
    return elf_prepare_exec(target, root) == 0 ? 0 : 1;
}

static int cmd_sign(int argc, char **argv) {
    char default_root[512];
    detect_default_root(default_root, sizeof(default_root));
    const char *raw_root = default_root;
    int force = 0, strip_only = 0, check_only = 0, virtual_paths = 0;
    const char *path = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) raw_root = argv[++i];
        else if (strcmp(argv[i], "--virtual") == 0) virtual_paths = 1;
        else if (strcmp(argv[i], "--force") == 0 || strcmp(argv[i], "-f") == 0) force = 1;
        else if (strcmp(argv[i], "--strip") == 0) strip_only = 1;
        else if (strcmp(argv[i], "--check") == 0) check_only = 1;
        else if (!path) path = argv[i];
        else { fprintf(stderr, "apt-ohos sign: unexpected arg: %s\n", argv[i]); return 2; }
    }
    if (!path) {
        fprintf(stderr, "apt-ohos sign: missing <elf>\n");
        return 2;
    }
    char mapped[4096], resolved[4096];
    if (virtual_paths) {
        char root[512];
        if (apt_ohos_normalize_root(raw_root, root, sizeof(root)) == 0 &&
            apt_ohos_translate_path(root, path, mapped, sizeof(mapped)) == 1) {
            path = mapped;
        }
    }
    if (!check_only && realpath(path, resolved) != NULL) {
        path = resolved;
    }

    if (check_only) {
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); return 2; }
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t *raw = malloc(sz > 0 ? (size_t)sz : 1);
        if (!raw) { fclose(f); return 2; }
        if (sz > 0 && fread(raw, 1, (size_t)sz, f) != (size_t)sz) { free(raw); fclose(f); return 2; }
        fclose(f);
        const char *reason = NULL;
        int ok = check_selfsign(raw, (size_t)sz, &reason);
        free(raw);
        if (ok) { printf("check ok: %s\n", path); return 0; }
        fprintf(stderr, "check failed: %s (%s)\n", path, reason);
        return 1;
    }

    if (strip_only) {
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); return 2; }
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t *raw = malloc(sz > 0 ? (size_t)sz : 1);
        if (!raw) { fclose(f); return 2; }
        if (sz > 0 && fread(raw, 1, (size_t)sz, f) != (size_t)sz) { free(raw); fclose(f); return 2; }
        fclose(f);
        size_t rlen = (size_t)sz;
        int rc = strip_codesign(&raw, &rlen);
        if (rc < 0) { free(raw); return 2; }
        if (rc == 0) { printf("no .codesign section: %s\n", path); free(raw); return 0; }
        char tmp[4096];
        snprintf(tmp, sizeof(tmp), "%s.strip.tmp", path);
        FILE *o = fopen(tmp, "wb");
        if (!o) { free(raw); perror(tmp); return 2; }
        fwrite(raw, 1, rlen, o);
        fclose(o);
        free(raw);
        struct stat st;
        if (stat(path, &st) == 0) chmod(tmp, st.st_mode & 07777);
        if (rename(tmp, path) != 0) { unlink(path); if (rename(tmp, path) != 0) { unlink(tmp); perror(path); return 2; } }
        printf("strip ok: %s\n", path);
        return 0;
    }

    int rc = sign_file_atomic(path, force);
    if (rc == 1) return 3;
    if (rc != 0) return 2;
    printf("sign ok: %s\n", path);
    return 0;
}

static int cmd_translate(int argc, char **argv) {
    const char *raw_root = getenv("APT_OHOS_ROOT");
    if (!raw_root || !*raw_root) raw_root = APT_OHOS_DEFAULT_ROOT;
    const char *path = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) raw_root = argv[++i];
        else if (!path) path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "apt-ohos translate: missing <path>\n");
        return 2;
    }
    char root[512], out[4096];
    if (apt_ohos_normalize_root(raw_root, root, sizeof(root)) != 0) {
        fprintf(stderr, "apt-ohos translate: invalid root: %s\n", raw_root);
        return 2;
    }
    int rc = apt_ohos_translate_path(root, path, out, sizeof(out));
    if (rc < 0) return 1;
    printf("%s\n", rc == 1 ? out : path);
    return 0;
}

static int cmd_info(int argc, char **argv) {
    char default_root[512];
    detect_default_root(default_root, sizeof(default_root));
    const char *raw_root = default_root;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) raw_root = argv[++i];
    }
    char root[512];
    if (apt_ohos_normalize_root(raw_root, root, sizeof(root)) != 0) {
        fprintf(stderr, "apt-ohos info: invalid root: %s\n", raw_root);
        return 2;
    }
    printf("root=%s\n", root);
    printf("interp=%s%s\n", root, APT_OHOS_INTERP_RELPATH);
    printf("max_root_len=%d\n", APT_OHOS_MAX_ROOT_LEN);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 2;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "relocate") == 0)  return cmd_relocate(argc - 2, argv + 2);
    if (strcmp(sub, "prepare") == 0)   return cmd_prepare(argc - 2, argv + 2);
    if (strcmp(sub, "sign") == 0)      return cmd_sign(argc - 2, argv + 2);
    if (strcmp(sub, "translate") == 0) return cmd_translate(argc - 2, argv + 2);
    if (strcmp(sub, "info") == 0)      return cmd_info(argc - 2, argv + 2);
    if (strcmp(sub, "ld-wrap") == 0 || strcmp(sub, "strip-wrap") == 0) {
        char default_root[512], root[512];
        detect_default_root(default_root, sizeof(default_root));
        if (apt_ohos_normalize_root(default_root, root, sizeof(root)) != 0) {
            fprintf(stderr, "apt-ohos %s: invalid root: %s\n", sub, default_root);
            return 2;
        }
        return (strcmp(sub, "ld-wrap") == 0)
                   ? cmd_ld_wrap(root, argc - 2, argv + 2)
                   : cmd_strip_wrap(root, argc - 2, argv + 2);
    }
    if (strcmp(sub, "-h") == 0 || strcmp(sub, "--help") == 0) {
        usage(argv[0]);
        return 0;
    }
    fprintf(stderr, "apt-ohos: unknown subcommand: %s\n", sub);
    usage(argv[0]);
    return 2;
}
