// SPDX-License-Identifier: GPL-2.0-only
// SeedSwap platform backend for kaiHEN (libounce). Display: linear RGBA8888
// framebuffer, double buffered. Files: the SD card and the Seedsow account
// save through fsp-srv (HEN's FS proxy root, as mxdump/mxwrite use it).
#include "platform.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <switch.h>
#include <zlib.h>

static Framebuffer g_fb;
static Canvas g_canvas;
static PadState g_pad;
static FsFileSystem g_sd, g_save;
static bool g_save_open, g_acc_ok;
static char g_err[160];
static uint64_t g_down, g_held, g_repeat_at;

struct VfsFile { FsFile f; };

static void set_err(const char *what, Result rc) { snprintf(g_err, sizeof(g_err), "%s failed (0x%x)", what, rc); }
const char *vfs_last_error(void) { return g_err; }

bool plat_init(void) {
    if (R_FAILED(framebufferCreate(&g_fb, nwindowGetDefault(), SCREEN_W, SCREEN_H, PIXEL_FORMAT_RGBA_8888, 2)))
        return false;
    framebufferMakeLinear(&g_fb);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    Result rc = fsOpenSdCardFileSystem(&g_sd);
    if (R_FAILED(rc)) { set_err("open SD card", rc); return false; }
    g_acc_ok = R_SUCCEEDED(accountInitialize(AccountServiceType_Application));
    timeInitialize();
    return true;
}

void plat_exit(void) {
    save_unmount();
    fsFsClose(&g_sd);
    if (g_acc_ok) accountExit();
    timeExit();
    framebufferClose(&g_fb);
}

static uint64_t map_buttons(uint64_t b) {
    uint64_t o = 0;
    if (b & HidNpadButton_A) o |= BTN_A;
    if (b & HidNpadButton_B) o |= BTN_B;
    if (b & HidNpadButton_X) o |= BTN_X;
    if (b & HidNpadButton_Y) o |= BTN_Y;
    if (b & HidNpadButton_L) o |= BTN_L;
    if (b & HidNpadButton_R) o |= BTN_R;
    if (b & HidNpadButton_ZL) o |= BTN_ZL;
    if (b & HidNpadButton_ZR) o |= BTN_ZR;
    if (b & HidNpadButton_Plus) o |= BTN_PLUS;
    if (b & HidNpadButton_Minus) o |= BTN_MINUS;
    if (b & HidNpadButton_AnyUp) o |= BTN_UP;
    if (b & HidNpadButton_AnyDown) o |= BTN_DOWN;
    if (b & HidNpadButton_AnyLeft) o |= BTN_LEFT;
    if (b & HidNpadButton_AnyRight) o |= BTN_RIGHT;
    return o;
}

bool plat_loop(void) {
    if (!appletMainLoop()) return false;
    padUpdate(&g_pad);
    g_down = map_buttons(padGetButtonsDown(&g_pad));
    g_held = map_buttons(padGetButtons(&g_pad));
    const uint64_t dirs = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT;
    uint64_t now = plat_ms();
    if (g_down & dirs) g_repeat_at = now + 380;
    else if ((g_held & dirs) && now >= g_repeat_at) { g_down |= g_held & dirs; g_repeat_at = now + 70; }
    return true;
}

uint64_t plat_buttons_down(void) { return g_down; }
uint64_t plat_buttons_held(void) { return g_held; }
uint64_t plat_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }
void plat_sleep_ms(int ms) { svcSleepThread((s64)ms * 1000000LL); }
void plat_keep_awake(bool on) { (void)appletSetAutoSleepDisabled(on); }  // best effort: an error changes nothing

bool plat_now(char *out, size_t n, bool compact) {
    time_t t = time(NULL);
    if (t < 1600000000) { snprintf(out, n, compact ? "boot%llu" : "time unknown", (unsigned long long)plat_ms()); return false; }
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, compact ? "%Y%m%dT%H%M%S" : "%Y-%m-%d %H:%M", &tm);
    return true;
}

