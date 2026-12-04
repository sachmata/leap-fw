/*
 * Open-source custom FX3 firmware for Leap Motion Controller (LMC1, f182:0003).
 *
 * Features:
 *   - Dual MT9V024 stereo IR capture over 16-bit AN75779 GPIF II + bulk EP 0x83
 *   - No SHA-1 auth gate (works directly with V4L2/uvcvideo & leapcam)
 *   - No adaptive bandwidth throttling (full 115 fps across unlimited stream restarts)
 *   - Full UVC control compatibility (exposure, analog/digital gain, HDR, flip, IR LEDs, ROI)
 *   - Factory serial (0x00FF00) & calibration (0x0F0064) readout + uvcflash A/B slot support
 */

#include "cyu3system.h"
#include "cyu3os.h"
#include "cyu3dma.h"
#include "cyu3socket.h"
#include "cyu3error.h"
#include "cyu3usb.h"
#include "cyu3pib.h"
#include "cyu3gpif.h"
#include "cyu3gpio.h"
#include "cyu3utils.h"
#include "cyu3i2c.h"
#include "cyu3vic.h"

#include "gpif_config.h"
#include "usb_desc.h"
#include "sensor_mt9v024.h"
#include "spi_flash.h"
#include "spi_flash_fast.h"
#include "../common/ram_window.h"
#include "../common/launcher_proto.h"
#include "../common/wdt_policy.h"
#include "../common/flash_policy.h"
#include "../common/uvc_xu.h"
#include "../common/frame_meta.h"
#include "../common/stream_ctl.h"

#define EP_STREAM_IN        0x83
#define EP_CTRL_IN          0x82
#define DMA_BUF_SIZE        16384u
#define DMA_BUF_COUNT       6u
#define UVC_HEADER_LEN      12u
#define UVC_FOOTER_LEN      4u
#define DMA_PAYLOAD_MAX     (DMA_BUF_SIZE - UVC_HEADER_LEN - UVC_FOOTER_LEN) /* 0x3FF0 */

#define EVT_START_STREAM    (1u << 0)
#define EVT_STOP_STREAM     (1u << 1)
#define EVT_UVC_CTRL        (1u << 2)
#define EVT_JUMP_BOOTER     (1u << 3)
#define EVT_FLASH_REQ       (1u << 4)
#define EVT_DEV_RESET       (1u << 5)
#define EVT_FLASH_ABORT     (1u << 6)

/* OpenLMC1 launcher vendor requests 0xE0/0xE1: firmware/common/launcher_proto.h */

/* UVC Probe/Commit control (26 bytes) */
static uint8_t g_uvc_probe[26] __attribute__ ((aligned (32))) = {
    0x00, 0x00,             /* bmHint */
    0x01,                   /* bFormatIndex */
    0x02,                   /* bFrameIndex (default 640x240) */
    0xAC, 0x53, 0x01, 0x00, /* dwFrameInterval (86956 = 115 fps) */
    0x00, 0x00,             /* wKeyFrameRate */
    0x00, 0x00,             /* wPFrameRate */
    0x00, 0x00,             /* wCompQuality */
    0x00, 0x00,             /* wCompWindowSize */
    0x00, 0x00,             /* wDelay */
    0x00, 0xB0, 0x04, 0x00, /* dwMaxVideoFrameSize (307200) */
    0x00, 0x40, 0x00, 0x00, /* dwMaxPayloadTransferSize (16384) */
};

static uint8_t g_ep0_buf[64] __attribute__ ((aligned (32)));
static uint8_t g_xu_buf[160] __attribute__ ((aligned (32)));  /* XU 6 replies (156 B calibration) */
static uint8_t g_launch_buf[VREQ_LAUNCH_MAX] __attribute__ ((aligned (32)));
static volatile uint32_t g_jump_entry = 0;
static launch_state_t g_launch; /* 0xE1 needs a 0xE0 upload with no stream start since */
static uint8_t g_reg[256];
static uint8_t g_reg_addr = 0;

static CyU3PThread          g_app_thread;
static CyU3PThread          g_ctrl_thread;
static CyU3PEvent           g_events;
static CyU3PDmaMultiChannel g_dma_ch;

static volatile uint8_t  g_streaming     = 0;
static volatile uint8_t  g_gpif_loaded   = 0;
static volatile uint8_t  g_usb_configured = 0;
static volatile uint8_t  g_gpif_eof      = 0;
static volatile uint8_t  g_pib_overrun   = 0;  /* PIB write overrun seen: resync at the next EOF */
#if TEST_ROLLBACK
static uint32_t          g_wdt_last      = 0;  /* CyU3PGetTime() of the last watchdog clear */
#endif
static volatile uint8_t  g_new_frame     = 1;
static volatile uint8_t  g_fid           = 0;
static volatile uint32_t g_frame_count   = 0;
static uint32_t          g_seq           = 0;  /* frames sent since stream start (footer v2) */
static uint32_t          g_frame_t_us    = 0;  /* capture time of the current frame, us */
/* End of the previous frame (gpif_sm_isr), us: frame N is stamped with the end of frame N-1,
 * where its vblank (and exposure) starts. Taken in the ISR, so it has no thread latency. */
static volatile uint32_t g_eof_t_us      = 0;
static volatile uint8_t  g_eof_t_valid   = 0;

/* Watchdog timer 1 counter (GCTLAON, always-on domain): the SDK's OS tick timer. */
#define WDT1_COUNTER (*(volatile uint32_t *)0xE005001Cu)
/* VIC raw interrupt status; bit 4 = CY_U3P_VIC_WDT_VECTOR (the OS tick timer) */
#define VIC_RAW_STATUS (*(volatile uint32_t *)0xFFFFF008u)
/* GCTLAON watchdog_cs; bit 10 = INTR1, timer 1's interrupt flag (cleared by the SDK handler) */
#define WDT_CS (*(volatile uint32_t *)0xE0050014u)

/* Capture time in us (firmware/common/frame_meta.h). Re-read if a tick lands in between. */
static __attribute__((noinline)) uint32_t frame_clock_now(void)
{
    uint32_t t1, t2, c, pending;
    do {
        t1 = CyU3PGetTime();
        c  = WDT1_COUNTER;
        /* VIC raw bit 4 can lag the timer's own interrupt flag (GCTLAON watchdog_cs INTR1).
         * Known limit: a read in the first count after the wrap (-1) sometimes precedes the
         * tick with neither flag set; ~0.3% of stamps at 270-310 fps come out one tick
         * (976.6 us) early (measured 2026-12-01). */
        pending = ((VIC_RAW_STATUS >> 4) | (WDT_CS >> 10)) & 1u;
        t2 = CyU3PGetTime();
    } while (t1 != t2);
    return clock_us(t1, c, pending);
}
static volatile uint32_t g_prod_count    = 0;
static volatile uint32_t g_cons_count    = 0;

static volatile uint8_t  g_led_en[3]     = {1, 1, 1};
static volatile uint16_t g_led_mode      = 0;
static volatile uint8_t  g_led_alt       = 0;
static volatile uint16_t g_req_row_center = 240;
static volatile uint16_t g_req_row_shift  = 0;
/* Fast slot flash session (0xE4-0xE7). SPI is only touched from the ctrl thread. */
static volatile flash_session_t g_fs;
static volatile uint8_t  g_flash_bmreq = 0, g_flash_req = 0;
static volatile uint16_t g_flash_val = 0, g_flash_idx = 0, g_flash_len = 0;

