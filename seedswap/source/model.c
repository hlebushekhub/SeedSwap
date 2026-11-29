// SPDX-License-Identifier: GPL-2.0-only
#include "model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat_words.h"
#include "fixes.h"
#include "crypto.h"
#include "stage.h"
#include "users.h"

// Switch 2 Control Data icons can be larger than the legacy Switch 1 512 KiB limit.
// Keep enough headroom for high-resolution PNG/JPEG assets, then downscale immediately.
#define GAME_ICON_MAX_BYTES (4u * 1024u * 1024u)

static bool compat_paths(const Library *L, const Game *g, char *exefs, size_t en, char *gdir, size_t gn);
static bool fit_host(Library *L, int host, const Game *game, const char *exefs, ProgressFn cb, char *err, size_t errn);

// Match a 16-digit title ID in a comma/semicolon/space separated metadata list.
static bool read_raw_npdm(const char *path, uint8_t **out, size_t *n) {
    VfsFile *f = vfs_open(VFS_SD, path, false);
    if (!f) return false;
    int64_t size = vfs_size(f);
    if (size <= 0 || size > 0x10000) {
        vfs_close(f);
        return false;
    }
    uint8_t *data = malloc((size_t)size);
    size_t got = 0;
    bool ok = data && vfs_read(f, 0, data, (size_t)size, &got) == 0 && got == (size_t)size;
    vfs_close(f);
    if (!ok) {
        free(data);
        return false;
    }
    *out = data;
    *n = got;
    return true;
}

static bool id_list_has(const char *list, const char *id) {
    if (!list || !id || strlen(id) != 16) return false;
    for (const char *p = list; *p;) {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == ';') p++;
        const char *q = p;
        while (*q && *q != ' ' && *q != '\t' && *q != ',' && *q != ';') q++;
        if ((size_t)(q - p) == 16) {
            bool same = true;
            for (int i = 0; i < 16; i++) {
                char a = p[i], b = id[i];
                if (a >= 'A' && a <= 'F') a = (char)(a + 32);
                if (b >= 'A' && b <= 'F') b = (char)(b + 32);
                if (a != b) { same = false; break; }
            }
            if (same) return true;
        }
        p = q;
    }
    return false;
}

bool uid_protected(const Uid *u) { return users_protected(u); }

static bool game_icon_from_blob(Game *g, const void *blob, size_t len) {
    Image full = {0};
    if (!blob || !len || len > GAME_ICON_MAX_BYTES || !img_decode_image(blob, (int)len, &full)) return false;
    bool small = img_scale(&full, 72, 72, &g->icon_small);
    bool big = img_scale(&full, 176, 176, &g->icon_big);
    img_free(&full);
    if (!small || !big) {
        img_free(&g->icon_small);
        img_free(&g->icon_big);
        return false;
    }
    return true;
}

static void load_icon(Game *g, const char *dir) {
    static const char *NAMES[] = {"icon.jpg", "icon.png"};
    char path[256];
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(*NAMES); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, NAMES[i]);
        void *blob = NULL;
        size_t len = 0;
        if (!read_blob(VFS_SD, path, GAME_ICON_MAX_BYTES, &blob, &len)) continue;
        bool ok = game_icon_from_blob(g, blob, len);
        free(blob);
        if (ok) return;
    }
}

static bool write_icon_blob(const char *path, const void *blob, size_t len) {
    vfs_delete(VFS_SD, path);
    if (!len || vfs_create(VFS_SD, path, (int64_t)len) != 0) return false;
    VfsFile *f = vfs_open(VFS_SD, path, true);
    if (!f) { vfs_delete(VFS_SD, path); return false; }
    bool ok = vfs_write(f, 0, blob, len) == 0 && vfs_flush(f) == 0;
    vfs_close(f);
    if (!ok) vfs_delete(VFS_SD, path);
    return ok;
}

static void load_icon_from_installed(Game *g, const AppEntry *apps, int napps, const char *dir,
                                     uint64_t application_id) {
    if (g->icon_small.px) return;
    if (!application_id) application_id = g->title_id;
    if (!application_id) return;
    for (int i = 0; i < napps; i++) {
        if (apps[i].id != application_id && apps[i].application_id != application_id) continue;
        void *blob = NULL;
        size_t len = 0;
        if (!app_icon(apps[i].application_id, &blob, &len)) continue;
        if (game_icon_from_blob(g, blob, len)) {
            char path[256];
            bool png = len >= 8 && ((const uint8_t *)blob)[0] == 0x89 &&
                       ((const uint8_t *)blob)[1] == 0x50 && ((const uint8_t *)blob)[2] == 0x4e &&
                       ((const uint8_t *)blob)[3] == 0x47;
            mkdirs(VFS_SD, dir);
            snprintf(path, sizeof(path), "%s/icon.%s", dir, png ? "png" : "jpg");
            write_icon_blob(path, blob, len);
            free(blob);
            return;
        }
        free(blob);
    }
}

static void slot_path(const Library *L, const char *id, char *out, size_t n) {
    snprintf(out, n, SS_ROOT "/saves/%s/%s", id, L->play_user_hex);
}

static void load_slot(Library *L, Game *g) {
    char root[256];
    snprintf(root, sizeof(root), SS_ROOT "/saves/%s", g->id);
    VfsEntry *entries = NULL;
    int count = 0;
    if (vfs_list(VFS_SD, root, &entries, &count) == 0) {
        for (int i = 0; i < count; i++) if (entries[i].is_dir) g->save_slots++;
        free(entries);
    }
    if (!L->play_user_set) return;
    char p[256];
    slot_path(L, g->id, p, sizeof(p));
    bool dir = false;
    if (vfs_stat(VFS_SD, p, &dir, NULL) == 0 && dir) {
        g->slot = true;
        tree_stats(VFS_SD, p, &g->slot_stats);
    }
}

static int cmp_games(const void *a, const void *b) {
    const Game *x = a, *y = b;
    if (x->builtin != y->builtin) return x->builtin ? 1 : -1;
    return strcmp(x->name, y->name);
}

int64_t version_code_from_text(const char *text) {
    const char *last = strrchr(text, ' ');  // "update v1507328": the number is the last word
    if (last) text = last + 1;
    if (*text == 'v' || *text == 'V') text++;
    if (!*text) return -1;
    int64_t value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9' || value > INT64_MAX / 16) return -1;  // "1.0.0" is a display version
        value = value * 10 + (*p - '0');
    }
    return value;
}

VersionRelation lib_version_relation(const Game *g, int64_t candidate) {
    if (g->version_code < 0 || candidate < 0) return VER_UNKNOWN;
    return candidate > g->version_code ? VER_NEWER : candidate == g->version_code ? VER_SAME : VER_OLDER;
}

static int cmp_backups(const void *a, const void *b) { return strcmp(((const Backup *)b)->dir, ((const Backup *)a)->dir); }

void lib_free(Library *L) {
    for (int i = 0; i < L->count; i++) {
        img_free(&L->games[i].icon_small);
        img_free(&L->games[i].icon_big);
    }
    memset(L, 0, sizeof(*L));
}

int lib_active_for_host(const Library *L, int host) {
    if (!L || host < 0 || host >= L->hs.count) return -1;
    for (int i = 0; i < L->count; i++)
        if (L->games[i].active && L->games[i].host == host && !L->games[i].builtin) return i;
    for (int i = 0; i < L->count; i++)
        if (L->games[i].active && L->games[i].host == host) return i;
    return -1;
}

int lib_active(const Library *L) {
    return L ? lib_active_for_host(L, L->host) : -1;
}

static void load_backups(Library *L) {
    L->backup_count = 0;
    VfsEntry *e;
    int n;
    if (vfs_list(VFS_SD, SS_ROOT "/backups", &e, &n) != 0) return;
    for (int i = 0; i < n && L->backup_count < MAX_BACKUPS; i++) {
        if (!e[i].is_dir) continue;
        Backup *b = &L->backups[L->backup_count++];
        memset(b, 0, sizeof(*b));
        snprintf(b->dir, sizeof(b->dir), "%s", e[i].name);
        // <yyyymmddThhmmss>-<game id>-<uid 8>
        char stamp[24] = {0};
        sscanf(e[i].name, "%15[^-]-%23[^-]", stamp, b->game);
        if (strlen(stamp) == 15 && stamp[8] == 'T')
            snprintf(b->when, sizeof(b->when), "%.4s-%.2s-%.2s %.2s:%.2s", stamp, stamp + 4, stamp + 6, stamp + 9, stamp + 11);
        else snprintf(b->when, sizeof(b->when), "%s", stamp);
        char p[256];
        snprintf(p, sizeof(p), SS_ROOT "/backups/%s", e[i].name);
        tree_stats(VFS_SD, p, &b->st);
    }
    free(e);
    qsort(L->backups, (size_t)L->backup_count, sizeof(Backup), cmp_backups);
}

// Which loader is in memory now? The launcher's A run (s2_ml.lua) appends to seedsow_run.log; the
// last successful run names its report file, which the resident loader keeps open exclusively until
// reboot. Report present but not openable = that run's loader is in memory now.
static const char *rfind(const char *hay, const char *end, const char *needle) {
    const char *last = NULL;
    for (const char *p = hay; (p = strstr(p, needle)) && p < end; p++) last = p;
    return last;
}

static void load_loader_state(Library *L) {
    L->loader = LOADER_OFF;
    L->loader_guard = false;
    L->loader_split_romfs = false;
    L->loader_guard_user[0] = L->loader_report[0] = 0;
    char *log = read_text(VFS_SD, "/kaihen-seedsow/seedsow_run.log", 4 * 1024 * 1024);
    if (!log) return;
    const char *end = log + strlen(log);
    const char *m3 = rfind(log, end, "milestone 3: modloader resident");
    const char *start = m3 ? rfind(log, m3, "ML: image ") : NULL;
    // The current launcher logs its save-guard preflight before the ML: image summary.
    const char *run = m3 ? rfind(log, m3, "ML: helper RO running, pid=") : NULL;
    if (!run) run = start;
    const char *rep = m3 ? strstr(m3, "loader report: ") : NULL;
    if (m3 && rep) {
        rep += strlen("loader report: ");
        size_t n = strcspn(rep, "\r\n");
        if (n < sizeof(L->loader_report)) {
            memcpy(L->loader_report, rep, n);
            L->loader_report[n] = 0;
        }
    }
    bool live = start && rfind(start, m3, "live SD sizes:");
    const char *split = start ? strstr(start, "split RomFS parts") : NULL;
    L->loader_split_romfs = split && m3 && split < m3;
    const char *gnew = run ? rfind(run, m3, "save guard preflight passed: program ") : NULL;
    const char *gold = run ? rfind(run, m3, "save guard: account saves") : NULL;
    const char *ts = start ? strstr(start, ": titles ") : NULL;
    L->loader_titles[0] = L->loader_guard_program[0] = 0;
    if (ts && ts < m3) {
        ts += strlen(": titles ");
        size_t n = strcspn(ts, ";\r\n");
        snprintf(L->loader_titles, sizeof(L->loader_titles), "%.*s", (int)n, ts);
    }
    if (gnew) {
        const char *line_end = strpbrk(gnew, "\r\n");
        if (!line_end || line_end > m3) line_end = m3;
        const char *gp = strstr(gnew, "program ");
        const char *gu = strstr(gnew, "allowed user ");
        if (gp && gp < line_end && gu && gu < line_end) {
            L->loader_guard = true;
            snprintf(L->loader_guard_program, sizeof(L->loader_guard_program), "%.16s", gp + strlen("program "));
            snprintf(L->loader_guard_user, sizeof(L->loader_guard_user), "%.32s", gu + strlen("allowed user "));
        }
    } else if (gold) {  // compatibility with the older report wording
        const char *gp = strstr(gold, "of program ");
        const char *ge = strstr(gold, "every user except ");
        if (gp && gp < m3) snprintf(L->loader_guard_program, sizeof(L->loader_guard_program), "%.16s", gp + strlen("of program "));
        if (ge && ge < m3) {
            L->loader_guard = true;
            snprintf(L->loader_guard_user, sizeof(L->loader_guard_user), "%.32s", ge + strlen("every user except "));
        }
    }
    free(log);
    if (!L->loader_report[0]) return;
    bool dir = false;
    if (vfs_stat(VFS_SD, L->loader_report, &dir, NULL) != 0 || dir) return;
    VfsFile *f = vfs_open(VFS_SD, L->loader_report, false);
    if (f) { vfs_close(f); return; }  // readable: that loader is gone (rebooted since)
    L->loader = live ? LOADER_LIVE : LOADER_FIXED;
}

