// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "model.h"

int main(void) {
    Library lib = {0};
    lib.host = 0;                 // The UI is currently showing the Switch 2 donor.
    lib.host_chosen = true;
    lib.hs.count = 2;
    lib.hs.list[0].id = UINT64_C(0x0400000000000000);
    lib.hs.list[1].id = UINT64_C(0x0100000000000000);
    lib.preferred_host[0] = 0;    // Preferred native Switch 2 donor.
    lib.preferred_host[1] = 1;    // Preferred Switch 1 donor.

    Game switch1 = {0};
    switch1.title_id = UINT64_C(0x0100965017338000);
    switch1.host = -1;
    assert(lib_game_target_host_index(&lib, &switch1) == 1);

    Game switch2 = {0};
    switch2.title_id = UINT64_C(0x0400000000000000);
    switch2.host = -1;
    assert(lib_game_target_host_index(&lib, &switch2) == 0);

    // A Switch 2 Edition with a Switch 1 base title ID uses the native Switch 2 donor.
    Game switch2_edition = {0};
    switch2_edition.title_id = UINT64_C(0x0100965017338000);
    switch2_edition.switch2_edition = true;
    switch2_edition.host = -1;
    assert(lib_game_target_host_index(&lib, &switch2_edition) == 0);

    // Never silently route a Switch 1 conversion through the currently shown Switch 2 donor.
    lib.preferred_host[1] = 0;
    assert(lib_game_target_host_index(&lib, &switch1) == -1);

    puts("convert host selection: platform-specific donors and Switch 2 Edition passed");
    return 0;
}