static volatile uint16_t g_pending_ctrl_req  = 0;
static volatile uint16_t g_pending_ctrl_val  = 0;
static volatile uint16_t g_pending_ctrl_idx  = 0;
static volatile uint16_t g_pending_ctrl_len  = 0;
static volatile uint16_t g_contrast_val      = 0;

enum { STATUS_LED_OFF = 0, STATUS_LED_GREEN = 1, STATUS_LED_RED = 2 };

static void set_status_led(uint8_t color)
{
    /* Verified on hardware: GPIO24=1,GPIO23=0 -> GREEN; GPIO24=0,GPIO23=1 -> RED;
     * 0,0 is NOT off (dim red). Testing 1,1 as OFF. */
    CyU3PGpioSetValue(GPIO_STATUS_LED_B, (color != STATUS_LED_RED)   ? CyTrue : CyFalse);
    CyU3PGpioSetValue(GPIO_STATUS_LED_A, (color != STATUS_LED_GREEN) ? CyTrue : CyFalse);
}

static void update_status_led(void)
{
    if (g_streaming) {
        set_status_led(STATUS_LED_GREEN); /* Solid GREEN while streaming */
        return;
    }
    uint32_t t = CyU3PGetTime();
    if (!g_usb_configured) {
        /* Fast 5 Hz RED blink: booted, waiting for USB */
        set_status_led(((t / 100u) & 1u) ? STATUS_LED_RED : STATUS_LED_OFF);
    } else {
        /* Slow GREEN heartbeat (150 ms ON every 2000 ms): enumerated & idle */
        set_status_led(((t % 2000u) < 150u) ? STATUS_LED_GREEN : STATUS_LED_OFF);
    }
}

static void update_ir_leds_eof(void)
{
    uint8_t l0 = g_led_en[0], l1 = g_led_en[1], l2 = g_led_en[2];
    uint16_t mode = g_led_mode;
    uint32_t fc = g_frame_count;

    if (mode == 0) {
        /* Direct per-LED enables */
    } else if (mode <= 15) {
        uint32_t mod = fc % mode;
        if (mod == 1 && mode > 2) {
            g_led_alt ^= 1u;
            l0 = l0 ? (uint8_t)(!g_led_alt) : 0;
            l2 = l2 ? g_led_alt : 0;
        } else {
            uint8_t on = (mod != 0) ? 1 : 0;
            l0 = l0 ? on : 0;
            l1 = l1 ? on : 0;
            l2 = l2 ? on : 0;
        }
    } else if (mode <= 21) {
        switch (mode) {
            case 16: l0 = ((fc & 3u) == 1u); l1 = ((fc & 1u) == 0u); l2 = ((fc & 3u) == 3u); break;
            case 17: l0 = ((fc & 1u) == 0u); l1 = 1;                 l2 = ((fc & 1u) == 1u); break;
            case 18: l0 = ((fc % 3u) == 2u); l1 = ((fc % 3u) == 1u); l2 = ((fc % 3u) == 0u); break;
            case 19: l0 = ((fc % 3u) == 0u); l1 = ((fc % 3u) == 1u); l2 = ((fc % 3u) == 2u); break;
            case 20: l0 = ((fc % 3u) != 2u); l1 = ((fc % 3u) != 1u); l2 = ((fc % 3u) != 0u); break;
            case 21: l0 = ((fc % 3u) != 0u); l1 = ((fc % 3u) != 1u); l2 = ((fc % 3u) != 2u); break;
            default: break;
        }
    }

    CyU3PGpioSetValue(GPIO_IR_LED_0, l0 ? CyTrue : CyFalse);
    CyU3PGpioSetValue(GPIO_IR_LED_1, l1 ? CyTrue : CyFalse);
    CyU3PGpioSetValue(GPIO_IR_LED_2, l2 ? CyTrue : CyFalse);
}

static void write_frame_footer(uint8_t *buf, uint32_t count)
{
    if (count < FOOTER_V2_LEN)
        return;
    uint16_t rc = SensorGetRowCenter();
    uint16_t exp = SensorGetExposureUs();
    uint16_t gain = SensorGetAnalogGain();
    uint16_t shift = SensorGetRowBinShift();
    uint16_t mod = g_led_mode ? (uint16_t)(g_frame_count % g_led_mode) : 0;
    uint8_t led_on = (g_led_mode == 0 || mod != 0) ? 1 : 0;

    uint8_t b0 = (uint8_t)(rc >> 1);
    uint8_t b1 = (uint8_t)(((mod >> 4) & 7u) | ((g_led_alt & 1u) << 3));
    uint8_t b2 = (uint8_t)(mod & 0x0Fu);
    uint8_t b3 = (uint8_t)((led_on << 4) | ((exp >> 5) & 0x0Fu));
    uint8_t b4 = (uint8_t)(exp & 0x1Fu);
    uint8_t b5 = (uint8_t)((gain & 0x1Fu) | ((shift & 3u) << 6));

    const uint8_t legacy[6] = { b0, b1, b2, b3, b4, b5 };
    footer_pack(buf + (count - FOOTER_V2_LEN), legacy, g_seq, g_frame_t_us, exp,
                (uint8_t)gain, (uint8_t)SensorGetDigitalGain());
}

static void handle_reg_write(uint8_t val)
{
    if (g_reg_addr < 0x10 || (g_reg_addr >= 0x50 && g_reg_addr <= 0x63))
        return; /* Read-only serial / Fuse ID / slot / version */

    g_reg[g_reg_addr] = val;

    /* reg[0x28..0x2B] are plain storage: the stock-compatible uvcflash magics (erase + CT 0x06
     * word stream, slot flip) were retired for the 0xE4-0xE8 fast slot flash requests. */
}

/* GPIF II SM interrupt (INTR_CPU at end of frame): wrap up the partial DMA buffer.
 * Runs in interrupt context (CyU3PGpifRegisterSMIntrCallback). The thread-context
 * CyU3PGpifRegisterCallback goes through the PIB thread (priority 4, below the DMA thread) and
 * CyU3PDmaMultiChannelSetWrapUp waits for the channel mutex the app thread holds in
 * GetBuffer/CommitBuffer. That combination occasionally reopened the gate after mode 4's 150 us
 * vblank: capture started mid-row and the frame came out short by < 1 row (measured ~1 frame per
 * 3 s at 752x480). Here: no mutex, only the socket's wrap-up bit and the SW input register. */
