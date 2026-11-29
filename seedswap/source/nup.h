// SPDX-License-Identifier: GPL-2.0-only
// NUP v1 reader and on-console installer for decrypted Switch 2 game packages.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "model.h"

#define NUP_DIR "/games"

typedef struct {
    uint64_t title_id;
    uint32_t version_code;
    uint32_t base_version_code;
    int package_count;
    int update_count;
    int addon_count;
    bool has_base;
    bool has_update;
    char name[128];
    char publisher[96];
    char display_version[32];
} NupSummary;

typedef struct {
    char id[24];
    char name[128];
    char version[32];
    bool replaced;
    int updates;
    int addons_not_installed;
    int64_t exefs_size;
    int64_t romfs_size;
} NupResult;

// Reads and validates the NUP superblock, TOC hash, package records and file extents.
// Does not decrypt anything and does not need prod.keys.
bool nup_inspect(const char *path, NupSummary *out, char *err, size_t errn);

// Installs the base package and the newest full update tree into the SeedSwap library.
// DLC/add-on packages are reported but deliberately not merged by this first NUP installer.
bool nup_install(Library *L, const char *path, bool allow_older, ProgressFn cb,
                 NupResult *out, char *err, size_t errn);
