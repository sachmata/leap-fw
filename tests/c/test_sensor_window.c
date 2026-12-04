/* Host test for firmware/common/sensor_window.h; built and run by tests/test_xu_policy.py. */
#include <stdio.h>
#include "sensor_window.h"

static int fails;
static void check(const char *what, sensor_window_t w, uint16_t cs, uint16_t rs, uint16_t ww,
                  uint16_t wh, uint16_t bin)
{
    if (w.col_start != cs || w.row_start != rs || w.win_w != ww || w.win_h != wh || w.bin != bin) {
        printf("FAIL %s: got {%u,%u,%u,%u,%u} want {%u,%u,%u,%u,%u}\n", what, w.col_start,
               w.row_start, w.win_w, w.win_h, w.bin, cs, rs, ww, wh, bin);
        fails++;
    }
}

int main(void)
{
    /* sensor_window(width, height, row_center, row_bin_shift, flip_bits) */
    check("mode 1", sensor_window(640, 480, 240, 0, 0x30), 57, 4, 640, 480, 1);
    check("mode 2", sensor_window(640, 240, 240, 0, 0x30), 57, 4, 640, 480, 2);
    check("mode 3", sensor_window(640, 120, 240, 0, 0x30), 57, 4, 640, 480, 4);
    check("mode 4", sensor_window(752, 480, 240, 0, 0x30), 1, 4, 752, 480, 1);
    check("mode 6", sensor_window(752, 120, 240, 0, 0x30), 1, 4, 752, 480, 4);
    check("row centre 200", sensor_window(640, 480, 200, 0, 0x30), 57, 44, 640, 480, 1);
    check("bin shift 1", sensor_window(640, 240, 240, 1, 0x30), 57, 124, 640, 240, 1);
    check("unflipped", sensor_window(640, 480, 240, 0, 0x00), 57, 4, 640, 480, 1);
    /* eff height < output height (shift 2, 240 rows): firmware writes bin 0 -> 1x */
    check("shift 2 at 240", sensor_window(640, 240, 240, 2, 0x30), 57, 184, 640, 120, 1);
    /* sensor_vblank_rows(interval_100ns, fps_scale, width, hblank, height): same formula as
     * SensorApplyGeometryAndTiming (frame length in whole rows, vblank clamped to 4..3000) */
    if (sensor_vblank_rows(63621, 1000, 640, 64, 240) != 4) { printf("FAIL vblank max rate\n"); fails++; }
    if (sensor_vblank_rows(333333, 1000, 640, 64, 240) != 1038) { printf("FAIL vblank 30 fps\n"); fails++; }
    if (sensor_vblank_rows(86806, 1000, 640, 224, 240) != 31) { printf("FAIL vblank USB 2\n"); fails++; }
    if (sensor_vblank_rows(10000000, 1, 640, 64, 240) != 3000) { printf("FAIL vblank clamp\n"); fails++; }
    if (sensor_vblank_rows(333333, 0, 640, 64, 240) != 1038) { printf("FAIL vblank scale 0\n"); fails++; }
    if (fails) return 1;
    printf("ok\n");
    return 0;
}