static void builtin_id(const Host *h, char *out, size_t n) {
    if (h->id == SEEDSOW_TITLE) snprintf(out, n, SEEDSOW_ID);
    else snprintf(out, n, HOST_ID_PREFIX "%s", h->hex);
}

static int host_platform_slot(uint64_t id) {
    unsigned family = (unsigned)(id >> 56);
    return family == 0x04 ? 0 : family == 0x01 ? 1 : -1;
}

static int game_platform_slot(const Game *g) {
    if (!g) return -1;
    if (g->switch2_edition) return 0;
    unsigned family = (unsigned)(g->title_id >> 56);
    return family == 0x04 ? 0 : family == 0x01 ? 1 : -1;
}

int lib_game_target_host_index(const Library *L, const Game *g) {
    if (!L || !g) return -1;
    if (g->builtin) return g->host >= 0 && g->host < L->hs.count ? g->host : -1;
    int platform = game_platform_slot(g);
    if (platform < 0) return L->host_chosen && L->host >= 0 && L->host < L->hs.count ? L->host : -1;
    int host = L->preferred_host[platform];
    if (host < 0 || host >= L->hs.count || host_platform_slot(L->hs.list[host].id) != platform) return -1;
    return host;
}

const Host *lib_game_target_host(const Library *L, const Game *g) {
    int host = lib_game_target_host_index(L, g);
    return host >= 0 ? &L->hs.list[host] : NULL;
}

static int host_fallback_for_platform(const Library *L, int platform, int exclude) {
    if (platform == 1) {
        int seedsow = hosts_find(&L->hs, SEEDSOW_TITLE);
        if (seedsow >= 0 && seedsow != exclude) return seedsow;
    }
    for (int i = 0; i < L->hs.count; i++)
        if (i != exclude && host_platform_slot(L->hs.list[i].id) == platform) return i;
    return -1;
}

// state.ini: host=<currently shown>, host_s2/host_s1=<preferred donor per platform>,
// active=<Seedsow's game>, active.<host>=<that donor's current game>.
static void read_state(Library *L) {
    char *state = read_text(VFS_SD, SS_ROOT "/state.ini", 8192);
    char v[24], key[32], preferred[2][24] = {{0}};
    L->host = 0;
    L->host_chosen = false;
    L->preferred_host[0] = L->preferred_host[1] = -1;
    if (state && ini_get(state, "host", v, sizeof(v)) && strlen(v) == 16) {
        int i = hosts_find(&L->hs, strtoull(v, NULL, 16));
        if (i >= 0) { L->host = i; L->host_chosen = true; }
    }
    if (state) {
        ini_get(state, "host_s2", preferred[0], sizeof(preferred[0]));
        ini_get(state, "host_s1", preferred[1], sizeof(preferred[1]));
    }
    for (int i = 0; state && i < L->hs.count; i++) {
        Host *h = &L->hs.list[i];
        if (h->id == SEEDSOW_TITLE) snprintf(key, sizeof(key), "active");
        else snprintf(key, sizeof(key), "active.%s", h->hex);
        ini_get(state, key, h->active_id, sizeof(h->active_id));
    }
    free(state);
    // no host picked yet: one that holds a game counts as picked; an image without host slots has
    // only Seedsow; otherwise the user picks (Hosts, -)
    for (int i = 0; !L->host_chosen && i < L->hs.count; i++)
        if (L->hs.list[i].active_id[0]) { L->host = i; L->host_chosen = true; }
    if (!L->hs.ini) L->host_chosen = true;

    for (int platform = 0; platform < 2; platform++) {
        int chosen = -1;
        if (strlen(preferred[platform]) == 16) {
            uint64_t id = strtoull(preferred[platform], NULL, 16);
            int candidate = hosts_find(&L->hs, id);
            if (candidate >= 0 && host_platform_slot(id) == platform) chosen = candidate;
        }
        if (chosen < 0 && L->host_chosen && L->host >= 0 && L->host < L->hs.count &&
            host_platform_slot(L->hs.list[L->host].id) == platform) chosen = L->host;
        if (chosen < 0) chosen = host_fallback_for_platform(L, platform, -1);
        L->preferred_host[platform] = chosen;
    }
}

static bool split_romfs_stats(const char *dir, int64_t *bytes, int *parts) {
    char meta_path[256];
    snprintf(meta_path, sizeof(meta_path), "%s/parts.ini", dir);
    char *meta = read_text(VFS_SD, meta_path, 4096);
    if (!meta) return false;
    int64_t format = ini_get_i64(meta, "format", -1);
    int64_t count = ini_get_i64(meta, "parts", -1);
    int64_t expected = ini_get_i64(meta, "size", -1);
    if (format != 1 || count < 1 || count > 16 || expected <= 0) { free(meta); return false; }
    VfsEntry *entries = NULL;
    int n = 0;
    if (vfs_list(VFS_SD, dir, &entries, &n) != 0) { free(meta); return false; }
    bool seen[16] = {0}, ok = true;
    int found = 0;
    int64_t sum = 0;
    for (int i = 0; i < n && ok; i++) {
        const char *name = entries[i].name;
        if (!strcmp(name, "parts.ini") || !strcmp(name, ".listing") || !strcmp(name, ".DS_Store") ||
            !strcmp(name, "Thumbs.db") || !strcmp(name, ".gitkeep")) continue;
        if (entries[i].is_dir || strlen(name) != 11 || memcmp(name, "part", 4) || memcmp(name + 7, ".bin", 4) ||
            name[4] < '0' || name[4] > '9' || name[5] < '0' || name[5] > '9' || name[6] < '0' || name[6] > '9') {
            ok = false; break;
        }
        int index = (name[4] - '0') * 100 + (name[5] - '0') * 10 + (name[6] - '0');
        if (index >= count || seen[index] || entries[i].size <= 0 || entries[i].size > INT64_C(3800000000)) {
            ok = false; break;
        }
        char key[16]; snprintf(key, sizeof(key), "part%03d", index);
        if (ini_get_i64(meta, key, -1) != entries[i].size || sum > INT64_MAX - entries[i].size) {
            ok = false; break;
        }
        seen[index] = true; found++; sum += entries[i].size;
    }
    if (found != count || sum != expected) ok = false;
    for (int i = 0; i < count && ok; i++) if (!seen[i]) ok = false;
    free(entries); free(meta);
    if (!ok) return false;
    if (bytes) *bytes = sum;
    if (parts) *parts = (int)count;
    return true;
}

static bool write_state(const Library *L) {
    char st[1600], when[32];
    plat_now(when, sizeof(when), false);
    int si = hosts_find(&L->hs, SEEDSOW_TITLE);
    size_t k = (size_t)snprintf(st, sizeof(st), "active=%s\n", si >= 0 ? L->hs.list[si].active_id : "");
    for (int i = 0; i < L->hs.count && k < sizeof(st); i++)
        if (L->hs.list[i].id != SEEDSOW_TITLE && L->hs.list[i].active_id[0])
            k += (size_t)snprintf(st + k, sizeof(st) - k, "active.%s=%s\n", L->hs.list[i].hex, L->hs.list[i].active_id);
    if (k < sizeof(st) && L->host_chosen) k += (size_t)snprintf(st + k, sizeof(st) - k, "host=%s\n", L->hs.list[L->host].hex);
    if (k < sizeof(st) && L->preferred_host[0] >= 0 && L->preferred_host[0] < L->hs.count)
        k += (size_t)snprintf(st + k, sizeof(st) - k, "host_s2=%s\n", L->hs.list[L->preferred_host[0]].hex);
    if (k < sizeof(st) && L->preferred_host[1] >= 0 && L->preferred_host[1] < L->hs.count)
        k += (size_t)snprintf(st + k, sizeof(st) - k, "host_s1=%s\n", L->hs.list[L->preferred_host[1]].hex);
    if (k < sizeof(st)) snprintf(st + k, sizeof(st) - k, "changed=%s\nby=SeedSwap\n", when);
    return write_text(VFS_SD, SS_ROOT "/state.ini", st);
}

const Host *lib_host(const Library *L) { return &L->hs.list[L->host]; }

const Host *lib_game_host(const Library *L, const Game *g) {
    return g->host >= 0 && g->host < L->hs.count ? &L->hs.list[g->host] : NULL;
}

static bool title_in(const char *list, const char *hex) {
    for (const char *p = list; (p = strstr(p, hex)); p += 16)
        if ((p == list || p[-1] == ' ' || p[-1] == ',') && (p[16] == 0 || p[16] == ',' || p[16] == ' ')) return true;
    return false;
}

