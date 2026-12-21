#ifndef APT_OHOS_ELF_RELOC_H
#define APT_OHOS_ELF_RELOC_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int verbose;
    int force_sign;
    int skip_sign;
} reloc_opts_t;

/*
 * Check whether buffer starts with ELF64 little-endian AArch64 ET_EXEC/ET_DYN.
 */
int elf_is_aarch64_exec_or_dyn(const uint8_t *buf, size_t len);

/*
 * Relocate an ELF file in-place (atomic temp + rename):
 *   1. Rewrite embedded 255-byte root placeholder (in glibc/ld.so) to `root`.
 *   2. Rewrite PT_INTERP to `<root>/rt/lib/ld-linux-aarch64.so.1` (extending
 *      with a new read-only PT_LOAD if needed, shrinking p_filesz/p_memsz if
 *      shorter, preserving ET_EXEC load_bias for AT_PHDR).
 *   3. Rewrite FHS entries in DT_RPATH / DT_RUNPATH.
 *   4. Self-sign with ohos-selfsign (unless opts->skip_sign is set).
 *
 * Returns:
 *   1 if modified/signed,
 *   0 if skipped (not an applicable ELF or already up-to-date),
 *  -1 on error.
 */
int elf_relocate_file(const char *path, const char *root,
                      const reloc_opts_t *opts);

/*
 * Fast-path pre-exec check for HarmonyOS native shells (e.g. zsh preexec):
 * reads only ELF headers/PHDRs/SHT (< 16 KiB) without hashing large payloads.
 * Returns 0 immediately if not an applicable ELF or already relocated+signed
 * (with valid AppImage SHT-before-payload layout); otherwise relocates/signs
 * once (and ensures +x on Type 2 AppImages).
 */
int elf_prepare_exec(const char *path, const char *root);

#endif /* APT_OHOS_ELF_RELOC_H */
