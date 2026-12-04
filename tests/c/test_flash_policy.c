/* Host test for firmware/common/flash_policy.h; built and run by tests/test_flash_policy.py. */
#include <stdio.h>
#include "flash_policy.h"

static int fails;
#define CHECK(expr, want) do { int got = !!(expr); if (got != (want)) { \
    printf("FAIL %s: got %d want %d\n", #expr, got, (want)); fails++; } } while (0)
#define CHECKV(expr, want) do { unsigned long got = (unsigned long)(expr); \
    if (got != (unsigned long)(want)) { printf("FAIL %s: got 0x%lx want 0x%lx\n", #expr, got, \
    (unsigned long)(want)); fails++; } } while (0)

int main(void)
{
    flash_session_t open1 = { 1, 1 }, closed1 = { 0, 1 }, open8 = { 1, 8 };

    /* target slot = inactive slot; anything but 1/8 refuses everything */
    CHECKV(flash_target_slot(1), 8);
    CHECKV(flash_target_slot(8), 1);
    CHECKV(flash_target_slot(0), 0);
    CHECKV(flash_target_slot(0xFF), 0);
    CHECKV(flash_target_slot(2), 0);

    CHECK(flash_erase_ok(1, 0), 1);
    CHECK(flash_erase_ok(8, 0), 1);
    CHECK(flash_erase_ok(1, 1), 0);   /* streaming */
    CHECK(flash_erase_ok(0, 0), 0);
    CHECK(flash_erase_ok(0xFF, 0), 0);

    CHECK(flash_write_ok(&open1, 0, 2048, 0), 1);
    CHECK(flash_write_ok(&open1, 256u * 1791u, 256, 0), 1);   /* last page */
    CHECK(flash_write_ok(&open1, 256u * 1792u, 256, 0), 0);   /* past slot end */
    CHECK(flash_write_ok(&open1, 256u * 1791u, 512, 0), 0);   /* crosses slot end */
    CHECK(flash_write_ok(&open1, 128, 256, 0), 0);            /* unaligned offset */
    CHECK(flash_write_ok(&open1, 0, 300, 0), 0);              /* not a page multiple */
    CHECK(flash_write_ok(&open1, 0, 0, 0), 0);
    CHECK(flash_write_ok(&open1, 0, 4096, 0), 0);             /* > 2048 */
    CHECK(flash_write_ok(&open1, 0xFFFFFF00u, 512, 0), 0);    /* wraps */
    CHECK(flash_write_ok(&open1, 0, 256, 1), 0);              /* streaming */
    CHECK(flash_write_ok(&closed1, 0, 256, 0), 0);            /* no session */
    CHECK(flash_write_ok(&open8, 0, 256, 0), 1);

    CHECK(flash_read_ok(8, 0, 1, 0), 1);
    CHECK(flash_read_ok(8, FLASH_SLOT_SIZE - 1u, 1, 0), 1);
    CHECK(flash_read_ok(8, FLASH_SLOT_SIZE, 1, 0), 0);
    CHECK(flash_read_ok(8, FLASH_SLOT_SIZE - 1u, 2, 0), 0);
    CHECK(flash_read_ok(8, 0xFFFFFFFFu, 2, 0), 0);
    CHECK(flash_read_ok(8, 0, 0, 0), 0);
    CHECK(flash_read_ok(8, 0, 2049, 0), 0);
    CHECK(flash_read_ok(0, 0, 1, 0), 0);

    CHECK(flash_read_ok(8, 0, 1, 1), 0);   /* streaming: every flash request refused */
    CHECK(flash_commit_ok(&open1, 0), 1);
    CHECK(flash_commit_ok(&closed1, 0), 0);
    CHECK(flash_commit_ok(&open1, 1), 0);

    CHECKV(flash_abs(8, 0), 0x80000u);
    CHECKV(flash_abs(1, 0x100), 0x10100u);

    /* last line of defence: only inside the inactive slot */
    CHECK(flash_abs_allowed(0x10000u, 256, 8), 1);
    CHECK(flash_abs_allowed(0x7FF00u, 256, 8), 1);
    CHECK(flash_abs_allowed(0x7FF00u, 512, 8), 0);   /* runs into Slot 1 */
    CHECK(flash_abs_allowed(0x80000u, 256, 8), 0);   /* active slot */
    CHECK(flash_abs_allowed(0x0FF00u, 256, 8), 0);   /* sector 0 (serial) */
    CHECK(flash_abs_allowed(0x0FF00u, 512, 8), 0);   /* straddles sector 0 / Slot 0 */
    CHECK(flash_abs_allowed(0xF0000u, 256, 1), 0);   /* sector 15 (calibration) */
    CHECK(flash_abs_allowed(0xEFF00u, 512, 1), 0);   /* straddles Slot 1 / sector 15 */
    CHECK(flash_abs_allowed(0x80000u, 256, 1), 1);
    CHECK(flash_abs_allowed(0x10000u, 256, 1), 0);   /* active slot */
    CHECK(flash_abs_allowed(0x10000u, 0, 8), 0);
    CHECK(flash_abs_allowed(0xFFFFFF00u, 512, 8), 0);
    CHECK(flash_abs_allowed(0x10000u, 256, 0), 0);   /* unknown boot slot */

    /* host tool: Slot 1 (the resident fallback) only with an explicit opt-in */
    CHECK(slot_flash_target_ok(1, 0), 1);
    CHECK(slot_flash_target_ok(8, 0), 0);
    CHECK(slot_flash_target_ok(8, 1), 1);
    CHECK(slot_flash_target_ok(0, 1), 0);

    if (fails)
        printf("%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
