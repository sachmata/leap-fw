/* Host test for firmware/common/stream_ctl.h; built and run by tests/test_xu_policy.py. */
#include <stdio.h>
#include "stream_ctl.h"

static int fails;
#define EQ(a, b) do { int _a = (a), _b = (b); if (_a != _b) { \
    printf("FAIL %s: got %d want %d\n", #a, _a, _b); fails++; } } while (0)

int main(void)
{
    /* is_stream_stop(bmRequestType, bRequest, wValue, wIndex) */
    EQ(is_stream_stop(0x01, 0x0B, 0, 1), 1);      /* SET_INTERFACE(1, alt 0): leapcam, libusb */
    EQ(is_stream_stop(0x01, 0x0B, 0, 0), 1);      /* any interface alt 0 (as before) */
    EQ(is_stream_stop(0x01, 0x0B, 1, 1), 0);      /* alt 1 */
    EQ(is_stream_stop(0x02, 0x01, 0, 0x83), 1);   /* CLEAR_FEATURE(ENDPOINT_HALT, 0x83): uvcvideo */
    EQ(is_stream_stop(0x02, 0x01, 0, 0x82), 0);   /* interrupt endpoint */
    EQ(is_stream_stop(0x02, 0x03, 0, 0x83), 0);   /* SET_FEATURE(HALT) */
    EQ(is_stream_stop(0x02, 0x01, 1, 0x83), 0);   /* other feature selector */
    EQ(is_stream_stop(0x21, 0x01, 0x0200, 0x0001), 0); /* VS commit */
    /* probe_interval(requested, min): the interval the device commits to. uvcvideo clamps a
     * request to the descriptor maximum but not to the minimum (1000 fps arrived as 10000). */
    EQ((int)probe_interval(10000, 63621), 63621);
    EQ((int)probe_interval(0, 63621), 63621);          /* unset: fastest */
    EQ((int)probe_interval(166667, 63621), 166667);
    EQ((int)probe_interval(1000000, 63621), 333333);   /* slower than 30 fps */
    EQ((int)probe_interval(63621, 63621), 63621);
    if (fails) return 1;
    printf("ok\n");
    return 0;
}
