// SPDX-License-Identifier: GPL-2.0-only
// NUP v1 reader and SeedSwap installer. NUP contains decrypted ExeFS/RomFS files;
// the installer validates the TOC, verifies every payload hash, rebuilds RomFS,
// and re-hosts the game's NPDM with the selected signed donor.
#include "nup.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <zstd.h>

#include "crypto.h"
#include "hosts.h"
#include "stage.h"
#include "util.h"

#define NUP_HEADER_SIZE 0x80u
#define NUP_TOC_HEADER_SIZE 0x30u
#define NUP_PACKAGE_SIZE 0x40u
#define NUP_DIR_SIZE 0x18u
#define NUP_FILE_SIZE 0x50u
#define NUP_NO_INDEX 0xFFFFFFFFu
#define NUP_MAX_PACKAGES 64u
#define NUP_MAX_DIRS 100000u
#define NUP_MAX_FILES 500000u
#define NUP_MAX_TOC (128u * 1024u * 1024u)
#define NUP_MAX_META (4u * 1024u * 1024u)
#define NUP_MAX_PATH 1024u
#define NUP_IO_CHUNK (1024u * 1024u)
#define NUP_MAX_EXEFS (512u * 1024u * 1024u)
#ifndef SEEDSWAP_VERSION
#define SEEDSWAP_VERSION "0.12.23"
#endif

enum { NUP_BASE = 0, NUP_UPDATE = 1, NUP_ADDON = 2, NUP_ADDON_UPDATE = 3, NUP_SYSTEM = 4 };
// Keep these IDs aligned with the installed NUP reference packer (format.py).
enum { NUP_META_NPDM = 0, NUP_META_NACP = 1, NUP_META_ICON = 2, NUP_META_VERSION = 3,
       NUP_META_NAME = 4, NUP_META_PUBLISHER = 5 };

typedef struct {
    uint64_t title_id;
    uint32_t root_dir, exefs_dir, romfs_dir, version;
    uint8_t kind, flags;
    uint64_t meta_offset;
    uint32_t meta_size;
} NupPackage;

typedef struct {
    const uint8_t *name;
    uint32_t name_len, first_child, child_count;
} NupDir;

typedef struct {
    const uint8_t *name, *sha256;
    uint32_t name_len;
    uint64_t size, extent_offset, extent_size;
    uint8_t codec;
} NupFile;

typedef struct {
    VfsFile *file;
    uint64_t file_size, toc_offset, toc_size, blob_offset, blob_end;
    uint8_t *toc;
    uint32_t package_count;
    uint64_t dir_count, file_count, child_count;
    NupPackage *packages;
    NupDir *dirs;
    NupFile *files;
    const uint8_t *children, *pool;
    uint64_t pool_size;
} Nup;

typedef struct {
    uint8_t *raw;
    size_t size;
    const uint8_t *nacp, *icon;
    size_t nacp_size, icon_size;
    uint32_t supported_language_flag;
    char name[128], publisher[96], display_version[32];
    uint64_t save_size, save_journal;
} NupMeta;

typedef struct {
    char *path;
    uint32_t file_index;
    uint8_t priority;
} NupPathFile;

typedef struct {
    NupPathFile *items;
    size_t count, capacity;
} NupPathFiles;

typedef struct {
    char **items;
    size_t count, capacity;
} NupStrings;

typedef struct {
    char *path;
    char *name;
    uint32_t parent;
    uint32_t meta_offset;
    uint32_t name_len;
    uint32_t child_dir, child_file;
    uint32_t hash_sibling;
} RomfsDirBuild;

typedef struct {
    char *path;
    char *name;
    uint32_t parent;
    uint32_t meta_offset;
    uint32_t name_len;
    uint32_t hash_sibling;
    uint64_t data_rel, size;
    uint32_t file_index;
} RomfsFileBuild;

typedef struct {
    RomfsDirBuild *dirs;
    size_t dir_count;
    RomfsFileBuild *files;
    size_t file_count;
    uint8_t *dir_hash, *dir_meta, *file_hash, *file_meta;
    uint32_t dir_buckets, file_buckets;
    uint64_t dir_meta_size, file_meta_size;
    uint64_t file_data_offset, total_size;
} RomfsBuild;

static uint16_t nup_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}
static uint32_t nup_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t nup_rd64(const uint8_t *p) {
    return (uint64_t)nup_rd32(p) | (uint64_t)nup_rd32(p + 4) << 32;
}
static void nup_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void nup_wr64(uint8_t *p, uint64_t v) {
    nup_wr32(p, (uint32_t)v); nup_wr32(p + 4, (uint32_t)(v >> 32));
}
static bool nup_add_ok(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b) return false;
    *out = a + b;
    return true;
}
static uint64_t nup_align(uint64_t v, uint64_t a) {
    return (v + a - 1) & ~(a - 1);
}
static bool nup_read_exact(VfsFile *f, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return off <= INT64_MAX && vfs_read(f, (int64_t)off, buf, n, &got) == 0 && got == n;
}
static bool nup_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i]) return false;
    return true;
}
static bool nup_name_ok(const uint8_t *s, uint32_t n, bool root) {
    if (root) return n == 0;
    if (!n || n > 255 || (n == 1 && s[0] == '.') ||
        (n == 2 && s[0] == '.' && s[1] == '.')) return false;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = s[i];
        if (!c || c == '/' || c == '\\' || c < 0x20 || c == 0x7f) return false;
    }
    return true;
}
static void nup_close(Nup *n) {
    if (!n) return;
    if (n->file) vfs_close(n->file);
    free(n->toc);
    free(n->packages);
    free(n->dirs);
    free(n->files);
    memset(n, 0, sizeof(*n));
}

static int nup_extent_cmp(const void *a, const void *b) {
    const uint64_t *x = a, *y = b;
    if (x[0] < y[0]) return -1;
    if (x[0] > y[0]) return 1;
    if (x[1] < y[1]) return -1;
    if (x[1] > y[1]) return 1;
    return 0;
}

static uint32_t nup_find_child(const Nup *n, uint32_t parent, const char *name, size_t name_len);

