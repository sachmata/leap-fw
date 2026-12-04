/*
 * RAM address windows shared by the launcher app (firmware/custom), the RAM loader
 * (firmware/loader) and the host tool (tools/fx3flash). Host- and target-compilable.
 *
 *  - Launch window [0x40068000, 0x40070000): the only RAM the launcher app's 0xE0 request may
 *    write and the only place its 0xE1 jump may land. The loader is linked there.
 *  - Loader write ranges: ITCM [0x100, 0x4000) and SYSMEM [0x40003000, 0x40068000) — the app
 *    load ranges, excluding the vectors, the DMA descriptor area, the loader itself, its USB
 *    scratch (0x40077000) and stage-1's region / slot byte (0x40078000+, 0x4007F000).
 *
 * All predicates require 4-byte alignment, reject 32-bit overflow and require the whole
 * [addr, addr + len) inside a single allowed range.
 */
#ifndef RAM_WINDOW_H
#define RAM_WINDOW_H

#include <stdint.h>

#define LAUNCH_WIN_START   0x40068000u
#define LAUNCH_WIN_END     0x40070000u
#define LOADER_ITCM_START  0x00000100u
#define LOADER_ITCM_END    0x00004000u
#define LOADER_SYS_START   0x40003000u
#define LOADER_SYS_END     0x40068000u

static inline int ram_range_in(uint32_t addr, uint32_t len, uint32_t start, uint32_t end)
{
    if (addr & 3u)
        return 0;
    if (addr < start || addr >= end) /* the start address itself must lie in the range */
        return 0;
    return len <= end - addr; /* no addr + len: cannot overflow */
}

static inline int launcher_range_ok(uint32_t addr, uint32_t len)
{
    return ram_range_in(addr, len, LAUNCH_WIN_START, LAUNCH_WIN_END);
}

static inline int launcher_entry_ok(uint32_t entry)
{
    return ram_range_in(entry, 4u, LAUNCH_WIN_START, LAUNCH_WIN_END);
}

static inline int loader_range_ok(uint32_t addr, uint32_t len)
{
    return ram_range_in(addr, len, LOADER_ITCM_START, LOADER_ITCM_END) ||
           ram_range_in(addr, len, LOADER_SYS_START, LOADER_SYS_END);
}

/*
 * Launch upload validity (launcher app). The launch window lies inside the SDK's DMA buffer heap
 * (0x40040000-0x40078000): the video channel needs 2 x 6 x 16 KB = 192 KB, which does not fit
 * below 0x40068000, so the heap cannot be capped there. Idle buffers are harmless, but a stream
 * start may overwrite uploaded code. So a jump needs an upload (0xE0) with no stream start since.
 */
typedef struct {
    uint8_t valid;
} launch_state_t;

static inline void launch_on_write(launch_state_t *s)
{
    s->valid = 1;
}

static inline void launch_on_stream_start(launch_state_t *s)
{
    s->valid = 0;
}

/* No jump while a fast-flash session (0xE4-0xE7) is open: finish or abort the flash first. */
static inline int launch_jump_ok(const launch_state_t *s, uint32_t entry, int flash_session_open)
{
    return s->valid && !flash_session_open && launcher_entry_ok(entry);
}

#endif /* RAM_WINDOW_H */
