/*
 * OpenLMC1 launcher protocol, shared by the custom app (firmware/custom) and tools/fx3flash.
 *   Vendor requests (bmRequestType 0x40, device recipient):
 *     0xE0 RAM write: wValue = addr & 0xFFFF, wIndex = addr >> 16, 1..2048 B, launch window only
 *     0xE1 jump:      no data, entry = wIndex << 16 | wValue, inside the launch window
 *   Version marker in the vendor register window, reg[0x62..0x63]: 99 03 = launcher + fast slot
 *   flash (0xE4-0xE8), 99 02 = launcher only
 *   (99 01 = earlier custom builds without 0xE0/0xE1).
 */
#ifndef LAUNCHER_PROTO_H
#define LAUNCHER_PROTO_H

#define VREQ_LAUNCH_WRITE     0xE0u
#define VREQ_LAUNCH_JUMP      0xE1u
#define VREQ_LAUNCH_MAX       2048u
/* Fast slot flash (custom app only; rules: firmware/common/flash_policy.h). Inactive slot only.
 *   0xE4 ERASE  OUT, no data        erase the inactive slot, open a session
 *   0xE5 WRITE  OUT, 256..2048 B     wIndex:wValue = offset in slot; byte 0 always programmed 0xFF
 *   0xE6 READ   IN,  1..2048 B       wIndex:wValue = offset in slot
 *   0xE7 COMMIT OUT, no data        program flag byte 'C' (only from 0xFF), close the session
 *   0xE8 RESET  OUT, no data        device reset (~50 ms after the status stage) */
#define VREQ_FLASH_ERASE      0xE4u
#define VREQ_FLASH_WRITE      0xE5u
#define VREQ_FLASH_READ       0xE6u
#define VREQ_FLASH_COMMIT     0xE7u
#define VREQ_DEV_RESET        0xE8u

#define LAUNCHER_VERSION_HI   0x99u
#define LAUNCHER_VERSION_LO   0x03u

/* Host-side capability checks on the version register pair (negative = read error). */
static inline int launcher_has_launch(int hi, int lo)
{
    return hi == (int)LAUNCHER_VERSION_HI && lo >= 0x02;
}

static inline int launcher_has_slot_flash(int hi, int lo)
{
    return hi == (int)LAUNCHER_VERSION_HI && lo >= 0x03;
}

/* tools/uvcflash drives stock's reg[0x28..0x2B] magics. The custom firmware (99 xx) retired them
 * in 99 03 (it would silently ignore an erase and turn the image stream into fps settings), so
 * refuse any custom firmware; it has `fx3flash slot-flash` instead. */
static inline int stock_flash_writer_ok(int hi)
{
    return hi >= 0 && hi != (int)LAUNCHER_VERSION_HI;
}

#endif /* LAUNCHER_PROTO_H */