static bool nup_parse_toc(Nup *n, char *err, size_t errn) {
    const uint8_t *t = n->toc;
    if (n->toc_size < NUP_TOC_HEADER_SIZE || memcmp(t, "TOC\x01", 4)) {
        snprintf(err, errn, "NUP TOC header is missing or invalid.");
        return false;
    }
    uint32_t package_count = nup_rd32(t + 4);
    uint64_t dirs = nup_rd64(t + 8), files = nup_rd64(t + 16);
    uint64_t pool_off = nup_rd64(t + 24), pool_size = nup_rd64(t + 32);
    if (package_count != n->package_count || !package_count || package_count > NUP_MAX_PACKAGES ||
        !dirs || dirs > NUP_MAX_DIRS || files > NUP_MAX_FILES || !files || nup_rd64(t + 40) != 0) {
        snprintf(err, errn, "NUP TOC counts or reserved field are invalid.");
        return false;
    }
    uint64_t pos = NUP_TOC_HEADER_SIZE;
    if (!nup_add_ok(pos, (uint64_t)package_count * NUP_PACKAGE_SIZE, &pos) ||
        !nup_add_ok(pos, dirs * NUP_DIR_SIZE, &pos) ||
        !nup_add_ok(pos, files * NUP_FILE_SIZE, &pos) ||
        pool_off < pos || pool_off > n->toc_size || pool_size > n->toc_size - pool_off ||
        pool_off + pool_size > n->toc_size || (pool_off - pos) % 4 || (pool_off & 3)) {
        snprintf(err, errn, "NUP TOC arrays or string pool exceed the TOC bounds.");
        return false;
    }
    uint64_t children = (pool_off - pos) / 4;
    n->dir_count = dirs;
    n->file_count = files;
    n->child_count = children;
    n->pool = t + pool_off;
    n->pool_size = pool_size;

    n->packages = calloc(package_count, sizeof(*n->packages));
    n->dirs = calloc((size_t)dirs, sizeof(*n->dirs));
    n->files = calloc((size_t)files, sizeof(*n->files));
    if (!n->packages || !n->dirs || !n->files) {
        snprintf(err, errn, "Not enough memory to read the NUP table of contents.");
        return false;
    }

    pos = NUP_TOC_HEADER_SIZE;
    for (uint32_t i = 0; i < package_count; i++, pos += NUP_PACKAGE_SIZE) {
        const uint8_t *p = t + pos;
        NupPackage *q = &n->packages[i];
        q->title_id = nup_rd64(p);
        q->root_dir = nup_rd32(p + 8);
        q->exefs_dir = nup_rd32(p + 12);
        q->romfs_dir = nup_rd32(p + 16);
        q->version = nup_rd32(p + 20);
        q->kind = p[24];
        q->flags = p[25];
        q->meta_offset = nup_rd64(p + 32);
        q->meta_size = nup_rd32(p + 40);
        if (!q->title_id || q->kind > NUP_SYSTEM || (q->flags & ~1u) ||
            (q->flags && q->kind != NUP_UPDATE) || nup_rd16(p + 26) || nup_rd32(p + 28) || !nup_zero(p + 44, 20) ||
            q->root_dir >= dirs ||
            (q->exefs_dir != NUP_NO_INDEX && q->exefs_dir >= dirs) ||
            (q->romfs_dir != NUP_NO_INDEX && q->romfs_dir >= dirs) ||
            ((q->meta_offset == 0) != (q->meta_size == 0))) {
            snprintf(err, errn, "NUP package record %u is invalid.", i);
            return false;
        }
    }

    for (uint64_t i = 0; i < dirs; i++, pos += NUP_DIR_SIZE) {
        const uint8_t *p = t + pos;
        uint32_t no = nup_rd32(p), nl = nup_rd32(p + 4);
        uint32_t first = nup_rd32(p + 8), count = nup_rd32(p + 12);
        bool is_package_root = false;
        for (uint32_t k = 0; k < package_count; k++)
            if (n->packages[k].root_dir == i) { is_package_root = true; break; }
        if (no > pool_size || nl > pool_size - no || !nup_name_ok(n->pool + no, nl, is_package_root) ||
            (uint64_t)first + count > children || nup_rd64(p + 16) != 0) {
            snprintf(err, errn, "NUP directory record %llu is invalid.", (unsigned long long)i);
            return false;
        }
        n->dirs[i] = (NupDir){.name = n->pool + no, .name_len = nl, .first_child = first, .child_count = count};
    }

    for (uint64_t i = 0; i < files; i++, pos += NUP_FILE_SIZE) {
        const uint8_t *p = t + pos;
        uint32_t no = nup_rd32(p), nl = nup_rd32(p + 4);
        NupFile *f = &n->files[i];
        f->size = nup_rd64(p + 8);
        f->extent_offset = nup_rd64(p + 16);
        f->extent_size = nup_rd64(p + 24);
        f->sha256 = p + 32;
        f->codec = p[64];
        f->name = n->pool + (no <= pool_size ? no : 0);
        f->name_len = nl;
        if (no > pool_size || nl > pool_size - no || !nup_name_ok(n->pool + no, nl, false) ||
            f->codec > 1 || p[65] != 0 || nup_rd16(p + 66) != 0 || !nup_zero(p + 68, 12) ||
            (f->size == 0 && (f->extent_offset || f->extent_size || f->codec)) ||
            (f->size != 0 && !f->extent_size) ||
            (f->codec == 0 && f->size != f->extent_size)) {
            snprintf(err, errn, "NUP file record %llu is invalid.", (unsigned long long)i);
            return false;
        }
    }

    n->children = t + pos;
    uint8_t *slot_seen = children ? calloc((size_t)children, 1) : NULL;
    if (children && !slot_seen) {
        snprintf(err, errn, "Not enough memory to validate NUP directory children.");
        return false;
    }
    for (uint64_t i = 0; i < dirs; i++) {
        const NupDir *d = &n->dirs[i];
        for (uint32_t k = 0; k < d->child_count; k++) {
            uint64_t slot = (uint64_t)d->first_child + k;
            if (slot >= children || slot_seen[slot]) {
                free(slot_seen);
                snprintf(err, errn, "NUP directory child ranges overlap or exceed the TOC.");
                return false;
            }
            slot_seen[slot] = 1;
            uint32_t child = nup_rd32(n->children + slot * 4);
            if (child >= dirs + files) {
                free(slot_seen);
                snprintf(err, errn, "NUP directory references an invalid child node.");
                return false;
            }
        }
    }
    for (uint64_t i = 0; i < children; i++) {
        if (!slot_seen[i]) {
            free(slot_seen);
            snprintf(err, errn, "NUP child array contains an unreferenced slot.");
            return false;
        }
    }
    free(slot_seen);

    n->blob_end = n->file_size;
    uint64_t meta_ranges[NUP_MAX_PACKAGES][2];
    int meta_count = 0;
    for (uint32_t i = 0; i < package_count; i++) {
        const NupPackage *p = &n->packages[i];
        if (!p->meta_size) continue;
        uint64_t end;
        if (p->meta_offset < n->blob_offset ||
            !nup_add_ok(p->meta_offset, p->meta_size, &end) || end > n->file_size) {
            snprintf(err, errn, "NUP package %u metadata block is outside the file.", i);
            return false;
        }
        meta_ranges[meta_count][0] = p->meta_offset;
        meta_ranges[meta_count][1] = end;
        if (p->meta_offset < n->blob_end) n->blob_end = p->meta_offset;
        meta_count++;
    }
    for (int i = 0; i < meta_count; i++)
        for (int j = i + 1; j < meta_count; j++)
            if (meta_ranges[i][0] < meta_ranges[j][1] && meta_ranges[j][0] < meta_ranges[i][1]) {
                snprintf(err, errn, "NUP package metadata blocks overlap.");
                return false;
            }

    uint64_t (*ranges)[2] = files ? calloc((size_t)files, sizeof(*ranges)) : NULL;
    if (files && !ranges) {
        snprintf(err, errn, "Not enough memory to validate NUP file extents.");
        return false;
    }
    size_t range_count = 0;
    for (uint64_t i = 0; i < files; i++) {
        const NupFile *f = &n->files[i];
        if (!f->size) continue;
        uint64_t end;
        if (f->extent_offset < n->blob_offset || (f->extent_offset & 15) ||
            !nup_add_ok(f->extent_offset, f->extent_size, &end) || end > n->blob_end) {
            free(ranges);
            snprintf(err, errn, "NUP file %llu extent is outside the data region.", (unsigned long long)i);
            return false;
        }
        ranges[range_count][0] = f->extent_offset;
        ranges[range_count][1] = end;
        range_count++;
    }
    qsort(ranges, range_count, sizeof(*ranges), nup_extent_cmp);
    for (size_t i = 1; i < range_count; i++) {
        if (ranges[i][0] < ranges[i - 1][1] &&
            !(ranges[i][0] == ranges[i - 1][0] && ranges[i][1] == ranges[i - 1][1])) {
            free(ranges);
            snprintf(err, errn, "NUP file extents overlap inconsistently.");
            return false;
        }
    }
    free(ranges);

    for (uint32_t i = 0; i < package_count; i++) {
        const NupPackage *p = &n->packages[i];
        if (p->exefs_dir != NUP_NO_INDEX &&
            (n->dirs[p->exefs_dir].name_len != 5 ||
             memcmp(n->dirs[p->exefs_dir].name, "exefs", 5) ||
             nup_find_child(n, p->root_dir, "exefs", 5) != p->exefs_dir)) {
            snprintf(err, errn, "NUP package %u has an invalid ExeFS directory reference.", i);
            return false;
        }
        if (p->romfs_dir != NUP_NO_INDEX &&
            (n->dirs[p->romfs_dir].name_len != 5 ||
             memcmp(n->dirs[p->romfs_dir].name, "romfs", 5) ||
             nup_find_child(n, p->root_dir, "romfs", 5) != p->romfs_dir)) {
            snprintf(err, errn, "NUP package %u has an invalid RomFS directory reference.", i);
            return false;
        }
    }
    return true;
}

static uint32_t nup_find_child(const Nup *n, uint32_t parent, const char *name, size_t name_len) {
    if (parent >= n->dir_count) return NUP_NO_INDEX;
    const NupDir *d = &n->dirs[parent];
    for (uint32_t i = 0; i < d->child_count; i++) {
        uint32_t id = nup_rd32(n->children + ((uint64_t)d->first_child + i) * 4);
        if (id < n->dir_count) {
            const NupDir *x = &n->dirs[id];
            if (x->name_len == name_len && !memcmp(x->name, name, name_len)) return id;
        }
    }
    return NUP_NO_INDEX;
}

static bool nup_open(Nup *n, const char *path, char *err, size_t errn) {
    memset(n, 0, sizeof(*n));
    n->file = vfs_open(VFS_SD, path, false);
    if (!n->file) {
        snprintf(err, errn, "Cannot open NUP: %s", vfs_last_error());
        return false;
    }
    int64_t sz = vfs_size(n->file);
    if (sz < NUP_HEADER_SIZE) {
        snprintf(err, errn, "NUP file is shorter than its superblock.");
        nup_close(n);
        return false;
    }
    n->file_size = (uint64_t)sz;
    uint8_t h[NUP_HEADER_SIZE];
    if (!nup_read_exact(n->file, 0, h, sizeof(h))) {
        snprintf(err, errn, "Cannot read the NUP superblock.");
        nup_close(n);
        return false;
    }
    if (memcmp(h, "NUP\x01", 4) || nup_rd16(h + 4) < NUP_HEADER_SIZE ||
        nup_rd16(h + 6) == 0 || !nup_zero(h + 96, 32)) {
        snprintf(err, errn, "Unsupported or malformed NUP superblock.");
        nup_close(n);
        return false;
    }
    uint16_t header_size = nup_rd16(h + 4);
    uint64_t toc_off = nup_rd64(h + 8), toc_size = nup_rd64(h + 16);
    uint64_t blob_off = nup_rd64(h + 56), file_size = nup_rd64(h + 64);
    uint32_t packages = nup_rd32(h + 72), flags = nup_rd32(h + 76);
    uint64_t toc_end;
    if (header_size > 0x1000 || toc_off != header_size || !toc_size || toc_size > NUP_MAX_TOC ||
        !nup_add_ok(toc_off, toc_size, &toc_end) || toc_end > n->file_size ||
        blob_off < toc_end || blob_off > n->file_size || (blob_off & 15) || file_size != n->file_size ||
        !packages || packages > NUP_MAX_PACKAGES || flags != 0) {
        snprintf(err, errn, "NUP superblock offsets, sizes or flags are invalid.");
        nup_close(n);
        return false;
    }
    n->toc_offset = toc_off;
    n->toc_size = toc_size;
    n->blob_offset = blob_off;
    n->package_count = packages;
    n->toc = malloc((size_t)toc_size);
    if (!n->toc || !nup_read_exact(n->file, toc_off, n->toc, (size_t)toc_size)) {
        snprintf(err, errn, "Cannot read the NUP table of contents.");
        nup_close(n);
        return false;
    }
    uint8_t digest[32];
    fsha256(n->toc, (size_t)toc_size, digest);
    if (memcmp(digest, h + 24, 32)) {
        snprintf(err, errn, "NUP TOC SHA-256 does not match the superblock.");
        nup_close(n);
        return false;
    }
    if (!nup_parse_toc(n, err, errn)) {
        nup_close(n);
        return false;
    }

    // The UUID is SHA-256(title_id || version || kind for each package), truncated to 16 bytes.
    FastSha256 uuid_hash;
    uint8_t uuid[32], identity[13];
    fsha256_init(&uuid_hash);
    for (uint32_t i = 0; i < n->package_count; i++) {
        nup_wr64(identity, n->packages[i].title_id);
        nup_wr32(identity + 8, n->packages[i].version);
        identity[12] = n->packages[i].kind;
        fsha256_update(&uuid_hash, identity, sizeof(identity));
    }
    fsha256_final(&uuid_hash, uuid);
    if (memcmp(uuid, h + 80, 16)) {
        snprintf(err, errn, "NUP package identity UUID is invalid.");
        nup_close(n);
        return false;
    }
    return true;
}

static bool nup_select_packages(const Nup *n, int *base_out, int *update_out,
                                int *addon_count, char *err, size_t errn) {
    int base = -1, update = -1, addons = 0;
    for (uint32_t i = 0; i < n->package_count; i++) {
        const NupPackage *p = &n->packages[i];
        if (p->kind == NUP_BASE) {
            if (base >= 0) {
                snprintf(err, errn, "This NUP contains more than one base game package.");
                return false;
            }
            base = (int)i;
        } else if (p->kind == NUP_ADDON || p->kind == NUP_ADDON_UPDATE) {
            addons++;
        }
    }
    uint64_t expected_id = base >= 0 ? n->packages[base].title_id : 0;
    for (uint32_t i = 0; i < n->package_count; i++) {
        const NupPackage *p = &n->packages[i];
        if (p->kind != NUP_UPDATE) continue;
        bool standalone = (p->flags & 1u) != 0;
        if ((base >= 0 && standalone) || (base < 0 && !standalone)) {
            snprintf(err, errn, "NUP update package standalone flags do not match the presence of a base package.");
            return false;
        }
        if (expected_id && p->title_id != expected_id) {
            snprintf(err, errn, "This NUP contains an update for a different title ID.");
            return false;
        }
        if (!expected_id) expected_id = p->title_id;
        else if (p->title_id != expected_id) {
            snprintf(err, errn, "This NUP contains updates for more than one title ID.");
            return false;
        }
        if (update < 0 || p->version > n->packages[update].version) update = (int)i;
    }
    if (base < 0 && update < 0) {
        snprintf(err, errn, "This NUP has no base game or standalone update package.");
        return false;
    }
    *base_out = base;
    *update_out = update;
    *addon_count = addons;
    return true;
}