Canvas *plat_frame_begin(void) {
    u32 stride = 0;
    g_canvas.px = framebufferBegin(&g_fb, &stride);
    g_canvas.w = SCREEN_W;
    g_canvas.h = SCREEN_H;
    g_canvas.stride = (int)(stride / 4);
    return &g_canvas;
}
void plat_frame_end(void) { framebufferEnd(&g_fb); }

// ---- files
static FsFileSystem *fsys(VfsRoot r) { return r == VFS_SAVE ? (g_save_open ? &g_save : NULL) : &g_sd; }

int vfs_stat(VfsRoot r, const char *path, bool *is_dir, int64_t *size) {
    FsFileSystem *fs = fsys(r);
    if (!fs) return -1;
    FsDirEntryType type;
    if (R_FAILED(fsFsGetEntryType(fs, path, &type))) return -1;
    if (is_dir) *is_dir = type == FsDirEntryType_Dir;
    if (size) {
        *size = 0;
        if (type == FsDirEntryType_File) {
            FsFile f;
            if (R_SUCCEEDED(fsFsOpenFile(fs, path, FsOpenMode_Read, &f))) {
                s64 s = 0;
                fsFileGetSize(&f, &s);
                *size = s;
                fsFileClose(&f);
            }
        }
    }
    return 0;
}

int vfs_list(VfsRoot r, const char *dir, VfsEntry **out, int *count) {
    *out = NULL;
    *count = 0;
    FsFileSystem *fs = fsys(r);
    if (!fs) return -1;
    FsDir d;
    Result rc = fsFsOpenDirectory(fs, dir, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &d);
    if (R_FAILED(rc)) { set_err("open directory", rc); return -1; }
    s64 n = 0;
    fsDirGetEntryCount(&d, &n);
    if (n <= 0) { fsDirClose(&d); return 0; }
    FsDirectoryEntry *raw = calloc((size_t)n, sizeof(*raw));
    VfsEntry *e = calloc((size_t)n, sizeof(*e));
    s64 got = 0;
    rc = raw && e ? fsDirRead(&d, &got, (size_t)n, raw) : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    fsDirClose(&d);
    if (R_FAILED(rc)) { free(raw); free(e); set_err("read directory", rc); return -1; }
    for (s64 i = 0; i < got; i++) {
        snprintf(e[i].name, sizeof(e[i].name), "%s", raw[i].name);
        e[i].is_dir = raw[i].type == FsDirEntryType_Dir;
        e[i].size = raw[i].file_size;
    }
    free(raw);
    *out = e;
    *count = (int)got;
    return 0;
}

int vfs_create(VfsRoot r, const char *path, int64_t size) {
    FsFileSystem *fs = fsys(r);
    Result rc = fs ? fsFsCreateFile(fs, path, size, 0) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_FAILED(rc)) { set_err("create file", rc); return -1; }
    return 0;
}

VfsFile *vfs_open(VfsRoot r, const char *path, bool write) {
    FsFileSystem *fs = fsys(r);
    if (!fs) return NULL;
    VfsFile *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    Result rc = fsFsOpenFile(fs, path, write ? (FsOpenMode_Read | FsOpenMode_Write | FsOpenMode_Append) : FsOpenMode_Read, &f->f);
    if (R_FAILED(rc)) { set_err("open file", rc); free(f); return NULL; }
    return f;
}

int vfs_read(VfsFile *f, int64_t off, void *buf, size_t n, size_t *got) {
    u64 g = 0;
    Result rc = fsFileRead(&f->f, off, buf, n, FsReadOption_None, &g);
    if (got) *got = g;
    if (R_FAILED(rc)) { set_err("read", rc); return -1; }
    return 0;
}

int vfs_write(VfsFile *f, int64_t off, const void *buf, size_t n) {
    Result rc = fsFileWrite(&f->f, off, buf, n, FsWriteOption_None);
    if (R_FAILED(rc)) { set_err("write", rc); return -1; }
    return 0;
}

