#ifndef APT_OHOS_SELFSIGN_H
#define APT_OHOS_SELFSIGN_H

#include <stddef.h>
#include <stdint.h>

int has_codesign_section(const uint8_t *elf, size_t elf_len);
int strip_codesign(uint8_t **buf, size_t *buf_len);
int is_type2_appimage_magic(const uint8_t *elf, size_t elf_len);
uint64_t appimage_elf_end(const uint8_t *elf, size_t elf_len);
int sign_elf_with_payload(const uint8_t *elf, size_t elf_len,
                          const uint8_t *payload, size_t payload_len,
                          int force, uint8_t **out, size_t *out_len);
int sign_elf(const uint8_t *elf, size_t elf_len, int force,
             uint8_t **out, size_t *out_len);
int check_selfsign(const uint8_t *elf, size_t elf_len, const char **reason);
int sign_file_atomic(const char *path, int force);

#endif /* APT_OHOS_SELFSIGN_H */
