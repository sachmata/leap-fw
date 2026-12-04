/* Host test for firmware/common/uvc_xu.h; built and run by tests/test_xu_policy.py. */
#include <stdio.h>
#include <string.h>
#include "uvc_xu.h"

static int fails;
#define EQ(a, b) do { long _a = (long)(a), _b = (long)(b); if (_a != _b) { \
    printf("FAIL %s: got %ld want %ld\n", #a, _a, _b); fails++; } } while (0)

int main(void)
{
    uint16_t len = 0xFFFF; uint8_t info = 0xFF;

    EQ(xu_reply(XU_SEL_CALIBRATION, 0x85, &len, &info), 0); EQ(len, 156);   /* GET_LEN */
    EQ(xu_reply(XU_SEL_GEOMETRY, 0x85, &len, &info), 0);    EQ(len, 20);
    EQ(xu_reply(XU_SEL_CALIBRATION, 0x86, &len, &info), 0); EQ(info, 0x01); /* GET_INFO */
    EQ(xu_reply(XU_SEL_GEOMETRY, 0x86, &len, &info), 0);    EQ(info, 0x01);
    EQ(xu_reply(XU_SEL_CALIBRATION, 0x81, &len, &info), 0); EQ(len, 156);   /* GET_CUR */
    EQ(xu_reply(XU_SEL_GEOMETRY, 0x81, &len, &info), 0);    EQ(len, 20);
    EQ(xu_reply(XU_SEL_CALIBRATION, 0x01, &len, &info), -1);                /* SET_CUR */
    EQ(xu_reply(3, 0x81, &len, &info), -1);                                 /* unknown sel */
    EQ(xu_reply(0, 0x81, &len, &info), -1);
    EQ(xu_reply(XU_SEL_GEOMETRY, 0x82, &len, &info), -1);                   /* MIN */
    EQ(xu_reply(XU_SEL_GEOMETRY, 0x83, &len, &info), -1);                   /* MAX */
    EQ(xu_reply(XU_SEL_GEOMETRY, 0x84, &len, &info), -1);                   /* RES */
    EQ(xu_reply(XU_SEL_GEOMETRY, 0x87, &len, &info), -1);                   /* DEF */

    sensor_window_t w = sensor_window(640, 240, 240, 0, 0x30);
    uint8_t out[XU_GEOM_LEN];
    memset(out, 0xAA, sizeof out);
    xu_pack_geometry(out, &w, 640, 240, 0x30, 240);
    static const uint8_t want[20] = { 1, 0, 57, 0, 4, 0, 0x80, 2, 0xe0, 1, 2, 0,
                                      0x80, 2, 0xf0, 0, 0x30, 0, 0xf0, 0 };
    if (memcmp(out, want, sizeof want)) {
        printf("FAIL geometry:");
        for (int i = 0; i < 20; i++) printf(" %02x", out[i]);
        printf("\n"); fails++;
    }
    if (fails) return 1;
    printf("ok\n");
    return 0;
}