static void gpif_sm_isr(uint8_t currentState)
{
    /* End of frame (FV fell): the SM sits in state 8/10 (partial buffer in SCK0/SCK1) or 12/14
     * (frame ended on a full buffer) and moves on when FV & LV & !SW_INPUT, a level, not an
     * edge. It resumes on the other socket (8/12 -> 15 -> SCK1, 10/14 -> 2 -> SCK0), so the
     * MANY_TO_ONE socket order holds across frames with no resync.
     *
     * The gate (SW input) only has to cover the wrap-up: without it the SM stalls after one
     * frame (measured). It must open again inside vblank (4 rows = 150 us at 752 wide,
     * ~0.48 ms at 120p, ~1 ms at 240p). A late open either starts capture mid-frame
     * (truncated frame) or, after a resync, skips a frame (state 0 waits for FV low and a
     * new frame). So it is reopened right here, a few us after FV falls. Stock and AN75779
     * keep it shut until the frame has drained to USB (~0.4 ms at best), which over-runs the
     * shorter vblanks; stock also resyncs every 7th frame (120p: 231 -> 202 fps).
     *
     * Only after a PIB write overrun does the gate stay shut: the streaming loop then waits for
     * the drain and does a full DMA + SM resync. */
    CyU3PGpifControlSWInput(CyTrue);
    if (currentState == 8) {
        CyU3PDmaSocketSetWrapUp(CY_U3P_PIB_SOCKET_0);
    } else if (currentState == 10) {
        CyU3PDmaSocketSetWrapUp(CY_U3P_PIB_SOCKET_1);
    }
    if (!g_streaming)
        ; /* stopped: hold the SM at EOF so nothing enters the DMA until the next start */
    else if (g_pib_overrun)
        g_gpif_eof = 1;
    else
        CyU3PGpifControlSWInput(CyFalse);
    /* after the gate: the stamp must not delay the reopen inside vblank */
    if (g_streaming) {
        g_eof_t_us = frame_clock_now();
        g_eof_t_valid = 1;
    }
}

static void pib_event_cb(CyU3PPibIntrType cbType, uint16_t cbArg)
{
    /* No adaptive bandwidth throttling (stock's g_bw_pct); a write overrun only forces a full
     * DMA/GPIF resync at the next frame release (stock 0x4000715c checks 0x1005/0x1006 too).
     * The per-frame SCK_INACTIVE errors (0x12/0x1A) come from the EOF wrap-up and are harmless. */
    if (cbType == CYU3P_PIB_INTR_ERROR &&
        (CYU3P_GET_PIB_ERROR_TYPE(cbArg) == CYU3P_PIB_ERR_THR0_WR_OVERRUN ||
         CYU3P_GET_PIB_ERROR_TYPE(cbArg) == CYU3P_PIB_ERR_THR1_WR_OVERRUN))
        g_pib_overrun = 1;
}

static void dma_cb(CyU3PDmaMultiChannel *chHandle, CyU3PDmaCbType_t type, CyU3PDmaCBInput_t *input)
{
    (void)chHandle;
    (void)input;
    if (type == CY_U3P_DMA_CB_CONS_EVENT) {
        g_cons_count++;
    }
}

static void usb_event_cb(CyU3PUsbEventType_t evtype, uint16_t evdata)
{
    switch (evtype) {
        case CY_U3P_USB_EVENT_SETCONF:
            g_usb_configured = (evdata != 0); /* SET_CONFIGURATION(0) = back to unconfigured */
            break;
        case CY_U3P_USB_EVENT_RESET:
        case CY_U3P_USB_EVENT_DISCONNECT:
            g_usb_configured = 0;
            g_fs.open = 0; /* an uncommitted slot keeps its 0xFF flag: never booted */
            CyU3PEventSet(&g_events, EVT_STOP_STREAM | EVT_FLASH_ABORT, CYU3P_EVENT_OR);
            break;
        case CY_U3P_USB_EVENT_SUSPEND:
            CyU3PEventSet(&g_events, EVT_STOP_STREAM, CYU3P_EVENT_OR);
            break;
        default:
            break;
    }
}

static CyBool_t usb_setup_cb(uint32_t setupdat0, uint32_t setupdat1)
{
    uint8_t  bmReqType = (uint8_t)(setupdat0 & 0xFFu);
    uint8_t  bRequest  = (uint8_t)((setupdat0 >> 8) & 0xFFu);
    uint16_t wValue    = (uint16_t)(setupdat0 >> 16);
    uint16_t wIndex    = (uint16_t)(setupdat1 & 0xFFFFu);
    uint16_t wLength   = (uint16_t)(setupdat1 >> 16);

    /* Stream stop: SET_INTERFACE(alt 0) or CLEAR_FEATURE(ENDPOINT_HALT) on 0x83 (uvcvideo),
     * firmware/common/stream_ctl.h. The SDK still completes the standard request. */
    if (is_stream_stop(bmReqType, bRequest, wValue, wIndex)) {
        CyU3PEventSet(&g_events, EVT_STOP_STREAM, CYU3P_EVENT_OR);
        return CyFalse;
    }
    if ((bmReqType & 0x7Fu) == 0x01u && bRequest == 0x0Bu)
        return CyFalse; /* other SET_INTERFACE: let the SDK complete it */

    /* OpenLMC1 launcher requests: RAM writes confined to the launch window, then a jump */
    if (bmReqType == 0x40u && (bRequest == VREQ_LAUNCH_WRITE || bRequest == VREQ_LAUNCH_JUMP)) {
        uint32_t addr = ((uint32_t)wIndex << 16) | wValue;
        if (bRequest == VREQ_LAUNCH_WRITE) {
            uint16_t rlen = 0;
            if (g_streaming || g_fs.open || wLength == 0 || wLength > VREQ_LAUNCH_MAX ||
                !launcher_range_ok(addr, wLength) ||
                CyU3PUsbGetEP0Data(wLength, g_launch_buf, &rlen) != CY_U3P_SUCCESS || rlen != wLength) {
                CyU3PUsbStall(0, CyTrue, CyFalse);
                return CyTrue;
            }
            CyU3PMemCopy((uint8_t *)addr, g_launch_buf, wLength);
            launch_on_write(&g_launch);
            return CyTrue;
        }
        if (wLength != 0 || !launch_jump_ok(&g_launch, addr, g_fs.open)) {
            CyU3PUsbStall(0, CyTrue, CyFalse);
            return CyTrue;
        }
        g_jump_entry = addr;
        CyU3PUsbAckSetup();
        CyU3PEventSet(&g_events, EVT_JUMP_BOOTER, CYU3P_EVENT_OR);
        return CyTrue;
    }

    /* Fast slot flash (0xE4-0xE7): SPI work runs in the ctrl thread (handle_flash_request). */
    if ((bmReqType == 0x40u || bmReqType == 0xC0u) &&
        bRequest >= VREQ_FLASH_ERASE && bRequest <= VREQ_FLASH_COMMIT) {
        g_flash_bmreq = bmReqType;
        g_flash_req   = bRequest;
        g_flash_val   = wValue;
        g_flash_idx   = wIndex;
        g_flash_len   = wLength;
        CyU3PEventSet(&g_events, EVT_FLASH_REQ, CYU3P_EVENT_OR);
        return CyTrue;
    }
    if (bmReqType == 0x40u && bRequest == VREQ_DEV_RESET) {
        if (wLength != 0) {
            CyU3PUsbStall(0, CyTrue, CyFalse);
            return CyTrue;
        }
        CyU3PUsbAckSetup();
        CyU3PEventSet(&g_events, EVT_DEV_RESET, CYU3P_EVENT_OR);
        return CyTrue;
    }

    /* UVC Class Interface requests (bmRequestType 0x21 or 0xA1) */
    if ((bmReqType & 0x7Fu) == 0x21u) {
        g_pending_ctrl_req = bRequest;
        g_pending_ctrl_val = wValue;
        g_pending_ctrl_idx = wIndex;
        g_pending_ctrl_len = wLength;
        CyU3PEventSet(&g_events, EVT_UVC_CTRL, CYU3P_EVENT_OR);
        return CyTrue;
    }

    return CyFalse;
}