void lib_load(Library *L) {
    lib_free(L);
    mkdirs(VFS_SD, SS_ROOT "/games");
    // loader capability: an install image built for switching on the console says so
    char *img = read_text(VFS_SD, INSTALL_DIR "/image.lua", 256 * 1024);
    L->live_sizes = img && strstr(img, "live_sizes = true");
    L->image_split_romfs = img && strstr(img, "split_romfs = true");
    L->image_guard_user[0] = L->image_guard_program[0] = 0;
    const char *gb = img ? strstr(img, "guard = {") : NULL;
    const char *gu = gb ? strstr(gb, "user = \"") : NULL;
    const char *gp = gb ? strstr(gb, "program = \"") : NULL;
    if (gu && strlen(gu + 8) >= 32) snprintf(L->image_guard_user, sizeof(L->image_guard_user), "%.32s", gu + 8);
    if (gp && strlen(gp + 11) >= 16) snprintf(L->image_guard_program, sizeof(L->image_guard_program), "%.16s", gp + 11);
    free(img);
    load_loader_state(L);
    // the hosts; the NPDMs the loader's reports hold for hosts that lack one
    hosts_load(&L->hs);
    hosts_import(&L->hs);
    for (int i = 0; i < L->hs.count; i++) hosts_request(&L->hs.list[i]);   // the loader fills it when that game starts
    read_state(L);
    save_set_title(L->hs.list[L->host].application_id ? L->hs.list[L->host].application_id : L->hs.list[L->host].id);
    // the play user: config.ini, else the loader guard's user; never the user SeedSwap runs on
    users_load(L);

    // games parked or described under /seedswap/games/<id>/
    VfsEntry *e;
    int n;
    if (vfs_list(VFS_SD, SS_ROOT "/games", &e, &n) == 0) {
        for (int i = 0; i < n && L->count < MAX_GAMES - HOSTS_MAX - L->hs.count; i++) {
            if (!e[i].is_dir) continue;
            if (!strcmp(e[i].name, SEEDSOW_ID) && hosts_find(&L->hs, SEEDSOW_TITLE) >= 0) continue;
            if (!strncmp(e[i].name, "host-", 5) && strlen(e[i].name) == 21) {
                uint64_t donor_id = strtoull(e[i].name + 5, NULL, 16);
                int donor_index = donor_id ? hosts_find(&L->hs, donor_id) : -1;
                if (donor_index >= 0) continue;
            }
            Game *g = &L->games[L->count++];
            memset(g, 0, sizeof(*g));
            g->host = -1;
            snprintf(g->language, sizeof(g->language), "auto");
            g->romfs_size = g->exefs_size = -1;
            char dir[256], p[300];
            snprintf(dir, sizeof(dir), SS_ROOT "/games/%s", e[i].name);
            snprintf(g->id, sizeof(g->id), "%s", e[i].name);
            snprintf(p, sizeof(p), "%s/game.ini", dir);
            char *ini = read_text(VFS_SD, p, 16384);
            if (ini) {
                ini_get(ini, "name", g->name, sizeof(g->name));
                ini_get(ini, "publisher", g->publisher, sizeof(g->publisher));
                ini_get(ini, "version", g->version, sizeof(g->version));
                ini_get(ini, "status", g->status, sizeof(g->status));
                ini_get(ini, "notes", g->notes, sizeof(g->notes));
                ini_get(ini, "source", g->source, sizeof(g->source));
                ini_get(ini, "added", g->added, sizeof(g->added));
                char tid[24];
                if (ini_get(ini, "title_id", tid, sizeof(tid)) && tid[0]) g->title_id = strtoull(tid, NULL, 16);
                g->romfs_size = ini_get_i64(ini, "romfs_size", -1);
                g->exefs_size = ini_get_i64(ini, "exefs_size", -1);
                char romfs_mode[32] = "";
                ini_get(ini, "romfs_mode", romfs_mode, sizeof(romfs_mode));
                g->romfs_split = !strcmp(romfs_mode, "split-image");
                // version_code is written by prepare_game.py; older entries only have "v<number>"
                g->version_code = ini_get_i64(ini, "version_code", version_code_from_text(g->version));
                ini_get(ini, "previous_version", g->prev_version, sizeof(g->prev_version));
                ini_get(ini, "dlc", g->dlc, sizeof(g->dlc));
                ini_get(ini, "dlc_names", g->dlc_names, sizeof(g->dlc_names));
                ini_get(ini, "target_npdm", g->target_npdm, sizeof(g->target_npdm));
                ini_get(ini, "target_npdm_sha256", g->target_npdm_sha256, sizeof(g->target_npdm_sha256));
                char supported[16] = "";
                if (ini_get(ini, "supported_languages", supported, sizeof(supported)) && supported[0])
                    g->supported_languages = (uint32_t)strtoul(supported, NULL, 16);
                char edition[24] = "", s2_flag[8] = "", upgrade[24] = "", upgrade_mode[24] = "", aoc_mount[32] = "";
                char dlc_signed[200] = "", aoc_verification[32] = "";
                ini_get(ini, "edition", edition, sizeof(edition));
                ini_get(ini, "switch2_edition", s2_flag, sizeof(s2_flag));
                ini_get(ini, "switch2_upgrade_pack", upgrade, sizeof(upgrade));
                ini_get(ini, "switch2_upgrade_pack_mode", upgrade_mode, sizeof(upgrade_mode));
                ini_get(ini, "aoc_mount", aoc_mount, sizeof(aoc_mount));
                ini_get(ini, "dlc_signed", dlc_signed, sizeof(dlc_signed));
                ini_get(ini, "aoc_verification", aoc_verification, sizeof(aoc_verification));
                bool signed_claim = id_list_has(dlc_signed, upgrade);
                g->aoc_verified = !strcmp(aoc_verification, "nca-verified") && signed_claim;
                // Local NUP AOC payloads remain explicitly unverified until their original NCA signatures
                // are independently checked; this is separate from the native Program 1 upgrade payload.
                g->aoc_local_unverified = !strcmp(aoc_verification, "local-unverified") ||
                                          (!aoc_verification[0] && signed_claim);
                uint64_t upgrade_id = strlen(upgrade) == 16 ? strtoull(upgrade, NULL, 16) : 0;
                g->switch2_upgrade_embedded = !strcmp(upgrade_mode, "program1") &&
                                              g->title_id && upgrade_id == g->title_id &&
                                              (g->title_id >> 56) == 0x04;
                g->switch2_edition = !strcmp(edition, "switch2") && !strcmp(s2_flag, "1") &&
                                     !strcmp(g->target_npdm, "target.npdm") && upgrade[0] && aoc_mount[0] &&
                                     ini_get_i64(ini, "aoc_sdk_patched", 0) > 0 &&
                                     (g->switch2_upgrade_embedded || id_list_has(g->dlc, upgrade)) &&
                                     (g->aoc_verified || g->aoc_local_unverified);
                char words[96] = "";
                ini_get(ini, "compat_words", words, sizeof(words));
                g->has_compat_words = cw_ini_parse(words, g->compat_words);
                g->save_need = ini_get_i64(ini, "save_size", 0);
                g->journal_need = ini_get_i64(ini, "save_journal", 0);
                char save_only[8] = "";
                ini_get(ini, "save_only", save_only, sizeof(save_only));
                g->save_only = !strcmp(save_only, "1");
                free(ini);
            } else g->version_code = -1;
            snprintf(p, sizeof(p), "%s/language.ini", dir);
            char *language_ini = read_text(VFS_SD, p, 4096);
            if (language_ini) {
                char language_version[32] = "";
                ini_get(language_ini, "language", g->language, sizeof(g->language));
                ini_get(language_ini, "version_code", language_version, sizeof(language_version));
                if (language_version[0] && strtoll(language_version, NULL, 10) != g->version_code)
                    snprintf(g->language, sizeof(g->language), "auto");
                free(language_ini);
            }
            if (!g->language[0]) snprintf(g->language, sizeof(g->language), "auto");
            if (!g->name[0]) memcpy(g->name, g->id, strlen(g->id) + 1);  // id[24] fits name[128]
            if (!g->title_id && strlen(g->id) == 16) g->title_id = strtoull(g->id, NULL, 16);  // ids are program ids
            int64_t rs = -1, es = -1, split_bytes = -1;
            int split_count = 0;
            bool d = false;
            snprintf(p, sizeof(p), "%s/romfs.bin", dir);
            bool has_r_image = vfs_stat(VFS_SD, p, &d, &rs) == 0 && !d;
            snprintf(p, sizeof(p), "%s/romfs.parts", dir);
            bool parts_dir = vfs_stat(VFS_SD, p, &d, NULL) == 0 && d;
            bool has_parts = parts_dir && split_romfs_stats(p, &split_bytes, &split_count) &&
                             (g->romfs_size <= 0 || g->romfs_size == split_bytes);
            snprintf(p, sizeof(p), "%s/exefs.nsp", dir);
            bool has_e = vfs_stat(VFS_SD, p, &d, &es) == 0 && !d;
            if (has_r_image && has_parts) {
                g->unknown = true;
                snprintf(g->notes, sizeof(g->notes), "Both romfs.bin and romfs.parts exist. Keep only one RomFS format.");
            } else {
                g->parked = (has_r_image || has_parts) && has_e;
                if (g->parked) { g->romfs_split = has_parts; g->romfs_size = has_parts ? split_bytes : rs; g->exefs_size = es; }
                else if (parts_dir && !has_parts) {
                    g->unknown = true;
                    snprintf(g->notes, sizeof(g->notes), "Split RomFS parts are incomplete or don't match parts.ini.");
                }
            }
            snprintf(p, sizeof(p), "%s/" DLC_KEPT_IMAGE, dir);
            g->dlc_removable = g->dlc[0] && vfs_stat(VFS_SD, p, &d, NULL) == 0;
            load_icon(g, dir);
            load_slot(L, g);
        }
        free(e);
    }

    // the hosts' folders
    bool d = false;
    for (int hi = 0; hi < L->hs.count; hi++) {
        Host *h = &L->hs.list[hi];
        char pr[128], pe[128];
        int64_t image_bytes = -1, split_bytes = -1, exefs_bytes = -1;
        int split_count = 0;
        snprintf(pr, sizeof(pr), "%s/romfs.bin", h->dir);
        bool has_r_image = vfs_stat(VFS_SD, pr, &d, &image_bytes) == 0 && !d;
        snprintf(pr, sizeof(pr), "%s/romfs.parts", h->dir);
        bool parts_dir = vfs_stat(VFS_SD, pr, &d, NULL) == 0 && d;
        bool has_parts = parts_dir && split_romfs_stats(pr, &split_bytes, &split_count);
        snprintf(pe, sizeof(pe), "%s/exefs.nsp", h->dir);
        bool has_e = vfs_stat(VFS_SD, pe, &d, &exefs_bytes) == 0 && !d;
        h->overlay_romfs_split = parts_dir;
        h->overlay_invalid = (parts_dir && !has_parts) || (has_r_image && parts_dir) ||
                             ((has_r_image || parts_dir) && !has_e);
        h->overlay_romfs = has_parts ? split_bytes : image_bytes;
        h->overlay_exefs = has_e ? exefs_bytes : -1;
        h->overlay_present = ((has_r_image || has_parts) && has_e) || h->overlay_invalid;
        if (!h->overlay_present) continue;
        Game *act = NULL;
        for (int i = 0; i < L->count; i++)
            if (!strcmp(L->games[i].id, h->active_id) && !L->games[i].parked && L->games[i].host < 0 && !L->games[i].unknown)
                act = &L->games[i];
        if (act && !h->overlay_invalid && act->romfs_split == h->overlay_romfs_split &&
            (act->romfs_size < 0 || act->romfs_size == h->overlay_romfs)) {
            act->host = hi;
            act->romfs_size = h->overlay_romfs;
            act->exefs_size = h->overlay_exefs;
            act->active = true;
        } else if (L->count < MAX_GAMES - L->hs.count) {
            Game *g = &L->games[L->count++];
            memset(g, 0, sizeof(*g));
            snprintf(g->id, sizeof(g->id), "unknown");
            g->version_code = -1;
            snprintf(g->name, sizeof(g->name), "Unrecognised game");
            if (h->overlay_invalid)
                snprintf(g->notes, sizeof(g->notes), "The host folder has an incomplete or conflicting RomFS payload. Check parts.ini and the switch journal.");
            else
                snprintf(g->notes, sizeof(g->notes),
                         "SeedSwap doesn't know the game in %s's folder (state.ini says \"%s\"). Push it again from the PC.",
                         h->name, h->active_id[0] ? h->active_id : "nothing");
            g->romfs_size = h->overlay_romfs;
            g->exefs_size = h->overlay_exefs;
            g->romfs_split = h->overlay_romfs_split;
            g->unknown = true;
            g->host = hi;
            g->active = true;
        }
    }
    Host *H = &L->hs.list[L->host];
    L->overlay_present = H->overlay_present;
    L->overlay_split_romfs = H->overlay_romfs_split;
    L->overlay_romfs = H->overlay_romfs;
    L->overlay_exefs = H->overlay_exefs;
    snprintf(L->active_id, sizeof(L->active_id), "%s", H->active_id);

    // Nintendo's compatibility patches: what is recorded for each game that has its files here
    L->patcher_present = compat_patcher_present();
    for (int i = 0; i < L->count; i++) {
        Game *g = &L->games[i];
        char exefs[256], gdir[160];
        if (compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) compat_load(exefs, gdir, &g->compat);
    }

    // Every registered donor is visible in Library. The preferred donor for each platform is
    // pinned at the top; the rest sort after ordinary games. A donor row uses the same save ID
    // as its old Save-only placeholder, so saved slots remain attached when a donor is re-added.
    for (int hi = 0; hi < L->hs.count && L->count < MAX_GAMES; hi++) {
        Host *self = &L->hs.list[hi];
        Game *s = &L->games[L->count++];
        memset(s, 0, sizeof(*s));
        builtin_id(self, s->id, sizeof(s->id));
        s->version_code = -1;
        s->romfs_size = s->exefs_size = -1;
        snprintf(s->name, sizeof(s->name), "%s", self->name);
        s->title_id = self->id;
        snprintf(s->publisher, sizeof(s->publisher), "Switch %s donor",
                 host_platform_slot(self->id) == 0 ? "2" : "1");
        snprintf(s->notes, sizeof(s->notes), "Donor host. Select it to view and use its own library.");
        s->builtin = true;
        s->host = hi;
        s->active = !self->overlay_present;
        int platform = host_platform_slot(self->id);
        s->pinned_donor = platform >= 0 && L->preferred_host[platform] == hi;
        load_slot(L, s);
    }

    qsort(L->games, (size_t)L->count, sizeof(Game), cmp_games);

    // Existing packages may predate icon extraction. If a matching title is installed, use its
    // Control Data icon and cache it beside the game's metadata for the next load.
    bool need_icon = false;
    for (int i = 0; i < L->count; i++) need_icon = need_icon || !L->games[i].icon_small.px;
    if (need_icon) {
        AppEntry *apps = malloc(INSTALLED_APPS_MAX * sizeof(AppEntry));
        int napps = apps ? apps_list(apps, INSTALLED_APPS_MAX) : -1;
        if (napps > 0) for (int i = 0; i < L->count; i++) {
            Game *g = &L->games[i];
            if (g->icon_small.px || !g->title_id) continue;
            char dir[256];
            uint64_t application_id = g->title_id;
            if (g->builtin && g->host >= 0 && g->host < L->hs.count) {
                snprintf(dir, sizeof(dir), HOSTS_DIR "/%s", L->hs.list[g->host].hex);
                application_id = L->hs.list[g->host].application_id;
            } else snprintf(dir, sizeof(dir), SS_ROOT "/games/%s", g->id);
            load_icon_from_installed(g, apps, napps, dir, application_id);
        }
        free(apps);
    }

    L->journal_pending = vfs_stat(VFS_SD, SS_ROOT "/journal.ini", &d, NULL) == 0;
    L->sd_free = vfs_free_space(VFS_SD);

    // which hosts the play user has a save for; the shown host's save
    Uid users[16];
    for (int hi = 0; hi < L->hs.count; hi++) {
        save_set_title(L->hs.list[hi].application_id ? L->hs.list[hi].application_id : L->hs.list[hi].id);
        int nu = save_list_users(users, 16);
        for (int i = 0; L->play_user_set && i < nu; i++)
            if (!memcmp(users[i].b, L->play_user.b, 16)) L->hs.list[hi].user_save = true;
    }
    save_set_title(H->application_id ? H->application_id : H->id);
    L->play_user_has_save = H->user_save;
    if (L->play_user_has_save && save_mount(&L->play_user, false) == 0) {
        L->current_save_ok = tree_stats(VFS_SAVE, "/", &L->current_save);
        save_unmount();
    }
    load_backups(L);
}

