#include "elf_reloc.h"
#include "path_map.h"
#include "selfsign.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* ELF64 constants (little-endian AArch64) */
#define EI_CLASS    4
#define EI_DATA     5
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define ET_EXEC     2
#define ET_DYN      3
#define EM_AARCH64  183

#define PT_LOAD     1
#define PT_DYNAMIC  2
#define PT_INTERP   3
#define PT_PHDR     6

#define PF_X        1
#define PF_W        2
#define PF_R        4

#define SHT_NOBITS  8

#define DT_NULL     0
#define DT_NEEDED   1
#define DT_STRTAB   5
#define DT_STRSZ    10
#define DT_SONAME   14
#define DT_RPATH    15
#define DT_RUNPATH  29

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} Elf64_Shdr;

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} Elf64_Dyn;

static uint64_t align_up(uint64_t v, uint64_t a) {
    if (a <= 1) return v;
    return (v + a - 1) & ~(a - 1);
}

static int is_pow2(uint64_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}

int elf_is_aarch64_exec_or_dyn(const uint8_t *buf, size_t len) {
    if (len < sizeof(Elf64_Ehdr)) return 0;
    if (memcmp(buf, "\x7f" "ELF", 4) != 0) return 0;
    if (buf[EI_CLASS] != ELFCLASS64 || buf[EI_DATA] != ELFDATA2LSB) return 0;
    Elf64_Ehdr eh;
    memcpy(&eh, buf, sizeof(eh));
    if (eh.e_machine != EM_AARCH64) return 0;
    if (eh.e_type != ET_EXEC && eh.e_type != ET_DYN) return 0;
    return 1;
}

static int vaddr_to_offset(const Elf64_Phdr *phdrs, uint16_t phnum,
                           uint64_t vaddr, uint64_t *out_off) {
    for (uint16_t i = 0; i < phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (vaddr >= phdrs[i].p_vaddr &&
            vaddr < phdrs[i].p_vaddr + phdrs[i].p_filesz) {
            *out_off = phdrs[i].p_offset + (vaddr - phdrs[i].p_vaddr);
            return 0;
        }
    }
    return -1;
}

/*
 * Replace all occurrences of the 256-byte glibc placeholder slot
 * ("/.apt-ohos-root-placeholder-AAA...\0") with `root` NUL-padded to 256 bytes.
 * Returns number of replacements made.
 */
static int patch_root_placeholders(uint8_t *buf, size_t len, const char *root) {
    uint8_t pattern[APT_OHOS_PLACEHOLDER_LEN + 1];
    size_t pfx_len = sizeof(APT_OHOS_PLACEHOLDER_PREFIX) - 1;
    memcpy(pattern, APT_OHOS_PLACEHOLDER_PREFIX, pfx_len);
    memset(pattern + pfx_len, 'A', APT_OHOS_PLACEHOLDER_LEN - pfx_len);
    pattern[APT_OHOS_PLACEHOLDER_LEN] = '\0';

    size_t rlen = strlen(root);
    if (rlen > APT_OHOS_PLACEHOLDER_LEN) return -1;

    uint8_t replacement[APT_OHOS_PLACEHOLDER_LEN + 1];
    memset(replacement, 0, sizeof(replacement));
    memcpy(replacement, root, rlen);

    int count = 0;
    if (len < sizeof(pattern)) return 0;
    size_t limit = len - sizeof(pattern);
    for (size_t i = 0; i <= limit; i++) {
        if (buf[i] == '/' && memcmp(buf + i, pattern, sizeof(pattern)) == 0) {
            memcpy(buf + i, replacement, sizeof(replacement));
            count++;
            i += sizeof(pattern) - 1;
        }
    }
    return count;
}

/*
 * Rewrite a colon-separated RPATH/RUNPATH string.
 * Returns newly allocated string if modified, or NULL if unchanged.
 */
static char *rewrite_rpath_str(const char *orig, const char *root) {
    if (!orig || !*orig) return NULL;
    size_t cap = strlen(orig) * 2 + 256;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t out_len = 0;
    int changed = 0;

    const char *p = orig;
    while (1) {
        const char *colon = strchr(p, ':');
        size_t part_len = colon ? (size_t)(colon - p) : strlen(p);

        char part[4096];
        const char *emit = p;
        size_t emit_len = part_len;

        if (part_len > 0 && part_len < sizeof(part) && p[0] == '/') {
            memcpy(part, p, part_len);
            part[part_len] = '\0';
            char mapped[4096];
            int rc = apt_ohos_translate_path(root, part, mapped, sizeof(mapped));
            if (rc == 1) {
                emit = mapped;
                emit_len = strlen(mapped);
                changed = 1;
            }
        }

        while (out_len + emit_len + 2 > cap) {
            cap *= 2;
            char *n = realloc(out, cap);
            if (!n) { free(out); return NULL; }
            out = n;
        }
        if (out_len > 0) out[out_len++] = ':';
        memcpy(out + out_len, emit, emit_len);
        out_len += emit_len;

        if (!colon) break;
        p = colon + 1;
    }
    out[out_len] = '\0';

    if (!changed) {
        free(out);
        return NULL;
    }
    return out;
}

static int should_rewrite_interp(const char *cur_interp, const char *target_interp,
                                 const char *static_interp, int *is_static_target) {
    *is_static_target = 0;
    if (!cur_interp || !*cur_interp) return 0;
    /* Never touch HarmonyOS native musl binaries */
    if (strstr(cur_interp, "ld-musl") != NULL) return 0;
    /* Re-relocating a static binary already injected with ld-static-apt-ohos.so */
    if (strstr(cur_interp, "ld-static-apt-ohos.so") != NULL) {
        *is_static_target = 1;
        return strcmp(cur_interp, static_interp) != 0;
    }
    if (strcmp(cur_interp, target_interp) == 0) return 0;
    /* Rewrite standard Linux glibc loaders or previous relocated glibc loaders */
    if (strstr(cur_interp, "ld-linux") != NULL ||
        strstr(cur_interp, "ld.so") != NULL ||
        strstr(cur_interp, APT_OHOS_PLACEHOLDER_PREFIX) != NULL) {
        return 1;
    }
    return 0;
}

static int is_path_shared_lib_or_rt(const char *path) {
    if (!path) return 0;
    if (strstr(path, "/rt/") != NULL) return 1;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (strcmp(base, "ldconfig") == 0 || strcmp(base, "ldconfig.real") == 0 ||
        strncmp(base, "ldconfig.", 9) == 0)
        return 1;
    if (strstr(base, ".so") != NULL) return 1;
    return 0;
}

/*
 * Identify statically-linked AArch64 executables (ET_EXEC or static-PIE ET_DYN
 * without PT_INTERP, DT_NEEDED, or DT_SONAME) so we can inject PT_INTERP =
 * <root>/rt/lib/ld-static-apt-ohos.so for SIGSYS shielding & FHS virtualization.
 */