static void nup_copy_text(char *out, size_t outn, const uint8_t *src, size_t n) {
    if (!outn) return;
    size_t k = n < outn - 1 ? n : outn - 1;
    for (size_t i = 0; i < k; i++) {
        uint8_t c = src[i];
        out[i] = (c >= 0x20 || c >= 0x80) && c != 0x7f ? (char)c : ' ';
    }
    out[k] = 0;
    while (k && (out[k - 1] == ' ' || out[k - 1] == '\r' || out[k - 1] == '\n')) out[--k] = 0;
}

static bool nup_meta_load(Nup *n, int package_index, NupMeta *m, char *err, size_t errn) {
    memset(m, 0, sizeof(*m));
    if (package_index < 0 || (uint32_t)package_index >= n->package_count) return true;
    const NupPackage *p = &n->packages[package_index];
    if (!p->meta_size) return true;
    if (p->meta_size > NUP_MAX_META) {
        snprintf(err, errn, "NUP metadata block is unexpectedly large.");
        return false;
    }
    m->raw = malloc(p->meta_size);
    if (!m->raw || !nup_read_exact(n->file, p->meta_offset, m->raw, p->meta_size)) {
        snprintf(err, errn, "Cannot read the NUP metadata block.");
        free(m->raw);
        memset(m, 0, sizeof(*m));
        return false;
    }
    m->size = p->meta_size;
    size_t at = 0;
    while (at < m->size) {
        if (m->size - at < 8) {
            snprintf(err, errn, "NUP metadata TLV header is truncated.");
            free(m->raw);
            memset(m, 0, sizeof(*m));
            return false;
        }
        uint16_t type = nup_rd16(m->raw + at);
        uint16_t reserved = nup_rd16(m->raw + at + 2);
        uint32_t len = nup_rd32(m->raw + at + 4);
        at += 8;
        if (reserved || len > m->size - at) {
            snprintf(err, errn, "NUP metadata TLV has an invalid length or reserved field.");
            free(m->raw);
            memset(m, 0, sizeof(*m));
            return false;
        }
        const uint8_t *value = m->raw + at;
        switch (type) {
        case NUP_META_NACP:
            if (len >= 0x4000) { m->nacp = value; m->nacp_size = len; }
            break;
        case NUP_META_ICON:
            if (len && len <= 2 * 1024 * 1024) { m->icon = value; m->icon_size = len; }
            break;
        case NUP_META_VERSION:
            nup_copy_text(m->display_version, sizeof(m->display_version), value, len);
            break;
        case NUP_META_NAME:
            nup_copy_text(m->name, sizeof(m->name), value, len);
            break;
        case NUP_META_PUBLISHER:
            nup_copy_text(m->publisher, sizeof(m->publisher), value, len);
            break;
        default:
            break;
        }
        at += len;
    }
    if (m->nacp) {
        const uint8_t *nacp = m->nacp;
        if (m->nacp_size >= 0x3030) m->supported_language_flag = nup_rd32(nacp + 0x302c);
        int lang = -1;
        for (int i = 0; i < 16; i++)
            if (nacp[i * 0x300] && (lang < 0 || i == 0)) lang = i;
        if (lang >= 0) {
            if (!m->name[0]) nup_copy_text(m->name, sizeof(m->name), nacp + lang * 0x300, 0x200);
            if (!m->publisher[0]) nup_copy_text(m->publisher, sizeof(m->publisher), nacp + lang * 0x300 + 0x200, 0x100);
        }
        if (!m->display_version[0])
            nup_copy_text(m->display_version, sizeof(m->display_version), nacp + 0x3060, 0x10);
        m->save_size = nup_rd64(nacp + 0x3080);
        m->save_journal = nup_rd64(nacp + 0x3088);
    }
    return true;
}

static void nup_meta_free(NupMeta *m) {
    free(m->raw);
    memset(m, 0, sizeof(*m));
}

static void nup_version_text(uint32_t version, char *out, size_t outn) {
    unsigned major = version >> 16;
    unsigned minor = (version >> 8) & 0xff;
    unsigned micro = version & 0xff;
    snprintf(out, outn, "v%u.%u.%u", major, minor, micro);
}

bool nup_inspect(const char *path, NupSummary *out, char *err, size_t errn) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    Nup n;
    if (!nup_open(&n, path, err, errn)) return false;
    int base = -1, update = -1, addons = 0;
    bool ok = nup_select_packages(&n, &base, &update, &addons, err, errn);
    if (ok) {
        int meta_pkg = base >= 0 ? base : update;
        NupMeta m;
        ok = nup_meta_load(&n, meta_pkg, &m, err, errn);
        if (ok) {
            out->has_base = base >= 0;
            out->has_update = update >= 0;
            out->package_count = (int)n.package_count;
            out->addon_count = addons;
            const NupPackage *selected = update >= 0 ? &n.packages[update] : &n.packages[base];
            const NupPackage *base_pkg = base >= 0 ? &n.packages[base] : selected;
            out->update_count = 0;
            for (uint32_t i = 0; i < n.package_count; i++)
                if (n.packages[i].kind == NUP_UPDATE && n.packages[i].title_id == base_pkg->title_id)
                    out->update_count++;
            out->title_id = base_pkg->title_id;
            out->version_code = selected->version;
            out->base_version_code = base_pkg->version;
            snprintf(out->name, sizeof(out->name), "%s", m.name);
            snprintf(out->publisher, sizeof(out->publisher), "%s", m.publisher);
            if (m.display_version[0]) snprintf(out->display_version, sizeof(out->display_version), "%s", m.display_version);
            else nup_version_text(selected->version, out->display_version, sizeof(out->display_version));
            nup_meta_free(&m);
        }
    }
    nup_close(&n);
    return ok;
}

static void nup_paths_free(NupPathFiles *v) {
    if (!v) return;
    for (size_t i = 0; i < v->count; i++) free(v->items[i].path);
    free(v->items);
    memset(v, 0, sizeof(*v));
}
static bool nup_paths_add(NupPathFiles *v, const char *path, uint32_t file_index, uint8_t priority) {
    if (v->count == v->capacity) {
        size_t cap = v->capacity ? v->capacity * 2 : 64;
        if (cap > NUP_MAX_FILES * 2u) return false;
        NupPathFile *p = realloc(v->items, cap * sizeof(*p));
        if (!p) return false;
        v->items = p;
        v->capacity = cap;
    }
    char *copy = strdup(path);
    if (!copy) return false;
    v->items[v->count++] = (NupPathFile){.path = copy, .file_index = file_index, .priority = priority};
    return true;
}
static int nup_path_cmp(const void *a, const void *b) {
    const NupPathFile *x = a, *y = b;
    int c = strcmp(x->path, y->path);
    if (c) return c;
    return (int)x->priority - (int)y->priority;
}
static bool nup_paths_merge(NupPathFiles *base, NupPathFiles *update, NupPathFiles *out) {
    size_t total = base->count + update->count;
    if (total > NUP_MAX_FILES * 2u) return false;
    NupPathFile *all = calloc(total ? total : 1, sizeof(*all));
    if (!all) return false;
    size_t at = 0;
    for (size_t i = 0; i < base->count; i++) all[at++] = base->items[i];
    for (size_t i = 0; i < update->count; i++) all[at++] = update->items[i];
    qsort(all, total, sizeof(*all), nup_path_cmp);
    bool ok = true;
    for (size_t i = 0; i < total;) {
        size_t j = i + 1;
        while (j < total && !strcmp(all[i].path, all[j].path)) j++;
        for (size_t k = i + 1; k < j; k++) {
            if (all[k].priority == all[k - 1].priority) { ok = false; break; }
        }
        if (!ok) break;
        NupPathFile *chosen = &all[j - 1];
        if (!nup_paths_add(out, chosen->path, chosen->file_index, chosen->priority)) {
            ok = false;
            break;
        }
        i = j;
    }
    for (size_t i = 0; i < total; i++) free(all[i].path);
    free(all);
    free(base->items); memset(base, 0, sizeof(*base));
    free(update->items); memset(update, 0, sizeof(*update));
    if (!ok) nup_paths_free(out);
    return ok;
}

static bool nup_collect_dir(Nup *n, uint32_t dir, const char *prefix, bool direct_only,
                            uint8_t priority, NupPathFiles *out, int depth, char *err, size_t errn) {
    if (dir >= n->dir_count || depth > 128) {
        snprintf(err, errn, "NUP directory tree is invalid or too deep.");
        return false;
    }
    const NupDir *d = &n->dirs[dir];
    for (uint32_t i = 0; i < d->child_count; i++) {
        uint32_t child = nup_rd32(n->children + ((uint64_t)d->first_child + i) * 4);
        bool is_dir = child < n->dir_count;
        const uint8_t *name;
        uint32_t name_len;
        char path[NUP_MAX_PATH];
        if (is_dir) {
            const NupDir *sub = &n->dirs[child];
            name = sub->name; name_len = sub->name_len;
        } else {
            uint32_t fi = child - (uint32_t)n->dir_count;
            if (fi >= n->file_count) {
                snprintf(err, errn, "NUP directory contains an invalid file index.");
                return false;
            }
            const NupFile *f = &n->files[fi];
            name = f->name; name_len = f->name_len;
        }
        size_t prefix_len = strlen(prefix);
        if (prefix_len + (prefix_len ? 1 : 0) + name_len >= sizeof(path)) {
            snprintf(err, errn, "A NUP path is too long for SeedSwap.");
            return false;
        }
        size_t p = 0;
        if (prefix_len) {
            memcpy(path, prefix, prefix_len);
            p = prefix_len;
            path[p++] = '/';
        }
        memcpy(path + p, name, name_len);
        path[p + name_len] = 0;
        if (is_dir) {
            if (direct_only) {
                snprintf(err, errn, "ExeFS in this NUP contains a subdirectory; it cannot be installed as an ExeFS image.");
                return false;
            }
            if (!nup_collect_dir(n, child, path, false, priority, out, depth + 1, err, errn)) return false;
        } else if (!nup_paths_add(out, path, child - (uint32_t)n->dir_count, priority)) {
            snprintf(err, errn, "Not enough memory to list NUP files.");
            return false;
        }
    }
    return true;
}

