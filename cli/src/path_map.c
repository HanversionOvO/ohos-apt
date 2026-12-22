#include "path_map.h"

#include <string.h>

/*
 * Keep these prefix tables STRICTLY identical to glibc/prefix/apt_ohos_path.h!
 */
static const char *const PASSTHROUGH_PREFIXES[] = {
    "/proc",
    "/sys",
    "/dev",
    "/selinux",
    "/storage",
    "/mnt",
    "/media",
    NULL
};

static const char *const MAPPED_PREFIXES[] = {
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
    NULL
};

static int match_prefix(const char *path, const char *prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0)
        return 0;
    return path[plen] == '\0' || path[plen] == '/';
}

static int match_mapped_prefix(const char *path, const char *prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0)
        return 0;
    return path[plen] == '\0' || path[plen] == '/' || path[plen] == '.';
}

int apt_ohos_normalize_root(const char *root, char *out, size_t out_sz) {
    if (!root || root[0] != '/')
        return -1;
    size_t len = strlen(root);
    while (len > 1 && root[len - 1] == '/')
        len--;
    if (len == 1) /* cannot use "/" itself as prefix root */
        return -1;
    if (len > (size_t)APT_OHOS_MAX_ROOT_LEN || len + 1 > out_sz)
        return -1;
    memcpy(out, root, len);
    out[len] = '\0';
    return 0;
}

int apt_ohos_is_under_root(const char *root, const char *path) {
    if (!root || !path)
        return 0;
    return match_prefix(path, root);
}

int apt_ohos_translate_path(const char *root, const char *path,
                            char *buf, size_t buflen) {
    if (!root || !path || !buf || buflen == 0)
        return -1;

    /* Rule 1: exact "/" -> root */
    if (path[0] == '/' && path[1] == '\0') {
        size_t rlen = strlen(root);
        if (rlen + 1 > buflen)
            return -1;
        memcpy(buf, root, rlen + 1);
        return 1;
    }

    /* Rule 2: relative path -> unchanged */
    if (path[0] != '/')
        return 0;

    /* Rule 3: already under root -> idempotent unchanged */
    if (match_prefix(path, root))
        return 0;

    /* Rule 3a: keep narrow exact-match passthrough for /system/etc/resolv.conf */
    if (strcmp(path, "/system/etc/resolv.conf") == 0)
        return 0;

    /* Rule 4: passthrough prefix -> unchanged */
    for (size_t i = 0; PASSTHROUGH_PREFIXES[i] != NULL; i++) {
        if (match_prefix(path, PASSTHROUGH_PREFIXES[i]))
            return 0;
    }

    /* Rule 5: mapped FHS prefix or top-level guest dotfile -> root + path */
    int is_dotfile = (path[0] == '/' && path[1] == '.' && path[2] != '\0' && path[2] != '/' &&
                      !(path[2] == '.' && (path[3] == '\0' || path[3] == '/')));
    if (is_dotfile) {
        size_t rlen = strlen(root);
        size_t plen = strlen(path);
        if (rlen + plen + 1 > buflen)
            return -1;
        memcpy(buf, root, rlen);
        memcpy(buf + rlen, path, plen + 1);
        return 1;
    }
    for (size_t i = 0; MAPPED_PREFIXES[i] != NULL; i++) {
        if (match_mapped_prefix(path, MAPPED_PREFIXES[i])) {
            size_t rlen = strlen(root);
            size_t plen = strlen(path);
            if (rlen + plen + 1 > buflen)
                return -1;
            memcpy(buf, root, rlen);
            memcpy(buf + rlen, path, plen + 1);
            return 1;
        }
    }

    /* Rule 6: other absolute path -> unchanged */
    return 0;
}