static void handle_uvc_control(void)
{
    uint8_t  req   = (uint8_t)g_pending_ctrl_req;
    uint16_t wVal  = g_pending_ctrl_val;
    uint16_t wIdx  = g_pending_ctrl_idx;
    uint16_t wLen  = g_pending_ctrl_len;
    uint8_t  intf  = (uint8_t)(wIdx & 0xFFu);
    uint8_t  unit  = (uint8_t)(wIdx >> 8);
    uint8_t  cs    = (uint8_t)(wVal >> 8);
    uint16_t rlen  = 0;

    /* Video Streaming Interface (Probe / Commit) */
    if (intf == 1) {
        static const uint32_t frame_sz[6] = { 614400, 307200, 153600, 721920, 360960, 180480 };
        static const uint32_t min_iv[6]   = { 125000, 62500, 31250, 125000, 62500, 31250 };
        if (req == 0x01) { /* SET_CUR */
            CyU3PUsbGetEP0Data(wLen > sizeof(g_uvc_probe) ? sizeof(g_uvc_probe) : wLen, g_uvc_probe, &rlen);
            uint8_t fidx = (g_uvc_probe[3] >= 1 && g_uvc_probe[3] <= 6) ? (uint8_t)(g_uvc_probe[3] - 1) : 1;
            uint32_t fsz = frame_sz[fidx];
            /* commit to an interval the link delivers (firmware/common/stream_ctl.h) */
            if (rlen >= 8) {
                const uint32_t *mins = (CyU3PUsbGetSpeed() == CY_U3P_SUPER_SPEED)
                                       ? LmcMinFrameIntervalSS : LmcMinFrameIntervalHS;
                uint32_t req_iv = (uint32_t)g_uvc_probe[4] | ((uint32_t)g_uvc_probe[5] << 8) |
                                  ((uint32_t)g_uvc_probe[6] << 16) | ((uint32_t)g_uvc_probe[7] << 24);
                uint32_t iv = probe_interval(req_iv, mins[fidx]);
                g_uvc_probe[4] = (uint8_t)iv; g_uvc_probe[5] = (uint8_t)(iv >> 8);
                g_uvc_probe[6] = (uint8_t)(iv >> 16); g_uvc_probe[7] = (uint8_t)(iv >> 24);
            }
            g_uvc_probe[18] = (uint8_t)fsz; g_uvc_probe[19] = (uint8_t)(fsz >> 8);
            g_uvc_probe[20] = (uint8_t)(fsz >> 16); g_uvc_probe[21] = (uint8_t)(fsz >> 24);
            g_uvc_probe[22] = 0x00; g_uvc_probe[23] = 0x40; g_uvc_probe[24] = 0x00; g_uvc_probe[25] = 0x00;
            if (cs == 0x02 && rlen >= 26) { /* VS_COMMIT_CONTROL — no auth gate! */
                uint32_t interval = (uint32_t)g_uvc_probe[4] |
                                    ((uint32_t)g_uvc_probe[5] << 8) |
                                    ((uint32_t)g_uvc_probe[6] << 16) |
                                    ((uint32_t)g_uvc_probe[7] << 24);
                SensorSetFrameInterval(interval);
                SensorSetFrameMode(g_uvc_probe[3]);
                CyU3PEventSet(&g_events, EVT_START_STREAM, CYU3P_EVENT_OR);
            }
        } else { /* GET_CUR (0x81) / GET_MIN (0x82) / GET_MAX (0x83) / GET_DEF (0x87) */
            uint8_t resp[26] __attribute__ ((aligned (32)));
            CyU3PMemCopy(resp, g_uvc_probe, sizeof(resp));
            uint8_t fidx = (resp[3] >= 1 && resp[3] <= 6) ? (uint8_t)(resp[3] - 1) : 1;
            if (req == 0x83) { /* GET_MAX -> stock puts fastest min_iv here */
                uint32_t iv = min_iv[fidx];
                resp[4] = (uint8_t)iv; resp[5] = (uint8_t)(iv >> 8);
                resp[6] = (uint8_t)(iv >> 16); resp[7] = (uint8_t)(iv >> 24);
            } else if (req == 0x82) { /* GET_MIN -> stock puts 333333 here */
                uint32_t iv = 333333u;
                resp[4] = (uint8_t)iv; resp[5] = (uint8_t)(iv >> 8);
                resp[6] = (uint8_t)(iv >> 16); resp[7] = (uint8_t)(iv >> 24);
            }
            CyU3PUsbSendEP0Data(wLen > sizeof(resp) ? sizeof(resp) : wLen, resp);
        }
        return;
    }

    /* Extension unit 6: read-only calibration and sensor window (firmware/common/uvc_xu.h) */
    if (intf == 0 && unit == XU_UNIT) {
        uint16_t xlen = 0;
        uint8_t info = 0;
        if (xu_reply(cs, req, &xlen, &info) != 0) {
            CyU3PUsbStall(0, CyTrue, CyFalse);
            return;
        }
        if (req == UVC_GET_INFO) {
            g_xu_buf[0] = info;
            CyU3PUsbSendEP0Data(wLen > 1 ? 1 : wLen, g_xu_buf);
        } else if (req == UVC_GET_LEN) {
            g_xu_buf[0] = (uint8_t)xlen;
            g_xu_buf[1] = (uint8_t)(xlen >> 8);
            CyU3PUsbSendEP0Data(wLen > 2 ? 2 : wLen, g_xu_buf);
        } else {
            if (cs == XU_SEL_CALIBRATION)
                CyU3PMemCopy(g_xu_buf, &g_reg[0x64], XU_CALIB_LEN);
            else
                SensorGetGeometry(g_xu_buf);
            CyU3PUsbSendEP0Data(wLen > xlen ? xlen : wLen, g_xu_buf);
        }
        return;
    }

    /* Video Control Interface (Camera Terminal = 2, Processing Unit = 5) */
    if (req == 0x01) { /* SET_CUR */
        CyU3PUsbGetEP0Data(wLen > 32 ? 32 : wLen, g_ep0_buf, &rlen);
        uint16_t v16 = (uint16_t)g_ep0_buf[0] | ((uint16_t)g_ep0_buf[1] << 8);

        if (unit == 2) {
            if (cs == 0x06) {
                SensorSetFpsScale(v16);
            } else if (cs == 0x0B) {
                SensorSetExposureUs(v16);
            }
        } else if (unit == 5) {
            if (cs == 0x02) {
                SensorSetDigitalGain(v16);
            } else if (cs == 0x03) {
                g_contrast_val = v16;
                uint8_t sel = (uint8_t)(v16 & 0x3Fu);
                uint16_t val = (uint16_t)(v16 >> 6);
                switch (sel) {
                    case 0: SensorSetHDR(val ? 1 : 0); break;
                    case 1: SensorSetFlip(val ? 1 : 0); break;
                    case 2: g_led_en[0] = val ? 1 : 0; break;
                    case 3: g_led_en[1] = val ? 1 : 0; break;
                    case 4: g_led_en[2] = val ? 1 : 0; break;
                    case 5: g_req_row_center = val; break;
                    case 6: g_req_row_shift  = val; break;
                    default: break;
                }
            } else if (cs == 0x04) {
                SensorSetAnalogGain(v16);
            } else if (cs == 0x07) {
                handle_reg_write((uint8_t)(v16 & 0xFFu));
            } else if (cs == 0x08) {
                g_reg_addr = (uint8_t)(v16 & 0xFFu);
            } else if (cs == 0x09) {
                SensorSetCompanding(v16 ? 1 : 0);
            } else if (cs == 0x0A) {
                g_led_mode = v16;
                g_frame_count = 0;
                g_led_alt = 0;
                if (v16 == 0) {
                    CyU3PGpioSetValue(GPIO_IR_LED_0, CyTrue);
                    CyU3PGpioSetValue(GPIO_IR_LED_1, CyTrue);
                    CyU3PGpioSetValue(GPIO_IR_LED_2, CyTrue);
                } else if (v16 == 64) {
                    SensorSetExposureUs(0);
                }
            }
        }
        return;
    }

    /* GET_CUR / GET_MIN / GET_MAX / GET_RES / GET_INFO / GET_DEF */
    CyU3PMemSet(g_ep0_buf, 0, 4);
    uint32_t out = 0;
    if (req == 0x86) { /* GET_INFO */
        out = 0x03; /* Supports GET and SET */
    } else if (req == 0x84) { /* GET_RES */
        out = 1;
    } else if (unit == 2 && cs == 0x0B) {
        out = (req == 0x81) ? SensorGetExposureUs() : (req == 0x83 ? 65535u : (req == 0x87 ? 300u : 0u));
    } else if (unit == 5 && cs == 0x04) {
        out = (req == 0x81) ? SensorGetAnalogGain() : (req == 0x83 ? 63u : 16u);
    } else if (unit == 5 && cs == 0x02) {
        out = (req == 0x81) ? SensorGetDigitalGain() : (req == 0x83 ? 15u : 4u);
    } else if (unit == 5 && cs == 0x03) {
        out = (req == 0x81) ? g_contrast_val : (req == 0x83 ? 0xFFFFu : 0u);
    } else if (unit == 5 && cs == 0x07) {
        out = (req == 0x81) ? g_reg[g_reg_addr] : (req == 0x83 ? 255u : 0u);
    } else if (unit == 5 && cs == 0x08) {
        out = (req == 0x81) ? g_reg_addr : (req == 0x83 ? 255u : 0u);
    } else if (unit == 5 && cs == 0x09) {
        out = (req == 0x81) ? SensorGetCompanding() : 1u;
    } else if (unit == 5 && cs == 0x0A) {
        out = (req == 0x81) ? g_led_mode : (req == 0x83 ? 127u : 0u);
    }

    g_ep0_buf[0] = (uint8_t)(out & 0xFFu);
    g_ep0_buf[1] = (uint8_t)((out >> 8) & 0xFFu);
    g_ep0_buf[2] = (uint8_t)((out >> 16) & 0xFFu);
    g_ep0_buf[3] = (uint8_t)((out >> 24) & 0xFFu);
    CyU3PUsbSendEP0Data(wLen > 4 ? 4 : wLen, g_ep0_buf);
}