int vfs_flush(VfsFile *f) { return R_SUCCEEDED(fsFileFlush(&f->f)) ? 0 : -1; }
int64_t vfs_size(VfsFile *f) { s64 s = -1; fsFileGetSize(&f->f, &s); return s; }
void vfs_close(VfsFile *f) { if (f) { fsFileClose(&f->f); free(f); } }

int vfs_mkdir(VfsRoot r, const char *path) {
    bool dir = false;
    if (vfs_stat(r, path, &dir, NULL) == 0) return dir ? 0 : -1;
    FsFileSystem *fs = fsys(r);
    Result rc = fs ? fsFsCreateDirectory(fs, path) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_FAILED(rc)) { set_err("create directory", rc); return -1; }
    return 0;
}

int vfs_delete(VfsRoot r, const char *path) {
    FsFileSystem *fs = fsys(r);
    Result rc = fs ? fsFsDeleteFile(fs, path) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_FAILED(rc)) { set_err("delete file", rc); return -1; }
    return 0;
}

int vfs_rmtree(VfsRoot r, const char *path) {
    FsFileSystem *fs = fsys(r);
    Result rc = fs ? fsFsDeleteDirectoryRecursively(fs, path) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_FAILED(rc)) { set_err("delete directory", rc); return -1; }
    return 0;
}

int vfs_rename(VfsRoot r, const char *from, const char *to) {
    FsFileSystem *fs = fsys(r);
    bool dir = false;
    if (!fs || vfs_stat(r, from, &dir, NULL) != 0) { snprintf(g_err, sizeof(g_err), "rename: %s missing", from); return -1; }
    Result rc = dir ? fsFsRenameDirectory(fs, from, to) : fsFsRenameFile(fs, from, to);
    if (R_FAILED(rc)) { set_err("rename", rc); return -1; }
    return 0;
}

int64_t vfs_free_space(VfsRoot r) {
    FsFileSystem *fs = fsys(r);
    s64 s = -1;
    if (fs) fsFsGetFreeSpace(fs, "/", &s);
    return s;
}

// ---- account saves of the host title (Seedsow unless save_set_title chose another)
static uint64_t g_title = SEEDSOW_TITLE;

void save_set_title(uint64_t title) {
    if (title != g_title) save_unmount();
    g_title = title ? title : SEEDSOW_TITLE;
}

uint64_t save_title(void) { return g_title; }

int save_list_users(Uid *out, int max) {
    FsSaveDataInfoReader reader;
    if (R_FAILED(fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_User))) return -1;
    int n = 0;
    FsSaveDataInfo infos[16];
    s64 total = 0;
    while (R_SUCCEEDED(fsSaveDataInfoReaderRead(&reader, infos, 16, &total)) && total > 0) {
        for (s64 i = 0; i < total && n < max; i++) {
            if (infos[i].application_id != g_title || infos[i].save_data_type != FsSaveDataType_Account) continue;
            memcpy(out[n++].b, &infos[i].uid, 16);
        }
    }
    fsSaveDataInfoReaderClose(&reader);
    return n;
}

// Second line of defence (model.c and users.c refuse these too): only the play user's save is ever
// mounted; save_find_files only looks whether files exist in another one, read-only. (Which user has the
// exploit save is not asked of the account service: under kaiHEN its preselected and last opened users
// are whoever last started a game.)
static Uid g_allowed;
static bool g_allowed_set;

void save_allow_only(const Uid *uid) {
    g_allowed_set = uid != NULL;
    if (uid) g_allowed = *uid;
}

static bool never_open(const Uid *uid) {
    return !g_allowed_set || memcmp(g_allowed.b, uid->b, 16) != 0;
}