static bool nup_decode_file(Nup *n, uint32_t file_index, uint8_t *memory, VfsFile *out,
                            uint64_t out_off, ProgressFn cb, char *err, size_t errn) {
    if (file_index >= n->file_count) {
        snprintf(err, errn, "NUP file index is invalid.");
        return false;
    }
    const NupFile *f = &n->files[file_index];
    if (memory && (f->size > SIZE_MAX)) {
        snprintf(err, errn, "NUP file is too large to stage in memory.");
        return false;
    }
    if (out && (out_off > INT64_MAX || f->size > (uint64_t)INT64_MAX - out_off)) {
        snprintf(err, errn, "NUP output offset exceeds the filesystem limit.");
        return false;
    }
    FastSha256 sha;
    fsha256_init(&sha);
    uint8_t *inbuf = malloc(NUP_IO_CHUNK);
    uint8_t *outbuf = f->codec == 1 ? malloc(NUP_IO_CHUNK) : NULL;
    ZSTD_DStream *ds = f->codec == 1 ? ZSTD_createDStream() : NULL;
    if (!inbuf || (f->codec == 1 && (!outbuf || !ds))) {
        free(inbuf); free(outbuf); if (ds) ZSTD_freeDStream(ds);
        snprintf(err, errn, "Not enough memory to decompress a NUP file.");
        return false;
    }
    if (ds) {
        size_t zr = ZSTD_initDStream(ds);
        if (ZSTD_isError(zr)) {
            free(inbuf); free(outbuf); ZSTD_freeDStream(ds);
            snprintf(err, errn, "Cannot initialize the NUP Zstandard decoder.");
            return false;
        }
    }

    uint64_t in_done = 0, out_done = 0;
    bool frame_done = f->codec == 0;
    bool ok = true;
    while (in_done < f->extent_size && ok) {
        size_t take = (size_t)((f->extent_size - in_done) > NUP_IO_CHUNK ? NUP_IO_CHUNK : (f->extent_size - in_done));
        if (!nup_read_exact(n->file, f->extent_offset + in_done, inbuf, take)) {
            snprintf(err, errn, "Cannot read a NUP file extent.");
            ok = false;
            break;
        }
        in_done += take;
        if (f->codec == 0) {
            if (take > f->size - out_done) {
                snprintf(err, errn, "Raw NUP extent is larger than its declared file.");
                ok = false;
                break;
            }
            fsha256_update(&sha, inbuf, take);
            if (memory) memcpy(memory + out_done, inbuf, take);
            if (out && vfs_write(out, (int64_t)(out_off + out_done), inbuf, take) != 0) {
                snprintf(err, errn, "Cannot write a RomFS file: %s", vfs_last_error());
                ok = false;
                break;
            }
            out_done += take;
        } else {
            ZSTD_inBuffer input = {inbuf, take, 0};
            while (input.pos < input.size && ok) {
                ZSTD_outBuffer output = {outbuf, NUP_IO_CHUNK, 0};
                size_t before = input.pos;
                size_t zr = ZSTD_decompressStream(ds, &output, &input);
                if (ZSTD_isError(zr)) {
                    snprintf(err, errn, "NUP Zstandard stream is invalid: %s", ZSTD_getErrorName(zr));
                    ok = false;
                    break;
                }
                if (output.pos > f->size - out_done) {
                    snprintf(err, errn, "NUP decompressed data exceeds its declared file size.");
                    ok = false;
                    break;
                }
                if (output.pos) {
                    fsha256_update(&sha, outbuf, output.pos);
                    if (memory) memcpy(memory + out_done, outbuf, output.pos);
                    if (out && vfs_write(out, (int64_t)(out_off + out_done), outbuf, output.pos) != 0) {
                        snprintf(err, errn, "Cannot write a RomFS file: %s", vfs_last_error());
                        ok = false;
                        break;
                    }
                    out_done += output.pos;
                }
                if (zr == 0) {
                    frame_done = true;
                    if (input.pos != input.size || in_done != f->extent_size) {
                        snprintf(err, errn, "NUP Zstandard extent contains trailing data after its frame.");
                        ok = false;
                    }
                    break;
                }
                if (before == input.pos && output.pos == 0) {
                    snprintf(err, errn, "NUP Zstandard decoder made no progress.");
                    ok = false;
                    break;
                }
            }
            if (frame_done && in_done < f->extent_size) {
                snprintf(err, errn, "NUP Zstandard extent contains more than one frame.");
                ok = false;
            }
        }
        if (cb && ok) {
            float frac = f->extent_size ? (float)((double)in_done / (double)f->extent_size) : 1.0f;
            if (!cb(frac, "Reading NUP content")) {
                snprintf(err, errn, "NUP installation was cancelled.");
                ok = false;
            }
        }
        if (frame_done && f->codec == 1) break;
    }
    if (ok && f->codec == 1 && !frame_done) {
        snprintf(err, errn, "NUP Zstandard stream ended before its frame was complete.");
        ok = false;
    }
    if (ok && (in_done != f->extent_size || out_done != f->size)) {
        snprintf(err, errn, "NUP file size does not match its decoded extent.");
        ok = false;
    }
    uint8_t digest[32];
    fsha256_final(&sha, digest);
    if (ok && memcmp(digest, f->sha256, 32)) {
        snprintf(err, errn, "NUP file SHA-256 verification failed.");
        ok = false;
    }
    free(inbuf);
    free(outbuf);
    if (ds) ZSTD_freeDStream(ds);
    return ok;
}

static bool nup_read_file_alloc(Nup *n, uint32_t file_index, uint8_t **out, size_t *size,
                                char *err, size_t errn) {
    *out = NULL;
    *size = 0;
    if (file_index >= n->file_count || n->files[file_index].size > SIZE_MAX ||
        n->files[file_index].size > NUP_MAX_EXEFS) {
        snprintf(err, errn, "NUP ExeFS file is too large to stage.");
        return false;
    }
    size_t nbytes = (size_t)n->files[file_index].size;
    uint8_t *buf = malloc(nbytes ? nbytes : 1);
    if (!buf) {
        snprintf(err, errn, "Not enough memory to stage a NUP ExeFS file.");
        return false;
    }
    if (!nup_decode_file(n, file_index, buf, NULL, 0, NULL, err, errn)) {
        free(buf);
        return false;
    }
    *out = buf;
    *size = nbytes;
    return true;
}

static void nup_strings_free(NupStrings *v) {
    if (!v) return;
    for (size_t i = 0; i < v->count; i++) free(v->items[i]);
    free(v->items);
    memset(v, 0, sizeof(*v));
}
static bool nup_strings_add_n(NupStrings *v, const char *s, size_t n) {
    if (v->count == v->capacity) {
        size_t cap = v->capacity ? v->capacity * 2 : 64;
        if (cap > NUP_MAX_FILES * 2u) return false;
        char **p = realloc(v->items, cap * sizeof(*p));
        if (!p) return false;
        v->items = p;
        v->capacity = cap;
    }
    char *copy = malloc(n + 1);
    if (!copy) return false;
    memcpy(copy, s, n);
    copy[n] = 0;
    v->items[v->count++] = copy;
    return true;
}
static int nup_string_cmp(const void *a, const void *b) {
    const char *const *x = a, *const *y = b;
    return strcmp(*x, *y);
}
static void nup_strings_unique(NupStrings *v) {
    qsort(v->items, v->count, sizeof(*v->items), nup_string_cmp);
    size_t w = 0;
    for (size_t i = 0; i < v->count; i++) {
        if (w && !strcmp(v->items[w - 1], v->items[i])) {
            free(v->items[i]);
            continue;
        }
        v->items[w++] = v->items[i];
    }
    v->count = w;
}
static int64_t nup_string_find(const NupStrings *v, const char *s) {
    size_t lo = 0, hi = v->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(v->items[mid], s);
        if (!c) return (int64_t)mid;
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return -1;
}
static const char *nup_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}
static bool nup_parent_copy(const char *path, char *out, size_t outn) {
    const char *slash = strrchr(path, '/');
    size_t n = slash ? (size_t)(slash - path) : 0;
    if (n >= outn) return false;
    memcpy(out, path, n);
    out[n] = 0;
    return true;
}
static uint64_t nup_align4(uint64_t v) { return (v + 3) & ~3ULL; }
static uint32_t nup_next_buckets(uint64_t count) {
    uint64_t want = count < 128 ? 256 : count * 2;
    uint32_t v = 256;
    while ((uint64_t)v < want && v < (1u << 24)) v <<= 1;
    return v;
}
static uint32_t romfs_name_hash(uint32_t parent, const char *name, size_t n) {
    uint32_t v = parent ^ 123456789u;
    for (size_t i = 0; i < n; i++) {
        v = v >> 5 | v << 27;
        v ^= (uint8_t)name[i];
    }
    return v;
}
static void romfs_build_free(RomfsBuild *b) {
    if (!b) return;
    for (size_t i = 0; i < b->dir_count; i++) {
        free(b->dirs[i].path);
        free(b->dirs[i].name);
    }
    for (size_t i = 0; i < b->file_count; i++) {
        free(b->files[i].path);
        free(b->files[i].name);
    }
    free(b->dirs); free(b->files);
    free(b->dir_hash); free(b->dir_meta); free(b->file_hash); free(b->file_meta);
    memset(b, 0, sizeof(*b));
}