// Where a game's exefs.nsp is now (a host's folder or its own) and where SeedSwap keeps its records.
// False for entries that have no files or no program ID of their own.
static bool compat_paths(const Library *L, const Game *g, char *exefs, size_t en, char *gdir, size_t gn) {
    const Host *h = lib_game_host(L, g);
    if (g->builtin || g->unknown || !g->title_id || !(h || g->parked)) return false;
    snprintf(gdir, gn, SS_ROOT "/games/%s", g->id);
    if (h) snprintf(exefs, en, "%s/exefs.nsp", h->dir);
    else snprintf(exefs, en, "%s/exefs.nsp", gdir);
    return true;
}

// The image in a host's folder must carry that host's own signed NPDM: Loader refuses another's.
// Rewrites main.npdm when it is not the host's (hosts.h exefs_rehost); Nintendo's-patch records follow.
static bool fit_host(Library *L, int host, const Game *game, const char *exefs, ProgressFn cb, char *err, size_t errn) {
    const Host *h = &L->hs.list[host];
    const char *game_id = game ? game->id : "";
    bool switch2_edition = game && game->switch2_edition;
    uint8_t *cur = NULL, *npdm = NULL;
    size_t cn = 0, n = 0;
    if (h->id == SEEDSOW_TITLE) {
        // as before hosts: an image whose NPDM can't be read is moved as it is; one built for Seedsow
        // needs nothing (also when Seedsow's NPDM is nowhere else on the card)
        if (!exefs_read_npdm(exefs, &cur, &cn)) {
            app_log("%s: the code image's main.npdm can't be read; moved to Seedsow as it is", game_id);
            return true;
        }
        bool seedsow = host_npdm_valid(cur, cn);
        free(cur);
        if (seedsow) return true;
    }
    if (!hosts_npdm(h, &npdm, &n, err, errn)) return false;
    char gdir[160], old_key[17] = "", new_key[17] = "";
    snprintf(gdir, sizeof(gdir), SS_ROOT "/games/%s", game_id);
    uint8_t *identity_npdm = NULL;
    size_t identity_n = 0;
    if (switch2_edition) {
        char original_npdm[256];
        snprintf(original_npdm, sizeof(original_npdm), "%s/%s", gdir, game->target_npdm);
        if (!read_raw_npdm(original_npdm, &identity_npdm, &identity_n)) {
            free(npdm);
            snprintf(err, errn, "This Switch 2 Edition package is missing its preserved original target.npdm sidecar.");
            app_log("ERROR %s", err);
            return false;
        }
        /* The platform-aware ACID check runs in npdm_target_for_host_ok() below.
         * npdm_acid_signed() is strict when the Switch 2 modulus is absent from prod.keys;
         * npdm_target_for_host_ok() verifies it when available and otherwise records the
         * local-dump limitation, which is the intended policy for native Switch 2 targets. */
        if (npdm_program(identity_npdm, identity_n) != game->title_id) {
            free(identity_npdm);
            free(npdm);
            snprintf(err, errn, "The preserved original NPDM does not match this game's Title ID.");
            app_log("ERROR %s", err);
            return false;
        }
        if (strlen(game->target_npdm_sha256) != 64) {
            free(identity_npdm);
            free(npdm);
            snprintf(err, errn, "The Switch 2 Edition package has no valid target NPDM SHA-256 record.");
            app_log("ERROR %s", err);
            return false;
        }
        uint8_t target_hash[32];
        char target_hex[65];
        fsha256(identity_npdm, identity_n, target_hash);
        for (int i = 0; i < 32; i++) snprintf(target_hex + i * 2, 3, "%02x", target_hash[i]);
        target_hex[64] = 0;
        if (strcmp(target_hex, game->target_npdm_sha256)) {
            free(identity_npdm);
            free(npdm);
            snprintf(err, errn, "The preserved target.npdm does not match the SHA-256 recorded in game.ini.");
            app_log("ERROR %s", err);
            return false;
        }
        if (game->aoc_local_unverified)
            app_log("WARNING %s: Switch 2 Edition AOC data came from a local NUP dump; original NCA/NSP signatures were not independently verified",
                    game_id);
        PolicyLine policy[12];
        int npol = stage_policy(identity_npdm, identity_n, npdm, n, 0, h->name, policy, 12);
        for (int i = 0; i < npol; i++) {
            const char *level = policy[i].level == POLICY_BLOCKER ? "PROBLEM" :
                                policy[i].level == POLICY_WARNING ? "WARNING" : "NOTE";
            app_log("Switch 2 Edition policy %s: %s", level, policy[i].text);
            if (policy[i].level == POLICY_BLOCKER) {
                snprintf(err, errn, "This Switch 2 Edition cannot use %s: %s", h->name, policy[i].text);
                free(identity_npdm);
                free(npdm);
                return false;
            }
        }
    }
    bool have_key = compat_image_key(exefs, old_key), changed = false;
    bool ok = exefs_rehost(exefs, npdm, n, switch2_edition, identity_npdm, identity_n, &changed, cb, err, errn);
    free(identity_npdm);
    free(npdm);
    if (ok && changed) {
        app_log("%s: code image moved to host %s (%s)", game_id, h->hex, h->name);
        if (have_key && compat_image_key(exefs, new_key)) compat_rekey(gdir, old_key, new_key);
    }
    if (!ok) app_log("ERROR %s", err);
    return ok;
}

bool lib_compat_wanted(const Library *L, int idx) {
    const Game *g = &L->games[idx];
    // This compatibility patcher handles Switch 1 titles only.
    if ((g->title_id >> 56) == 0x04) return false;
    char exefs[256], gdir[160];
    return L->patcher_present && compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir)) &&
           (g->compat.state == COMPAT_ST_UNKNOWN || g->compat.state == COMPAT_ST_PENDING);
}

bool lib_compat(Library *L, int idx, bool apply, ProgressFn cb, char *err, size_t errn) {
    Game *g = &L->games[idx];
    if (strcmp(g->language, "auto")) {
        snprintf(err, errn, "Restore Automatic language for this game before changing Nintendo compatibility patches.");
        return false;
    }
    if ((g->title_id >> 56) == 0x04) {
        snprintf(err, errn, "The compatibility patcher is Switch 1-only; native Switch 2 titles are left untouched.");
        return false;
    }
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) {
        snprintf(err, errn, "This entry has no game files of its own on the SD card.");
        return false;
    }
    return compat_run(exefs, gdir, g->title_id, apply, &g->compat, cb, err, errn);
}

bool lib_compat_revert(Library *L, int idx, char *err, size_t errn) {
    Game *g = &L->games[idx];
    if (strcmp(g->language, "auto")) {
        snprintf(err, errn, "Restore Automatic language for this game before reverting Nintendo compatibility patches.");
        return false;
    }
    if ((g->title_id >> 56) == 0x04) {
        snprintf(err, errn, "The compatibility patcher is Switch 1-only; native Switch 2 titles are left untouched.");
        return false;
    }
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) {
        snprintf(err, errn, "This entry has no game files of its own on the SD card.");
        return false;
    }
    if (!compat_revert(exefs, gdir, &g->compat, err, errn)) return false;
    // the image put back may have been made for another host
    return g->host < 0 || fit_host(L, g->host, g, exefs, NULL, err, errn);
}

bool lib_language_set(Library *L, int idx, const char *tag, ProgressFn cb, char *err, size_t errn) {
    if (err && errn) err[0] = 0;
    if (!L || idx < 0 || idx >= L->count || !tag || !tag[0]) {
        snprintf(err, errn, "The selected game or language is no longer available.");
        return false;
    }
    Game *g = &L->games[idx];
    if (strcmp(tag, "auto")) {
        uint64_t code = fixes_language_code(tag);
        uint32_t flag = fixes_language_flag(tag);
        if (!code) {
            snprintf(err, errn, "Unknown language code: %s", tag);
            return false;
        }
        if (g->supported_languages && (!flag || !(g->supported_languages & flag))) {
            snprintf(err, errn, "%s is not listed as a supported language for this game.", tag);
            return false;
        }
        if ((g->title_id >> 56) != 0x04 && lib_compat_wanted(L, idx)) {
            snprintf(err, errn, "Apply the Switch 1 compatibility patches first, then set the language. This keeps both patches reversible.");
            return false;
        }
    }
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) {
        snprintf(err, errn, "This entry has no game ExeFS on the SD card.");
        return false;
    }
    if (!language_set(exefs, gdir, tag, g->version_code, cb, err, errn)) return false;
    snprintf(g->language, sizeof(g->language), "%s", tag);
    compat_load(exefs, gdir, &g->compat);
    app_log("game language set: %s -> %s", g->id, tag);
    return true;
}

