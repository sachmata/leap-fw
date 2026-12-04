/*
 * Sensor readout window of the MT9V024 pair for a stream mode. Pure logic, shared by
 * firmware/custom (XU 6 GEOMETRY control) and the host test tests/c/test_sensor_window.c.
 * Same formulas as SensorApplyGeometryAndTiming (sensor_mt9v024.c), which stays unchanged
 * because it is pre-guard code (Gate A).
 */
#ifndef LMC1_SENSOR_WINDOW_H
#define LMC1_SENSOR_WINDOW_H

#include <stdint.h>

typedef struct {
    uint16_t col_start;   /* reg 0x01 */
    uint16_t row_start;   /* reg 0x02 */
    uint16_t win_w;       /* reg 0x04 */
    uint16_t win_h;       /* reg 0x03, rows read before binning */
    uint16_t bin;         /* vertical bin factor 1, 2 or 4 */
} sensor_window_t;

/* width/height: output size per camera; row_center, row_bin_shift: PU contrast sel 5/6;
 * flip_bits: reg 0x0D flip bits (0x30 = this board's normal orientation). */
static inline sensor_window_t sensor_window(uint16_t width, uint16_t height, uint16_t row_center,
                                            uint16_t row_bin_shift, uint8_t flip_bits)
{
    sensor_window_t w;
    uint16_t eff_height = (uint16_t)(480u >> row_bin_shift);
    uint16_t center = flip_bits ? (uint16_t)(484u - row_center) : (uint16_t)(row_center + 4u);
    uint16_t ratio = height ? (uint16_t)(eff_height / height) : 1u;

    w.col_start = (uint16_t)(((752u - width) >> 1) + 1u);
    w.row_start = (uint16_t)(center - (eff_height >> 1));
    w.win_w = width;
    w.win_h = eff_height;
    w.bin = (ratio >= 4) ? 4u : (ratio == 2 ? 2u : 1u);
    return w;
}

/* Vertical blanking in rows for a frame interval: same formula as SensorApplyGeometryAndTiming
 * (frame length = (frame_clks - 4) / line rounded down to whole rows, vblank clamped 4..3000).
 * interval_100ns at a 27 MHz pixel clock is interval * 2.7 clocks. */
static inline uint32_t sensor_vblank_rows(uint32_t interval_100ns, uint32_t fps_scale,
                                          uint16_t width, uint16_t hblank, uint16_t height)
{
    uint32_t scale = fps_scale ? fps_scale : 1000u;
    uint32_t frame_clks = (interval_100ns * 2700u) / scale;
    uint32_t line = (uint32_t)width + hblank;
    int32_t total = (frame_clks > 4u) ? (int32_t)((frame_clks - 4u) / line) : (int32_t)height;
    int32_t vblank = total - (int32_t)height;
    if (vblank < 4) vblank = 4;
    if (vblank > 3000) vblank = 3000;
    return (uint32_t)vblank;
}

#endif /* LMC1_SENSOR_WINDOW_H */
