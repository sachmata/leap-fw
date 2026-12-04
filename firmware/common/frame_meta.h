/*
 * Per-frame metadata: footer v2 and the capture clock. Pure logic, shared by
 * firmware/custom/main.c and the host test tests/c/test_frame_meta.c.
 *
 * Footer v2: the last 48 bytes of every frame. Each logical byte is written twice (the frame is
 * L/R byte-interleaved, so both cameras' bottom rows carry a copy); logical record
 * r = frame[-48:][0::2]:
 *   r[0..5]   legacy footer (row centre, LED strobe state, exposure low bits, gain low bits,
 *             bin shift), unchanged
 *   r[6]      0x5A magic
 *   r[7]      2 (version)
 *   r[8..11]  frame counter, little-endian (1 = first frame after stream start)
 *   r[12..15] capture time in microseconds, little-endian, wraps at 2^32 (~71.6 min): the end of
 *             the previous frame, where this frame's vblank and exposure start
 *   r[16..17] exposure in microseconds, little-endian
 *   r[18]     analog gain (16..63), r[19] digital gain (4..15)
 *   r[20..23] 0 (reserved)
 *
 * Capture clock: the SDK's OS timer runs on watchdog timer 1 of the 32.768 kHz always-on
 * domain, a down-counter the SDK reloads with 25 each tick (cyu3vic.c). Measured sequence of one
 * 32-count tick (raw counter and tick logged at 3000 frame ends, 2026-12-01): -1, -2, -3, -4,
 * then 25 held ~3 counts while the reload lands in the slow domain, then 24 ... 1, 0; the tick
 * is counted when the counter wraps past 0. Ticks plus the counts elapsed in the tick give
 * ~30.5 us resolution (+-1 count during the reload hold). Read only, never written.
 */
#ifndef LMC1_FRAME_META_H
#define LMC1_FRAME_META_H

#include <stdint.h>

#define FOOTER_V2_LEN       48u
#define FOOTER_MAGIC        0x5Au
#define FOOTER_VERSION      2u
#define CLOCK_TICK_COUNTS   32u
#define CLOCK_RELOAD        25u
#define CLOCK_WRAP_MAX      4u     /* counts into the tick of the deepest wrapped read (-4 = 3) */
#define CLOCK_RELOAD_AT     5u     /* counts into the tick while 25 is held (4..6) */
#define CLOCK_HZ            32768u

static inline void footer_pack(uint8_t *dst, const uint8_t legacy6[6], uint32_t counter,
                               uint32_t t_us, uint16_t exposure_us, uint8_t analog_gain,
                               uint8_t digital_gain)
{
    uint8_t r[FOOTER_V2_LEN / 2];
    for (int i = 0; i < 6; i++) r[i] = legacy6[i];
    r[6] = FOOTER_MAGIC;
    r[7] = FOOTER_VERSION;
    for (int i = 0; i < 4; i++) {
        r[8 + i]  = (uint8_t)(counter >> (8 * i));
        r[12 + i] = (uint8_t)(t_us >> (8 * i));
    }
    r[16] = (uint8_t)exposure_us;
    r[17] = (uint8_t)(exposure_us >> 8);
    r[18] = analog_gain;
    r[19] = digital_gain;
    r[20] = r[21] = r[22] = r[23] = 0;
    for (unsigned i = 0; i < FOOTER_V2_LEN / 2; i++) dst[2 * i] = dst[2 * i + 1] = r[i];
}

/* Sensor time from the end of the previous frame to the end of this frame's first DMA buffer:
 * vblank plus the rows that buffer holds, at a 27 MHz pixel clock. The first frame of a stream
 * (and the first after a resync) has no frame-end stamp before it; its stamp is taken when that
 * buffer arrives and moved back by this much. */
static inline uint32_t frame_lead_us(uint32_t vblank_rows, uint32_t line_clks,
                                     uint32_t rows_in_buffer)
{
    return (uint32_t)(((uint64_t)(vblank_rows + rows_in_buffer) * line_clks) / 27u);
}

/* ticks: CyU3PGetTime(); wdt1_count: the WDT1 counter read in the same tick; tick_pending: the
 * OS timer interrupt (VIC vector 4) is raised but not yet handled (only seen from an ISR). */
static inline uint32_t clock_us(uint32_t ticks, uint32_t wdt1_count, uint32_t tick_pending)
{
    uint32_t in_tick;
    if (wdt1_count > CLOCK_RELOAD) {                      /* wrapped: -w, w-1 counts in */
        uint32_t w = 0u - wdt1_count;
        in_tick = (w - 1u > CLOCK_WRAP_MAX) ? CLOCK_WRAP_MAX : w - 1u;
        if (tick_pending)
            in_tick += CLOCK_TICK_COUNTS;                 /* wrapped, tick not counted yet */
    } else if (wdt1_count == CLOCK_RELOAD) {
        in_tick = CLOCK_RELOAD_AT;
    } else {
        in_tick = CLOCK_TICK_COUNTS - 1u - wdt1_count;    /* 24 .. 0 -> 7 .. 31 */
    }
    uint64_t counts = (uint64_t)ticks * CLOCK_TICK_COUNTS + in_tick;
    return (uint32_t)((counts * 15625u) / 512u);          /* 1e6 / 32768 = 15625 / 512 */
}

#endif /* LMC1_FRAME_META_H */
