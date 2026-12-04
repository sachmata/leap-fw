/*
 * When the custom app feeds its 30 s hardware watchdog (the TEST_ROLLBACK guard).
 * Pure logic, shared by firmware/custom/main.c and the host test tests/c/test_wdt_policy.c.
 */
#ifndef LMC1_WDT_POLICY_H
#define LMC1_WDT_POLICY_H

#include <stdint.h>

#ifndef WDT_BOOT_SLOT0
#define WDT_BOOT_SLOT0      1u     /* stage-1 value at 0x4007F000 after booting Slot 0 */
#endif
#define WDT_CLEAR_EVERY_MS  1000u
#define WDT_DEFER_MAX_MS    5000u

/*
 * boot_slot:      byte stage-1 left at 0x4007F000 (1 = Slot 0, 8 = Slot 1)
 * usb_configured: a host has sent SET_CONFIGURATION
 * streaming, resync_pending: a post-overrun resync is waiting on the USB drain
 * since_ms:       ms since the last clear
 *
 * - Slot 0 (test build): fed only once a host configured it. A build that never gets that
 *   far is reset by the guard and stage-1 falls back to Slot 1.
 * - Otherwise (the resident build in Slot 1): fed whenever the loop runs, host or not, so a
 *   power-only device does not reboot every 30 s. The watchdog still catches a hung loop.
 * - At most once a second: each clear writes the always-on WDT0 register (~2 ms).
 * - Not while a resync is pending during streaming (it holds the GPIF gate), deferred at
 *   most 5 s so a host that stops reading cannot starve it.
 */
static inline int wdt_should_clear(uint8_t boot_slot, uint8_t usb_configured, uint8_t streaming,
                                   uint8_t resync_pending, uint32_t since_ms)
{
    if (boot_slot == WDT_BOOT_SLOT0 && !usb_configured)
        return 0;
    if (since_ms < WDT_CLEAR_EVERY_MS)
        return 0;
    if (streaming && resync_pending && since_ms < WDT_DEFER_MAX_MS)
        return 0;
    return 1;
}

#endif /* LMC1_WDT_POLICY_H */