static int is_static_executable(const uint8_t *buf, size_t len,
                                const Elf64_Ehdr *eh, const Elf64_Phdr *phdrs,
                                int interp_idx, int dyn_idx, mode_t mode,
                                const char *path, int ph_replaced) {
    if (interp_idx >= 0) return 0;
    if (ph_replaced > 0) return 0; /* already has our patched glibc built-in */
    if (eh->e_entry == 0) return 0;
    if (is_path_shared_lib_or_rt(path)) return 0;

    if (eh->e_type == ET_EXEC)
        return 1;

    if (eh->e_type == ET_DYN) {
        if ((mode & 0111) == 0) return 0;
        if (dyn_idx >= 0) {
            Elf64_Phdr dp = phdrs[dyn_idx];
            if (dp.p_offset + dp.p_filesz <= len) {
                size_t ndyn = (size_t)(dp.p_filesz / sizeof(Elf64_Dyn));
                const Elf64_Dyn *dyns = (const Elf64_Dyn *)(buf + dp.p_offset);
                for (size_t i = 0; i < ndyn; i++) {
                    if (dyns[i].d_tag == DT_NULL) break;
                    if (dyns[i].d_tag == DT_NEEDED || dyns[i].d_tag == DT_SONAME)
                        return 0; /* shared library, NOT a static-PIE executable */
                }
            }
        }
        return 1;
    }
    return 0;
}