int save_find_files(const Uid *uid, const char *const *names, int n, char *found, size_t fn) {
    FsSaveDataAttribute attr = {0};
    attr.application_id = SEEDSOW_TITLE;
    memcpy(&attr.uid, uid->b, 16);
    attr.save_data_type = FsSaveDataType_Account;
    FsFileSystem fs;
    Result rc = fsOpenReadOnlySaveDataFileSystem(&fs, FsSaveDataSpaceId_User, &attr);
    if (R_FAILED(rc)) { set_err("open save (read-only check)", rc); return -1; }
    int hit = 0;
    for (int i = 0; i < n && !hit; i++) {
        char path[96];
        FsDirEntryType type;
        snprintf(path, sizeof(path), "/%s", names[i]);
        if (R_SUCCEEDED(fsFsGetEntryType(&fs, path, &type)) && type == FsDirEntryType_File) {
            hit = 1;
            if (found) snprintf(found, fn, "%s", names[i]);
        }
    }
    fsFsClose(&fs);
    return hit;
}

int save_mount(const Uid *uid, bool write) {
    save_unmount();
    if (never_open(uid)) { snprintf(g_err, sizeof(g_err), "refused: not the play user's save"); return -1; }
    FsSaveDataAttribute attr = {0};
    attr.application_id = g_title;
    memcpy(&attr.uid, uid->b, 16);
    attr.save_data_type = FsSaveDataType_Account;
    Result rc = write ? fsOpenSaveDataFileSystem(&g_save, FsSaveDataSpaceId_User, &attr)
                      : fsOpenReadOnlySaveDataFileSystem(&g_save, FsSaveDataSpaceId_User, &attr);
    if (R_FAILED(rc)) { set_err(write ? "open save (write)" : "open save", rc); return -1; }
    g_save_open = true;
    return 0;
}

int save_commit(void) {
    if (!g_save_open) return -1;
    Result rc = fsFsCommit(&g_save);
    if (R_FAILED(rc)) { set_err("commit save", rc); return -1; }
    return 0;
}

void save_unmount(void) {
    if (g_save_open) fsFsClose(&g_save);
    g_save_open = false;
}

// the save data ID of the allowed user's account save for the title (0: none)
static u64 save_id_of(const Uid *uid) {
    FsSaveDataInfoReader reader;
    if (R_FAILED(fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_User))) return 0;
    u64 id = 0;
    FsSaveDataInfo infos[16];
    s64 total = 0;
    while (!id && R_SUCCEEDED(fsSaveDataInfoReaderRead(&reader, infos, 16, &total)) && total > 0) {
        for (s64 i = 0; i < total; i++)
            if (infos[i].application_id == g_title && infos[i].save_data_type == FsSaveDataType_Account &&
                !memcmp(&infos[i].uid, uid->b, 16)) {
                id = infos[i].save_data_id;
                break;
            }
    }
    fsSaveDataInfoReaderClose(&reader);
    return id;
}

int save_get_size(const Uid *uid, int64_t *data, int64_t *journal) {
    if (never_open(uid)) { snprintf(g_err, sizeof(g_err), "refused: not the play user's save"); return -1; }
    u64 id = save_id_of(uid);
    if (!id) { snprintf(g_err, sizeof(g_err), "the play user has no save for this host"); return -1; }
    FsSaveDataExtraData extra;
    memset(&extra, 0, sizeof(extra));
    Result rc = fsReadSaveDataFileSystemExtraDataBySaveDataSpaceId(&extra, sizeof(extra), FsSaveDataSpaceId_User, id);
    if (R_FAILED(rc)) { set_err("read the save's size", rc); return -1; }
    *data = extra.data_size;
    *journal = extra.journal_size;
    return 0;
}

int save_extend(const Uid *uid, int64_t data, int64_t journal) {
    if (never_open(uid)) { snprintf(g_err, sizeof(g_err), "refused: not the play user's save"); return -1; }
    if (g_save_open) { snprintf(g_err, sizeof(g_err), "the save is open"); return -1; }
    int64_t now_d = 0, now_j = 0;
    if (save_get_size(uid, &now_d, &now_j) != 0) return -1;
    if (data < now_d || journal < now_j || (data | journal) & 0xFFFFF) {
        snprintf(g_err, sizeof(g_err), "refused: %lld + %lld is not a growth of %lld + %lld", (long long)data,
                 (long long)journal, (long long)now_d, (long long)now_j);
        return -1;
    }
    u64 id = save_id_of(uid);
    Result rc = fsExtendSaveDataFileSystem(FsSaveDataSpaceId_User, id, data, journal);
    if (R_FAILED(rc)) { set_err("ExtendSaveData", rc); return -1; }
    return 0;
}

