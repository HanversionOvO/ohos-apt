#ifndef APT_OHOS_PATH_MAP_H
#define APT_OHOS_PATH_MAP_H

#include <stddef.h>

/* Default instance root on HarmonyOS PC (hmfs: case-sensitive, hardlinks, chmod) */
#define APT_OHOS_DEFAULT_ROOT "/opt/apt-ohos"

/*
 * 255-byte placeholder embedded inside patched glibc / ld.so.
 * Replaced in-place by `apt-ohos relocate` with the actual instance root
 * (NUL-padded to 256 bytes).
 */
#define APT_OHOS_PLACEHOLDER_PREFIX "/.apt-ohos-root-placeholder-"
#define APT_OHOS_PLACEHOLDER_LEN    255

/*
 * Relative paths of the dynamic linker & static ELF runtime interpreter inside
 * an instance root. Kernel BINPRM_BUF_SIZE = 256 => max interpreter path = 254.
 */
#define APT_OHOS_INTERP_RELPATH        "/rt/lib/ld-linux-aarch64.so.1"
#define APT_OHOS_STATIC_INTERP_RELPATH "/rt/lib/ld-static-apt-ohos.so"
#define APT_OHOS_MAX_INTERP_LEN        254
#define APT_OHOS_MAX_ROOT_LEN          (APT_OHOS_MAX_INTERP_LEN - (int)(sizeof(APT_OHOS_INTERP_RELPATH) - 1))

/*
 * Normalize root path (strip trailing slashes unless root is "/").
 * Returns 0 on success, -1 if invalid or too long.
 */
int apt_ohos_normalize_root(const char *root, char *out, size_t out_sz);

/*
 * Translate `path` according to apt-ohos FHS mapping rules.
 * Returns:
 *   1 if translated (written into `buf`)
 *   0 if unchanged (not mapped or passthrough or relative)
 *  -1 if buffer too small
 */
int apt_ohos_translate_path(const char *root, const char *path,
                            char *buf, size_t buflen);

/*
 * Check if `path` is inside `root` (at a path segment boundary).
 */
int apt_ohos_is_under_root(const char *root, const char *path);

#endif /* APT_OHOS_PATH_MAP_H */
