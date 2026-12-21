#ifndef APT_OHOS_FS_RELOC_H
#define APT_OHOS_FS_RELOC_H

#include "elf_reloc.h"

typedef struct {
    size_t elf_count;
    size_t shebang_count;
    size_t symlink_count;
    size_t error_count;
} reloc_stats_t;

/*
 * Relocate a single path (regular file, symlink, or recursively if directory).
 */
int fs_relocate_path(const char *path, const char *root,
                     const reloc_opts_t *opts, reloc_stats_t *stats);

#endif /* APT_OHOS_FS_RELOC_H */