const char *lib_dlc_blocker(const Library *L, int idx) {
    const Game *g = &L->games[idx];
    if (g->romfs_split) return g->switch2_edition
        ? "The Switch 2 Edition Upgrade Pack is already built in. Adding or removing DLC for split RomFS packages isn't supported yet."
        : "DLC operations for split RomFS packages aren't supported yet.";
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) return "This entry has no game files of its own on the SD card.";
    if (L->journal_pending) return "The last switch didn't finish. Check the Log tab first.";
    if (g->host >= 0 && L->loader == LOADER_FIXED)
        return "Reboot first, or switch to another game, add it, and switch back.";
    if (g->host >= 0 && L->loader == LOADER_OFF && !L->live_sizes)
        return "This loader can't handle the game changing size. Use the PC tools for this game.";
    return NULL;
}

bool lib_dlc_built_in(const Game *g, uint64_t dlc_title_id) {
    char want[20];
    snprintf(want, sizeof(want), "%016llx", (unsigned long long)dlc_title_id);
    for (const char *p = g->dlc; (p = strstr(p, want)); p += 16)
        if ((p == g->dlc || p[-1] == ',') && (p[16] == 0 || p[16] == ',')) return true;
    return false;
}

bool lib_dlc_add(Library *L, int idx, const char *nsp_path, const char *keys_path, const char *const *siblings,
                 int nsiblings, ProgressFn cb, DlcResult *res, char *err, size_t errn) {
    Game *g = &L->games[idx];
    const char *why = lib_dlc_blocker(L, idx);
    if (why) {
        snprintf(err, errn, "%s", why);
        return false;
    }
    char gdir[160], folder[160];
    const Host *h = lib_game_host(L, g);
    snprintf(gdir, sizeof(gdir), SS_ROOT "/games/%s", g->id);
    snprintf(folder, sizeof(folder), "%s", h ? h->dir : gdir);
    return dlc_add(nsp_path, keys_path, folder, gdir, g->title_id, g->version_code, siblings, nsiblings, cb, res, err,
                   errn);
}

bool lib_dlc_remove(Library *L, int idx, char *err, size_t errn) {
    Game *g = &L->games[idx];
    if (g->romfs_split) { snprintf(err, errn, "DLC operations for split RomFS packages aren't supported yet."); return false; }
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) {
        snprintf(err, errn, "This entry has no game files of its own on the SD card.");
        return false;
    }
    const Host *h = lib_game_host(L, g);
    if (!dlc_remove(h ? h->dir : gdir, gdir, err, errn)) return false;
    // the image without DLC may have been made for another host
    return !h || fit_host(L, g->host, g, exefs, NULL, err, errn);
}

// moving: game idx is in another host and would come here with lib_move (legacy/manual move).
// Normal switching always resolves the game's own platform to its preferred donor.
static const char *switch_blocker(const Library *L, int idx, bool moving) {
    static char why[320];
    if (!L || idx < 0 || idx >= L->count) return "The selected game is no longer in the library.";
    const Game *g = &L->games[idx];
    int host_index = moving ? L->host : lib_game_target_host_index(L, g);
    if (host_index < 0 || host_index >= L->hs.count) {
        int platform = game_platform_slot(g);
        return platform == 0 ? "No Switch 2 donor is configured. Add or choose one in Hosts (-)."
             : platform == 1 ? "No Switch 1 donor is configured. Add or choose one in Hosts (-)."
             : "No donor is configured. Choose one in Hosts (-).";
    }
    const Host *H = &L->hs.list[host_index];
    if (g->save_only) return "Only this game's saved data remains. Convert the game again before switching to it.";
    if (!g->builtin) {
        int game_platform = game_platform_slot(g), donor_platform = host_platform_slot(H->id);
        if (game_platform >= 0 && donor_platform != game_platform)
            return game_platform == 0 ? "A native Switch 2 game needs a native Switch 2 donor." :
                                        "A Switch 1 game needs a Switch 1 donor unless it is a prepared Switch 2 Edition.";
    }
    if (g->active) {
        snprintf(why, sizeof(why), "This game is already active in %s.", H->name);
        return why;
    }
    if (!moving && !g->builtin && g->host >= 0 && g->host != host_index) {
        snprintf(why, sizeof(why), "It's already in %s. Switch it back to that donor first.", L->hs.list[g->host].name);
        return why;
    }
    if (L->journal_pending) return "The last switch didn't finish. Check the Log tab first.";
    if (L->loader == LOADER_FIXED) return "Restart and run the launcher (A) first.";
    if (L->loader == LOADER_OFF && !L->live_sizes) return "This loader can't switch games. Install the newer loader.";
    if (g->romfs_split && L->loader == LOADER_LIVE && !L->loader_split_romfs)
        return "The loader in memory doesn't support split RomFS. Restart and run the updated launcher (A) first.";
    if (g->romfs_split && L->loader != LOADER_LIVE && !L->image_split_romfs)
        return "The install image doesn't support split RomFS. Install the updated loader image first.";
    if (L->loader == LOADER_LIVE && L->loader_titles[0] && !title_in(L->loader_titles, H->hex))
        return "Restart and run the launcher (A) first.";
    const char *gprog = L->loader == LOADER_LIVE ? L->loader_guard_program : L->image_guard_program;
    if (!g->builtin && gprog[0] && strcmp(gprog, "ffffffffffffffff") && strcmp(gprog, H->hex)) {
        snprintf(why, sizeof(why), "The loader's save guard doesn't cover %s. Install the image with host slots.", H->name);
        return why;
    }
    if (!L->play_user_set) return "Choose who plays first: Saves tab, Y.";
    const char *guard = L->loader == LOADER_LIVE ? (L->loader_guard ? L->loader_guard_user : "") : L->image_guard_user;
    if (users_guard_follows() && users_guard_differs(L->play_user_hex)) {
        snprintf(why, sizeof(why), "The loader isn't set up for %s yet. Choose the play user again in Saves (Y).",
                 L->play_user_name);
        return why;
    }
    if (guard[0] && strcmp(guard, L->play_user_hex)) {
        if (!users_guard_follows())
            return "The loader is set up for a different user than the play user. Pick that user in Saves (Y).";
        snprintf(why, sizeof(why), "Restart and run the launcher (A) so the loader is set up for %s.", L->play_user_name);
        return why;
    }
    int active = lib_active_for_host(L, host_index);
    if (active >= 0 && L->games[active].unknown)
        return "The active game isn't known to SeedSwap. Push it again from the PC first so it isn't lost.";
    if (!g->builtin && !g->parked && !moving) return "This game's files are missing from the SD card.";
    if (uid_protected(&L->play_user)) return "The play user can't be used. Pick another in Saves (Y).";
    if (!H->user_save) {
        snprintf(why, sizeof(why), "Start %s once on the play user first.", H->name);
        return why;
    }
    if (!g->builtin && !H->npdm) {
        snprintf(why, sizeof(why), "Start %s once from the HOME menu, then open SeedSwap again. If it still says this, "
                 "restart and run the launcher (A) first.", H->name);
        return why;
    }
    return NULL;
}

const char *lib_switch_blocker(const Library *L, int idx) { return switch_blocker(L, idx, false); }

bool lib_host_served(const Library *L, const Host *h) {
    return L->loader != LOADER_LIVE || !L->loader_titles[0] || title_in(L->loader_titles, h->hex);
}

const char *lib_move_blocker(const Library *L, int idx) {
    static char why[320];
    const Game *g = &L->games[idx];
    if (g->builtin || g->unknown || g->host < 0 || g->host == L->host || g->host >= L->hs.count)
        return "This game can't be moved.";
    const Host *from = &L->hs.list[g->host];
    if (L->loader == LOADER_LIVE && L->loader_titles[0] && !title_in(L->loader_titles, from->hex))
        return "Restart and run the launcher (A) first.";
    if (!from->user_save) {
        snprintf(why, sizeof(why), "The play user has no %s save, so its save can't be taken out.", from->name);
        return why;
    }
    return switch_blocker(L, idx, true);
}

static int builtin_index(const Library *L) {
    for (int i = 0; i < L->count; i++)
        if (L->games[i].builtin && L->games[i].host == L->host) return i;
    return -1;
}

static int game_index(const Library *L, const char *id) {
    for (int i = 0; i < L->count; i++)
        if (!L->games[i].builtin && !strcmp(L->games[i].id, id)) return i;
    return -1;
}

bool lib_move(Library *L, int idx, ProgressFn cb, char *err, size_t errn) {
    const char *why = lib_move_blocker(L, idx);
    if (why) { snprintf(err, errn, "%s", why); return false; }
    char id[24], name[128], from_name[64], to_name[64];
    snprintf(id, sizeof(id), "%s", L->games[idx].id);
    snprintf(name, sizeof(name), "%s", L->games[idx].name);
    int from = L->games[idx].host, to = L->host;
    snprintf(from_name, sizeof(from_name), "%s", L->hs.list[from].name);
    snprintf(to_name, sizeof(to_name), "%s", L->hs.list[to].name);
    app_log("move %s from %s to %s", id, L->hs.list[from].hex, L->hs.list[to].hex);
    char extra[120];
    if (lib_host_adds_settings(&L->games[idx], &L->hs.list[to], extra, sizeof(extra)))
        app_log("%s adds Nintendo's settings %s", L->hs.list[to].hex, extra);
    // 1. its host back to itself: the game's files go to SeedSwap's folder, its save to its slot
    lib_set_host(L, from);
    int b = builtin_index(L);
    char e1[300] = "";
    bool ok = b >= 0 && lib_switch(L, b, cb, e1, sizeof(e1));
    if (!ok) {
        lib_set_host(L, to);
        snprintf(err, errn, "%s couldn't leave %s: %s", name, from_name, e1[0] ? e1 : "its host has no entry of its own.");
        app_log("ERROR %s", err);
        return false;
    }
    // 2. into the host shown
    lib_set_host(L, to);
    int k = game_index(L, id);
    char e2[300] = "";
    ok = k >= 0 && lib_switch(L, k, cb, e2, sizeof(e2));
    if (!ok) {
        snprintf(err, errn, "%s left %s but didn't go into %s: %s\n\nIts files and save are kept; switch to it again "
                 "when that is sorted.", name, from_name, to_name, e2[0] ? e2 : "it's no longer in the library.");
        app_log("ERROR %s", err);
        return false;
    }
    app_log("moved %s to %s", id, L->hs.list[L->host].hex);
    return true;
}

static void fail(char *err, size_t n, const char *what) {
    snprintf(err, n, "%s: %s", what, vfs_last_error());
    app_log("ERROR %s", err);
}

// Copy the play user's save to SD:/seedswap/backups/<stamp>-<game>-<uid8>/
static bool backup_save(Library *L, char *out_dir, size_t on, ProgressFn cb, char *err, size_t errn) {
    if (!L->play_user_set) { snprintf(err, errn, "No play user is chosen (Saves tab, Y)."); return false; }
    if (uid_protected(&L->play_user)) { snprintf(err, errn, "refused: protected user"); return false; }
    char stamp[24];
    plat_now(stamp, sizeof(stamp), true);
    int a = lib_active(L);
    snprintf(out_dir, on, SS_ROOT "/backups/%s-%s-%.8s", stamp, a >= 0 ? L->games[a].id : "unknown", L->play_user_hex);
    if (save_mount(&L->play_user, false) != 0) { fail(err, errn, "open the save"); return false; }
    TreeStats st = {0};
    tree_stats(VFS_SAVE, "/", &st);
    int64_t done = 0;
    bool ok = mkdirs(VFS_SD, out_dir) && copy_tree(VFS_SAVE, "/", VFS_SD, out_dir, st.bytes, &done, cb);
    save_unmount();
    TreeStats chk = {0};
    if (ok) ok = tree_stats(VFS_SD, out_dir, &chk) && chk.files == st.files && chk.bytes == st.bytes;
    if (!ok) { fail(err, errn, "back up the save"); return false; }
    app_log("backup %s: %d files, %lld bytes", out_dir, st.files, (long long)st.bytes);
    return true;
}