static void flash_stall(void)
{
    CyU3PUsbStall(0, CyTrue, CyFalse);
}

/* Close the session and release SPI (ctrl thread only). */
static void flash_session_close(void)
{
    g_fs.open = 0;
    SpiFlashDeInit();
}

/* 0xE4-0xE7, rules in firmware/common/flash_policy.h. Inactive slot only; the flag byte goes
 * last, so an interrupted or unverified write leaves 0xFF there and stage-1 keeps booting the
 * resident Slot 1 (spec 2026-12-01-resident-fw §5.1). */
static void handle_flash_request(void)
{
    uint8_t  bm = g_flash_bmreq, req = g_flash_req;
    uint16_t len = g_flash_len, rlen = 0;
    uint32_t off = ((uint32_t)g_flash_idx << 16) | g_flash_val;
    uint8_t  boot = g_reg[0x60], target = flash_target_slot(boot);
    flash_session_t fs = { g_fs.open, g_fs.target };
    uint8_t  b = 0;

    switch (req) {
    case VREQ_FLASH_ERASE:
        if (bm != 0x40u || len != 0 || off != 0 || !flash_erase_ok(boot, g_streaming)) {
            flash_stall();
            return;
        }
        g_fs.open = 0;
        if (SpiFlashInit() != CY_U3P_SUCCESS || FastFlashErase(target) != CY_U3P_SUCCESS) {
            flash_session_close();
            flash_stall();
            return;
        }
        g_fs.target = target;
        g_fs.open   = 1;
        CyU3PUsbAckSetup();
        return;

    case VREQ_FLASH_WRITE:
        if (bm != 0x40u || !flash_write_ok(&fs, off, len, g_streaming)) {
            flash_stall();
            return;
        }
        if (CyU3PUsbGetEP0Data(len, g_launch_buf, &rlen) != CY_U3P_SUCCESS || rlen != len) {
            flash_session_close();
            flash_stall(); /* fail the request now instead of leaving the host to time out */
            return;
        }
        if (off == 0)
            g_launch_buf[0] = 0xFF; /* flag byte: only COMMIT programs it */
        if (FastFlashProgram(flash_abs(fs.target, off), g_launch_buf, len) != CY_U3P_SUCCESS)
            flash_session_close(); /* later requests STALL; the host's readback fails anyway */
        return;

    case VREQ_FLASH_READ:
        if (bm != 0xC0u || !flash_read_ok(boot, off, len, g_streaming)) {
            flash_stall();
            return;
        }
        if ((!fs.open && SpiFlashInit() != CY_U3P_SUCCESS) ||
            FastFlashRead(flash_abs(target, off), g_launch_buf, len) != CY_U3P_SUCCESS) {
            if (!fs.open)
                SpiFlashDeInit();
            flash_stall();
            return;
        }
        if (!fs.open)
            SpiFlashDeInit();
        CyU3PUsbSendEP0Data(len, g_launch_buf);
        return;

    case VREQ_FLASH_COMMIT:
        if (bm != 0x40u || len != 0 || !flash_commit_ok(&fs, g_streaming)) {
            flash_stall();
            return;
        }
        if (FastFlashRead(flash_abs(fs.target, 0), &b, 1) != CY_U3P_SUCCESS || b != 0xFFu ||
            FastFlashProgramByte(flash_abs(fs.target, 0), 'C') != CY_U3P_SUCCESS ||
            FastFlashRead(flash_abs(fs.target, 0), &b, 1) != CY_U3P_SUCCESS || b != 'C') {
            flash_session_close();
            flash_stall();
            return;
        }
        flash_session_close();
        CyU3PUsbAckSetup();
        return;

    default:
        flash_stall();
        return;
    }
}

static void uvc_ctrl_thread_entry(uint32_t arg)
{
    (void)arg;
    uint32_t ev = 0;
    for (;;) {
        if (CyU3PEventGet(&g_events, EVT_UVC_CTRL | EVT_FLASH_REQ | EVT_FLASH_ABORT,
                          CYU3P_EVENT_OR_CLEAR, &ev, CYU3P_WAIT_FOREVER) == CY_U3P_SUCCESS) {
            if (ev & EVT_FLASH_ABORT)
                flash_session_close();
            if (ev & EVT_FLASH_REQ)
                handle_flash_request();
            if (ev & EVT_UVC_CTRL)
                handle_uvc_control();
        } else {
            /* e.g. before CyU3PEventCreate (the guard can sleep first on a Slot 0 boot): back off
             * instead of spinning at the app thread's priority. */
            CyU3PThreadSleep(1);
        }
    }
}

