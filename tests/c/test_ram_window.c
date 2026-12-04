/* Host test for firmware/common/ram_window.h; built and run by tests/test_ram_window.py. */
#include <stdio.h>
#include "ram_window.h"

static int fails;
#define CHECK(expr, want) do { int got = !!(expr); if (got != (want)) { \
    printf("FAIL %s: got %d want %d\n", #expr, got, (want)); fails++; } } while (0)

int main(void)
{
    /* launcher window [0x40068000, 0x40070000) */
    CHECK(launcher_range_ok(0x40068000u, 0x8000u), 1);
    CHECK(launcher_range_ok(0x40068000u, 0x8004u), 0);
    CHECK(launcher_range_ok(0x40067ffcu, 4u), 0);
    CHECK(launcher_range_ok(0x4006fffcu, 4u), 1);
    CHECK(launcher_range_ok(0x40070000u, 0u), 0);
    CHECK(launcher_range_ok(0x40068000u, 0u), 1);
    CHECK(launcher_range_ok(0x40068002u, 4u), 0);
    CHECK(launcher_range_ok(0xFFFFFFF0u, 0x20u), 0);
    CHECK(launcher_range_ok(0x40068000u, 0xFFFFFFFCu), 0);
    CHECK(launcher_entry_ok(0x40068000u), 1);
    CHECK(launcher_entry_ok(0x4006FFFCu), 1);
    CHECK(launcher_entry_ok(0x40070000u), 0);
    CHECK(launcher_entry_ok(0x40068002u), 0);
    CHECK(launcher_entry_ok(0xFFFFFFF0u), 0);
    /* loader ranges: ITCM [0x100, 0x4000), SYSMEM [0x40003000, 0x40068000) */
    CHECK(loader_range_ok(0x100u, 0x3F00u), 1);
    CHECK(loader_range_ok(0xFCu, 4u), 0);
    CHECK(loader_range_ok(0x3FFCu, 8u), 0);
    CHECK(loader_range_ok(0x40003000u, 0x65000u), 1);
    CHECK(loader_range_ok(0x40067ffcu, 8u), 0);
    CHECK(loader_range_ok(0x40068000u, 4u), 0);   /* loader's own code */
    CHECK(loader_range_ok(0x40077000u, 4u), 0);   /* loader USB scratch */
    CHECK(loader_range_ok(0x4007F000u, 1u), 0);   /* stage-1 slot byte */
    CHECK(loader_range_ok(0x40002ffcu, 8u), 0);
    CHECK(loader_range_ok(0x40003002u, 4u), 0);
    CHECK(loader_range_ok(0xFFFFFFF0u, 0x20u), 0);
    CHECK(loader_range_ok(0x100u, 0xFFFFFFFCu), 0);
    /* launch upload validity: the window lies inside the SDK DMA buffer heap, so a stream start
     * may overwrite an upload; 0xE1 needs an upload with no stream start since. */
    {
        launch_state_t ls = { 0 };
        CHECK(launch_jump_ok(&ls, 0x40068000u, 0), 0);   /* nothing uploaded */
        launch_on_write(&ls);
        CHECK(launch_jump_ok(&ls, 0x40068000u, 0), 1);
        CHECK(launch_jump_ok(&ls, 0x40070000u, 0), 0);   /* entry rule still applies */
        launch_on_stream_start(&ls);
        CHECK(launch_jump_ok(&ls, 0x40068000u, 0), 0);   /* stream may have overwritten it */
        launch_on_write(&ls);
        CHECK(launch_jump_ok(&ls, 0x40068000u, 0), 1);
        CHECK(launch_jump_ok(&ls, 0x40068000u, 1), 0);   /* flash session open */
    }
    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("ram_window: all checks passed\n");
    return 0;
}