static int find_section_idx(const uint8_t *buf, size_t len, const Elf64_Ehdr *eh,
                            const char *name) {
    if (eh->e_shoff == 0 || eh->e_shnum == 0 ||
        eh->e_shentsize < sizeof(Elf64_Shdr) ||
        eh->e_shstrndx >= eh->e_shnum) {
        return -1;
    }
    uint64_t sht_end = eh->e_shoff + (uint64_t)eh->e_shnum * eh->e_shentsize;
    if (sht_end > len) return -1;

    Elf64_Shdr shstr;
    memcpy(&shstr, buf + eh->e_shoff + (uint64_t)eh->e_shstrndx * eh->e_shentsize,
           sizeof(shstr));
    if (shstr.sh_offset > len || shstr.sh_size > len - shstr.sh_offset)
        return -1;

    for (uint16_t i = 0; i < eh->e_shnum; i++) {
        Elf64_Shdr sh;
        memcpy(&sh, buf + eh->e_shoff + (uint64_t)i * eh->e_shentsize, sizeof(sh));
        if (sh.sh_name >= shstr.sh_size) continue;
        const char *sname = (const char *)(buf + shstr.sh_offset + sh.sh_name);
        size_t max_n = (size_t)(shstr.sh_size - sh.sh_name);
        if (strnlen(sname, max_n) == strlen(name) &&
            strcmp(sname, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int read_entire_file(const char *path, uint8_t **out_buf, size_t *out_len,
                            mode_t *out_mode) {
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (!S_ISREG(st.st_mode)) return -2;
    if (out_mode) *out_mode = st.st_mode & 07777;

    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz ? sz : 1);
    if (!buf) { close(fd); return -1; }
    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(fd, buf + got, sz - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf); close(fd); return -1;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    *out_buf = buf;
    *out_len = got;
    return 0;
}

static int write_file_atomic(const char *path, const uint8_t *buf, size_t len,
                             mode_t mode) {
    char tmp_path[4096];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.apt-ohos.%ld.tmp",
                     path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) return -1;

    unlink(tmp_path);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, mode ? mode : 0644);
    if (fd < 0) return -1;

    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, buf + written, len - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd); unlink(tmp_path); return -1;
        }
        written += (size_t)w;
    }
    if (close(fd) != 0) { unlink(tmp_path); return -1; }
    if (mode) chmod(tmp_path, mode);

    if (rename(tmp_path, path) != 0) {
        /* Fallback for filesystems where overwriting a verified signed file fails */
        if (unlink(path) == 0 && rename(tmp_path, path) == 0)
            return 0;
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

static int scan_embedded_appimage_fs(const uint8_t *buf, size_t start, size_t end,
                                     size_t *out_pos) {
    if (start >= end) return 0;
    for (size_t pos = start; pos + 16 <= end; pos++) {
        if (buf[pos] == 'h' && pos + 96 <= end && memcmp(buf + pos, "hsqs", 4) == 0) {
            uint32_t blk_sz = rd_u32_le(buf + pos + 12);
            uint16_t s_maj  = rd_u16_le(buf + pos + 28);
            uint16_t s_min  = rd_u16_le(buf + pos + 30);
            uint64_t bytes_used = rd_u64_le(buf + pos + 40);
            if (s_maj == 4 && s_min == 0 &&
                blk_sz >= 4096 && blk_sz <= 1048576 && is_pow2(blk_sz) &&
                bytes_used > 0 && bytes_used <= (uint64_t)(end - pos)) {
                *out_pos = pos;
                return 1;
            }
        } else if (buf[pos] == 'D' && pos + 16 <= end &&
                   memcmp(buf + pos, "DWARFS", 6) == 0 && buf[pos + 6] == 2) {
            *out_pos = pos;
            return 1;
        }
    }
    return 0;
}

/*
 * Repair a Type 2 AppImage whose PHDRs/SHT/.codesign were previously pushed
 * past its SquashFS/DwarFS payload to EOF by an older relocator/signer.
 * On success returns 1, replacing *buf_io and *len_io with a clean ELF-only prefix,
 * extracting the filesystem payload into *payload_out and *payload_len_out, and
 * setting *force_reextend_out = 1 so Step 3 rebuilds the mapped PT_LOAD cleanly
 * before the payload.
 */
static int repair_broken_appimage_prefix(uint8_t **buf_io, size_t *len_io,
                                         uint8_t **payload_out, size_t *payload_len_out,
                                         int *force_reextend_out) {
    uint8_t *buf = *buf_io;
    size_t len = *len_io;
    if (!is_type2_appimage_magic(buf, len)) return 0;

    Elf64_Ehdr eh;
    memcpy(&eh, buf, sizeof(eh));
    if (eh.e_phoff == 0 || eh.e_phnum == 0 || eh.e_phentsize != sizeof(Elf64_Phdr) ||
        eh.e_phoff > len || (uint64_t)eh.e_phnum * sizeof(Elf64_Phdr) > len - eh.e_phoff) {
        return 0;
    }

    const Elf64_Phdr *phdrs = (const Elf64_Phdr *)(buf + eh.e_phoff);
    uint64_t orig_load_end = 0;
    uint64_t split_hint = (eh.e_phoff > 0x1000) ? eh.e_phoff : (uint64_t)(len / 2);
    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (phdrs[i].p_offset >= split_hint) continue;
        uint64_t fend = phdrs[i].p_offset + phdrs[i].p_filesz;
        if (fend <= len && fend > orig_load_end) orig_load_end = fend;
    }
    if (orig_load_end < 64) return 0;

    uint64_t tail_start = len;
    if (eh.e_phoff > orig_load_end && eh.e_phoff < tail_start) tail_start = eh.e_phoff;
    if (eh.e_shoff > orig_load_end && eh.e_shoff < tail_start) tail_start = eh.e_shoff;

    int cs_idx = find_section_idx(buf, len, &eh, ".codesign");
    if (eh.e_shoff && eh.e_shnum && eh.e_shentsize >= sizeof(Elf64_Shdr) &&
        eh.e_shoff <= len && (uint64_t)eh.e_shnum * eh.e_shentsize <= len - eh.e_shoff) {
        if (cs_idx >= 0) {
            Elf64_Shdr csh;
            memcpy(&csh, buf + eh.e_shoff + (uint64_t)cs_idx * eh.e_shentsize, sizeof(csh));
            if (csh.sh_offset > orig_load_end && csh.sh_offset < tail_start)
                tail_start = csh.sh_offset;
        }
        if (eh.e_shstrndx < eh.e_shnum) {
            Elf64_Shdr ssh;
            memcpy(&ssh, buf + eh.e_shoff + (uint64_t)eh.e_shstrndx * eh.e_shentsize, sizeof(ssh));
            if (ssh.sh_offset > orig_load_end && ssh.sh_offset < tail_start)
                tail_start = ssh.sh_offset;
        }
    }

    if (tail_start <= orig_load_end + 4096) return 0;

    size_t sq_pos = 0;
    if (!scan_embedded_appimage_fs(buf, (size_t)orig_load_end, (size_t)tail_start, &sq_pos))
        return 0;

    size_t pay_len = (size_t)tail_start - sq_pos;
    uint8_t *pay = malloc(pay_len ? pay_len : 1);
    if (!pay) return -1;
    memcpy(pay, buf + sq_pos, pay_len);

    /* Filter out any previously appended tail PT_LOAD (p_offset >= sq_pos) */
    Elf64_Phdr *clean_phdrs = malloc((size_t)eh.e_phnum * sizeof(Elf64_Phdr));
    if (!clean_phdrs) { free(pay); return -1; }
    uint16_t clean_phnum = 0;
    char saved_interp[512] = {0};
    int clean_interp_idx = -1;
    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_offset >= sq_pos)
            continue;
        if (phdrs[i].p_type == PT_INTERP && phdrs[i].p_offset >= sq_pos &&
            phdrs[i].p_offset < len && phdrs[i].p_filesz > 0 &&
            phdrs[i].p_offset + phdrs[i].p_filesz <= len) {
            size_t cn = phdrs[i].p_filesz < sizeof(saved_interp) - 1
                            ? (size_t)phdrs[i].p_filesz
                            : sizeof(saved_interp) - 1;
            memcpy(saved_interp, buf + phdrs[i].p_offset, cn);
            saved_interp[cn] = '\0';
            clean_interp_idx = (int)clean_phnum;
        }
        clean_phdrs[clean_phnum++] = phdrs[i];
    }

    /* Rebuild clean SHT + shstrtab (stripping .codesign if present) */
    uint8_t *clean_sht = NULL;
    uint16_t clean_shnum = 0;
    uint16_t clean_shstrndx = eh.e_shstrndx;
    uint8_t *clean_shstr = NULL;
    size_t clean_shstr_sz = 0;

    if (eh.e_shoff && eh.e_shnum && eh.e_shentsize >= sizeof(Elf64_Shdr) &&
        eh.e_shstrndx < eh.e_shnum &&
        eh.e_shoff <= len && (uint64_t)eh.e_shnum * eh.e_shentsize <= len - eh.e_shoff) {
        Elf64_Shdr old_shstr;
        memcpy(&old_shstr, buf + eh.e_shoff + (uint64_t)eh.e_shstrndx * eh.e_shentsize,
               sizeof(old_shstr));
        if (old_shstr.sh_offset <= len && old_shstr.sh_size <= len - old_shstr.sh_offset) {
            clean_shstr_sz = (size_t)old_shstr.sh_size;
            clean_shstr = malloc(clean_shstr_sz ? clean_shstr_sz : 1);
            if (!clean_shstr) { free(clean_phdrs); free(pay); return -1; }
            memcpy(clean_shstr, buf + old_shstr.sh_offset, clean_shstr_sz);

            uint32_t cs_name_off = 0;
            size_t cs_name_len = 0;
            if (cs_idx >= 0) {
                Elf64_Shdr csh;
                memcpy(&csh, buf + eh.e_shoff + (uint64_t)cs_idx * eh.e_shentsize, sizeof(csh));
                cs_name_off = csh.sh_name;
                cs_name_len = 10; /* ".codesign\0" */
                if ((size_t)cs_name_off + cs_name_len <= clean_shstr_sz) {
                    memmove(clean_shstr + cs_name_off,
                            clean_shstr + cs_name_off + cs_name_len,
                            clean_shstr_sz - cs_name_off - cs_name_len);
                    clean_shstr_sz -= cs_name_len;
                } else {
                    cs_name_len = 0;
                }
                clean_shnum = (uint16_t)(eh.e_shnum - 1);
                if (cs_idx < eh.e_shstrndx) clean_shstrndx = (uint16_t)(eh.e_shstrndx - 1);
            } else {
                clean_shnum = eh.e_shnum;
            }

            clean_sht = malloc((size_t)clean_shnum * eh.e_shentsize);
            if (!clean_sht) { free(clean_shstr); free(clean_phdrs); free(pay); return -1; }
            size_t dst = 0;
            for (uint16_t i = 0; i < eh.e_shnum; i++) {
                if ((int)i == cs_idx) continue;
                memcpy(clean_sht + dst,
                       buf + eh.e_shoff + (uint64_t)i * eh.e_shentsize,
                       eh.e_shentsize);
                if (cs_name_len > 0) {
                    Elf64_Shdr sh;
                    memcpy(&sh, clean_sht + dst, sizeof(sh));
                    if (sh.sh_name > cs_name_off) {
                        sh.sh_name -= (uint32_t)cs_name_len;
                        memcpy(clean_sht + dst, &sh, sizeof(sh));
                    }
                }
                dst += eh.e_shentsize;
            }
        }
    }

    size_t cur = align_up(sq_pos, 8);
    size_t c_phoff = cur;
    cur += (size_t)clean_phnum * sizeof(Elf64_Phdr);

    size_t c_interp_off = 0;
    size_t saved_interp_len = saved_interp[0] ? (strlen(saved_interp) + 1) : 0;
    if (saved_interp_len > 0) {
        cur = align_up(cur, 8);
        c_interp_off = cur;
        cur += saved_interp_len;
    }

    size_t c_shstr_off = 0, c_sht_off = 0;
    if (clean_sht && clean_shstr) {
        cur = align_up(cur, 8);
        c_shstr_off = cur;
        cur += clean_shstr_sz;
        cur = align_up(cur, 8);
        c_sht_off = cur;
        cur += (size_t)clean_shnum * eh.e_shentsize;
    }

    uint8_t *compact = calloc(1, cur ? cur : 1);
    if (!compact) {
        free(clean_sht); free(clean_shstr); free(clean_phdrs); free(pay);
        return -1;
    }
    memcpy(compact, buf, sq_pos);
    if (saved_interp_len > 0 && clean_interp_idx >= 0) {
        memcpy(compact + c_interp_off, saved_interp, saved_interp_len);
        clean_phdrs[clean_interp_idx].p_offset = c_interp_off;
        clean_phdrs[clean_interp_idx].p_filesz = saved_interp_len;
        clean_phdrs[clean_interp_idx].p_memsz  = saved_interp_len;
    }
    memcpy(compact + c_phoff, clean_phdrs, (size_t)clean_phnum * sizeof(Elf64_Phdr));
    if (clean_sht && clean_shstr) {
        memcpy(compact + c_shstr_off, clean_shstr, clean_shstr_sz);
        Elf64_Shdr shstr_ent;
        memcpy(&shstr_ent, clean_sht + (size_t)clean_shstrndx * eh.e_shentsize, sizeof(shstr_ent));
        shstr_ent.sh_offset = c_shstr_off;
        shstr_ent.sh_size   = clean_shstr_sz;
        memcpy(clean_sht + (size_t)clean_shstrndx * eh.e_shentsize, &shstr_ent, sizeof(shstr_ent));
        memcpy(compact + c_sht_off, clean_sht, (size_t)clean_shnum * eh.e_shentsize);
    }

    Elf64_Ehdr *ceh = (Elf64_Ehdr *)compact;
    ceh->e_phoff = c_phoff;
    ceh->e_phnum = clean_phnum;
    if (clean_sht && clean_shstr) {
        ceh->e_shoff    = c_sht_off;
        ceh->e_shnum    = clean_shnum;
        ceh->e_shstrndx = clean_shstrndx;
    }

    free(clean_sht);
    free(clean_shstr);
    free(clean_phdrs);
    free(buf);

    *buf_io = compact;
    *len_io = cur;
    *payload_out = pay;
    *payload_len_out = pay_len;
    *force_reextend_out = 1;
    return 1;
}

