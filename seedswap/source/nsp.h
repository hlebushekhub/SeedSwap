// SPDX-License-Identifier: GPL-2.0-only
// Game dumps on the SD card (.nsp, .nsz, .xci, .xcz) and decrypted Switch 2 NUP packages.
// Dumps are scanned in /games, /seedswap/nsp, and the SD root; NUP files are read from /games.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "nup.h"

#define MAX_NSPS 64
#define NSP_DIR "/seedswap/nsp"

enum { NSP_BASE, NSP_UPDATE, NSP_DLC, NSP_UNKNOWN };

typedef struct {
    char path[320], file[256];
    char name[128], version[16];
    int64_t size;
    uint64_t title_id;
    int kind;
    int ncas, files, cnmts;
    bool ticket, cnmt, inspected, ok;
    bool with_update;
    bool is_nup;
    NupSummary nup;
    char err[96];
    char container[8];
} NspInfo;

int nsp_scan(NspInfo *out, int max);   // NSP/NSZ/XCI/XCZ and NUP in SD:/games, plus /seedswap/nsp and the SD root
bool nsp_is_dump(const char *file_name);  // .nsp, .nsz, .xci or .xcz
bool nsp_inspect(NspInfo *n);          // reads a PFS0 header or validates a NUP TOC
const char *nsp_kind_name(int kind);
uint64_t nsp_base_id(uint64_t title_id);
