#include "fs_reloc.h"
#include "path_map.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int relocate_symlink(const char *path, const char *root,
                            const reloc_opts_t *opts, reloc_stats_t *stats) {
    char target[4096];
    ssize_t n = readlink(path, target, sizeof(target) - 1);
    if (n < 0) return -1;
    target[n] = '\0';

    if (target[0] != '/') return 0;

    char mapped[4096];
    int rc = apt_ohos_translate_path(root, target, mapped, sizeof(mapped));
    if (rc != 1) return 0;

    char tmp[4096];
    int tn = snprintf(tmp, sizeof(tmp), "%s.apt-ohos.%ld.lnk", path, (long)getpid());
    if (tn < 0 || (size_t)tn >= sizeof(tmp)) return -1;

    unlink(tmp);
    if (symlink(mapped, tmp) != 0) return -1;
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    if (stats) stats->symlink_count++;
    if (opts && opts->verbose)
        printf("relocated symlink: %s -> %s\n", path, mapped);
    return 1;
}

static int relocate_shebang(const char *path, const char *root,
                            const reloc_opts_t *opts, reloc_stats_t *stats) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (st.st_size < 4) return 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char hdr[512];
    ssize_t n = read(fd, hdr, sizeof(hdr) - 1);
    close(fd);
    if (n < 4 || hdr[0] != '#' || hdr[1] != '!') return 0;
    hdr[n] = '\0';

    /* Find end of first line */
    char *nl = memchr(hdr, '\n', (size_t)n);
    size_t line_len = nl ? (size_t)(nl - hdr) : (size_t)n;
    size_t trim_len = line_len;
    if (trim_len > 0 && hdr[trim_len - 1] == '\r') trim_len--;

    /* Skip "#!" and optional spaces/tabs */
    size_t p = 2;
    while (p < trim_len && (hdr[p] == ' ' || hdr[p] == '\t')) p++;
    if (p >= trim_len || hdr[p] != '/') return 0;

    /* Extract interpreter token */
    size_t interp_start = p;
    while (p < trim_len && hdr[p] != ' ' && hdr[p] != '\t') p++;
    size_t interp_len = p - interp_start;
    if (interp_len == 0 || interp_len >= 512) return 0;

    char interp[512];
    memcpy(interp, hdr + interp_start, interp_len);
    interp[interp_len] = '\0';

    char mapped[1024];
    int rc = apt_ohos_translate_path(root, interp, mapped, sizeof(mapped));
    if (rc != 1) return 0;

    /* Build replacement first line (keeping any args after interpreter) */
    size_t rest_len = line_len - p;
    char new_line[1024];
    int nlen = snprintf(new_line, sizeof(new_line), "#!%s%.*s",
                        mapped, (int)rest_len, hdr + p);
    if (nlen <= 0 || nlen > APT_OHOS_MAX_INTERP_LEN) {
        /* If rewritten shebang exceeds kernel BINPRM_BUF_SIZE, keep original */
        return 0;
    }

    /* Read whole file and replace first line atomically */
    size_t fsz = (size_t)st.st_size;
    uint8_t *orig = malloc(fsz);
    if (!orig) return -1;
    fd = open(path, O_RDONLY);
    if (fd < 0) { free(orig); return -1; }
    size_t got = 0;
    while (got < fsz) {
        ssize_t r = read(fd, orig + got, fsz - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd); free(orig); return -1;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);

    size_t tail_off = line_len;
    size_t tail_len = got > tail_off ? got - tail_off : 0;

    char tmp[4096];
    int tn = snprintf(tmp, sizeof(tmp), "%s.apt-ohos.%ld.sh", path, (long)getpid());
    if (tn < 0 || (size_t)tn >= sizeof(tmp)) { free(orig); return -1; }
    unlink(tmp);

    mode_t mode = st.st_mode & 07777;
    int wfd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, mode ? mode : 0644);
    if (wfd < 0) { free(orig); return -1; }

    int ok = 1;
    if (write(wfd, new_line, (size_t)nlen) != (ssize_t)nlen) ok = 0;
    size_t off = 0;
    while (ok && off < tail_len) {
        ssize_t w = write(wfd, orig + tail_off + off, tail_len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = 0;
            break;
        }
        off += (size_t)w;
    }
    if (close(wfd) != 0) ok = 0;
    free(orig);

    if (!ok) { unlink(tmp); return -1; }
    if (mode) chmod(tmp, mode);
    if (rename(tmp, path) != 0) {
        if (unlink(path) != 0 || rename(tmp, path) != 0) {
            unlink(tmp);
            return -1;
        }
    }

    if (stats) stats->shebang_count++;
    if (opts && opts->verbose)
        printf("relocated shebang: %s (%s -> %s)\n", path, interp, mapped);
    return 1;
}

static int relocate_regular_file(const char *path, const char *root,
                                 const reloc_opts_t *opts, reloc_stats_t *stats) {
    /* Quick magic peek to avoid reading non-ELF / non-shebang files fully */
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t magic[4] = {0};
    ssize_t n = read(fd, magic, sizeof(magic));
    close(fd);
    if (n < 2) return 0;

    if (n >= 4 && memcmp(magic, "\x7f" "ELF", 4) == 0) {
        int rc = elf_relocate_file(path, root, opts);
        if (rc > 0 && stats) stats->elf_count++;
        if (rc < 0 && stats) stats->error_count++;
        return rc;
    }
    if (magic[0] == '#' && magic[1] == '!') {
        int rc = relocate_shebang(path, root, opts, stats);
        if (rc < 0 && stats) stats->error_count++;
        return rc;
    }
    return 0;
}

int fs_relocate_path(const char *path, const char *root,
                     const reloc_opts_t *opts, reloc_stats_t *stats) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        fprintf(stderr, "apt-ohos: lstat(%s): %s\n", path, strerror(errno));
        if (stats) stats->error_count++;
        return -1;
    }

    if (S_ISLNK(st.st_mode)) {
        int rc = relocate_symlink(path, root, opts, stats);
        if (rc < 0 && stats) stats->error_count++;
        return rc;
    }

    if (S_ISREG(st.st_mode)) {
        return relocate_regular_file(path, root, opts, stats);
    }

    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        if (!dir) {
            fprintf(stderr, "apt-ohos: opendir(%s): %s\n", path, strerror(errno));
            if (stats) stats->error_count++;
            return -1;
        }
        struct dirent *ent;
        int ret = 0;
        while ((ent = readdir(dir)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            char child[4096];
            size_t plen = strlen(path);
            int cn;
            if (plen > 0 && path[plen - 1] == '/')
                cn = snprintf(child, sizeof(child), "%s%s", path, ent->d_name);
            else
                cn = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
            if (cn < 0 || (size_t)cn >= sizeof(child)) continue;

            if (fs_relocate_path(child, root, opts, stats) < 0)
                ret = -1;
        }
        closedir(dir);
        return ret;
    }

    return 0;
}