int elf_relocate_file(const char *path, const char *root,
                      const reloc_opts_t *opts) {
    uint8_t *buf = NULL;
    size_t len = 0;
    mode_t mode = 0;

    int rrc = read_entire_file(path, &buf, &len, &mode);
    if (rrc == -2) return 0; /* not a regular file */
    if (rrc < 0) return -1;

    if (!elf_is_aarch64_exec_or_dyn(buf, len)) {
        free(buf);
        return 0;
    }

    /*
     * Type 2 AppImage awareness:
     *   - Healthy/virgin AppImage: ELF ends at appimage_elf_end() < len;
     *     bytes [elf_end .. len) are the embedded SquashFS/DwarFS payload.
     *     We MUST keep relocated PT_LOAD + .codesign + SHT strictly BEFORE
     *     the payload so appimage_get_elf_size() locates the filesystem!
     *   - Already-broken AppImage (previously relocated past SquashFS):
     *     detect and recover the embedded filesystem payload automatically.
     */
    size_t full_len = len;
    size_t appimage_payload_off = 0;
    size_t appimage_payload_len = 0;
    uint8_t *payload_copy = NULL;
    int force_reextend = 0;
    int modified = 0;

    if (is_type2_appimage_magic(buf, len)) {
        uint64_t e_end = appimage_elf_end(buf, len);
        if (e_end >= 64 && e_end < len) {
            appimage_payload_off = (size_t)e_end;
            appimage_payload_len = len - (size_t)e_end;
            len = (size_t)e_end;
        } else if (e_end >= len) {
            int rep = repair_broken_appimage_prefix(&buf, &len, &payload_copy,
                                                    &appimage_payload_len,
                                                    &force_reextend);
            if (rep < 0) { free(buf); return -1; }
            if (rep > 0) {
                full_len = len;
                modified = 1;
            }
        }
    }

    char target_interp[512];
    int ilen = snprintf(target_interp, sizeof(target_interp), "%s%s",
                        root, APT_OHOS_INTERP_RELPATH);
    char static_interp[512];
    int silen = snprintf(static_interp, sizeof(static_interp), "%s%s",
                         root, APT_OHOS_STATIC_INTERP_RELPATH);
    if (ilen <= 0 || ilen > APT_OHOS_MAX_INTERP_LEN ||
        silen <= 0 || silen > APT_OHOS_MAX_INTERP_LEN) {
        fprintf(stderr, "apt-ohos: interpreter path too long (%d > %d): %s\n",
                ilen, APT_OHOS_MAX_INTERP_LEN, target_interp);
        free(payload_copy);
        free(buf);
        return -1;
    }
    const char *chosen_interp = target_interp;
    size_t target_interp_sz = (size_t)ilen + 1; /* includes NUL */

    /* 1. Patch embedded glibc/ld.so root placeholders */
    int ph_replaced = patch_root_placeholders(buf, len, root);
    if (ph_replaced < 0) { free(payload_copy); free(buf); return -1; }
    if (ph_replaced > 0) modified = 1;

    /* Parse ELF header & program headers */
    Elf64_Ehdr eh;
    memcpy(&eh, buf, sizeof(eh));
    if (eh.e_phoff == 0 || eh.e_phnum == 0 || eh.e_phentsize != sizeof(Elf64_Phdr) ||
        eh.e_phoff + (uint64_t)eh.e_phnum * sizeof(Elf64_Phdr) > len) {
        free(payload_copy);
        free(buf);
        return 0;
    }

    Elf64_Phdr *phdrs = (Elf64_Phdr *)(buf + eh.e_phoff);
    int interp_idx = -1, dyn_idx = -1, phdr_idx = -1;
    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        if (phdrs[i].p_type == PT_INTERP && interp_idx < 0) interp_idx = i;
        else if (phdrs[i].p_type == PT_DYNAMIC && dyn_idx < 0) dyn_idx = i;
        else if (phdrs[i].p_type == PT_PHDR && phdr_idx < 0) phdr_idx = i;
    }

    /* Check if PT_INTERP needs rewriting or static-ELF injection */
    int need_interp_inplace = 0;
    int need_interp_extend = 0;
    int need_interp_inject = 0;
    if (interp_idx >= 0) {
        Elf64_Phdr ip = phdrs[interp_idx];
        if (ip.p_filesz == 0 && eh.e_entry != 0 && !is_path_shared_lib_or_rt(path)) {
            /* GNU strip zeroes PT_INTERP when no .interp section exists (e.g. after
             * static ELF PT_INTERP injection). Repair PT_INTERP via extension! */
            struct stat st_interp;
            int has_needed = 0;
            if (dyn_idx >= 0 && phdrs[dyn_idx].p_offset + phdrs[dyn_idx].p_filesz <= len) {
                size_t ndyn = (size_t)(phdrs[dyn_idx].p_filesz / sizeof(Elf64_Dyn));
                const Elf64_Dyn *dyns = (const Elf64_Dyn *)(buf + phdrs[dyn_idx].p_offset);
                for (size_t i = 0; i < ndyn && dyns[i].d_tag != DT_NULL; i++) {
                    if (dyns[i].d_tag == DT_NEEDED) { has_needed = 1; break; }
                }
            }
            if (!has_needed && stat(static_interp, &st_interp) == 0 && S_ISREG(st_interp.st_mode)) {
                chosen_interp = static_interp;
                target_interp_sz = (size_t)silen + 1;
                need_interp_extend = 1;
            } else {
                need_interp_extend = 1;
            }
        } else if (ip.p_offset < len && ip.p_filesz > 0 && ip.p_offset + ip.p_filesz <= len) {
            char cur_interp[512];
            size_t copy_n = ip.p_filesz < sizeof(cur_interp) - 1
                                ? (size_t)ip.p_filesz
                                : sizeof(cur_interp) - 1;
            memcpy(cur_interp, buf + ip.p_offset, copy_n);
            cur_interp[copy_n] = '\0';

            int is_static_t = 0;
            if (should_rewrite_interp(cur_interp, target_interp, static_interp, &is_static_t)) {
                if (is_static_t) {
                    chosen_interp = static_interp;
                    target_interp_sz = (size_t)silen + 1;
                }
                if (target_interp_sz <= ip.p_filesz) {
                    need_interp_inplace = 1;
                } else {
                    need_interp_extend = 1;
                }
            } else if (force_reextend &&
                       (strcmp(cur_interp, target_interp) == 0 ||
                        strcmp(cur_interp, static_interp) == 0)) {
                chosen_interp = (strcmp(cur_interp, static_interp) == 0)
                                    ? static_interp : target_interp;
                target_interp_sz = strlen(chosen_interp) + 1;
                need_interp_extend = 1;
            } else if ((strcmp(cur_interp, target_interp) == 0 ||
                        strcmp(cur_interp, static_interp) == 0) &&
                       ip.p_filesz > strlen(cur_interp) + 1) {
                chosen_interp = (strcmp(cur_interp, static_interp) == 0)
                                    ? static_interp : target_interp;
                target_interp_sz = strlen(chosen_interp) + 1;
                /* Shrink oversized PT_INTERP segment to prevent BINPRM_BUF_SIZE failure */
                need_interp_inplace = 1;
            }
        }
    } else if (is_static_executable(buf, len, &eh, phdrs, interp_idx, dyn_idx,
                                    mode, path, ph_replaced)) {
        /* Only inject if ld-static-apt-ohos.so exists inside this root */
        struct stat st_interp;
        if (stat(static_interp, &st_interp) == 0 && S_ISREG(st_interp.st_mode)) {
            chosen_interp = static_interp;
            target_interp_sz = (size_t)silen + 1;
            need_interp_inject = 1;
        }
    }

    /* Check if DT_RPATH / DT_RUNPATH needs rewriting */
    char *new_rpath = NULL;
    char *new_runpath = NULL;
    uint64_t strtab_vaddr = 0, strtab_off = 0, strtab_sz = 0;
    int rpath_dyn_idx = -1, runpath_dyn_idx = -1;
    int strtab_dyn_idx = -1, strsz_dyn_idx = -1;
    int need_dynstr_extend = 0;

    if (dyn_idx >= 0) {
        Elf64_Phdr dp = phdrs[dyn_idx];
        if (dp.p_offset + dp.p_filesz <= len) {
            size_t ndyn = (size_t)(dp.p_filesz / sizeof(Elf64_Dyn));
            Elf64_Dyn *dyns = (Elf64_Dyn *)(buf + dp.p_offset);
            for (size_t i = 0; i < ndyn; i++) {
                if (dyns[i].d_tag == DT_NULL) break;
                if (dyns[i].d_tag == DT_STRTAB) { strtab_vaddr = dyns[i].d_val; strtab_dyn_idx = (int)i; }
                else if (dyns[i].d_tag == DT_STRSZ) { strtab_sz = dyns[i].d_val; strsz_dyn_idx = (int)i; }
                else if (dyns[i].d_tag == DT_RPATH) rpath_dyn_idx = (int)i;
                else if (dyns[i].d_tag == DT_RUNPATH) runpath_dyn_idx = (int)i;
            }
            if (strtab_vaddr && strtab_sz &&
                vaddr_to_offset(phdrs, eh.e_phnum, strtab_vaddr, &strtab_off) == 0 &&
                strtab_off + strtab_sz <= len) {
                if (rpath_dyn_idx >= 0 && dyns[rpath_dyn_idx].d_val < strtab_sz) {
                    const char *s = (const char *)(buf + strtab_off + dyns[rpath_dyn_idx].d_val);
                    new_rpath = rewrite_rpath_str(s, root);
                    if (new_rpath && strlen(new_rpath) > strlen(s))
                        need_dynstr_extend = 1;
                }
                if (runpath_dyn_idx >= 0 && dyns[runpath_dyn_idx].d_val < strtab_sz) {
                    const char *s = (const char *)(buf + strtab_off + dyns[runpath_dyn_idx].d_val);
                    new_runpath = rewrite_rpath_str(s, root);
                    if (new_runpath && strlen(new_runpath) > strlen(s))
                        need_dynstr_extend = 1;
                }
            }
        }
    }

    /* 2. Apply in-place PT_INTERP / RPATH edits if no segment extension is needed */
    if (need_interp_inplace) {
        Elf64_Phdr *ip = (Elf64_Phdr *)(buf + eh.e_phoff) + interp_idx;
        memset(buf + ip->p_offset, 0, (size_t)ip->p_filesz);
        memcpy(buf + ip->p_offset, chosen_interp, target_interp_sz);
        ip->p_filesz = target_interp_sz;
        ip->p_memsz = target_interp_sz;

        int sec_idx = find_section_idx(buf, len, &eh, ".interp");
        if (sec_idx >= 0) {
            Elf64_Shdr *sh = (Elf64_Shdr *)(buf + eh.e_shoff + (uint64_t)sec_idx * eh.e_shentsize);
            sh->sh_size = target_interp_sz;
        }
        modified = 1;
    }

    if (!need_dynstr_extend && (new_rpath || new_runpath)) {
        Elf64_Dyn *dyns = (Elf64_Dyn *)(buf + phdrs[dyn_idx].p_offset);
        if (new_rpath) {
            char *dst = (char *)(buf + strtab_off + dyns[rpath_dyn_idx].d_val);
            size_t old_l = strlen(dst);
            memset(dst, 0, old_l);
            memcpy(dst, new_rpath, strlen(new_rpath) + 1);
            modified = 1;
        }
        if (new_runpath) {
            char *dst = (char *)(buf + strtab_off + dyns[runpath_dyn_idx].d_val);
            size_t old_l = strlen(dst);
            memset(dst, 0, old_l);
            memcpy(dst, new_runpath, strlen(new_runpath) + 1);
            modified = 1;
        }
    }

    /* 3. Segment extension path (for extended/injected PT_INTERP and/or extended DT_STRTAB) */
    if (need_interp_extend || need_interp_inject || need_dynstr_extend) {
        /* If splitting a healthy Type 2 AppImage, copy its payload before replacing buf */
        if (appimage_payload_len > 0 && payload_copy == NULL) {
            payload_copy = malloc(appimage_payload_len);
            if (!payload_copy) {
                free(new_rpath); free(new_runpath); free(buf);
                return -1;
            }
            memcpy(payload_copy, buf + appimage_payload_off, appimage_payload_len);
            appimage_payload_off = 0;
            full_len = len;
        }
        /* Strip existing .codesign before reorganizing layout */
        if (has_codesign_section(buf, len)) {
            if (strip_codesign(&buf, &len) < 0) {
                free(payload_copy); free(new_rpath); free(new_runpath); free(buf);
                return -1;
            }
            full_len = len;
        }

        /* Re-parse header/phdrs after potential strip */
        memcpy(&eh, buf, sizeof(eh));
        phdrs = (Elf64_Phdr *)(buf + eh.e_phoff);

        int has_load = 0;
        uint64_t load_bias = 0;
        uint64_t min_load_vaddr = UINT64_MAX;
        uint64_t max_vaddr_end = 0;
        uint64_t max_align = 0x10000; /* 64 KiB safe alignment for aarch64 */
        uint64_t file_end = len;

        for (uint16_t i = 0; i < eh.e_phnum; i++) {
            if (phdrs[i].p_type != PT_LOAD) continue;
            if (!has_load || phdrs[i].p_vaddr < min_load_vaddr) {
                has_load = 1;
                min_load_vaddr = phdrs[i].p_vaddr;
                load_bias = phdrs[i].p_vaddr - phdrs[i].p_offset;
            }
            uint64_t vend = phdrs[i].p_vaddr + phdrs[i].p_memsz;
            if (vend > max_vaddr_end) max_vaddr_end = vend;
            uint64_t fend = phdrs[i].p_offset + phdrs[i].p_filesz;
            if (fend > file_end) file_end = fend;
            if (is_pow2(phdrs[i].p_align) && phdrs[i].p_align > max_align &&
                phdrs[i].p_align <= 0x200000) {
                max_align = phdrs[i].p_align;
            }
        }

        if (!has_load) {
            free(payload_copy); free(new_rpath); free(new_runpath); free(buf);
            return -1;
        }

        if (eh.e_shoff && eh.e_shnum) {
            uint64_t sht_end = eh.e_shoff + (uint64_t)eh.e_shnum * eh.e_shentsize;
            if (sht_end > file_end) file_end = sht_end;
            for (uint16_t i = 0; i < eh.e_shnum; i++) {
                Elf64_Shdr sh;
                memcpy(&sh, buf + eh.e_shoff + (uint64_t)i * eh.e_shentsize, sizeof(sh));
                if (sh.sh_type != SHT_NOBITS && sh.sh_offset + sh.sh_size > file_end)
                    file_end = sh.sh_offset + sh.sh_size;
            }
        }

        /*
         * Compute new PT_LOAD file offset and virtual address such that:
         *   1) seg_off >= file_end
         *   2) seg_vaddr = load_bias + seg_off >= max_vaddr_end
         *   3) seg_off and seg_vaddr are aligned to max_align
         * Guaranteeing seg_vaddr == load_bias + e_phoff ensures AT_PHDR is valid
         * on both ET_DYN and ET_EXEC executables under HongMeng & Linux kernels!
         */
        uint64_t min_off = file_end;
        if (max_vaddr_end > load_bias) {
            uint64_t v_off = max_vaddr_end - load_bias;
            if (v_off > min_off) min_off = v_off;
        }
        uint64_t seg_off = align_up(min_off, max_align);
        uint64_t seg_vaddr = load_bias + seg_off;

        int add_phdr_entry = (need_interp_inject && phdr_idx < 0) ? 1 : 0;
        int extra_phdrs = 1 + (need_interp_inject ? 1 : 0) + add_phdr_entry;
        uint16_t new_phnum = (uint16_t)(eh.e_phnum + extra_phdrs);
        uint64_t pht_size = (uint64_t)new_phnum * sizeof(Elf64_Phdr);

        uint64_t cursor = pht_size;
        uint64_t interp_rel = 0;
        if (need_interp_extend || need_interp_inject) {
            cursor = align_up(cursor, 8);
            interp_rel = cursor;
            cursor += target_interp_sz;
        }

        uint64_t new_dynstr_rel = 0;
        uint64_t new_dynstr_sz = 0;
        uint64_t rpath_new_off = 0;
        uint64_t runpath_new_off = 0;
        if (need_dynstr_extend) {
            cursor = align_up(cursor, 8);
            new_dynstr_rel = cursor;
            new_dynstr_sz = strtab_sz;
            if (new_rpath) {
                rpath_new_off = new_dynstr_sz;
                new_dynstr_sz += strlen(new_rpath) + 1;
            }
            if (new_runpath) {
                runpath_new_off = new_dynstr_sz;
                new_dynstr_sz += strlen(new_runpath) + 1;
            }
            cursor += new_dynstr_sz;
        }

        uint64_t seg_size = align_up(cursor, 0x1000);
        uint64_t new_sht_off = 0;
        uint64_t new_total = seg_off + seg_size;
        if (eh.e_shoff && eh.e_shnum) {
            new_sht_off = align_up(seg_off + seg_size, 8);
            new_total = new_sht_off + (uint64_t)eh.e_shnum * eh.e_shentsize;
        }

        uint8_t *nbuf = calloc(1, (size_t)new_total);
        if (!nbuf) {
            free(payload_copy); free(new_rpath); free(new_runpath); free(buf);
            return -1;
        }
        memcpy(nbuf, buf, len);

        /* Build new PHT in the new segment (place injected PT_PHDR/PT_INTERP
         * before PT_LOAD segments per ELF spec) and append the new PF_R PT_LOAD. */
        Elf64_Phdr *nph = (Elf64_Phdr *)(nbuf + seg_off);
        uint16_t dst_i = 0;
        int new_phdr_idx = phdr_idx;
        int new_interp_idx = interp_idx;
        int new_dyn_idx = dyn_idx;

        if (add_phdr_entry) {
            new_phdr_idx = (int)dst_i;
            nph[dst_i].p_type  = PT_PHDR;
            nph[dst_i].p_flags = PF_R;
            nph[dst_i].p_align = 8;
            dst_i++;
        }
        if (need_interp_inject) {
            new_interp_idx = (int)dst_i;
            nph[dst_i].p_type  = PT_INTERP;
            nph[dst_i].p_flags = PF_R;
            nph[dst_i].p_align = 1;
            dst_i++;
        }
        if (dst_i > 0) {
            if (phdr_idx >= 0) new_phdr_idx = phdr_idx + (int)dst_i;
            if (interp_idx >= 0) new_interp_idx = interp_idx + (int)dst_i;
            if (dyn_idx >= 0) new_dyn_idx = dyn_idx + (int)dst_i;
        }
        memcpy(&nph[dst_i], buf + eh.e_phoff, (size_t)eh.e_phnum * sizeof(Elf64_Phdr));
        dst_i = (uint16_t)(dst_i + eh.e_phnum);

        if (new_phdr_idx >= 0) {
            nph[new_phdr_idx].p_offset = seg_off;
            nph[new_phdr_idx].p_vaddr  = seg_vaddr;
            nph[new_phdr_idx].p_paddr  = seg_vaddr;
            nph[new_phdr_idx].p_filesz = pht_size;
            nph[new_phdr_idx].p_memsz  = pht_size;
        }

        if (need_interp_extend || need_interp_inject) {
            memcpy(nbuf + seg_off + interp_rel, chosen_interp, target_interp_sz);
            nph[new_interp_idx].p_offset = seg_off + interp_rel;
            nph[new_interp_idx].p_vaddr  = seg_vaddr + interp_rel;
            nph[new_interp_idx].p_paddr  = seg_vaddr + interp_rel;
            nph[new_interp_idx].p_filesz = target_interp_sz;
            nph[new_interp_idx].p_memsz  = target_interp_sz;
        }

        if (need_dynstr_extend) {
            uint8_t *dst = nbuf + seg_off + new_dynstr_rel;
            memcpy(dst, buf + strtab_off, (size_t)strtab_sz);
            if (new_rpath)
                memcpy(dst + rpath_new_off, new_rpath, strlen(new_rpath) + 1);
            if (new_runpath)
                memcpy(dst + runpath_new_off, new_runpath, strlen(new_runpath) + 1);

            Elf64_Dyn *ndyns = (Elf64_Dyn *)(nbuf + nph[new_dyn_idx].p_offset);
            ndyns[strtab_dyn_idx].d_val = seg_vaddr + new_dynstr_rel;
            if (strsz_dyn_idx >= 0)
                ndyns[strsz_dyn_idx].d_val = new_dynstr_sz;
            if (new_rpath)
                ndyns[rpath_dyn_idx].d_val = rpath_new_off;
            if (new_runpath)
                ndyns[runpath_dyn_idx].d_val = runpath_new_off;
        }

        /* Append read-only PT_LOAD covering new PHT + interp + dynstr */
        Elf64_Phdr *added = &nph[dst_i];
        added->p_type   = PT_LOAD;
        added->p_flags  = PF_R;
        added->p_offset = seg_off;
        added->p_vaddr  = seg_vaddr;
        added->p_paddr  = seg_vaddr;
        added->p_filesz = seg_size;
        added->p_memsz  = seg_size;
        added->p_align  = max_align;

        /* Relocate section header table & update .interp / .dynstr entries */
        if (new_sht_off) {
            memcpy(nbuf + new_sht_off, buf + eh.e_shoff,
                   (size_t)eh.e_shnum * eh.e_shentsize);
            if (need_interp_extend) {
                int sec_idx = find_section_idx(buf, len, &eh, ".interp");
                if (sec_idx >= 0) {
                    Elf64_Shdr *sh = (Elf64_Shdr *)(nbuf + new_sht_off +
                                                    (uint64_t)sec_idx * eh.e_shentsize);
                    sh->sh_offset = seg_off + interp_rel;
                    sh->sh_addr   = seg_vaddr + interp_rel;
                    sh->sh_size   = target_interp_sz;
                }
            }
            if (need_dynstr_extend) {
                int sec_idx = find_section_idx(buf, len, &eh, ".dynstr");
                if (sec_idx >= 0) {
                    Elf64_Shdr *sh = (Elf64_Shdr *)(nbuf + new_sht_off +
                                                    (uint64_t)sec_idx * eh.e_shentsize);
                    sh->sh_offset = seg_off + new_dynstr_rel;
                    sh->sh_addr   = seg_vaddr + new_dynstr_rel;
                    sh->sh_size   = new_dynstr_sz;
                }
            }
        }

        /* Update ELF header */
        Elf64_Ehdr *neh = (Elf64_Ehdr *)nbuf;
        neh->e_phoff = seg_off;
        neh->e_phnum = new_phnum;
        if (new_sht_off) neh->e_shoff = new_sht_off;

        free(buf);
        buf = nbuf;
        len = (size_t)new_total;
        full_len = len;
        modified = 1;
    }

    free(new_rpath);
    free(new_runpath);

    const uint8_t *pay_ptr = payload_copy
                                 ? payload_copy
                                 : (appimage_payload_len > 0 ? buf + appimage_payload_off : NULL);

    /* 4. Self-sign ELF (always if modified, or if missing/invalid signature) */
    int need_sign = 0;
    if (!opts || !opts->skip_sign) {
        if (modified || (opts && opts->force_sign)) {
            need_sign = 1;
        } else {
            const char *reason = NULL;
            if (!check_selfsign(buf, full_len, &reason))
                need_sign = 1;
        }
    }

    if (!modified && !need_sign) {
        free(payload_copy);
        free(buf);
        return 0;
    }

    uint8_t *final_buf = buf;
    size_t final_len = full_len;
    if (need_sign) {
        /* Only sign if ELF has section headers (required by .codesign) */
        Elf64_Ehdr feh;
        memcpy(&feh, buf, sizeof(feh));
        if (feh.e_shoff != 0 && feh.e_shnum != 0) {
            uint8_t *signed_buf = NULL;
            size_t signed_len = 0;
            int src = sign_elf_with_payload(buf, len, pay_ptr, appimage_payload_len,
                                            /*force=*/1, &signed_buf, &signed_len);
            if (src != 0) {
                fprintf(stderr, "apt-ohos: failed to self-sign %s\n", path);
                free(payload_copy);
                free(buf);
                return -1;
            }
            free(buf);
            final_buf = signed_buf;
            final_len = signed_len;
        } else if (payload_copy && appimage_payload_len > 0) {
            uint8_t *joined = malloc(len + appimage_payload_len);
            if (!joined) { free(payload_copy); free(buf); return -1; }
            memcpy(joined, buf, len);
            memcpy(joined + len, payload_copy, appimage_payload_len);
            free(buf);
            final_buf = joined;
            final_len = len + appimage_payload_len;
        }
    } else if (payload_copy && appimage_payload_len > 0) {
        uint8_t *joined = malloc(len + appimage_payload_len);
        if (!joined) { free(payload_copy); free(buf); return -1; }
        memcpy(joined, buf, len);
        memcpy(joined + len, payload_copy, appimage_payload_len);
        free(buf);
        final_buf = joined;
        final_len = len + appimage_payload_len;
    }
    free(payload_copy);

    int wrc = write_file_atomic(path, final_buf, final_len, mode);
    free(final_buf);
    if (wrc != 0) {
        fprintf(stderr, "apt-ohos: failed to write %s: %s\n", path, strerror(errno));
        return -1;
    }

    if (opts && opts->verbose)
        printf("relocated ELF: %s\n", path);
    return 1;
}