static bool romfs_build_prepare(Nup *n, const NupPathFiles *paths, RomfsBuild *b, char *err, size_t errn) {
    memset(b, 0, sizeof(*b));
    if (!paths->count) {
        snprintf(err, errn, "The NUP package has no RomFS files.");
        return false;
    }
    NupStrings dirs = {0};
    if (!nup_strings_add_n(&dirs, "", 0)) goto memory_error;
    for (size_t i = 0; i < paths->count; i++) {
        const char *p = paths->items[i].path;
        if (!p[0] || p[0] == '/' || strlen(p) >= NUP_MAX_PATH) {
            snprintf(err, errn, "A NUP RomFS path is invalid.");
            nup_strings_free(&dirs);
            return false;
        }
        for (const char *s = p; (s = strchr(s, '/')) != NULL; s++) {
            size_t len = (size_t)(s - p);
            if (!len || !nup_strings_add_n(&dirs, p, len)) goto memory_error;
        }
    }
    nup_strings_unique(&dirs);
    if (!dirs.count || dirs.count > NUP_MAX_DIRS) {
        snprintf(err, errn, "The NUP RomFS directory count is invalid.");
        nup_strings_free(&dirs);
        return false;
    }
    b->dir_count = dirs.count;
    b->file_count = paths->count;
    b->dirs = calloc(b->dir_count, sizeof(*b->dirs));
    b->files = calloc(b->file_count, sizeof(*b->files));
    if (!b->dirs || !b->files) goto memory_error;

    for (size_t i = 0; i < b->dir_count; i++) {
        const char *path = dirs.items[i];
        const char *name = nup_basename(path);
        size_t name_len = strlen(name);
        if (name_len > 255 || (i == 0 && name_len) || (i && !name_len)) {
            snprintf(err, errn, "A NUP RomFS directory name is invalid.");
            nup_strings_free(&dirs);
            romfs_build_free(b);
            return false;
        }
        b->dirs[i].path = strdup(path);
        b->dirs[i].name = strdup(name);
        b->dirs[i].name_len = (uint32_t)name_len;
        if (!b->dirs[i].path || !b->dirs[i].name) goto memory_error;
        if (i) {
            char parent[NUP_MAX_PATH];
            if (!nup_parent_copy(path, parent, sizeof(parent))) goto memory_error;
            int64_t pi = nup_string_find(&dirs, parent);
            if (pi < 0 || (size_t)pi >= i) {
                snprintf(err, errn, "A NUP RomFS directory has no valid parent.");
                nup_strings_free(&dirs);
                romfs_build_free(b);
                return false;
            }
            b->dirs[i].parent = (uint32_t)pi;
        }
    }

    for (size_t i = 0; i < b->file_count; i++) {
        const char *path = paths->items[i].path;
        const char *name = nup_basename(path);
        size_t name_len = strlen(name);
        if (!name_len || name_len > 255 || nup_string_find(&dirs, path) >= 0) {
            snprintf(err, errn, "A NUP RomFS file conflicts with a directory or has an invalid name.");
            nup_strings_free(&dirs);
            romfs_build_free(b);
            return false;
        }
        b->files[i].path = strdup(path);
        b->files[i].name = strdup(name);
        b->files[i].name_len = (uint32_t)name_len;
        b->files[i].file_index = paths->items[i].file_index;
        b->files[i].size = n->files[b->files[i].file_index].size;
        if (!b->files[i].path || !b->files[i].name) goto memory_error;
        char parent[NUP_MAX_PATH];
        if (!nup_parent_copy(path, parent, sizeof(parent))) goto memory_error;
        int64_t pi = nup_string_find(&dirs, parent);
        if (pi < 0) {
            snprintf(err, errn, "A NUP RomFS file has no parent directory.");
            nup_strings_free(&dirs);
            romfs_build_free(b);
            return false;
        }
        b->files[i].parent = (uint32_t)pi;
    }
    nup_strings_free(&dirs);

    uint64_t dmeta = 0, fmeta = 0;
    for (size_t i = 0; i < b->dir_count; i++) {
        if (dmeta > UINT32_MAX) {
            snprintf(err, errn, "NUP RomFS directory metadata exceeds the RomFS format limit.");
            romfs_build_free(b);
            return false;
        }
        b->dirs[i].meta_offset = (uint32_t)dmeta;
        dmeta += nup_align4(0x18u + b->dirs[i].name_len);
    }
    for (size_t i = 0; i < b->file_count; i++) {
        if (fmeta > UINT32_MAX) {
            snprintf(err, errn, "NUP RomFS file metadata exceeds the RomFS format limit.");
            romfs_build_free(b);
            return false;
        }
        b->files[i].meta_offset = (uint32_t)fmeta;
        fmeta += nup_align4(0x20u + b->files[i].name_len);
    }
    if (dmeta > UINT32_MAX || fmeta > UINT32_MAX) {
        snprintf(err, errn, "NUP RomFS metadata exceeds the RomFS format limit.");
        romfs_build_free(b);
        return false;
    }
    b->dir_meta_size = dmeta;
    b->file_meta_size = fmeta;
    b->dir_buckets = nup_next_buckets(b->dir_count);
    b->file_buckets = nup_next_buckets(b->file_count);
    uint64_t dhs = (uint64_t)b->dir_buckets * 4, fhs = (uint64_t)b->file_buckets * 4;
    uint64_t dir_meta_off = 0x50 + dhs;
    uint64_t file_hash_off = dir_meta_off + dmeta;
    uint64_t file_meta_off = file_hash_off + fhs;
    uint64_t data_off = nup_align(file_meta_off + fmeta, 16);
    uint64_t data_cursor = 0;
    for (size_t i = 0; i < b->file_count; i++) {
        data_cursor = nup_align(data_cursor, 16);
        b->files[i].data_rel = data_cursor;
        if (!nup_add_ok(data_cursor, b->files[i].size, &data_cursor)) {
            snprintf(err, errn, "NUP RomFS data size overflows.");
            romfs_build_free(b);
            return false;
        }
    }
    b->file_data_offset = data_off;
    if (!nup_add_ok(data_off, data_cursor, &b->total_size) || b->total_size > INT64_MAX) {
        snprintf(err, errn, "The reconstructed RomFS is too large for this SD filesystem.");
        romfs_build_free(b);
        return false;
    }

    b->dir_hash = malloc((size_t)dhs);
    b->file_hash = malloc((size_t)fhs);
    b->dir_meta = calloc(1, (size_t)dmeta);
    b->file_meta = calloc(1, (size_t)fmeta);
    if (!b->dir_hash || !b->file_hash || !b->dir_meta || !b->file_meta) goto memory_error;
    memset(b->dir_hash, 0xff, (size_t)dhs);
    memset(b->file_hash, 0xff, (size_t)fhs);

    // Root directory record at offset zero.
    uint8_t *root = b->dir_meta;
    nup_wr32(root, 0);
    nup_wr32(root + 4, NUP_NO_INDEX);
    nup_wr32(root + 8, NUP_NO_INDEX);
    nup_wr32(root + 12, NUP_NO_INDEX);
    nup_wr32(root + 16, NUP_NO_INDEX);
    nup_wr32(root + 20, 0);

    for (size_t i = 1; i < b->dir_count; i++) {
        RomfsDirBuild *d = &b->dirs[i];
        uint8_t *rec = b->dir_meta + d->meta_offset;
        RomfsDirBuild *parent = &b->dirs[d->parent];
        uint32_t parent_off = parent->meta_offset;
        uint32_t bucket = romfs_name_hash(parent_off, d->name, d->name_len) % b->dir_buckets;
        nup_wr32(rec, parent_off);
        nup_wr32(rec + 4, parent->child_dir);
        nup_wr32(rec + 8, NUP_NO_INDEX);
        nup_wr32(rec + 12, NUP_NO_INDEX);
        nup_wr32(rec + 16, nup_rd32(b->dir_hash + bucket * 4));
        nup_wr32(rec + 20, d->name_len);
        memcpy(rec + 0x18, d->name, d->name_len);
        nup_wr32(b->dir_hash + bucket * 4, d->meta_offset);
        parent->child_dir = d->meta_offset;
        nup_wr32(b->dir_meta + parent->meta_offset + 8, parent->child_dir);
    }

    uint64_t data_cursor_check = 0;
    for (size_t i = 0; i < b->file_count; i++) {
        RomfsFileBuild *f = &b->files[i];
        uint8_t *rec = b->file_meta + f->meta_offset;
        RomfsDirBuild *parent = &b->dirs[f->parent];
        uint32_t parent_off = parent->meta_offset;
        uint32_t bucket = romfs_name_hash(parent_off, f->name, f->name_len) % b->file_buckets;
        nup_wr32(rec, parent_off);
        nup_wr32(rec + 4, parent->child_file);
        nup_wr64(rec + 8, f->data_rel);
        nup_wr64(rec + 16, f->size);
        nup_wr32(rec + 24, nup_rd32(b->file_hash + bucket * 4));
        nup_wr32(rec + 28, f->name_len);
        memcpy(rec + 0x20, f->name, f->name_len);
        nup_wr32(b->file_hash + bucket * 4, f->meta_offset);
        parent->child_file = f->meta_offset;
        nup_wr32(b->dir_meta + parent->meta_offset + 12, parent->child_file);
        data_cursor_check = f->data_rel + f->size;
    }
    (void)data_cursor_check;
    return true;

memory_error:
    snprintf(err, errn, "Not enough memory to build the NUP RomFS image.");
    nup_strings_free(&dirs);
    romfs_build_free(b);
    return false;
}

static bool nup_write_zeros(VfsFile *out, uint64_t off, uint64_t n) {
    static const uint8_t zeros[65536] = {0};
    while (n) {
        size_t take = n > sizeof(zeros) ? sizeof(zeros) : (size_t)n;
        if (off > INT64_MAX || vfs_write(out, (int64_t)off, zeros, take) != 0) return false;
        off += take;
        n -= take;
    }
    return true;
}

static bool nup_hash_region(VfsFile *f, uint64_t off, uint64_t size, uint8_t out[32]) {
    uint8_t *buf = malloc(NUP_IO_CHUNK);
    if (!buf) return false;
    FastSha256 sha;
    fsha256_init(&sha);
    uint64_t done = 0;
    bool ok = true;
    while (done < size) {
        size_t take = (size - done) > NUP_IO_CHUNK ? NUP_IO_CHUNK : (size_t)(size - done);
        if (!nup_read_exact(f, off + done, buf, take)) { ok = false; break; }
        fsha256_update(&sha, buf, take);
        done += take;
    }
    if (ok) fsha256_final(&sha, out);
    free(buf);
    return ok;
}

static bool romfs_build_write(Nup *n, const NupPathFiles *paths, const char *out_path,
                              ProgressFn cb, uint64_t *size_out, char *err, size_t errn) {
    RomfsBuild b;
    if (!romfs_build_prepare(n, paths, &b, err, errn)) return false;
    uint64_t dhs = (uint64_t)b.dir_buckets * 4, fhs = (uint64_t)b.file_buckets * 4;
    uint64_t dir_hash_off = 0x50;
    uint64_t dir_meta_off = dir_hash_off + dhs;
    uint64_t file_hash_off = dir_meta_off + b.dir_meta_size;
    uint64_t file_meta_off = file_hash_off + fhs;
    uint8_t header[0x50] = {0};
    nup_wr64(header, 0x50);
    nup_wr64(header + 8, dir_hash_off);
    nup_wr64(header + 16, dhs);
    nup_wr64(header + 24, dir_meta_off);
    nup_wr64(header + 32, b.dir_meta_size);
    nup_wr64(header + 40, file_hash_off);
    nup_wr64(header + 48, fhs);
    nup_wr64(header + 56, file_meta_off);
    nup_wr64(header + 64, b.file_meta_size);
    nup_wr64(header + 72, b.file_data_offset);

    vfs_delete(VFS_SD, out_path);
    if (vfs_create(VFS_SD, out_path, (int64_t)b.total_size) != 0) {
        snprintf(err, errn, "Cannot create RomFS output: %s", vfs_last_error());
        romfs_build_free(&b);
        return false;
    }
    VfsFile *out = vfs_open(VFS_SD, out_path, true);
    if (!out) {
        snprintf(err, errn, "Cannot open RomFS output: %s", vfs_last_error());
        vfs_delete(VFS_SD, out_path);
        romfs_build_free(&b);
        return false;
    }
    bool ok = vfs_write(out, 0, header, sizeof(header)) == 0 &&
              vfs_write(out, (int64_t)dir_hash_off, b.dir_hash, (size_t)dhs) == 0 &&
              vfs_write(out, (int64_t)dir_meta_off, b.dir_meta, (size_t)b.dir_meta_size) == 0 &&
              vfs_write(out, (int64_t)file_hash_off, b.file_hash, (size_t)fhs) == 0 &&
              vfs_write(out, (int64_t)file_meta_off, b.file_meta, (size_t)b.file_meta_size) == 0;
    if (!ok) snprintf(err, errn, "Cannot write RomFS metadata: %s", vfs_last_error());
    uint64_t meta_end = file_meta_off + b.file_meta_size;
    if (ok && b.file_data_offset > meta_end &&
        !nup_write_zeros(out, meta_end, b.file_data_offset - meta_end)) {
        snprintf(err, errn, "Cannot initialize RomFS data alignment: %s", vfs_last_error());
        ok = false;
    }
    uint64_t total_payload = 0, done_payload = 0;
    for (size_t i = 0; i < b.file_count; i++) total_payload += b.files[i].size;
    for (size_t i = 0; i < b.file_count && ok; i++) {
        const RomfsFileBuild *f = &b.files[i];
        uint64_t absolute = b.file_data_offset + f->data_rel;
        if (i && f->data_rel > b.files[i - 1].data_rel + b.files[i - 1].size &&
            !nup_write_zeros(out, b.file_data_offset + b.files[i - 1].data_rel + b.files[i - 1].size,
                             f->data_rel - b.files[i - 1].data_rel - b.files[i - 1].size)) {
            snprintf(err, errn, "Cannot initialize RomFS file alignment: %s", vfs_last_error());
            ok = false;
            break;
        }
        if (!nup_decode_file(n, f->file_index, NULL, out, absolute, NULL, err, errn)) {
            ok = false;
            break;
        }
        done_payload += f->size;
        if (cb) {
            float frac = total_payload ? (float)((double)done_payload / (double)total_payload) : 1.0f;
            char text[96];
            snprintf(text, sizeof(text), "Building RomFS (%zu/%zu files)", i + 1, b.file_count);
            if (!cb(frac, text)) {
                snprintf(err, errn, "NUP installation was cancelled.");
                ok = false;
                break;
            }
        }
    }
    if (ok && vfs_flush(out) != 0) {
        snprintf(err, errn, "Cannot flush RomFS output: %s", vfs_last_error());
        ok = false;
    }
    vfs_close(out);

    if (ok) {
        VfsFile *check = vfs_open(VFS_SD, out_path, false);
        uint8_t got_header[0x50], digest[32];
        if (!check || !nup_read_exact(check, 0, got_header, sizeof(got_header)) ||
            memcmp(got_header, header, sizeof(header)) || vfs_size(check) != (int64_t)b.total_size) {
            snprintf(err, errn, "RomFS output read-back check failed.");
            ok = false;
        }
        for (size_t i = 0; check && ok && i < b.file_count; i++) {
            const RomfsFileBuild *f = &b.files[i];
            const NupFile *src = &n->files[f->file_index];
            if (!nup_hash_region(check, b.file_data_offset + f->data_rel, f->size, digest) ||
                memcmp(digest, src->sha256, 32)) {
                snprintf(err, errn, "RomFS file read-back SHA-256 failed: %s", f->path);
                ok = false;
            }
        }
        if (check) vfs_close(check);
    }
    if (!ok) vfs_delete(VFS_SD, out_path);
    else if (size_out) *size_out = b.total_size;
    romfs_build_free(&b);
    return ok;
}