static void init_gpios(void)
{
    CyU3PGpioClock_t clk = { .fastClkDiv = 2, .slowClkDiv = 2, .simpleDiv = CY_U3P_GPIO_SIMPLE_DIV_BY_2, .clkSrc = CY_U3P_SYS_CLK, .halfDiv = 0 };
    CyU3PGpioInit(&clk, NULL);

    static const struct { uint8_t pin; CyBool_t init_val; } pins[] = {
        { GPIO_SENSOR_ADDR_SEL, CyFalse },
        { GPIO_SENSOR_STANDBY,  CyFalse },
        { GPIO_BOARD_ENABLE,    CyTrue  },
        { GPIO_IR_LED_0,        CyFalse },
        { GPIO_IR_LED_1,        CyFalse },
        { GPIO_SENSOR_RESET_N,  CyTrue  },
        { GPIO_STATUS_LED_A,    CyTrue  },
        { GPIO_STATUS_LED_B,    CyFalse },
        { GPIO_IR_LED_2,        CyFalse },
    };

    CyU3PGpioSimpleConfig_t cfg;
    cfg.driveLowEn  = CyTrue;
    cfg.driveHighEn = CyTrue;
    cfg.inputEn     = CyFalse;
    cfg.intrMode    = CY_U3P_GPIO_NO_INTR;

    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        CyU3PDeviceGpioOverride(pins[i].pin, CyTrue);
        cfg.outValue = pins[i].init_val;
        CyU3PGpioSetSimpleConfig(pins[i].pin, &cfg);
    }
}

/*
 * Hand the CPU to the RAM loader at `entry` (already written by 0xE0). Manual handover:
 * CyU3PUsbJumpBackToBooter cannot be used here, it only works when a no-renum boot-firmware
 * left USB running (glSwitchToBooter bit 1, set in CyU3PUsbStart); stage-1 boots us with USB
 * off. Peripherals are shut down as JumpBackToBooter requires (serial blocks off; GPIO may
 * stay on), interrupts masked at VIC and CPU, then a plain branch. The loader's reset handler
 * disables MMU/caches, sets its own stacks and vectors. GPIO is deinitialised and WDT1 (OS tick)
 * stopped before the VIC is masked. The 30 s watchdog (WDT0) stays armed: the
 * loader clears it; a hung loader resets the device into stock (Slot 0 is already 'A').
 * D-cache is disabled in this app (main), so there is nothing to clean.
 */
#define WDT_CS_REG          (*(volatile uint32_t *)0xE0050014u) /* GCTLAON->watchdog_cs */
#define WDT1_DISABLE_MASK   0x00000300u                          /* CY_U3P_GCTL_MODE1_MASK */

static void __attribute__ ((noreturn, noinline)) jump_to_loader(uint32_t entry)
{
    CyU3PThreadSleep(20); /* let the 0xE1 status stage reach the host */

    g_streaming = 0;
    CyU3PDmaMultiChannelReset(&g_dma_ch);
    CyU3PUsbFlushEp(EP_STREAM_IN);
    CyU3PGpioSetValue(GPIO_IR_LED_0, CyFalse);
    CyU3PGpioSetValue(GPIO_IR_LED_1, CyFalse);
    CyU3PGpioSetValue(GPIO_IR_LED_2, CyFalse);
    set_status_led(STATUS_LED_OFF);
    if (g_gpif_loaded) {
        CyU3PGpifDisable(CyTrue);
        g_gpif_loaded = 0;
    }
    CyU3PDmaMultiChannelDestroy(&g_dma_ch);

    CyU3PConnectState(CyFalse, CyFalse);
    CyU3PUsbStop();
    CyU3PPibDeInit();
    CyU3PI2cDeInit();
    SpiFlashDeInit();
    CyU3PGpioDeInit(); /* LEDs are already off; the loader starts with the GPIO block idle */

    CyU3PSysWatchDogClear();
    /* Stop WDT1, the ThreadX tick, as CyU3POsTimerInit does before reprogramming it (MODE1 = 3,
     * gctlaon_regs.h / cyu3vic.c): no tick interrupt may stay pending into the loader. */
    WDT_CS_REG |= WDT1_DISABLE_MASK;
    CyU3PVicDisableAllInterrupts();
    __asm__ volatile (
        "mrs   r1, cpsr\n\t"
        "orr   r1, r1, #0xC0\n\t"           /* mask IRQ + FIQ */
        "msr   cpsr_c, r1\n\t"
        "mov   r1, #0\n\t"
        "mcr   p15, 0, r1, c7, c10, 4\n\t"  /* drain write buffer */
        "mcr   p15, 0, r1, c7, c5, 0\n\t"   /* invalidate I-cache */
        "bx    %0\n\t"
        : : "r" (entry) : "r1", "memory");
    for (;;) {
    }
}

static void app_main(void);

/* Empty the video endpoint and reset its data toggle / sequence number. The host resets its
 * toggle on SET_INTERFACE; the FX3 keeps its own, whose parity depends on how many packets the
 * last stream sent. On a mismatch the host ACKs and silently drops the new stream's first
 * packet, the one carrying the UVC header. Measured at HS: every other start's first transfer
 * was 15868 B (16380 - one 512 B packet) of headerless pixels, i.e. two bad frames.
 * CyU3PUsbStall(ep, CyFalse, CyTrue) clears the HS toggle; CyU3PUsbResetEp covers SS (sequence
 * number). */
static void stream_ep_cleanup(void)
{
    CyU3PUsbSetEpNak(EP_STREAM_IN, CyTrue);
    CyU3PBusyWait(125);
    CyU3PDmaMultiChannelReset(&g_dma_ch);
    CyU3PUsbFlushEp(EP_STREAM_IN);
    CyU3PUsbStall(EP_STREAM_IN, CyFalse, CyTrue);
    CyU3PUsbResetEp(EP_STREAM_IN);
    CyU3PUsbSetEpNak(EP_STREAM_IN, CyFalse);
    /* At SS the NAK above forces NRDY, and clearing it sends no ERDY: a host that polled in
     * between waits until its transfers time out (measured: 1 s with no data, then a bad frame
     * on every start). Tell it the endpoint is ready. */
    if (CyU3PUsbGetSpeed() == CY_U3P_SUPER_SPEED)
        CyU3PUsbSendErdy(EP_STREAM_IN, 0);
}

static void uvc_app_thread_entry(uint32_t arg)
{
    (void)arg;

#if TEST_ROLLBACK
    /*
     * Pre-disarm safety guard (for one-shot testing in Slot 0 with known-good
     * firmware in Slot 1):
     *   1. Immediately arm 30 s FX3 hardware watchdog.
     *   2. If booted from Slot 0 (0x01), clear Slot 0 header 'C' -> 'A' (0xFD,
     *      1-byte NOR write, no erase) so ANY watchdog reset or USB replug
     *      immediately boots known-good Slot 1.
     */
    CyU3PSysWatchDogConfigure(CyTrue, 30000);
    if (*(volatile uint8_t *)0x4007F000 == 1) {
        if (SpiFlashInit() == CY_U3P_SUCCESS) {
            SpiFlashSetSlotActive(1, 0);
            SpiFlashDeInit();
        }
    }
#endif

    app_main();
}