static int pread_exact(int fd, void *buf, size_t n, off_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, p + got, n - got, off + (off_t)got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

int elf_prepare_exec(const char *path, const char *root) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(Elf64_Ehdr))
        return 0;
    uint64_t fsz = (uint64_t)st.st_size;

    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;

    Elf64_Ehdr eh;
    if (pread_exact(fd, &eh, sizeof(eh), 0) != 0) { close(fd); return 0; }
    if (memcmp(eh.e_ident, "\x7f""ELF", 4) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_machine != EM_AARCH64 ||
        (eh.e_type != ET_EXEC && eh.e_type != ET_DYN)) {
        close(fd);
        return 0;
    }

    int is_appimage = (eh.e_ident[8] == 'A' && eh.e_ident[9] == 'I' && eh.e_ident[10] == 2);

    char target_interp[512], static_interp[512];
    snprintf(target_interp, sizeof(target_interp), "%s%s", root, APT_OHOS_INTERP_RELPATH);
    snprintf(static_interp, sizeof(static_interp), "%s%s", root, APT_OHOS_STATIC_INTERP_RELPATH);

    int needs_reloc = 0;
    int is_musl = 0;
    int has_interp = 0;
    int has_needed_or_soname = 0;

    if (eh.e_phoff && eh.e_phnum && eh.e_phentsize == sizeof(Elf64_Phdr) &&
        eh.e_phnum <= 64 &&
        eh.e_phoff <= fsz && (uint64_t)eh.e_phnum * sizeof(Elf64_Phdr) <= fsz - eh.e_phoff) {
        Elf64_Phdr phdrs[64];
        if (pread_exact(fd, phdrs, (size_t)eh.e_phnum * sizeof(Elf64_Phdr), (off_t)eh.e_phoff) == 0) {
            for (uint16_t i = 0; i < eh.e_phnum; i++) {
                if (phdrs[i].p_type == PT_INTERP && phdrs[i].p_filesz > 0 &&
                    phdrs[i].p_offset <= fsz && phdrs[i].p_filesz <= fsz - phdrs[i].p_offset) {
                    has_interp = 1;
                    char cur[512];
                    size_t cn = phdrs[i].p_filesz < sizeof(cur) - 1
                                    ? (size_t)phdrs[i].p_filesz : sizeof(cur) - 1;
                    if (pread_exact(fd, cur, cn, (off_t)phdrs[i].p_offset) == 0) {
                        cur[cn] = '\0';
                        if (strstr(cur, "ld-musl") != NULL) {
                            is_musl = 1;
                        } else if (strcmp(cur, target_interp) != 0 &&
                                   strcmp(cur, static_interp) != 0) {
                            needs_reloc = 1;
                        }
                    }
                } else if (phdrs[i].p_type == PT_DYNAMIC && phdrs[i].p_filesz > 0 &&
                           phdrs[i].p_filesz <= 65536 &&
                           phdrs[i].p_offset <= fsz && phdrs[i].p_filesz <= fsz - phdrs[i].p_offset) {
                    size_t dsz = (size_t)phdrs[i].p_filesz;
                    Elf64_Dyn *dyns = malloc(dsz);
                    if (dyns) {
                        if (pread_exact(fd, dyns, dsz, (off_t)phdrs[i].p_offset) == 0) {
                            size_t nd = dsz / sizeof(Elf64_Dyn);
                            for (size_t j = 0; j < nd && dyns[j].d_tag != DT_NULL; j++) {
                                if (dyns[j].d_tag == DT_NEEDED || dyns[j].d_tag == DT_SONAME) {
                                    has_needed_or_soname = 1;
                                    break;
                                }
                            }
                        }
                        free(dyns);
                    }
                }
            }
        }
    }

    if (is_musl) { close(fd); return 0; }
    if (!has_interp) {
        if (eh.e_type == ET_DYN && has_needed_or_soname) {
            close(fd);
            return 0; /* shared library */
        }
        if (eh.e_entry != 0) needs_reloc = 1;
    }

    /* Fast header-only .codesign + AppImage SHT-before-payload check (zero payload scan!) */
    if (!needs_reloc && eh.e_shoff && eh.e_shnum && eh.e_shentsize >= sizeof(Elf64_Shdr) &&
        eh.e_shstrndx < eh.e_shnum &&
        eh.e_shoff <= fsz && (uint64_t)eh.e_shnum * eh.e_shentsize <= fsz - eh.e_shoff) {
        uint64_t sht_end = eh.e_shoff + (uint64_t)eh.e_shnum * eh.e_shentsize;
        /* Broken Type 2 AppImage has SHT at EOF instead of before payload! */
        if (is_appimage && sht_end >= fsz) {
            needs_reloc = 1;
        } else {
            size_t sht_bytes = (size_t)eh.e_shnum * eh.e_shentsize;
            uint8_t *sht = malloc(sht_bytes);
            int cs_ok = 0;
            if (sht && pread_exact(fd, sht, sht_bytes, (off_t)eh.e_shoff) == 0) {
                Elf64_Shdr shstr;
                memcpy(&shstr, sht + (size_t)eh.e_shstrndx * eh.e_shentsize, sizeof(shstr));
                if (shstr.sh_size > 0 && shstr.sh_size <= 1048576 &&
                    shstr.sh_offset <= fsz && shstr.sh_size <= fsz - shstr.sh_offset) {
                    uint8_t *sbuf = malloc((size_t)shstr.sh_size);
                    if (sbuf && pread_exact(fd, sbuf, (size_t)shstr.sh_size, (off_t)shstr.sh_offset) == 0) {
                        for (uint16_t i = 0; i < eh.e_shnum; i++) {
                            Elf64_Shdr sh;
                            memcpy(&sh, sht + (size_t)i * eh.e_shentsize, sizeof(sh));
                            if (sh.sh_name + 10 <= shstr.sh_size &&
                                memcmp(sbuf + sh.sh_name, ".codesign\0", 10) == 0) {
                                /* Verify ElfSignInfo header & descriptor fileSize == fsz */
                                uint8_t hdr[24];
                                if (sh.sh_size >= 296 && sh.sh_offset <= fsz &&
                                    24 <= fsz - sh.sh_offset &&
                                    pread_exact(fd, hdr, sizeof(hdr), (off_t)sh.sh_offset) == 0 &&
                                    rd_u32_le(hdr) == 1 && rd_u32_le(hdr + 4) == 288 &&
                                    rd_u64_le(hdr + 16) == fsz) {
                                    cs_ok = 1;
                                }
                                break;
                            }
                        }
                    }
                    free(sbuf);
                }
            }
            free(sht);
            if (!cs_ok) needs_reloc = 1;
        }
    } else if (!needs_reloc) {
        needs_reloc = 1;
    }

    close(fd);

    if (is_appimage && (st.st_mode & 0111) == 0) {
        chmod(path, (st.st_mode & 07777) | 0100);
    }
    if (!needs_reloc) return 0;

    reloc_opts_t opts = {0};
    return elf_relocate_file(path, root, &opts) >= 0 ? 0 : -1;
}