static bool nup_build_exefs(Nup *n, int base_index, int update_index, StageExefs *x,
                            uint8_t **game_npdm, size_t *game_npdm_size, char *err, size_t errn) {
    memset(x, 0, sizeof(*x));
    *game_npdm = NULL;
    *game_npdm_size = 0;
    NupPathFiles base = {0}, update = {0}, merged = {0};
    uint32_t base_dir = base_index >= 0 ? n->packages[base_index].exefs_dir : NUP_NO_INDEX;
    uint32_t update_dir = update_index >= 0 ? n->packages[update_index].exefs_dir : NUP_NO_INDEX;
    bool ok = true;
    if (base_dir != NUP_NO_INDEX)
        ok = nup_collect_dir(n, base_dir, "", true, 0, &base, 0, err, errn);
    if (ok && update_dir != NUP_NO_INDEX)
        ok = nup_collect_dir(n, update_dir, "", true, 1, &update, 0, err, errn);
    if (ok) ok = nup_paths_merge(&base, &update, &merged);
    nup_paths_free(&base);
    nup_paths_free(&update);
    if (!ok) {
        if (!err[0]) snprintf(err, errn, "Cannot combine the NUP ExeFS file list.");
        nup_paths_free(&merged);
        return false;
    }
    if (!merged.count) {
        snprintf(err, errn, "The NUP package does not contain an ExeFS directory.");
        nup_paths_free(&merged);
        return false;
    }
    uint64_t total = 0;
    bool have_main = false;
    for (size_t i = 0; i < merged.count; i++) {
        const NupPathFile *p = &merged.items[i];
        const NupFile *f = &n->files[p->file_index];
        if (strchr(p->path, '/') || strlen(p->path) >= sizeof(x->files[0].name)) {
            snprintf(err, errn, "NUP ExeFS contains a filename that cannot be stored in PFS0.");
            ok = false;
            break;
        }
        if (!strcmp(p->path, "main.npdm")) {
            if (*game_npdm) {
                snprintf(err, errn, "NUP ExeFS contains duplicate main.npdm files.");
                ok = false;
                break;
            }
            if (f->size > 1024 * 1024 ||
                !nup_read_file_alloc(n, p->file_index, game_npdm, game_npdm_size, err, errn)) {
                if (!err[0]) snprintf(err, errn, "NUP main.npdm is too large.");
                ok = false;
                break;
            }
            continue;
        }
        if (!strcmp(p->path, "main")) have_main = true;
        if (x->count >= STAGE_MAX_FILES || f->size > NUP_MAX_EXEFS - total) {
            snprintf(err, errn, "NUP ExeFS has too many files or exceeds the staging memory limit.");
            ok = false;
            break;
        }
        StageFile *sf = &x->files[x->count];
        snprintf(sf->name, sizeof(sf->name), "%s", p->path);
        if (!nup_read_file_alloc(n, p->file_index, &sf->data, &sf->size, err, errn)) {
            ok = false;
            break;
        }
        total += sf->size;
        x->count++;
    }
    nup_paths_free(&merged);
    if (!ok) {
        stage_exefs_free(x);
        free(*game_npdm);
        *game_npdm = NULL;
        *game_npdm_size = 0;
        return false;
    }
    if (!have_main || !*game_npdm || !*game_npdm_size) {
        snprintf(err, errn, "NUP ExeFS must contain both main and main.npdm.");
        stage_exefs_free(x);
        free(*game_npdm);
        *game_npdm = NULL;
        *game_npdm_size = 0;
        return false;
    }
    return true;
}

static bool nup_write_blob_checked(const char *path, const void *data, size_t size,
                                   uint8_t digest_out[32], char *err, size_t errn) {
    if (size > INT64_MAX) {
        snprintf(err, errn, "Output file is too large for the SD filesystem.");
        return false;
    }
    vfs_delete(VFS_SD, path);
    if (vfs_create(VFS_SD, path, (int64_t)size) != 0) {
        snprintf(err, errn, "Cannot create %s: %s", path, vfs_last_error());
        return false;
    }
    VfsFile *f = vfs_open(VFS_SD, path, true);
    if (!f) {
        snprintf(err, errn, "Cannot open %s: %s", path, vfs_last_error());
        vfs_delete(VFS_SD, path);
        return false;
    }
    FastSha256 sha;
    fsha256_init(&sha);
    const uint8_t *p = data;
    size_t done = 0;
    bool ok = true;
    while (done < size) {
        size_t take = size - done > NUP_IO_CHUNK ? NUP_IO_CHUNK : size - done;
        if (vfs_write(f, (int64_t)done, p + done, take) != 0) {
            snprintf(err, errn, "Cannot write %s: %s", path, vfs_last_error());
            ok = false;
            break;
        }
        fsha256_update(&sha, p + done, take);
        done += take;
    }
    if (ok && vfs_flush(f) != 0) {
        snprintf(err, errn, "Cannot flush %s: %s", path, vfs_last_error());
        ok = false;
    }
    vfs_close(f);
    if (ok) {
        uint8_t actual[32];
        fsha256_final(&sha, digest_out);
        VfsFile *check = vfs_open(VFS_SD, path, false);
        if (!check || vfs_size(check) != (int64_t)size || !nup_hash_region(check, 0, size, actual) ||
            memcmp(actual, digest_out, 32)) {
            snprintf(err, errn, "Read-back verification failed for %s.", path);
            ok = false;
        }
        if (check) vfs_close(check);
    }
    if (!ok) vfs_delete(VFS_SD, path);
    return ok;
}

static bool nup_path_exists(const char *path, bool *is_dir) {
    int64_t size = 0;
    bool dir = false;
    if (vfs_stat(VFS_SD, path, &dir, &size) != 0) return false;
    if (is_dir) *is_dir = dir;
    return true;
}
static void nup_remove_path(const char *path, bool dir) {
    if (dir) vfs_rmtree(VFS_SD, path);
    else vfs_delete(VFS_SD, path);
}

typedef struct {
    char final[320], backup[320];
    bool had_old, installed, is_dir;
} NupSwap;

static bool nup_swap_prepare(NupSwap *s, const char *final, const char *backup, char *err, size_t errn) {
    memset(s, 0, sizeof(*s));
    snprintf(s->final, sizeof(s->final), "%s", final);
    snprintf(s->backup, sizeof(s->backup), "%s", backup);
    bool backup_is_dir = false;
    if (nup_path_exists(backup, &backup_is_dir)) nup_remove_path(backup, backup_is_dir);
    bool is_dir = false;
    if (!nup_path_exists(final, &is_dir)) return true;
    s->is_dir = is_dir;
    if (vfs_rename(VFS_SD, final, backup) != 0) {
        snprintf(err, errn, "Cannot preserve the previous %s: %s", final, vfs_last_error());
        return false;
    }
    s->had_old = true;
    return true;
}
static bool nup_swap_install(NupSwap *s, const char *part, char *err, size_t errn) {
    if (vfs_rename(VFS_SD, part, s->final) != 0) {
        snprintf(err, errn, "Cannot install %s: %s", s->final, vfs_last_error());
        return false;
    }
    s->installed = true;
    return true;
}
static void nup_swap_rollback(NupSwap *s) {
    if (!s) return;
    if (s->installed) nup_remove_path(s->final, false);
    if (s->had_old) vfs_rename(VFS_SD, s->backup, s->final);
}
static void nup_swap_commit(NupSwap *s) {
    if (s && s->had_old) nup_remove_path(s->backup, s->is_dir);
}

static void nup_hex(const uint8_t *p, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = digits[p[i] >> 4];
        out[i * 2 + 1] = digits[p[i] & 15];
    }
    out[n * 2] = 0;
}
static void nup_clean_value(char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f) *s = ' ';
    }
}
static bool nup_ini_add(char *buf, size_t cap, const char *key, const char *value) {
    size_t used = strlen(buf);
    if (used >= cap) return false;
    int n = snprintf(buf + used, cap - used, "%s=%s\n", key, value ? value : "");
    return n >= 0 && (size_t)n < cap - used;
}