/* Everything after the boot guard. Kept out of line so that edits here cannot change
 * uvc_app_thread_entry's prologue (its stack frame is part of the Gate A pre-guard path,
 * spec 2026-12-01-resident-fw §5.2). */
static void __attribute__((noinline, noreturn)) app_main(void)
{
    CyU3PEventCreate(&g_events);
    SensorI2cInit();
    init_gpios();

    /* Initialize PIB & GPIF callbacks */
    CyU3PPibClock_t pib_clk = { .clkDiv = 2, .clkSrc = CY_U3P_SYS_CLK, .isDllEnable = CyFalse, .isHalfDiv = CyFalse };
    CyU3PPibInit(CyTrue, &pib_clk);
    CyU3PGpifRegisterSMIntrCallback(gpif_sm_isr);
    CyU3PPibRegisterCallback(pib_event_cb, CYU3P_PIB_INTR_ERROR);

    /* Load per-unit serial (0x00FF00) & factory calibration (0x0F0064) */
    SpiFlashLoadSerialAndCalib(g_reg);
    g_reg[0x60] = *(volatile uint8_t *)0x4007F000; /* Active A/B slot from bootstrap */
    g_reg[0x62] = LAUNCHER_VERSION_HI; /* Custom OpenLMC1 firmware version marker */
    g_reg[0x63] = LAUNCHER_VERSION_LO; /* 03: launcher (0xE0/0xE1) + fast slot flash (0xE4-0xE8) */

    set_status_led(0);
    SensorHardwareReset();
    SensorReadFuseIds(g_reg);
    SensorInitDefaults(g_reg[0x61]);

    /* USB + UVC endpoints */
    CyU3PUsbStart();
    CyU3PUsbRegisterSetupCallback(usb_setup_cb, CyFalse);
    CyU3PUsbRegisterEventCallback(usb_event_cb);

    CyU3PUsbSetDesc(CY_U3P_USB_SET_HS_DEVICE_DESCR, 0, (uint8_t *)CyFxUSB20DeviceDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_SS_DEVICE_DESCR, 0, (uint8_t *)CyFxUSB30DeviceDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_DEVQUAL_DESCR,   0, (uint8_t *)CyFxUSBDeviceQualDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_FS_CONFIG_DESCR, 0, (uint8_t *)CyFxUSBFSConfigDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_HS_CONFIG_DESCR, 0, (uint8_t *)CyFxUSBHSConfigDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_SS_BOS_DESCR,    0, (uint8_t *)CyFxUSBBOSDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_SS_CONFIG_DESCR, 0, (uint8_t *)CyFxUSBSSConfigDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_STRING_DESCR,    0, (uint8_t *)CyFxUSBStringLangIDDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_STRING_DESCR,    1, (uint8_t *)CyFxUSBManufactureDscr);
    CyU3PUsbSetDesc(CY_U3P_USB_SET_STRING_DESCR,    2, (uint8_t *)CyFxUSBProductDscr);

    /* Matches stock 0x40007e34-0x40007e68 exactly: pcktSize 1024 / burstLen 16 regardless of speed
     * (512 on HS was tested and breaks the consumer: no data, host transfer errors). */
    CyU3PEpConfig_t ep = { .enable = CyTrue, .epType = CY_U3P_USB_EP_BULK, .burstLen = 16, .streams = 0, .pcktSize = 1024, .isoPkts = 0 };
    CyU3PSetEpConfig(EP_STREAM_IN, &ep);
    ep.epType = CY_U3P_USB_EP_INTR; ep.burstLen = 1; ep.pcktSize = 64;
    CyU3PSetEpConfig(EP_CTRL_IN, &ep);

    /* 2-to-1 MANUAL_MANY_TO_ONE DMA: PIB sockets 0/1 -> EP 0x83 */
    CyU3PDmaMultiChannelConfig_t dma_cfg;
    CyU3PMemSet((uint8_t *)&dma_cfg, 0, sizeof(dma_cfg));
    dma_cfg.size           = DMA_BUF_SIZE;
    dma_cfg.count          = DMA_BUF_COUNT;
    dma_cfg.validSckCount  = 2;
    dma_cfg.prodSckId[0]   = CY_U3P_PIB_SOCKET_0;
    dma_cfg.prodSckId[1]   = CY_U3P_PIB_SOCKET_1;
    dma_cfg.consSckId[0]   = CY_U3P_UIB_SOCKET_CONS_3;
    dma_cfg.prodAvailCount = 0;
    dma_cfg.prodHeader     = UVC_HEADER_LEN;
    dma_cfg.prodFooter     = UVC_FOOTER_LEN;
    dma_cfg.consHeader     = 0;
    dma_cfg.dmaMode        = CY_U3P_DMA_MODE_BYTE;
    dma_cfg.notification   = CY_U3P_DMA_CB_PROD_EVENT | CY_U3P_DMA_CB_CONS_EVENT;
    dma_cfg.cb             = dma_cb;
    CyU3PDmaMultiChannelCreate(&g_dma_ch, CY_U3P_DMA_TYPE_MANUAL_MANY_TO_ONE, &dma_cfg);

    /* USB 3 (5000M) when port and cable carry it, else USB 2 HS. Stock has the same SS
     * descriptors but connects with ssEnable = 0. Measured on SS: every mode reaches the sensor's
     * row-timing limit (HBLANK drops to its minimum): 79/157/309 fps at 640x480/240/120,
     * 69/136/268 at 752 wide. */
    CyU3PConnectState(CyTrue, CyTrue);

    /* Main streaming loop */
    uint32_t ev = 0;
    CyU3PDmaBuffer_t buf;
    for (;;) {
#if TEST_ROLLBACK
        /* Feed the 30 s guard (policy and reasons: firmware/common/wdt_policy.h). Clearing on
         * every iteration delayed the end-of-frame release past vblank and halved the frame
         * rate (4.4 ms of a 4.5 ms hold, measured); stock never clears it while streaming. */
        if (wdt_should_clear(g_reg[0x60], g_usb_configured, g_streaming, g_gpif_eof,
                             CyU3PGetTime() - g_wdt_last)) {
            g_wdt_last = CyU3PGetTime();
            CyU3PSysWatchDogClear();
        }
#endif
        if (CyU3PEventGet(&g_events, EVT_JUMP_BOOTER, CYU3P_EVENT_OR_CLEAR, &ev, CYU3P_NO_WAIT) == CY_U3P_SUCCESS) {
            jump_to_loader(g_jump_entry);
        }
        if (CyU3PEventGet(&g_events, EVT_DEV_RESET, CYU3P_EVENT_OR_CLEAR, &ev, CYU3P_NO_WAIT) == CY_U3P_SUCCESS) {
            CyU3PThreadSleep(50); /* let the host see the status stage */
            CyU3PDeviceReset(CyFalse);
        }
        update_status_led();
        if (CyU3PEventGet(&g_events, EVT_STOP_STREAM, CYU3P_EVENT_OR_CLEAR, &ev, CYU3P_NO_WAIT) == CY_U3P_SUCCESS) {
            g_streaming = 0;
            g_gpif_eof  = 0; /* a stop mid-hold must not leave a resync (or WDT deferral) pending */
            CyU3PGpifControlSWInput(CyTrue); /* SM holds at the next EOF (gpif_sm_isr keeps it) */
            stream_ep_cleanup();
            CyU3PGpioSetValue(GPIO_IR_LED_0, CyFalse);
            CyU3PGpioSetValue(GPIO_IR_LED_1, CyFalse);
            CyU3PGpioSetValue(GPIO_IR_LED_2, CyFalse);
            set_status_led(0);
        }

        if (!g_streaming) {
            if (CyU3PEventGet(&g_events, EVT_START_STREAM, CYU3P_EVENT_OR_CLEAR, &ev, 10) == CY_U3P_SUCCESS) {
                g_streaming  = 1;
                launch_on_stream_start(&g_launch); /* buffers may overlap the launch window */
                if (g_fs.open) { /* a stream start aborts a flash session (flag stays 0xFF) */
                    g_fs.open = 0;
                    CyU3PEventSet(&g_events, EVT_FLASH_ABORT, CYU3P_EVENT_OR);
                }
                g_fid        = 0;
                g_new_frame  = 1;
                g_seq        = 0;
                g_eof_t_valid = 0;
                g_gpif_eof   = 0;
                g_pib_overrun = 0;
                g_prod_count = 0;
                g_cons_count = 0;
                CyU3PGpioSetValue(GPIO_IR_LED_0, g_led_en[0] ? CyTrue : CyFalse);
                CyU3PGpioSetValue(GPIO_IR_LED_1, g_led_en[1] ? CyTrue : CyFalse);
                CyU3PGpioSetValue(GPIO_IR_LED_2, g_led_en[2] ? CyTrue : CyFalse);
                set_status_led(STATUS_LED_GREEN);

                /* The stop path left the SM held at EOF (gate shut, writing nothing). Clean the
                 * endpoint/DMA, arm the sockets, THEN move the SM to state 0 (waits for FV low and a
                 * whole new frame). Measured: arming after the switch lost the start of frame 0 when
                 * the frame began first (120p vblank 0.48 ms: 17-22 lines, or 172 B).
                 * An SM caught mid-frame by a start right after a stop is reset by the switch too. */
                CyU3PGpifControlSWInput(CyTrue);
                stream_ep_cleanup();
                CyU3PDmaMultiChannelSetXfer(&g_dma_ch, 0, 0);
                if (g_gpif_loaded)
                    CyU3PGpifSMSwitch(257, 0, 257, 0, 2);
                if (!g_gpif_loaded) {
                    CyU3PGpifLoad(&CyFxGpifConfig);
                    CyU3PGpifSMStart(0, 0);
                    g_gpif_loaded = 1;
                }
                CyU3PGpifControlSWInput(CyFalse);
            }
            continue;
        }

        /* Forward produced DMA buffers with 12-byte UVC header + EOF telemetry */
        /* Never block while a resync is pending: the GPIF is gated so no buffer can arrive,
         * and a 20 ms wait here delays the release past ~3 sensor frames (115 -> 28.8 fps).
         * Stock polls with timeout 0 (0x40007f98). */
        if (CyU3PDmaMultiChannelGetBuffer(&g_dma_ch, &buf, g_gpif_eof ? CYU3P_NO_WAIT : 20) == CY_U3P_SUCCESS) {
            uint8_t *hdr = buf.buffer - UVC_HEADER_LEN;
            uint8_t is_eof = (buf.count != DMA_PAYLOAD_MAX) ? 1 : 0;

            if (g_new_frame && !is_eof) {
                g_new_frame = 0;
                /* end of the previous frame; the first frame of a stream and the first after
                 * a resync have none: take the time now, moved back by the sensor's vblank and
                 * this buffer's rows (frame_lead_us), leaving only the thread latency */
                g_frame_t_us = g_eof_t_valid ? g_eof_t_us
                                             : frame_clock_now() - SensorFrameLeadUs(buf.count);
                g_seq++;
                g_frame_count++;
                update_ir_leds_eof();
                g_fid ^= 1u;
                if (g_req_row_center != SensorGetRowCenter())
                    SensorSetRowCenter(g_req_row_center);
                if (g_req_row_shift != SensorGetRowBinShift())
                    SensorSetRowBinShift(g_req_row_shift);
            }

            uint32_t ts = g_frame_t_us;   /* PTS: frame capture time, us (dwClockFrequency 1 MHz) */
            CyU3PMemSet(hdr, 0, UVC_HEADER_LEN);
            hdr[0] = UVC_HEADER_LEN;
            hdr[1] = (uint8_t)(0x8Cu | (g_fid & 1u) | (is_eof ? 0x02u : 0x00u));
            hdr[2] = (uint8_t)(ts & 0xFFu);
            hdr[3] = (uint8_t)((ts >> 8) & 0xFFu);
            hdr[4] = (uint8_t)((ts >> 16) & 0xFFu);
            hdr[5] = (uint8_t)((ts >> 24) & 0xFFu);

            if (is_eof) {
                write_frame_footer(buf.buffer, buf.count);
                g_new_frame = 1;
            }

            if (CyU3PDmaMultiChannelCommitBuffer(&g_dma_ch, (uint16_t)(buf.count + UVC_HEADER_LEN), 0) == CY_U3P_SUCCESS) {
                g_prod_count++;
            }
        }

        /* Resync after a PIB write overrun (gate held by gpif_sm_isr): once every committed
         * buffer has gone out, reset the DMA channel, restart the SM at state 0 and reopen
         * the gate. Costs one frame; overruns only show up around stream stop/start. */
        if (g_gpif_eof && g_prod_count == g_cons_count) {
            g_gpif_eof    = 0;
            g_pib_overrun = 0;
            g_prod_count  = 0;
            g_cons_count  = 0;
            CyU3PDmaMultiChannelReset(&g_dma_ch);
            CyU3PDmaMultiChannelSetXfer(&g_dma_ch, 0, 0);
            g_eof_t_valid = 0;   /* skipped frames must show as a long timestamp step */
            CyU3PGpifSMSwitch(257, 0, 257, 0, 2);
            CyU3PGpifControlSWInput(CyFalse);
        }
    }
}