static int64_t mib_up(int64_t n) { return (n + 0xFFFFF) & ~(int64_t)0xFFFFF; }

// The play user's save must hold what game g may grow to (game.ini save_size, save_journal) and the
// tree at src; its journal must hold the largest file in it, since a file is written within one commit.
// A smaller save is made bigger (it can't be made smaller again). *journal: its journal size afterwards
// (0 when the console can't tell; then the save is written in one commit, as before).
static bool ensure_save_room(Library *L, const Game *g, const char *src, int64_t *journal, char *err, size_t errn) {
    *journal = 0;
    int64_t blocks = 0, largest = 0, data = 0, jour = 0;
    if (src && !tree_save_room(VFS_SD, src, &blocks, &largest)) { fail(err, errn, "read the saved slot"); return false; }
    int64_t need_d = mib_up(blocks + (1 << 20)), need_j = mib_up(largest + (1 << 20));
    if (g && g->save_need > need_d) need_d = mib_up(g->save_need);
    if (g && g->journal_need > need_j) need_j = mib_up(g->journal_need);
    if (save_get_size(&L->play_user, &data, &jour) != 0) {
        app_log("the save's size can't be read (%s); writing it as before", vfs_last_error());
        return true;
    }
    if (need_d <= data && need_j <= jour) {
        *journal = jour;
        return true;
    }
    int64_t to_d = need_d > data ? need_d : data, to_j = need_j > jour ? need_j : jour;
    if (save_extend(&L->play_user, to_d, to_j) != 0 || save_get_size(&L->play_user, &data, &jour) != 0 ||
        data < to_d || jour < to_j) {
        snprintf(err, errn, "This game needs a bigger save (%lld + %lld MiB) and the play user's %s save couldn't be "
                 "made bigger: %s. If the console's storage is full, free some space and try again.",
                 (long long)(to_d >> 20), (long long)(to_j >> 20), lib_host(L)->name, vfs_last_error());
        app_log("ERROR %s", err);
        return false;
    }
    app_log("save of %.8s made bigger for %s: now %lld + %lld MiB", L->play_user_hex, g ? g->id : "a backup",
            (long long)(data >> 20), (long long)(jour >> 20));
    *journal = jour;
    return true;
}

// Replace the play user's save with the tree at src (NULL = empty), for game g (NULL: not known);
// verify. Written in parts that each fit the save's journal, each committed.
static bool restore_save(Library *L, const Game *g, const char *src, ProgressFn cb, char *err, size_t errn) {
    if (!L->play_user_set) { snprintf(err, errn, "No play user is chosen (Saves tab, Y)."); return false; }
    if (uid_protected(&L->play_user)) { snprintf(err, errn, "refused: protected user"); return false; }
    TreeStats want = {0};
    if (src && !tree_stats(VFS_SD, src, &want)) { fail(err, errn, "read the saved slot"); return false; }
    int64_t journal = 0;
    if (!ensure_save_room(L, g, src, &journal, err, errn)) return false;
    if (save_mount(&L->play_user, true) != 0) { fail(err, errn, "open the save for writing"); return false; }
    int64_t done = 0, budget = journal > (2 << 20) ? journal - (1 << 20) : 0;
    bool ok = clear_dir(VFS_SAVE, "/") && (budget <= 0 || save_commit() == 0) &&
              (!src || copy_tree_commit(VFS_SD, src, VFS_SAVE, "/", want.bytes, &done, cb, budget, save_commit)) &&
              save_commit() == 0;
    save_unmount();
    if (!ok) { fail(err, errn, "write the save"); return false; }
    TreeStats got = {0};
    if (save_mount(&L->play_user, false) == 0) {
        tree_stats(VFS_SAVE, "/", &got);
        save_unmount();
    }
    if (got.files != want.files || got.bytes != want.bytes) {
        snprintf(err, errn, "save check failed: %d files/%lld B, expected %d/%lld", got.files, (long long)got.bytes,
                 want.files, (long long)want.bytes);
        app_log("ERROR %s", err);
        return false;
    }
    return true;
}

static void prune_backups(Library *L, int keep) {
    load_backups(L);
    for (int i = keep; i < L->backup_count; i++) {
        char p[256];
        snprintf(p, sizeof(p), SS_ROOT "/backups/%s", L->backups[i].dir);
        vfs_rmtree(VFS_SD, p);
    }
    load_backups(L);
}

bool saves_backup_now(Library *L, const char *why, ProgressFn cb, char *err, size_t errn) {
    char dir[256];
    if (!L->play_user_set) { snprintf(err, errn, "No play user is chosen (Saves tab, Y)."); return false; }
    if (uid_protected(&L->play_user)) { snprintf(err, errn, "refused: protected user"); return false; }
    if (!L->play_user_has_save) { snprintf(err, errn, "The play user has no %s save.", lib_host(L)->name); return false; }
    bool ok = backup_save(L, dir, sizeof(dir), cb, err, errn);
    if (ok) app_log("backup (%s) done", why);
    prune_backups(L, 30);
    return ok;
}

bool saves_restore(Library *L, int bi, ProgressFn cb, char *err, size_t errn) {
    if (bi < 0 || bi >= L->backup_count) return false;
    char src[256], safety[256];
    snprintf(src, sizeof(src), SS_ROOT "/backups/%s", L->backups[bi].dir);
    app_log("restore %s into the save of %s", src, L->play_user_hex);
    if (!backup_save(L, safety, sizeof(safety), cb, err, errn)) return false;
    int a = lib_active(L);
    const Game *g = a >= 0 ? &L->games[a] : NULL;
    if (!restore_save(L, g, src, cb, err, errn)) {
        char e2[160];
        restore_save(L, g, safety, cb, e2, sizeof(e2));
        app_log("restore failed; put back %s", safety);
        return false;
    }
    app_log("restore done (safety backup %s)", safety);
    return true;
}

bool lib_host_adds_settings(const Game *g, const Host *H, char *desc, size_t n) {
    CompatWords host, own;
    char why[200];
    desc[0] = 0;
    if (g->builtin || !g->title_id || cw_for_game(H->id, H->id, 0, &host, why, sizeof(why)) != CW_FOUND) return false;
    uint64_t game[CW_FIELDS] = {0}, extra[CW_FIELDS];
    if (g->has_compat_words) memcpy(game, g->compat_words, sizeof(game));
    else if (cw_for_game(g->title_id, g->title_id, g->version_code > 0 ? (uint64_t)g->version_code : 0, &own, why,
                         sizeof(why)) == CW_FOUND)
        memcpy(game, own.words, sizeof(game));
    bool any = false;
    for (int i = 0; i < CW_FIELDS; i++) {
        extra[i] = host.words[i] & ~game[i];
        any = any || extra[i];
    }
    if (any) cw_describe(extra, desc, n);
    return any;
}

static bool move_game_payload(const char *from, const char *to, bool split_romfs) {
    char a[256], b[256];
    snprintf(a, sizeof(a), "%s/exefs.nsp", from);
    snprintf(b, sizeof(b), "%s/exefs.nsp", to);
    if (vfs_rename(VFS_SD, a, b) != 0) return false;
    const char *romfs = split_romfs ? "romfs.parts" : "romfs.bin";
    snprintf(a, sizeof(a), "%s/%s", from, romfs);
    snprintf(b, sizeof(b), "%s/%s", to, romfs);
    return vfs_rename(VFS_SD, a, b) == 0;
}

bool lib_switch(Library *L, int idx, ProgressFn cb, char *err, size_t errn) {
    if (!L || idx < 0 || idx >= L->count) { snprintf(err, errn, "The selected game is no longer in the library."); return false; }
    char selected_id[24];
    bool selected_builtin = L->games[idx].builtin;
    snprintf(selected_id, sizeof(selected_id), "%s", L->games[idx].id);
    if (L->games[idx].active) { snprintf(err, errn, "This game is already active in its donor."); return false; }
    int target_host = lib_game_target_host_index(L, &L->games[idx]);
    if (target_host < 0 || target_host >= L->hs.count) {
        snprintf(err, errn, "No donor is configured for this game's platform.");
        return false;
    }
    // Change only the internal save context. The game ID selects the preferred donor automatically.
    if (target_host != L->host) {
        lib_set_host(L, target_host);
        idx = -1;
        for (int i = 0; i < L->count; i++)
            if (L->games[i].builtin == selected_builtin && !strcmp(L->games[i].id, selected_id)) { idx = i; break; }
        if (idx < 0) { snprintf(err, errn, "The selected game disappeared while loading its platform donor."); return false; }
    }
    const char *why = lib_switch_blocker(L, idx);
    if (why) { snprintf(err, errn, "%s", why); return false; }
    int ai = lib_active(L);
    Game *from = ai >= 0 ? &L->games[ai] : NULL, *to = &L->games[idx];
    Host *H = &L->hs.list[L->host];
    app_log("switch %s -> %s in %s (user %s)", from ? from->id : "-", to->id, H->hex, L->play_user_hex);
    char extra[120];
    if (lib_host_adds_settings(to, H, extra, sizeof(extra))) app_log("%s adds Nintendo's settings %s", H->hex, extra);
    L->switch_note[0] = 0;
    L->switch_backed_up = false;

    // 0. the incoming game's code: the host's own patches must not touch it, and it must carry the host's NPDM
    if (!to->builtin) {
        char gdir[160], exefs[200];
        snprintf(gdir, sizeof(gdir), SS_ROOT "/games/%s", to->id);
        snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", gdir);
        int changes = 0;
        char e2[300] = "";
        if ((H->id >> 56) == 0x01) {
            if (!hosts_patch_check(exefs, gdir, H->id, &changes, cb, e2, sizeof(e2))) {
                app_log("host patch check: %s", e2);
                snprintf(L->switch_note, sizeof(L->switch_note), "%s", e2);
            } else if (changes) {
                snprintf(err, errn, "%s has Nintendo patches of its own that would change this game's code. Use another host "
                         "for it.", H->name);
                app_log("ERROR %s", err);
                return false;
            }
        } else {
            app_log("native Switch 2 Host %s: skip Switch 1 compatibility-patch conflict check", H->hex);
        }
        if (!fit_host(L, L->host, to, exefs, cb, err, errn)) return false;
    }

    // 1. saves: back up, keep the outgoing game's slot, load the incoming game's slot
    char backup[256], slot_from[256], slot_to[256], tmp[300];
    if (!backup_save(L, backup, sizeof(backup), cb, err, errn)) return false;
    L->switch_backed_up = true;
    if (from) {
        slot_path(L, from->id, slot_from, sizeof(slot_from));
        snprintf(tmp, sizeof(tmp), "%s.new", slot_from);
        vfs_rmtree(VFS_SD, tmp);
        int64_t done = 0;
        TreeStats st = {0};
        tree_stats(VFS_SD, backup, &st);
        if (!copy_tree(VFS_SD, backup, VFS_SD, tmp, st.bytes, &done, cb)) { fail(err, errn, "keep the outgoing save"); return false; }
        vfs_rmtree(VFS_SD, slot_from);
        if (vfs_rename(VFS_SD, tmp, slot_from) != 0) { fail(err, errn, "store the outgoing save"); return false; }
    }
    slot_path(L, to->id, slot_to, sizeof(slot_to));
    bool dir = false;
    bool has_slot = vfs_stat(VFS_SD, slot_to, &dir, NULL) == 0 && dir;
    if (!restore_save(L, to, has_slot ? slot_to : NULL, cb, err, errn)) {
        char e2[160];
        restore_save(L, from, backup, cb, e2, sizeof(e2));
        return false;
    }

    // 2. files, with a journal in case the console stops half way
    char j[512];
    snprintf(j, sizeof(j), "from=%s\nto=%s\nbackup=%s\nfrom_romfs=%s\nto_romfs=%s\n",
             from ? from->id : "", to->id, backup,
             from && !from->builtin ? (from->romfs_split ? "romfs.parts" : "romfs.bin") : "",
             !to->builtin ? (to->romfs_split ? "romfs.parts" : "romfs.bin") : "");
    write_text(VFS_SD, SS_ROOT "/journal.ini", j);
    bool ok = true;
    if (from && !from->builtin) {
        char gdir[160];
        snprintf(gdir, sizeof(gdir), SS_ROOT "/games/%s", from->id);
        mkdirs(VFS_SD, gdir);
        ok = move_game_payload(H->dir, gdir, from->romfs_split);
    }
    if (ok && !to->builtin) {
        char gdir[160];
        snprintf(gdir, sizeof(gdir), SS_ROOT "/games/%s", to->id);
        mkdirs(VFS_SD, H->dir);
        ok = move_game_payload(gdir, H->dir, to->romfs_split);
    }
    if (!ok) { fail(err, errn, "move the game files (journal kept)"); return false; }
    snprintf(H->active_id, sizeof(H->active_id), "%s", selected_id);
    write_state(L);
    vfs_delete(VFS_SD, SS_ROOT "/journal.ini");
    prune_backups(L, 30);
    app_log("switch done: %s is active in %s", to->id, H->hex);

    // The incoming game gets Nintendo's patches now if it has not had its look yet. A failure here
    // does not undo the switch: the game is as playable as it was before.
    if (!to->builtin && to->title_id && (to->title_id >> 56) == 0x01 && compat_patcher_present()) {
        char gdir[160], e2[300] = "", exefs[96];
        CompatInfo info;
        snprintf(gdir, sizeof(gdir), SS_ROOT "/games/%s", to->id);
        snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", H->dir);
        compat_load(exefs, gdir, &info);
        if (info.state == COMPAT_ST_UNKNOWN || info.state == COMPAT_ST_PENDING) {
            if (compat_run(exefs, gdir, to->title_id, true, &info, cb, e2, sizeof(e2))) {
                if (info.state == COMPAT_ST_APPLIED)
                    snprintf(L->switch_note, sizeof(L->switch_note),
                             "Nintendo's compatibility patches were applied to it (%d instruction%s).", info.changes,
                             info.changes == 1 ? "" : "s");
            } else {
                snprintf(L->switch_note, sizeof(L->switch_note), "Nintendo's compatibility patches could not be applied: %s", e2);
            }
        }
    }
    return true;
}