bool user_name(const Uid *uid, char *out, size_t n) {
    if (!g_acc_ok) return false;
    AccountUid au;
    memcpy(&au, uid->b, 16);
    AccountProfile prof;
    if (R_FAILED(accountGetProfile(&prof, au))) return false;
    AccountProfileBase base;
    bool ok = R_SUCCEEDED(accountProfileGet(&prof, NULL, &base));
    accountProfileClose(&prof);
    if (ok) snprintf(out, n, "%s", base.nickname);
    return ok && out[0];
}

static void normalize_nacp_titles(NacpStruct *nacp) {
    static const size_t language_data_size = 0x3000;
    static const size_t titles_format_offset = 0x3215;
    static const size_t compressed_header_size = sizeof(uint16_t);
    static const size_t decompressed_language_count = 32;
    static const size_t legacy_language_count = 16;
    _Static_assert(sizeof(NacpStruct) > 0x3215, "NACP title format byte must be present");
    _Static_assert(sizeof(NacpLanguageEntry) * 16 == 0x3000, "NACP legacy language table size changed");

    uint8_t *raw = (uint8_t *)nacp;
    if (raw[titles_format_offset] != 1) return;

    uint16_t compressed_size = 0;
    memcpy(&compressed_size, raw, sizeof(compressed_size));
    if (!compressed_size || compressed_size > language_data_size - compressed_header_size) {
        return;
        return;
    }

    NacpLanguageEntry *expanded = calloc(decompressed_language_count, sizeof(NacpLanguageEntry));
    if (!expanded) return;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    if (inflateInit2(&stream, -15) != Z_OK) {
        free(expanded);
        return;
        return;
    }
    stream.next_in = raw + compressed_header_size;
    stream.avail_in = compressed_size;
    stream.next_out = (Bytef *)expanded;
    stream.avail_out = (uInt)(sizeof(NacpLanguageEntry) * decompressed_language_count);
    int inflate_result = inflate(&stream, Z_FINISH);
    inflateEnd(&stream);
    if (inflate_result != Z_STREAM_END) {
        free(expanded);
        return;
        return;
    }

    bool has_legacy = false;
    for (size_t i = 0; i < legacy_language_count; i++) {
        if (expanded[i].name[0]) { has_legacy = true; break; }
    }
    memset(raw, 0, language_data_size);
    if (has_legacy) {
        memcpy(raw, expanded, language_data_size);
    } else {
        for (size_t i = legacy_language_count; i < decompressed_language_count; i++) {
            if (expanded[i].name[0]) {
                memcpy(raw, &expanded[i], sizeof(NacpLanguageEntry));
                break;
            }
        }
    }
    raw[titles_format_offset] = 0;
    free(expanded);
}

static Result get_application_control_data(u64 app_id, NsApplicationControlData *cd, u64 *actual_size) {
    Result rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    u64 size = 0;
    if (hosversionAtLeast(19, 0, 0)) {
        // The Switch 2-aware NS command is required on current firmware;
        // the legacy nsGetApplicationControlData can return 0x5010 for titles.
        for (u8 flag = 0; flag < 2; flag++) {
            u32 unk = 0;
            size = 0;
            rc = nsGetApplicationControlData2(NsApplicationControlSource_Storage, app_id,
                                               cd, sizeof(*cd), flag, 0, &size, &unk);
            if (R_SUCCEEDED(rc) && size >= sizeof(cd->nacp)) break;
        }
    }
    if (R_FAILED(rc) || size < sizeof(cd->nacp)) {
        size = 0;
        rc = nsGetApplicationControlData(NsApplicationControlSource_Storage, app_id,
                                         cd, sizeof(*cd), &size);
    }
    if (R_FAILED(rc)) return rc;
    if (size < sizeof(cd->nacp) || size > sizeof(*cd))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *actual_size = size;
    return 0;
}

