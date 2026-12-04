/* Host test for firmware/common/frame_meta.h; built and run by tests/test_xu_policy.py. */
#include <stdio.h>
#include <string.h>
#include "frame_meta.h"

static int fails;
#define EQ(a, b) do { unsigned long _a = (unsigned long)(a), _b = (unsigned long)(b); if (_a != _b) { \
    printf("FAIL %s: got %lu want %lu\n", #a, _a, _b); fails++; } } while (0)

int main(void)
{
    static const uint8_t legacy[6] = { 0x78, 0x01, 0x02, 0x19, 0x0c, 0x50 };
    static const uint8_t logical[24] = { 0x78, 0x01, 0x02, 0x19, 0x0c, 0x50, 0x5a, 0x02,
                                         0x04, 0x03, 0x02, 0x01, 0xd0, 0xc0, 0xb0, 0xa0,
                                         0xdc, 0x05, 0x20, 0x04, 0, 0, 0, 0 };
    uint8_t want[FOOTER_V2_LEN], got[FOOTER_V2_LEN + 2];
    EQ(FOOTER_V2_LEN, 48);
    for (int i = 0; i < 24; i++) want[2 * i] = want[2 * i + 1] = logical[i];
    memset(got, 0xEE, sizeof got);
    /* footer_pack(dst, legacy6, counter, t_us, exposure_us, analog_gain, digital_gain) */
    footer_pack(got + 1, legacy, 0x01020304u, 0xA0B0C0D0u, 1500, 32, 4);
    if (memcmp(got + 1, want, FOOTER_V2_LEN) || got[0] != 0xEE || got[FOOTER_V2_LEN + 1] != 0xEE) {
        printf("FAIL footer_pack\n"); fails++;
    }

    /* frame_lead_us(vblank_rows, line_clks, rows_in_buffer): sensor time from the end of the
     * previous frame to the end of this frame's first DMA buffer, 27 MHz pixel clock */
    EQ(frame_lead_us(4, 864, 12), 512);        /* (4 + 12) * 864 / 27 */
    EQ(frame_lead_us(1038, 704, 12), 27377);   /* mode 2 at 30 fps on USB 3: ~27 ms */

    /* clock_us(os_ticks, wdt1_count, tick_pending). Measured sequence of one 32-count tick
     * (raw counter and tick logged at 3000 frame ends, 2026-12-01): -1, -2, -3, -4, then 25
     * held ~3 counts while the reload lands, then 24 ... 1, 0. The tick is counted when the
     * counter wraps past 0 (every read of 0 belonged to the old tick). */
    static const uint32_t seq[] = { 0xFFFFFFFFu, 0xFFFFFFFEu, 0xFFFFFFFDu, 0xFFFFFFFCu, 25,
                                    24, 23, 12, 2, 1, 0 };
    for (unsigned i = 1; i < sizeof seq / sizeof seq[0]; i++)
        if (!(clock_us(7, seq[i - 1], 0) < clock_us(7, seq[i], 0))) {
            printf("FAIL order at %u\n", i); fails++;
        }
    if (!(clock_us(7, 0, 0) < clock_us(8, 0xFFFFFFFFu, 0))) { printf("FAIL tick boundary\n"); fails++; }
    EQ(clock_us(0, 0xFFFFFFFFu, 0), 0);
    EQ(clock_us(0, 0xFFFFFFFCu, 0), 91);     /* 3 counts */
    EQ(clock_us(0, 25, 0), 152);             /* 5 counts: middle of the reload hold */
    EQ(clock_us(0, 24, 0), 213);             /* 7 counts */
    EQ(clock_us(0, 1, 0), 915);              /* 30 counts */
    EQ(clock_us(0, 0, 0), 946);              /* 31 counts */
    EQ(clock_us(1, 0xFFFFFFFFu, 0), 976);    /* 32 counts */
    /* wrapped but the interrupt still pending (read from an ISR): tick not counted yet */
    EQ(clock_us(5, 0xFFFFFFFFu, 1), clock_us(6, 0xFFFFFFFFu, 0));
    EQ(clock_us(5, 0xFFFFFFFEu, 1), clock_us(6, 0xFFFFFFFEu, 0));
    EQ(clock_us(5, 0, 1), clock_us(5, 0, 0));             /* other reads are unaffected */
    EQ(clock_us(5, 3, 1), clock_us(5, 3, 0));
    EQ(clock_us(5, 0x80000000u, 0), clock_us(5, 0xFFFFFFFBu, 0)); /* implausible wrap: clamp */
    EQ(clock_us(134217727u, 0xFFFFFFFFu, 0), (uint32_t)((134217727ull * 32u * 15625u) / 512u));

    if (fails) return 1;
    printf("ok\n");
    return 0;
}