bool lib_unload_host(Library *L, int game_idx, ProgressFn cb, char *err, size_t errn) {
    if (!L || game_idx < 0 || game_idx >= L->count) {
        snprintf(err, errn, "The selected game is no longer in the library.");
        return false;
    }
    const Game *game = &L->games[game_idx];
    if (game->builtin || !game->active || game->host < 0 || game->host >= L->hs.count) {
        snprintf(err, errn, "This game is not currently loaded into a host.");
        return false;
    }
    int donor = -1;
    for (int i = 0; i < L->count; i++)
        if (L->games[i].builtin && L->games[i].host == game->host) { donor = i; break; }
    if (donor < 0) {
        snprintf(err, errn, "The original donor entry for this host is missing.");
        return false;
    }
    app_log("unload %s from host %s", game->id, L->hs.list[game->host].hex);
    return lib_switch(L, donor, cb, err, errn);
}

// ---- hosts

void lib_set_host(Library *L, int host) {
    if (host < 0 || host >= L->hs.count || (host == L->host && L->host_chosen)) return;
    L->host = host;
    L->host_chosen = true;
    int platform = host_platform_slot(L->hs.list[host].id);
    if (platform >= 0) L->preferred_host[platform] = host;
    write_state(L);
    app_log("showing host %s (%s)", L->hs.list[host].hex, L->hs.list[host].name);
    lib_load(L);
}

int lib_host_candidates(const Library *L, AppEntry *out, int max) {
    AppEntry *all = malloc(INSTALLED_APPS_MAX * sizeof(AppEntry));
    if (!all) return -1;
    int n = apps_list(all, INSTALLED_APPS_MAX), k = 0, named = 0, unnamed = 0;
    if (n < 0) { free(all); return -1; }
    for (int i = 0; i < n && k < max; i++) {
        uint64_t program_id = all[i].id;
        unsigned family = (unsigned)(program_id >> 56);
        // Both platform families can be Hosts. The later game/Host compatibility checks
        // prevent cross-platform pairing (except a verified Switch 2 Edition package).
        if ((family != 0x01 && family != 0x04) || (program_id & 0xfff) ||
            hosts_find(&L->hs, program_id) >= 0) continue;
        out[k++] = all[i];
        if (all[i].name[0]) named++;
        else {
            unnamed++;
            app_log("installed title name unavailable: application=%016llx program=%016llx platform=%d",
                    (unsigned long long)all[i].application_id, (unsigned long long)program_id, all[i].platform);
        }
    }
    app_log("host candidates: %d unregistered installed title(s) shown (%d named, %d without control-data titles)",
            k, named, unnamed);
    free(all);
    return k;
}

bool lib_host_add(Library *L, uint64_t id, uint64_t application_id, const char *name, char *err, size_t errn) {
    if (!L->hs.ini || !L->hs.spare_count) {
        snprintf(err, errn, "The install image has no free host slot. Build one with more slots on the PC "
                 "(build_host_image.py).");
        return false;
    }
    if (hosts_find(&L->hs, id) >= 0) {
        snprintf(err, errn, "That game is a host already.");
        return false;
    }
    char stamp[24], backup[96], hex[17], path[96], ini[224];
    plat_now(stamp, sizeof(stamp), true);
    snprintf(backup, sizeof(backup), SS_ROOT "/install-backups/%s", stamp);
    if (!hostimg_retitle(INSTALL_DIR, L->hs.spares[0], id, backup, err, errn)) {
        app_log("ERROR add host %016llx: %s", (unsigned long long)id, err);
        return false;
    }
    hosts_hex(id, hex);
    snprintf(path, sizeof(path), HOSTS_DIR "/%s", hex);
    mkdirs(VFS_SD, path);
    snprintf(path, sizeof(path), HOSTS_DIR "/%s/host.ini", hex);
    snprintf(ini, sizeof(ini), "name=%s\napplication_id=%016llx\n", name && name[0] ? name : hex,
             (unsigned long long)(application_id ? application_id : id));
    write_text(VFS_SD, path, ini);
    app_log("host added: %s (%s)", hex, name ? name : "");
    lib_load(L);
    int i = hosts_find(&L->hs, id);
    if (i >= 0) lib_set_host(L, i);
    return true;
}


static bool tree_exists(const char *path) {
    bool dir = false;
    return vfs_stat(VFS_SD, path, &dir, NULL) == 0 && dir;
}

static bool remove_tree_if_present(const char *path) {
    bool dir = false;
    if (vfs_stat(VFS_SD, path, &dir, NULL) != 0) return true;
    return dir ? vfs_rmtree(VFS_SD, path) == 0 : vfs_delete(VFS_SD, path) == 0;
}

static bool safe_game_folder_id(const char *id) {
    if (!id || strlen(id) != 16) return false;
    for (int i = 0; i < 16; i++)
        if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f') ||
              (id[i] >= 'A' && id[i] <= 'F'))) return false;
    return true;
}

static bool mark_save_only(const Game *g, const char *dir, char *err, size_t errn) {
    if (!mkdirs(VFS_SD, dir)) { snprintf(err, errn, "The save-only folder can't be made."); return false; }
    char path[256];
    snprintf(path, sizeof(path), "%s/game.ini", dir);
    char *old = read_text(VFS_SD, path, 16384);
    if (!old) {
        char text[768];
        snprintf(text, sizeof(text), "name=%s\npublisher=%s\ntitle_id=%016llX\nversion=%s\nsave_only=1\n",
                 g->name, g->publisher, (unsigned long long)g->title_id, g->version);
        if (!write_text(VFS_SD, path, text)) {
            snprintf(err, errn, "The saved game's library record can't be written: %s", vfs_last_error());
            return false;
        }
        return true;
    }
    size_t cap = strlen(old) + 32, used = 0;
    char *updated = malloc(cap);
    if (!updated) { free(old); snprintf(err, errn, "Not enough memory."); return false; }
    for (const char *p = old; *p;) {
        const char *eol = strchr(p, '\n');
        size_t n = eol ? (size_t)(eol - p) + 1 : strlen(p);
        if (strncmp(p, "save_only=", 10)) { memcpy(updated + used, p, n); used += n; }
        p += n;
    }
    if (used && updated[used - 1] != '\n') updated[used++] = '\n';
    memcpy(updated + used, "save_only=1\n", 12);
    used += 12;
    updated[used] = 0;
    bool ok = write_text(VFS_SD, path, updated);
    if (!ok) snprintf(err, errn, "The saved game's library record can't be updated: %s", vfs_last_error());
    free(old);
    free(updated);
    return ok;
}

static bool move_if_present(const char *from, const char *to, bool *moved) {
    *moved = false;
    bool dir = false;
    if (vfs_stat(VFS_SD, from, &dir, NULL) != 0) return true;
    if (!dir || vfs_rename(VFS_SD, from, to) != 0) return false;
    *moved = true;
    return true;
}

static void restore_move(const char *from, const char *to, bool moved) {
    if (moved) vfs_rename(VFS_SD, to, from);
}

