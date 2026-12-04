/* Host test for firmware/common/wdt_policy.h; built and run by tests/test_wdt_policy.py. */
#include <stdio.h>
#include "wdt_policy.h"

static int fails;
#define CHECK(expr, want) do { int got = !!(expr); if (got != (want)) { \
    printf("FAIL %s: got %d want %d\n", #expr, got, (want)); fails++; } } while (0)

int main(void)
{
    /* wdt_should_clear(boot_slot, usb_configured, streaming, resync_pending, since_ms) */

    /* Resident (booted from Slot 1, 0x4007F000 == 8): fed with no host at all, so a
     * power-only device does not reboot every 30 s. */
    CHECK(wdt_should_clear(8, 0, 0, 0, 1000), 1);
    CHECK(wdt_should_clear(8, 1, 0, 0, 1000), 1);
    /* Slot 0 test build: only fed once a host configured it; otherwise the guard resets it
     * into Slot 1 (that is its job). */
    CHECK(wdt_should_clear(1, 0, 0, 0, 1000), 0);
    CHECK(wdt_should_clear(1, 0, 0, 0, 60000), 0);
    CHECK(wdt_should_clear(1, 1, 0, 0, 1000), 1);
    /* Rate limit: at most once a second (each clear costs ~2 ms). */
    CHECK(wdt_should_clear(8, 0, 0, 0, 999), 0);
    CHECK(wdt_should_clear(1, 1, 0, 0, 0), 0);
    /* Not while a resync is pending during streaming, but deferred at most 5 s. */
    CHECK(wdt_should_clear(8, 1, 1, 1, 1000), 0);
    CHECK(wdt_should_clear(8, 1, 1, 1, 4999), 0);
    CHECK(wdt_should_clear(8, 1, 1, 1, 5000), 1);
    CHECK(wdt_should_clear(1, 1, 1, 1, 5000), 1);
    /* a stale resync flag while not streaming does not block it */
    CHECK(wdt_should_clear(8, 1, 0, 1, 1000), 1);
    /* other bootstrap values (unknown) count as resident: never reset an idle device */
    CHECK(wdt_should_clear(0, 0, 0, 0, 1000), 1);

    if (fails)
        printf("%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