void CyFxApplicationDefine(void)
{
    void *stack1 = CyU3PMemAlloc(0x2000);
    CyU3PThreadCreate(&g_app_thread, "10:LMC1_APP", uvc_app_thread_entry, 0,
                      stack1, 0x2000, 8, 8, CYU3P_NO_TIME_SLICE, CYU3P_AUTO_START);

    void *stack2 = CyU3PMemAlloc(0x2000);
    CyU3PThreadCreate(&g_ctrl_thread, "11:LMC1_CTRL", uvc_ctrl_thread_entry, 0,
                      stack2, 0x2000, 8, 8, CYU3P_NO_TIME_SLICE, CYU3P_AUTO_START);
}

int main(void)
{
    CyU3PIoMatrixConfig_t io_cfg;
    CyU3PDeviceInit(NULL);
    CyU3PDeviceCacheControl(CyTrue, CyFalse, CyFalse);

    CyU3PMemSet((uint8_t *)&io_cfg, 0, sizeof(io_cfg));
    io_cfg.isDQ32Bit = CyFalse; /* 16-bit GPIF II */
    io_cfg.useUart   = CyTrue;
    io_cfg.useI2C    = CyTrue;
    io_cfg.useI2S    = CyFalse;
    io_cfg.useSpi    = CyTrue;
    io_cfg.lppMode   = CY_U3P_IO_MATRIX_LPP_DEFAULT;

    CyU3PDeviceConfigureIOMatrix(&io_cfg);
    CyU3PKernelEntry();
    return 0;
}