bool lib_delete_game(Library *L, int idx, bool delete_saves, char *err, size_t errn) {
    if (!L || idx < 0 || idx >= L->count) { snprintf(err, errn, "The selected game is no longer in the library."); return false; }
    Game *g = &L->games[idx];
    if (g->builtin || g->unknown || !safe_game_folder_id(g->id)) {
        snprintf(err, errn, "This entry isn't a removable game package.");
        return false;
    }
    if (g->active) { snprintf(err, errn, "Switch back to the donor game before deleting this game's files."); return false; }
    char id[24], name[128], game_dir[256], save_dir[256], trash_root[256], stamp[32];
    snprintf(id, sizeof(id), "%s", g->id);
    snprintf(name, sizeof(name), "%s", g->name);
    snprintf(game_dir, sizeof(game_dir), SS_ROOT "/games/%s", id);
    snprintf(save_dir, sizeof(save_dir), SS_ROOT "/saves/%s", id);
    if (!mkdirs(VFS_SD, SS_ROOT "/trash")) { snprintf(err, errn, "The temporary deletion folder can't be made."); return false; }
    plat_now(stamp, sizeof(stamp), true);
    snprintf(trash_root, sizeof(trash_root), SS_ROOT "/trash/%s-%s", stamp, id);
    if (tree_exists(trash_root)) { snprintf(err, errn, "A deletion with the same timestamp already exists. Refresh and try again."); return false; }
    if (!mkdirs(VFS_SD, trash_root)) { snprintf(err, errn, "The temporary deletion folder can't be made."); return false; }

    char trash_game[256], trash_save[256], trash_host[256];
    snprintf(trash_game, sizeof(trash_game), "%s/game", trash_root);
    snprintf(trash_save, sizeof(trash_save), "%s/save", trash_root);
    trash_host[0] = 0;
    bool moved_game = false, moved_save = false, moved_host = false;
    int host_index = g->host;
    Host *host = NULL;
    char old_active[24] = "";
    if (host_index >= 0) {
        if (host_index >= L->hs.count) {
            vfs_rmtree(VFS_SD, trash_root);
            snprintf(err, errn, "This game's donor record is invalid. Nothing was deleted.");
            return false;
        }
        host = &L->hs.list[host_index];
        if (host->active_id[0] && strcmp(host->active_id, id)) {
            vfs_rmtree(VFS_SD, trash_root);
            snprintf(err, errn, "The donor's active-game record doesn't match this package. Nothing was deleted.");
            return false;
        }
        snprintf(old_active, sizeof(old_active), "%s", host->active_id);
        snprintf(trash_host, sizeof(trash_host), "%s/host", trash_root);
    }

    if (!move_if_present(game_dir, trash_game, &moved_game)) goto move_failed;
    if (delete_saves && g->save_slots && !move_if_present(save_dir, trash_save, &moved_save)) goto move_failed;
    if (host && !move_if_present(host->dir, trash_host, &moved_host)) goto move_failed;

    if (host) {
        host->active_id[0] = 0;
        if (!write_state(L)) {
            snprintf(host->active_id, sizeof(host->active_id), "%s", old_active);
            goto state_failed;
        }
    }

    if (!delete_saves && g->save_slots) {
        if (!mkdirs(VFS_SD, game_dir)) goto stub_failed;
        static const char *META[] = {"game.ini", "icon.jpg", "icon.png"};
        for (size_t i = 0; i < sizeof(META) / sizeof(*META); i++) {
            char from[300], to[300];
            snprintf(from, sizeof(from), "%s/%s", trash_game, META[i]);
            snprintf(to, sizeof(to), "%s/%s", game_dir, META[i]);
            bool dir = false;
            if (vfs_stat(VFS_SD, from, &dir, NULL) == 0 && !dir && vfs_rename(VFS_SD, from, to) != 0)
                goto stub_failed;
        }
        if (!mark_save_only(g, game_dir, err, errn)) goto stub_failed;
    }

    // The moves above are atomic on the SD card. Only after state and the optional save-only
    // record are valid do we permanently remove the staged data.
    bool cleanup_ok = remove_tree_if_present(trash_root);
    if (!cleanup_ok) {
        app_log("WARN delete %s: staged files remain in %s", id, trash_root);
        snprintf(err, errn, "The game is removed from Library, but some staged data remains under /seedswap/trash and may still occupy SD space.");
    }
    app_log("game files deleted: %s (%s), saves %s", id, name, delete_saves ? "removed" : "kept if present");
    return true;

stub_failed:
    if (game_dir[0] && tree_exists(game_dir)) {
        static const char *META[] = {"game.ini", "icon.jpg", "icon.png"};
        for (size_t i = 0; i < sizeof(META) / sizeof(*META); i++) {
            char from[300], to[300];
            snprintf(from, sizeof(from), "%s/%s", game_dir, META[i]);
            snprintf(to, sizeof(to), "%s/%s", trash_game, META[i]);
            bool dir = false;
            if (vfs_stat(VFS_SD, from, &dir, NULL) == 0 && !dir) vfs_rename(VFS_SD, from, to);
        }
        vfs_rmtree(VFS_SD, game_dir);
    }
    if (host) { snprintf(host->active_id, sizeof(host->active_id), "%s", old_active); write_state(L); }
state_failed:
    restore_move(game_dir, trash_game, moved_game);
    restore_move(save_dir, trash_save, moved_save);
    if (host) restore_move(host->dir, trash_host, moved_host);
    vfs_rmtree(VFS_SD, trash_root);
    if (!err[0]) snprintf(err, errn, "The deletion couldn't be completed. The original files were restored where possible.");
    return false;

move_failed:
    restore_move(game_dir, trash_game, moved_game);
    restore_move(save_dir, trash_save, moved_save);
    if (host) restore_move(host->dir, trash_host, moved_host);
    vfs_rmtree(VFS_SD, trash_root);
    snprintf(err, errn, "The files couldn't be staged for deletion: %s. Nothing was intentionally removed.", vfs_last_error());
    return false;
}

bool lib_delete_saves(Library *L, int idx, char *err, size_t errn) {
    if (!L || idx < 0 || idx >= L->count) { snprintf(err, errn, "The selected entry is no longer in the library."); return false; }
    Game *g = &L->games[idx];
    if (!g->save_slots) { snprintf(err, errn, "This game has no saved slots."); return false; }
    char id[24], name[128], save_dir[256], game_dir[256];
    snprintf(id, sizeof(id), "%s", g->id);
    snprintf(name, sizeof(name), "%s", g->name);
    snprintf(save_dir, sizeof(save_dir), SS_ROOT "/saves/%s", id);
    snprintf(game_dir, sizeof(game_dir), SS_ROOT "/games/%s", id);
    if (!remove_tree_if_present(save_dir)) {
        snprintf(err, errn, "The saved slots couldn't be removed: %s", vfs_last_error());
        return false;
    }
    if ((g->save_only || g->builtin) && !remove_tree_if_present(game_dir)) {
        snprintf(err, errn, "The saved slots were removed, but the empty library record remains: %s", vfs_last_error());
        return false;
    }
    app_log("saved slots deleted: %s (%s)", id, name);
    return true;
}

static int host_saved_slots(const Library *L, int host_index) {
    if (!L || host_index < 0 || host_index >= L->hs.count) return 0;
    char id[24];
    if (L->hs.list[host_index].id == SEEDSOW_TITLE) snprintf(id, sizeof(id), "%s", SEEDSOW_ID);
    else snprintf(id, sizeof(id), HOST_ID_PREFIX "%s", L->hs.list[host_index].hex);
    for (int i = 0; i < L->count; i++)
        if (!strcmp(L->games[i].id, id)) return L->games[i].save_slots;
    return 0;
}

bool lib_host_remove(Library *L, int host_index, bool delete_saves, char *err, size_t errn) {
    if (!L || host_index < 0 || host_index >= L->hs.count) { snprintf(err, errn, "The selected donor is no longer registered."); return false; }
    Host *h = &L->hs.list[host_index];
    if (h->id == SEEDSOW_TITLE) { snprintf(err, errn, "The Seedsow host is required and can't be removed."); return false; }
    if (h->overlay_present) { snprintf(err, errn, "Switch back to %s itself before removing it as a donor.", h->name); return false; }
    char hex[17], name[64], stamp[32], backup[128], old_active[24], save_id[24], save_dir[256], save_game_dir[256];
    uint64_t id = h->id, spare = 0;
    int saved_slots = 0;
    bool created_placeholder = false;
    snprintf(hex, sizeof(hex), "%s", h->hex);
    snprintf(name, sizeof(name), "%s", h->name);
    snprintf(save_id, sizeof(save_id), "host-%s", hex);
    snprintf(save_dir, sizeof(save_dir), SS_ROOT "/saves/%s", save_id);
    snprintf(save_game_dir, sizeof(save_game_dir), SS_ROOT "/games/%s", save_id);
    saved_slots = host_saved_slots(L, host_index);
    snprintf(old_active, sizeof(old_active), "%s", h->active_id);
    plat_now(stamp, sizeof(stamp), true);
    snprintf(backup, sizeof(backup), SS_ROOT "/install-backups/remove-%s-%s", stamp, hex);
    int old_host = L->host;
    bool old_chosen = L->host_chosen;
    int old_preferred[2] = {L->preferred_host[0], L->preferred_host[1]};
    int platform = host_platform_slot(id);
    int platform_fallback = platform >= 0 ? host_fallback_for_platform(L, platform, host_index) : -1;
    if (platform >= 0 && L->preferred_host[platform] == host_index)
        L->preferred_host[platform] = platform_fallback;
    if (host_index == L->host) {
        int fallback = platform_fallback;
        if (fallback < 0) fallback = hosts_find(&L->hs, SEEDSOW_TITLE);
        if (fallback < 0 || fallback == host_index) {
            snprintf(err, errn, "There is no other host to switch to before removing this donor.");
            L->preferred_host[0] = old_preferred[0];
            L->preferred_host[1] = old_preferred[1];
            return false;
        }
        L->host = fallback;
        L->host_chosen = true;
        int fallback_platform = host_platform_slot(L->hs.list[fallback].id);
        if (fallback_platform >= 0) L->preferred_host[fallback_platform] = fallback;
    }
    // A retained donor save gets a metadata-only library row. When the donor is registered again,
    // lib_load hides this row and the built-in donor entry reuses the same save directory.
    if (saved_slots && !delete_saves && !tree_exists(save_game_dir)) {
        if (!mkdirs(VFS_SD, save_game_dir)) {
            L->host = old_host;
            L->host_chosen = old_chosen;
            L->preferred_host[0] = old_preferred[0];
            L->preferred_host[1] = old_preferred[1];
            snprintf(err, errn, "The saved-slot placeholder folder can't be created.");
            return false;
        }
        char meta_path[300], meta[512];
        snprintf(meta_path, sizeof(meta_path), "%s/game.ini", save_game_dir);
        snprintf(meta, sizeof(meta), "name=%s\npublisher=Saved data only\ntitle_id=%016llX\nsave_only=1\n",
                 name, (unsigned long long)id);
        if (!write_text(VFS_SD, meta_path, meta)) {
            remove_tree_if_present(save_game_dir);
            L->host = old_host;
            L->host_chosen = old_chosen;
            L->preferred_host[0] = old_preferred[0];
            L->preferred_host[1] = old_preferred[1];
            snprintf(err, errn, "The saved-slot placeholder can't be written: %s", vfs_last_error());
            return false;
        }
        created_placeholder = true;
    }
    h->active_id[0] = 0;
    if (!write_state(L)) {
        L->host = old_host;
        L->host_chosen = old_chosen;
        L->preferred_host[0] = old_preferred[0];
        L->preferred_host[1] = old_preferred[1];
        snprintf(h->active_id, sizeof(h->active_id), "%s", old_active);
        if (created_placeholder) remove_tree_if_present(save_game_dir);
        snprintf(err, errn, "The current host selection couldn't be saved: %s", vfs_last_error());
        return false;
    }
    if (!hostimg_release(INSTALL_DIR, id, backup, &spare, err, errn)) {
        L->host = old_host;
        L->host_chosen = old_chosen;
        L->preferred_host[0] = old_preferred[0];
        L->preferred_host[1] = old_preferred[1];
        snprintf(h->active_id, sizeof(h->active_id), "%s", old_active);
        write_state(L);
        if (created_placeholder) remove_tree_if_present(save_game_dir);
        app_log("ERROR remove donor %s: %s", hex, err);
        return false;
    }
    if (delete_saves) {
        bool saves_removed = remove_tree_if_present(save_dir);
        if (!saves_removed) {
            app_log("WARN donor %s removed but saved-slot cleanup failed: %s", hex, vfs_last_error());
            snprintf(err, errn, "The donor was removed, but its SeedSwap save couldn't be deleted; it remains linked in Library as Save only.");
            if (saved_slots && !tree_exists(save_game_dir)) {
                mkdirs(VFS_SD, save_game_dir);
                char meta_path[300], meta[512];
                snprintf(meta_path, sizeof(meta_path), "%s/game.ini", save_game_dir);
                snprintf(meta, sizeof(meta), "name=%s\npublisher=Saved data only\ntitle_id=%016llX\nsave_only=1\n",
                         name, (unsigned long long)id);
                write_text(VFS_SD, meta_path, meta);
            }
        } else remove_tree_if_present(save_game_dir);
    } else if (!saved_slots) remove_tree_if_present(save_game_dir);
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", HOSTS_DIR, hex);
    if (!remove_tree_if_present(path)) app_log("WARN donor %s: stale host metadata remains at %s", hex, path);
    snprintf(path, sizeof(path), "%s/%s.bin", HOST_FILES_DIR, hex);
    remove_tree_if_present(path);
    snprintf(path, sizeof(path), "/ns2jb-modloader/contents/%s", hex);
    if (!remove_tree_if_present(path)) app_log("WARN donor %s: stale content folder remains at %s", hex, path);
    app_log("donor removed: %s (%s); saved slots %s; freed slot %016llx; install backup %s", hex, name,
            delete_saves ? "removed" : "kept if present", (unsigned long long)spare, backup);
    lib_load(L);
    return true;
}