static bool nup_write_game_ini(const char *path, const char *id, const NupMeta *meta,
                               const NupSummary *summary, const char *source_name,
                               uint64_t program_id, uint64_t exefs_size, uint64_t romfs_size,
                               const uint8_t exefs_sha[32], const uint8_t romfs_sha[32],
                               const char *old_ini, int addon_count, char *err, size_t errn) {
    char buf[8192] = {0}, value[512], tid[20], when[32], exefs_hex[65], romfs_hex[65];
    char old_version[32] = "", previous[32] = "", previous_code[32] = "";
    char status[24] = "", notes[320] = "", old_notes[320] = "";
    char fixes[120] = "", compat_words[96] = "", compat_record[20] = "";
    char save_size[32] = "", save_journal[32] = "";
    int64_t old_code = -1;
    if (old_ini) {
        ini_get(old_ini, "version", old_version, sizeof(old_version));
        old_code = ini_get_i64(old_ini, "version_code", version_code_from_text(old_version));
        ini_get(old_ini, "previous_version", previous, sizeof(previous));
        ini_get(old_ini, "previous_version_code", previous_code, sizeof(previous_code));
        ini_get(old_ini, "status", status, sizeof(status));
        ini_get(old_ini, "notes", old_notes, sizeof(old_notes));
        ini_get(old_ini, "fixes", fixes, sizeof(fixes));
        ini_get(old_ini, "compat_words", compat_words, sizeof(compat_words));
        ini_get(old_ini, "compat_record", compat_record, sizeof(compat_record));
        ini_get(old_ini, "save_size", save_size, sizeof(save_size));
        ini_get(old_ini, "save_journal", save_journal, sizeof(save_journal));
        if (old_version[0] && old_code != (int64_t)summary->version_code) {
            snprintf(previous, sizeof(previous), "%s", old_version);
            if (old_code >= 0) snprintf(previous_code, sizeof(previous_code), "%lld", (long long)old_code);
            status[0] = 0;
            old_notes[0] = 0;
        }
    }
    if (meta->save_size) snprintf(save_size, sizeof(save_size), "%llu", (unsigned long long)meta->save_size);
    if (meta->save_journal) snprintf(save_journal, sizeof(save_journal), "%llu", (unsigned long long)meta->save_journal);
    if (addon_count > 0)
        snprintf(notes, sizeof(notes), "NUP contains %d DLC/add-on package%s; this installer imported the game and update only.",
                 addon_count, addon_count == 1 ? "" : "s");
    else if (old_version[0] && old_code == (int64_t)summary->version_code)
        snprintf(notes, sizeof(notes), "%s", old_notes);
    char name[128], publisher[96], version[32], source[512];
    snprintf(name, sizeof(name), "%s", meta->name[0] ? meta->name : "Switch 2 game");
    snprintf(publisher, sizeof(publisher), "%s", meta->publisher);
    snprintf(version, sizeof(version), "%s", summary->display_version);
    if (!version[0]) nup_version_text(summary->version_code, version, sizeof(version));
    else if (version[0] != 'v') {
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "v%s", version);
        snprintf(version, sizeof(version), "%s", tmp);
    }
    snprintf(source, sizeof(source), "SeedSwap %s on the console: NUP %s%s",
             SEEDSWAP_VERSION, source_name, summary->has_update ? " (base + update)" : "");
    nup_clean_value(name);
    nup_clean_value(publisher);
    nup_clean_value(version);
    nup_clean_value(source);
    nup_clean_value(notes);
    plat_now(when, sizeof(when), false);
    snprintf(tid, sizeof(tid), "%016llx", (unsigned long long)program_id);
    nup_hex(exefs_sha, 32, exefs_hex);
    nup_hex(romfs_sha, 32, romfs_hex);

    if (!nup_ini_add(buf, sizeof(buf), "id", id) ||
        !nup_ini_add(buf, sizeof(buf), "name", name) ||
        !nup_ini_add(buf, sizeof(buf), "publisher", publisher) ||
        !nup_ini_add(buf, sizeof(buf), "version", version)) goto too_large;
    snprintf(value, sizeof(value), "%u", summary->version_code);
    if (!nup_ini_add(buf, sizeof(buf), "version_code", value)) goto too_large;
    snprintf(value, sizeof(value), "%08X", meta->supported_language_flag);
    if (!nup_ini_add(buf, sizeof(buf), "supported_languages", value)) goto too_large;
    snprintf(value, sizeof(value), "%u", summary->base_version_code);
    if (!nup_ini_add(buf, sizeof(buf), "base_version_code", value) ||
        !nup_ini_add(buf, sizeof(buf), "title_id", tid)) goto too_large;
    snprintf(value, sizeof(value), "%llu", (unsigned long long)exefs_size);
    if (!nup_ini_add(buf, sizeof(buf), "exefs_size", value)) goto too_large;
    snprintf(value, sizeof(value), "%llu", (unsigned long long)romfs_size);
    if (!nup_ini_add(buf, sizeof(buf), "romfs_size", value)) goto too_large;
    if (save_size[0] && !nup_ini_add(buf, sizeof(buf), "save_size", save_size)) goto too_large;
    if (save_journal[0] && !nup_ini_add(buf, sizeof(buf), "save_journal", save_journal)) goto too_large;
    if (!nup_ini_add(buf, sizeof(buf), "source", source) ||
        !nup_ini_add(buf, sizeof(buf), "added", when) ||
        !nup_ini_add(buf, sizeof(buf), "fixes", fixes) ||
        !nup_ini_add(buf, sizeof(buf), "compat_words", compat_words) ||
        !nup_ini_add(buf, sizeof(buf), "compat_record", compat_record) ||
        !nup_ini_add(buf, sizeof(buf), "status", status) ||
        !nup_ini_add(buf, sizeof(buf), "notes", notes) ||
        !nup_ini_add(buf, sizeof(buf), "romfs_sha256", romfs_hex) ||
        !nup_ini_add(buf, sizeof(buf), "exefs_sha256", exefs_hex) ||
        !nup_ini_add(buf, sizeof(buf), "previous_version", previous) ||
        !nup_ini_add(buf, sizeof(buf), "previous_version_code", previous_code)) goto too_large;

    vfs_delete(VFS_SD, path);
    if (!write_text(VFS_SD, path, buf)) {
        snprintf(err, errn, "Cannot write game.ini: %s", vfs_last_error());
        return false;
    }
    return true;

too_large:
    snprintf(err, errn, "NUP game metadata exceeds the game.ini limit.");
    return false;
}