bool app_icon(uint64_t application_id, void **data, size_t *size) {
    if (!data || !size) return false;
    *data = NULL;
    *size = 0;
    if (R_FAILED(nsInitialize())) return false;
    NsApplicationControlData *cd = malloc(sizeof(*cd));
    if (!cd) { nsExit(); return false; }
    u64 actual = 0;
    bool ok = R_SUCCEEDED(get_application_control_data(application_id, cd, &actual)) && actual > sizeof(cd->nacp);
    const uint8_t *icon = (const uint8_t *)cd + sizeof(cd->nacp);
    size_t bytes = ok ? (size_t)(actual - sizeof(cd->nacp)) : 0;
    bool jpeg = bytes >= 2 && icon[0] == 0xff && icon[1] == 0xd8;
    bool png = bytes >= 8 && icon[0] == 0x89 && icon[1] == 0x50 && icon[2] == 0x4e && icon[3] == 0x47;
    if (!jpeg && !png) ok = false;
    if (ok) {
        void *copy = malloc(bytes);
        if (!copy) ok = false;
        else { memcpy(copy, icon, bytes); *data = copy; *size = bytes; }
    }
    free(cd);
    nsExit();
    return ok;
}

static bool get_application_program_id(u64 app_id, u64 *out_program_id) {
    NsApplicationContentMetaStatus statuses[16];
    s32 count = 0;
    if (R_FAILED(nsListApplicationContentMetaStatus(app_id, 0, statuses, 16, &count)) || count <= 0)
        return false;

    for (s32 i = 0; i < count; i++) {
        if (statuses[i].meta_type != NcmContentMetaType_Application &&
            statuses[i].meta_type != NcmContentMetaType_Patch) continue;
        NcmStorageId storage_id = (NcmStorageId)statuses[i].storageID;
        if (storage_id != NcmStorageId_GameCard && storage_id != NcmStorageId_BuiltInUser &&
            storage_id != NcmStorageId_SdCard) continue;

        NcmContentMetaDatabase db = {0};
        NcmContentStorage cs = {0};
        if (R_FAILED(ncmOpenContentMetaDatabase(&db, storage_id))) continue;
        if (R_FAILED(ncmOpenContentStorage(&cs, storage_id))) {
            ncmContentMetaDatabaseClose(&db);
            continue;
        }

        NcmContentMetaKey key = {0};
        NcmContentId control_id = {0};
        u64 program_id = 0;
        bool ok = R_SUCCEEDED(ncmContentMetaDatabaseGetLatestContentMetaKey(&db, &key, app_id)) &&
                  R_SUCCEEDED(ncmContentMetaDatabaseGetContentIdByType(&db, &control_id, &key,
                                                                         NcmContentType_Control)) &&
                  R_SUCCEEDED(ncmContentStorageGetProgramId(&cs, &program_id, &control_id,
                                                            FsContentAttributes_All)) && program_id != 0;
        ncmContentStorageClose(&cs);
        ncmContentMetaDatabaseClose(&db);
        if (ok) {
            *out_program_id = program_id;
            return true;
        }
    }
    return false;
}

static uint16_t nacp_language_entries(const NacpStruct *nacp) {
    uint16_t mask = 0;
    for (unsigned i = 0; i < 16; i++)
        if (nacp->lang_data.lang[i].name[0] || nacp->lang_data.lang[i].author[0])
            mask |= (uint16_t)(1u << i);
    return mask;
}

