// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nsp.h"

typedef struct {
    const char *dir;
    const VfsEntry *entries;
    int count;
} MockDir;

static const VfsEntry games[] = {
    {.name = "Native Game.nsp", .is_dir = false, .size = 1234},
    {.name = "Native Game.nup", .is_dir = false, .size = 5678},
    {.name = "notes.txt", .is_dir = false, .size = 10},
    {.name = "subfolder", .is_dir = true, .size = 0},
};
static const VfsEntry library_dumps[] = {
    {.name = "Switch One.nsz", .is_dir = false, .size = 2345},
};
static const VfsEntry root_dumps[] = {
    {.name = "Root Cart.xci", .is_dir = false, .size = 3456},
};
static const MockDir dirs[] = {
    {"/games", games, (int)(sizeof(games) / sizeof(games[0]))},
    {"/seedswap/nsp", library_dumps, (int)(sizeof(library_dumps) / sizeof(library_dumps[0]))},
    {"/", root_dumps, (int)(sizeof(root_dumps) / sizeof(root_dumps[0]))},
};

bool mkdirs(VfsRoot root, const char *path) {
    (void)root;
    (void)path;
    return true;
}

int vfs_list(VfsRoot root, const char *path, VfsEntry **out, int *count) {
    if (root != VFS_SD || !out || !count) return -1;
    *out = NULL;
    *count = 0;
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (strcmp(path, dirs[i].dir)) continue;
        VfsEntry *copy = malloc((size_t)dirs[i].count * sizeof(*copy));
        if (!copy) return -1;
        memcpy(copy, dirs[i].entries, (size_t)dirs[i].count * sizeof(*copy));
        *out = copy;
        *count = dirs[i].count;
        return 0;
    }
    return -1;
}

static const NspInfo *find_file(const NspInfo *items, int count, const char *file) {
    for (int i = 0; i < count; i++)
        if (!strcmp(items[i].file, file)) return &items[i];
    return NULL;
}

int main(void) {
    NspInfo items[MAX_NSPS] = {0};
    int count = nsp_scan(items, MAX_NSPS);

    assert(count == 4);

    const NspInfo *nsp_in_games = find_file(items, count, "Native Game.nsp");
    assert(nsp_in_games && !nsp_in_games->is_nup);
    assert(!strcmp(nsp_in_games->path, "/games/Native Game.nsp"));

    const NspInfo *nup_in_games = find_file(items, count, "Native Game.nup");
    assert(nup_in_games && nup_in_games->is_nup);
    assert(!strcmp(nup_in_games->path, "/games/Native Game.nup"));

    const NspInfo *nsz_in_library = find_file(items, count, "Switch One.nsz");
    assert(nsz_in_library && !nsz_in_library->is_nup);
    assert(!strcmp(nsz_in_library->path, "/seedswap/nsp/Switch One.nsz"));

    const NspInfo *xci_in_root = find_file(items, count, "Root Cart.xci");
    assert(xci_in_root && !xci_in_root->is_nup);
    assert(!strcmp(xci_in_root->path, "/Root Cart.xci"));

    puts("nsp_scan: .nsp/.nup in /games and existing dump folders passed");
    return 0;
}