bool nup_install(Library *L, const char *path, bool allow_older, ProgressFn cb,
                 NupResult *out, char *err, size_t errn) {
    if (out) memset(out, 0, sizeof(*out));
    if (!L || !path || !path[0]) {
        snprintf(err, errn, "No NUP package was selected.");
        return false;
    }
    if (L->journal_pending) {
        snprintf(err, errn, "The previous game switch did not finish. Check the Log tab first.");
        return false;
    }
    if (cb && !cb(0.01f, "Validating NUP package")) {
        snprintf(err, errn, "NUP installation was cancelled.");
        return false;
    }

    Nup n;
    if (!nup_open(&n, path, err, errn)) return false;
    int base_index = -1, update_index = -1, addon_count = 0;
    if (!nup_select_packages(&n, &base_index, &update_index, &addon_count, err, errn)) {
        nup_close(&n);
        return false;
    }
    if (base_index < 0) {
        snprintf(err, errn, "This NUP contains only a standalone update. SeedSwap currently installs NUPs that include the base game; an update-only package cannot be installed by itself.");
        nup_close(&n);
        return false;
    }
    int meta_index = base_index >= 0 ? base_index : update_index;
    NupMeta meta;
    if (!nup_meta_load(&n, meta_index, &meta, err, errn)) {
        nup_close(&n);
        return false;
    }
    const NupPackage *base_pkg = base_index >= 0 ? &n.packages[base_index] : &n.packages[update_index];
    const NupPackage *selected_pkg = update_index >= 0 ? &n.packages[update_index] : base_pkg;
    NupSummary summary = {0};
    summary.title_id = base_pkg->title_id;
    summary.version_code = selected_pkg->version;
    summary.base_version_code = base_pkg->version;
    summary.package_count = (int)n.package_count;
    summary.has_base = base_index >= 0;
    summary.has_update = update_index >= 0;
    summary.addon_count = addon_count;
    for (uint32_t i = 0; i < n.package_count; i++)
        if (n.packages[i].kind == NUP_UPDATE && n.packages[i].title_id == base_pkg->title_id)
            summary.update_count++;
    snprintf(summary.name, sizeof(summary.name), "%s", meta.name);
    snprintf(summary.publisher, sizeof(summary.publisher), "%s", meta.publisher);
    if (meta.display_version[0]) snprintf(summary.display_version, sizeof(summary.display_version), "%s", meta.display_version);
    else nup_version_text(summary.version_code, summary.display_version, sizeof(summary.display_version));

    NupResult result = {0};
    const char *filename = strrchr(path, '/');
    filename = filename ? filename + 1 : path;
    uint64_t program_id = 0, romfs_size = 0;
    uint8_t *game_npdm = NULL, *host_npdm = NULL, *patched_npdm = NULL, *image = NULL;
    size_t game_npdm_size = 0, host_npdm_size = 0, image_unpadded = 0;
    StageExefs exefs = {0};
    NupPathFiles rom_base = {0}, rom_update = {0}, rom_merged = {0};
    bool ok = false;
    char id[24] = {0}, gdir[160] = {0}, exefs_part[320] = {0}, romfs_part[320] = {0}, icon_part[320] = {0};
    char game_ini_part[320] = {0}, game_ini_final[320] = {0}, game_ini_backup[320] = {0};
    char exefs_final[320] = {0}, romfs_final[320] = {0}, icon_final[320] = {0}, parts_final[320] = {0};
    char exefs_backup[320] = {0}, romfs_backup[320] = {0}, icon_backup[320] = {0}, parts_backup[320] = {0};
    NupSwap swaps[5] = {0};
    int swap_count = 0, icon_swap = -1, ini_swap = -1;
    uint8_t exefs_sha[32], romfs_sha[32];
    char *old_ini = NULL;
    int old_index = -1;
    int64_t old_version_code = -1;
    bool reset_language = false;
    uint64_t need_space = 0;

    if ((uint8_t)(base_pkg->title_id >> 56) != 0x04) {
        snprintf(err, errn, "This installer accepts native Switch 2 NUP games only.");
        goto done;
    }
    if (cb && !cb(0.05f, "Reading NUP ExeFS")) {
        snprintf(err, errn, "NUP installation was cancelled.");
        goto done;
    }
    if (!nup_build_exefs(&n, base_index, update_index, &exefs, &game_npdm, &game_npdm_size, err, errn)) goto done;
    program_id = npdm_program(game_npdm, game_npdm_size);
    if (!program_id || program_id != base_pkg->title_id) {
        snprintf(err, errn, "The NUP package title ID does not match ExeFS main.npdm.");
        goto done;
    }

    for (int i = 0; i < L->count; i++)
        if (!L->games[i].builtin && L->games[i].title_id == program_id) { old_index = i; break; }
    if (old_index >= 0) {
        const Game *old = &L->games[old_index];
        if (old->active || old->host >= 0) {
            snprintf(err, errn, "This game is currently assigned to a host. Use Unload from host in Library before replacing it.");
            goto done;
        }
        if (old->switch2_edition || old->switch2_upgrade_embedded || old->dlc_removable ||
            old->aoc_verified || old->aoc_local_unverified || old->dlc[0]) {
            snprintf(err, errn, "This game has built-in DLC or Switch 2 Edition data. Remove that content first; this NUP installer does not replace AOC images.");
            goto done;
        }
        if (lib_version_relation(old, summary.version_code) == VER_OLDER && !allow_older) {
            snprintf(err, errn, "This NUP is older than the version already in the library. Confirm the downgrade first.");
            goto done;
        }
    }

    Game target = {0};
    target.title_id = program_id;
    target.host = -1;
    int host_index = lib_game_target_host_index(L, &target);
    if (host_index < 0 || host_index >= L->hs.count ||
        (uint8_t)(L->hs.list[host_index].id >> 56) != 0x04) {
        snprintf(err, errn, "No native Switch 2 donor is configured. Add one in Hosts (-) first.");
        goto done;
    }
    if (!hosts_npdm(&L->hs.list[host_index], &host_npdm, &host_npdm_size, err, errn)) goto done;
    if (!stage_npdm(host_npdm, host_npdm_size, game_npdm, game_npdm_size, true, false,
                    &patched_npdm, err, errn)) goto done;
    if (!stage_image(&exefs, patched_npdm, host_npdm_size, &image, &image_unpadded, err, errn)) goto done;
    uint64_t exefs_size = stage_image_size(image_unpadded);

    uint32_t base_rom = base_index >= 0 ? n.packages[base_index].romfs_dir : NUP_NO_INDEX;
    uint32_t update_rom = update_index >= 0 ? n.packages[update_index].romfs_dir : NUP_NO_INDEX;
    if (base_rom != NUP_NO_INDEX &&
        !nup_collect_dir(&n, base_rom, "", false, 0, &rom_base, 0, err, errn)) goto done;
    if (update_rom != NUP_NO_INDEX &&
        !nup_collect_dir(&n, update_rom, "", false, 1, &rom_update, 0, err, errn)) goto done;
    if (!nup_paths_merge(&rom_base, &rom_update, &rom_merged)) {
        snprintf(err, errn, "Cannot combine the NUP RomFS file list.");
        goto done;
    }
    if (!rom_merged.count) {
        snprintf(err, errn, "The NUP package does not contain a RomFS tree.");
        goto done;
    }

    snprintf(id, sizeof(id), "%016llx", (unsigned long long)program_id);
    snprintf(gdir, sizeof(gdir), SS_ROOT "/games/%s", id);
    if (!mkdirs(VFS_SD, gdir)) {
        snprintf(err, errn, "Cannot create the game's library folder: %s", vfs_last_error());
        goto done;
    }
    snprintf(exefs_part, sizeof(exefs_part), "%s/exefs.nsp.nup-part", gdir);
    snprintf(romfs_part, sizeof(romfs_part), "%s/romfs.bin.nup-part", gdir);
    snprintf(icon_part, sizeof(icon_part), "%s/icon.jpg.nup-part", gdir);
    snprintf(game_ini_part, sizeof(game_ini_part), "%s/game.ini.nup-part", gdir);
    snprintf(game_ini_final, sizeof(game_ini_final), "%s/game.ini", gdir);
    snprintf(game_ini_backup, sizeof(game_ini_backup), "%s/game.ini.nup-old", gdir);
    snprintf(exefs_final, sizeof(exefs_final), "%s/exefs.nsp", gdir);
    snprintf(romfs_final, sizeof(romfs_final), "%s/romfs.bin", gdir);
    snprintf(icon_final, sizeof(icon_final), "%s/icon.jpg", gdir);
    snprintf(parts_final, sizeof(parts_final), "%s/romfs.parts", gdir);
    snprintf(exefs_backup, sizeof(exefs_backup), "%s/exefs.nsp.nup-old", gdir);
    snprintf(romfs_backup, sizeof(romfs_backup), "%s/romfs.bin.nup-old", gdir);
    snprintf(icon_backup, sizeof(icon_backup), "%s/icon.jpg.nup-old", gdir);
    snprintf(parts_backup, sizeof(parts_backup), "%s/romfs.parts.nup-old", gdir);

    uint64_t romfs_estimate = 0;
    // Prepare the RomFS metadata first so the free-space check uses the exact final size.
    RomfsBuild estimate;
    if (!romfs_build_prepare(&n, &rom_merged, &estimate, err, errn)) goto done;
    romfs_estimate = estimate.total_size;
    romfs_build_free(&estimate);
    need_space = exefs_size + romfs_estimate + 16 * 1024 * 1024;
    if (vfs_free_space(VFS_SD) >= 0 && (uint64_t)vfs_free_space(VFS_SD) < need_space) {
        snprintf(err, errn, "Not enough free SD space for this NUP. Need about %llu MiB.",
                 (unsigned long long)(need_space / (1024 * 1024)));
        goto done;
    }

    if (cb && !cb(0.12f, "Writing the game's ExeFS")) {
        snprintf(err, errn, "NUP installation was cancelled.");
        goto done;
    }
    if (!nup_write_blob_checked(exefs_part, image, (size_t)exefs_size, exefs_sha, err, errn)) goto done;
    if (!romfs_build_write(&n, &rom_merged, romfs_part, cb, &romfs_size, err, errn)) goto done;
    {
        VfsFile *rf = vfs_open(VFS_SD, romfs_part, false);
        if (!rf || !nup_hash_region(rf, 0, romfs_size, romfs_sha)) {
            if (rf) vfs_close(rf);
            snprintf(err, errn, "Cannot hash the finished RomFS image.");
            goto done;
        }
        vfs_close(rf);
    }

    if (meta.icon && meta.icon_size) {
        uint8_t icon_sha[32];
        if (!nup_write_blob_checked(icon_part, meta.icon, meta.icon_size, icon_sha, err, errn)) goto done;
    }
    bool old_ini_exists = nup_path_exists(game_ini_final, NULL);
    old_ini = read_text(VFS_SD, game_ini_final, 65536);
    if (old_ini_exists && !old_ini) {
        snprintf(err, errn, "Cannot read the previous game.ini; refusing to replace its metadata.");
        goto done;
    }
    if (old_ini) {
        old_version_code = ini_get_i64(old_ini, "version_code", -1);
        reset_language = old_version_code != (int64_t)summary.version_code;
    }
    if (old_index >= 0) {
        char language_ini_path[320], active_language[16] = "auto";
        snprintf(language_ini_path, sizeof(language_ini_path), "%s/language.ini", gdir);
        bool language_ini_exists = nup_path_exists(language_ini_path, NULL);
        char *language_ini = read_text(VFS_SD, language_ini_path, 4096);
        if (language_ini_exists && !language_ini) {
            snprintf(err, errn, "Cannot read the game's language settings; refusing to replace its ExeFS.");
            goto done;
        }
        if (language_ini) {
            if (!ini_get(language_ini, "language", active_language, sizeof(active_language))) {
                free(language_ini);
                snprintf(err, errn, "The game's language settings are incomplete; refusing to replace its ExeFS.");
                goto done;
            }
            free(language_ini);
        }
        char language_backup_path[320];
        snprintf(language_backup_path, sizeof(language_backup_path), "%s/%s", gdir, LANGUAGE_ORIGINAL);
        bool language_backup_exists = nup_path_exists(language_backup_path, NULL);
        if (language_backup_exists && !language_ini_exists) {
            snprintf(err, errn, "An unverified language backup exists. Resolve it in SeedSwap before updating or replacing this game.");
            goto done;
        }
        if (strcmp(active_language, "auto")) {
            snprintf(err, errn, "Restore Automatic language for this game in its Library menu before updating or replacing it.");
            goto done;
        }
    }
    if (!nup_write_game_ini(game_ini_part, id, &meta, &summary, filename, program_id, exefs_size, romfs_size,
                            exefs_sha, romfs_sha, old_ini, addon_count, err, errn)) goto done;
    if (cb && !cb(0.95f, "Saving SeedSwap library entry")) {
        snprintf(err, errn, "NUP installation was cancelled.");
        goto done;
    }

    if (!nup_swap_prepare(&swaps[swap_count], exefs_final, exefs_backup, err, errn)) goto rollback;
    swap_count++;
    if (!nup_swap_prepare(&swaps[swap_count], romfs_final, romfs_backup, err, errn)) goto rollback;
    swap_count++;
    if (!nup_swap_prepare(&swaps[swap_count], parts_final, parts_backup, err, errn)) goto rollback;
    swap_count++;
    if (meta.icon && meta.icon_size) {
        icon_swap = swap_count;
        if (!nup_swap_prepare(&swaps[swap_count], icon_final, icon_backup, err, errn)) goto rollback;
        swap_count++;
    }
    ini_swap = swap_count;
    if (!nup_swap_prepare(&swaps[swap_count], game_ini_final, game_ini_backup, err, errn)) goto rollback;
    swap_count++;
    if (!nup_swap_install(&swaps[0], exefs_part, err, errn)) goto rollback;
    if (!nup_swap_install(&swaps[1], romfs_part, err, errn)) goto rollback;
    if (icon_swap >= 0 && !nup_swap_install(&swaps[icon_swap], icon_part, err, errn)) goto rollback;
    if (!nup_swap_install(&swaps[ini_swap], game_ini_part, err, errn)) goto rollback;
    for (int i = 0; i < swap_count; i++) nup_swap_commit(&swaps[i]);
    ok = true;
    if (reset_language) {
        char language_path[320], language_backup[320];
        snprintf(language_path, sizeof(language_path), "%s/language.ini", gdir);
        snprintf(language_backup, sizeof(language_backup), "%s/exefs-language-original.nsp", gdir);
        vfs_delete(VFS_SD, language_path);
        vfs_delete(VFS_SD, language_backup);
    }
    if (out) {
        snprintf(result.id, sizeof(result.id), "%s", id);
        snprintf(result.name, sizeof(result.name), "%s", meta.name[0] ? meta.name : "Switch 2 game");
        snprintf(result.version, sizeof(result.version), "%s", summary.display_version);
        result.replaced = old_index >= 0;
        result.updates = summary.update_count;
        result.addons_not_installed = addon_count;
        result.exefs_size = (int64_t)exefs_size;
        result.romfs_size = (int64_t)romfs_size;
        *out = result;
    }
    if (cb) cb(1.0f, "NUP installed");

rollback:
    if (!ok) {
        for (int i = swap_count - 1; i >= 0; i--) nup_swap_rollback(&swaps[i]);
    }
done:
    if (!ok) {
        if (exefs_part[0]) vfs_delete(VFS_SD, exefs_part);
        if (romfs_part[0]) vfs_delete(VFS_SD, romfs_part);
        if (icon_part[0]) vfs_delete(VFS_SD, icon_part);
        if (game_ini_part[0]) vfs_delete(VFS_SD, game_ini_part);
    }
    free(old_ini);
    free(game_npdm);
    free(host_npdm);
    free(patched_npdm);
    free(image);
    stage_exefs_free(&exefs);
    nup_paths_free(&rom_base);
    nup_paths_free(&rom_update);
    nup_paths_free(&rom_merged);
    nup_meta_free(&meta);
    nup_close(&n);
    return ok;
}