int apps_list(AppEntry *out, int max) {
    u64 system_language = 0;
    SetLanguage system_language_id = SetLanguage_ENUS;
    bool system_language_known = false;
    if (R_SUCCEEDED(setInitialize())) {
        Result language_rc = setGetSystemLanguage(&system_language);
        if (R_SUCCEEDED(language_rc))
            system_language_known = R_SUCCEEDED(setMakeLanguage(system_language, &system_language_id));
        setExit();
        if (R_SUCCEEDED(language_rc))
            app_log("language probe: system LanguageCode=0x%016llx SetLanguage=%d (RU=10)",
                    (unsigned long long)system_language, (int)system_language_id);
    }
    if (R_FAILED(nsInitialize())) return -1;
    bool ncm_ok = R_SUCCEEDED(ncmInitialize());
    NsApplicationControlData *cd = malloc(sizeof(*cd));
    NsApplicationRecord recs[32];
    int n = 0;
    for (s32 offset = 0; cd && n < max;) {
        s32 got = 0;
        if (R_FAILED(nsListApplicationRecord(recs, 32, offset, &got)) || got <= 0) break;
        for (s32 i = 0; i < got && n < max; i++) {
            AppEntry *e = &out[n++];
            e->application_id = recs[i].application_id;
            e->id = e->application_id; // fallback for titles whose control metadata cannot be read
            e->name[0] = 0;
            e->platform = -1;

            NsApplicationDeliveryInfo di;
            s32 total = 0;
            memset(&di, 0, sizeof(di));
            if (R_SUCCEEDED(nsGetApplicationDeliveryInfo(&di, 1, e->application_id, 0, &total)) && total >= 1)
                e->platform = di.data.platform;

            if (ncm_ok) {
                u64 program_id = 0;
                if (get_application_program_id(e->application_id, &program_id)) e->id = program_id;
            }

            u64 size = 0;
            if (cd && R_SUCCEEDED(get_application_control_data(e->application_id, cd, &size))) {
                normalize_nacp_titles(&cd->nacp);
                uint16_t title_language_mask = nacp_language_entries(&cd->nacp);
                uint32_t supported = cd->nacp.supported_language_flag;
                NacpLanguageEntry *desired = NULL;
                Result desired_rc = nsGetApplicationDesiredLanguage(&cd->nacp, &desired);
                int desired_index = -1;
                NacpLanguageEntry *language_entries = cd->nacp.lang_data.lang;
                if (desired && desired >= language_entries && desired < language_entries + 16)
                    desired_index = (int)(desired - language_entries);

                NacpLanguageEntry *le = NULL;
                if (R_SUCCEEDED(nacpGetLanguageEntry(&cd->nacp, &le)) && le && le->name[0]) {
                    snprintf(e->name, sizeof(e->name), "%.*s", (int)sizeof(le->name), le->name);
                } else if (desired && desired->name[0]) {
                    snprintf(e->name, sizeof(e->name), "%.*s", (int)sizeof(desired->name), desired->name);
                } else {
                    for (size_t lang = 0; lang < 16; lang++) {
                        le = &cd->nacp.lang_data.lang[lang];
                        if (le->name[0]) {
                            snprintf(e->name, sizeof(e->name), "%.*s", (int)sizeof(le->name), le->name);
                            break;
                        }
                    }
                }
                app_log("language probe: app=%016llx program=%016llx platform=%d supported=%08x RU=%d ENUS=%d systemRU=%d desired_rc=0x%x desired_idx=%d title_entries=%04x name=%s",
                        (unsigned long long)e->application_id, (unsigned long long)e->id, e->platform,
                        supported, (supported & (1u << SetLanguage_RU)) != 0,
                        (supported & (1u << SetLanguage_ENUS)) != 0,
                        system_language_known && system_language_id == SetLanguage_RU,
                        desired_rc, desired_index, title_language_mask,
                        e->name[0] ? e->name : "(unnamed)");
            } else {
                e->name[0] = 0;
            }
        }
        offset += got;
        if (got < 32) break;
    }
    free(cd);
    if (ncm_ok) ncmExit();
    nsExit();
    return n;
}
