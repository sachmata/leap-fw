/* Host test for the version rules in firmware/common/launcher_proto.h. */
#include <stdio.h>
#include "launcher_proto.h"

static int fails;
#define CHECK(expr, want) do { int got = !!(expr); if (got != (want)) { \
    printf("FAIL %s: got %d want %d\n", #expr, got, (want)); fails++; } } while (0)

int main(void)
{
    CHECK(launcher_has_launch(0x99, 0x02), 1);  /* resident Slot 1 firmware */
    CHECK(launcher_has_launch(0x99, 0x03), 1);
    CHECK(launcher_has_launch(0x99, 0x01), 0);  /* no 0xE0/0xE1 */
    CHECK(launcher_has_launch(0x09, 0x11), 0);  /* stock */
    CHECK(launcher_has_launch(-1, -1), 0);      /* read error */
    CHECK(launcher_has_slot_flash(0x99, 0x03), 1);
    CHECK(launcher_has_slot_flash(0x99, 0x04), 1);
    CHECK(launcher_has_slot_flash(0x99, 0x02), 0);
    CHECK(launcher_has_slot_flash(0x09, 0x11), 0);
    /* uvcflash (stock's 0x28..0x2B magics) only against firmware that still has them */
    CHECK(stock_flash_writer_ok(0x11), 1);      /* stock 1.7.0 */
    CHECK(stock_flash_writer_ok(0x99), 0);      /* custom: magics retired in 99 03 */
    CHECK(stock_flash_writer_ok(-1), 0);        /* read error */
    if (fails)
        printf("%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
