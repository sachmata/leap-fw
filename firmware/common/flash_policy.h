/*
 * Rules for the custom firmware's fast slot flash protocol (vendor requests 0xE4-0xE7).
 * Pure logic, shared by firmware/custom/main.c and the host test tests/c/test_flash_policy.c.
 * Spec: docs/design/2026-12-01-resident-fw-improvements-design.md §5.1.
 *
 * Flash layout (64 KB blocks): sector 0 = stage-1 + serial (0x00FF00), Slot 0 = blocks 1-7,
 * Slot 1 = blocks 8-14, sector 15 = calibration. Slot ids are 1 and 8 (the byte stage-1 leaves
 * at 0x4007F000). Only the INACTIVE slot (9 - boot_slot) may be erased, written or read here;
 * by construction that excludes sector 0, sector 15 and the running slot.
 */
#ifndef LMC1_FLASH_POLICY_H
#define LMC1_FLASH_POLICY_H

#include <stdint.h>

#define FLASH_SLOT_BLOCKS  7u
#define FLASH_SLOT_SIZE    (7u * 65536u)
#define FLASH_PAGE         256u
#define FLASH_XFER_MAX     2048u

typedef struct {
    uint8_t open;    /* ERASE done since boot/abort, no COMMIT since */
    uint8_t target;  /* slot id the session erased (1 or 8) */
} flash_session_t;

/* Inactive slot for a boot slot id; 0 = unknown boot, refuse everything. */
static inline uint8_t flash_target_slot(uint8_t boot_slot)
{
    return boot_slot == 1u ? 8u : (boot_slot == 8u ? 1u : 0u);
}

/* [offset, offset+len) inside one slot, without uint32_t wrap. */
static inline int flash_in_slot(uint32_t offset, uint32_t len)
{
    return offset < FLASH_SLOT_SIZE && len <= FLASH_SLOT_SIZE - offset;
}

static inline int flash_erase_ok(uint8_t boot_slot, uint8_t streaming)
{
    return !streaming && flash_target_slot(boot_slot) != 0u;
}

static inline int flash_write_ok(const flash_session_t *s, uint32_t offset, uint32_t len,
                                 uint8_t streaming)
{
    return s->open && !streaming && (s->target == 1u || s->target == 8u) &&
           offset % FLASH_PAGE == 0u && len % FLASH_PAGE == 0u &&
           len >= FLASH_PAGE && len <= FLASH_XFER_MAX && flash_in_slot(offset, len);
}

/* Readback is allowed with or without an open session (verify after COMMIT), not while
 * streaming (like every flash request). */
static inline int flash_read_ok(uint8_t boot_slot, uint32_t offset, uint32_t len, uint8_t streaming)
{
    return !streaming && flash_target_slot(boot_slot) != 0u && len >= 1u &&
           len <= FLASH_XFER_MAX && flash_in_slot(offset, len);
}

static inline int flash_commit_ok(const flash_session_t *s, uint8_t streaming)
{
    return s->open && !streaming && (s->target == 1u || s->target == 8u);
}

static inline uint32_t flash_abs(uint8_t target, uint32_t offset)
{
    return ((uint32_t)target << 16) + offset;
}

/* Last line of defence, checked by every SPI erase/program/read helper. */
static inline int flash_abs_allowed(uint32_t abs, uint32_t len, uint8_t boot_slot)
{
    uint8_t target = flash_target_slot(boot_slot);
    uint32_t base = (uint32_t)target << 16;

    if (target == 0u || len == 0u || abs < base)
        return 0;
    return flash_in_slot(abs - base, len);
}

/* Host policy (tools/fx3flash slot-flash): Slot 1 holds the resident fallback; overwriting it is
 * only allowed with an explicit opt-in (spec §7: only bytes that booted from Slot 0). */
static inline int slot_flash_target_ok(uint8_t target, int allow_slot1)
{
    return target == 1u || (target == 8u && allow_slot1);
}

#endif /* LMC1_FLASH_POLICY_H */
