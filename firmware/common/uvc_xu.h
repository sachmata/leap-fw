/*
 * UVC extension unit 6: read-only calibration and sensor-window controls.
 * Pure logic, shared by firmware/custom/main.c and the host test tests/c/test_uvc_xu.c.
 *
 * Selector 1 CALIBRATION: 156 bytes, reg[0x64..0xFF] verbatim (factory stereo calibration).
 * Selector 2 GEOMETRY:    20 bytes, ten little-endian uint16:
 *   version (1), col_start, row_start, win_w, win_h, bin, out_w, out_h, flip_bits, row_center
 */
#ifndef LMC1_UVC_XU_H
#define LMC1_UVC_XU_H

#include <stdint.h>
#include "sensor_window.h"

#define XU_UNIT              6u
#define XU_SEL_CALIBRATION   1u
#define XU_SEL_GEOMETRY      2u
#define XU_CALIB_LEN         156u
#define XU_GEOM_LEN          20u
#define XU_GEOM_VERSION      1u

#define UVC_GET_CUR   0x81u
#define UVC_GET_LEN   0x85u
#define UVC_GET_INFO  0x86u

/* 0: answer (GET_CUR: send *len_out bytes; GET_LEN: send *len_out as 2-byte LE;
 * GET_INFO: send *info_out). -1: stall (writes, MIN/MAX/RES/DEF, unknown selector). */
static inline int xu_reply(uint8_t sel, uint8_t req, uint16_t *len_out, uint8_t *info_out)
{
    uint16_t len;
    if (sel == XU_SEL_CALIBRATION) len = XU_CALIB_LEN;
    else if (sel == XU_SEL_GEOMETRY) len = XU_GEOM_LEN;
    else return -1;

    if (req == UVC_GET_CUR || req == UVC_GET_LEN) { *len_out = len; return 0; }
    if (req == UVC_GET_INFO) { *info_out = 0x01u; return 0; }   /* GET supported, no SET */
    return -1;
}

static inline void xu_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static inline void xu_pack_geometry(uint8_t out[XU_GEOM_LEN], const sensor_window_t *w,
                                    uint16_t out_w, uint16_t out_h, uint8_t flip_bits,
                                    uint16_t row_center)
{
    xu_put16(out + 0, XU_GEOM_VERSION);
    xu_put16(out + 2, w->col_start);
    xu_put16(out + 4, w->row_start);
    xu_put16(out + 6, w->win_w);
    xu_put16(out + 8, w->win_h);
    xu_put16(out + 10, w->bin);
    xu_put16(out + 12, out_w);
    xu_put16(out + 14, out_h);
    xu_put16(out + 16, flip_bits);
    xu_put16(out + 18, row_center);
}

#endif /* LMC1_UVC_XU_H */
