/*
 * Which USB setup requests end a stream. Pure logic, shared by firmware/custom/main.c and the
 * host test tests/c/test_stream_ctl.c.
 *
 * - SET_INTERFACE(alt 0): leapcam and other libusb clients (stock behaviour).
 * - CLEAR_FEATURE(ENDPOINT_HALT) on the bulk stream endpoint 0x83: uvcvideo stops a bulk
 *   stream on an interface with a single alternate setting this way (as Windows does).
 *   Without it the firmware kept streaming into the stopped pipe and the next probe/commit
 *   failed with -EPROTO until the device was reset.
 */
#ifndef LMC1_STREAM_CTL_H
#define LMC1_STREAM_CTL_H

#include <stdint.h>

#define STREAM_EP_IN 0x83u

static inline int is_stream_stop(uint8_t bmReqType, uint8_t bRequest, uint16_t wValue,
                                 uint16_t wIndex)
{
    if ((bmReqType & 0x7Fu) == 0x01u && bRequest == 0x0Bu)          /* SET_INTERFACE */
        return (wValue & 0xFFu) == 0;
    if (bmReqType == 0x02u && bRequest == 0x01u && wValue == 0u)     /* CLEAR_FEATURE(HALT) */
        return (wIndex & 0xFFu) == STREAM_EP_IN;
    return 0;
}

#define PROBE_INTERVAL_MAX 333333u   /* 30 fps, the descriptors' slowest */

/* Frame interval the device commits to for a probe/commit request: uvcvideo clamps a request to
 * the descriptor maximum but not to the minimum (a 1000 fps request arrived as 10000, and the
 * device echoed it in GET_CUR while delivering its real maximum). 0 = fastest. */
static inline uint32_t probe_interval(uint32_t requested, uint32_t min_iv)
{
    if (requested == 0u || requested < min_iv) return min_iv;
    if (requested > PROBE_INTERVAL_MAX) return PROBE_INTERVAL_MAX;
    return requested;
}

#endif /* LMC1_STREAM_CTL_H */
