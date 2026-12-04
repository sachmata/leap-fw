/*
 * OpenLMC1 RAM loader — bare-metal FX3 USB loader on the SDK boot library (cyfx3_boot.a).
 *
 * Launched from RAM by the custom app (vendor requests 0xE0/0xE1, launch window
 * [0x40068000, 0x40070000)). Enumerates as f182:0b00 "OpenLMC1 RAM Loader" (USB 2.0 only) and
 * accepts the Cypress-style vendor request 0xA0:
 *   OUT, wLength > 0 : write RAM at (wIndex << 16 | wValue), loader_range_ok() only
 *   IN,  wLength > 0 : read back the same ranges
 *   OUT, wLength = 0 : jump to (wIndex << 16 | wValue) after disconnecting USB
 * It never touches SPI flash, 0x4007F000 (stage-1 slot byte) or 0x40078000+.
 *
 * Watchdog: re-armed at 30 s right after device init (the app's setting may not be visible
 * to the boot library's clear routine). The main loop clears it;
 * on a fatal init error the loader spins WITHOUT clearing it, so the device resets and boots
 * stock (Slot 0 is already 'A'). It is switched off just before the jump (see main()).
 */
#include "cyfx3usb.h"
#include "cyfx3device.h"
#include "cyfx3utils.h"
#include "ram_window.h"

#define USB_SCRATCH       ((uint8_t *)0x40077000u)  /* 4 KB, outside every app load range */
#define USB_SCRATCH_SIZE  4096u
#define XFER_TIMEOUT      10000u                    /* x 100 us = 1 s */
#define VREQ_RAM          0xA0u

extern const uint8_t ldr_dev_desc[18], ldr_devqual_desc[10], ldr_cfg_desc[18];
extern const uint8_t ldr_str_langid[4], ldr_str_manufacturer[18], ldr_str_product[40];

static CyFx3BootUsbEp0Pkt_t ep0;
static uint8_t usb_config;
static uint8_t usb_alt;
static volatile uint8_t jump_pending;
static volatile uint32_t jump_entry;

static void copy_bytes(uint8_t *d, const uint8_t *s, uint32_t n)
{
    while (n--)
        *d++ = *s++;
}

static void stall_ep0(void)
{
    CyFx3BootUsbStall(0, CyTrue, CyFalse);
}

/* Send `len` bytes (clipped to wLength) from `src` on EP0 IN via the scratch buffer. */
static void send_in(const uint8_t *src, uint32_t len)
{
    if (len > ep0.wLen)
        len = ep0.wLen;
    if (len > USB_SCRATCH_SIZE) {
        stall_ep0();
        return;
    }
    copy_bytes(USB_SCRATCH, src, len);
    CyFx3BootUsbAckSetup();
    if (CyFx3BootUsbDmaXferData(0x80, (uint32_t)USB_SCRATCH, len, XFER_TIMEOUT) != CY_FX3_BOOT_SUCCESS)
        stall_ep0();
}

static void get_descriptor(void)
{
    const uint8_t *d = 0;
    uint32_t len = 0;

    switch (ep0.bVal1) {
    case CY_U3P_USB_DEVICE_DESCR:
        d = ldr_dev_desc;
        len = sizeof ldr_dev_desc;
        break;
    case CY_U3P_USB_CONFIG_DESCR:
        d = ldr_cfg_desc;
        len = sizeof ldr_cfg_desc;
        break;
    case CY_U3P_USB_DEVQUAL_DESCR:
        d = ldr_devqual_desc;
        len = sizeof ldr_devqual_desc;
        break;
    case CY_U3P_USB_STRING_DESCR:
        if (ep0.bVal0 == 0) {
            d = ldr_str_langid;
        } else if (ep0.bVal0 == 1) {
            d = ldr_str_manufacturer;
        } else if (ep0.bVal0 == 2) {
            d = ldr_str_product;
        }
        if (d)
            len = d[0];
        break;
    default:
        break;
    }
    if (!d) {
        stall_ep0();
        return;
    }
    send_in(d, len);
}

static void standard_request(void)
{
    static const uint8_t zero2[2] = { 0, 0 };
    uint8_t status[2] = { 0, 0 };
    CyBool_t nak = CyFalse, stall = CyFalse;

    switch (ep0.bReq) {
    case 0x00: /* GET_STATUS */
        switch (ep0.bmReqType & 0x1F) {
        case 0: /* device: bus powered, no remote wakeup */
            send_in(zero2, 2);
            return;
        case 1:
            if (!usb_config) {
                stall_ep0();
                return;
            }
            send_in(zero2, 2);
            return;
        case 2:
            if (CyFx3BootUsbGetEpCfg(ep0.bIdx0, &nak, &stall) != CY_FX3_BOOT_SUCCESS) {
                stall_ep0();
                return;
            }
            status[0] = stall ? 1 : 0;
            send_in(status, 2);
            return;
        default:
            stall_ep0();
            return;
        }
    case 0x01: /* CLEAR_FEATURE */
    case 0x03: /* SET_FEATURE */
        if (CyFx3BootUsbSetClrFeature(ep0.bReq == 0x03, usb_config ? CyTrue : CyFalse, &ep0) !=
            CY_FX3_BOOT_SUCCESS) {
            stall_ep0();
            return;
        }
        CyFx3BootUsbAckSetup();
        return;
    case 0x05: /* SET_ADDRESS: handled by the hardware */
        CyFx3BootUsbAckSetup();
        return;
    case 0x06: /* GET_DESCRIPTOR */
        get_descriptor();
        return;
    case 0x08: /* GET_CONFIGURATION */
        send_in(&usb_config, 1);
        return;
    case 0x09: /* SET_CONFIGURATION: no endpoints besides EP0 */
        if (ep0.bVal0 > 1) {
            stall_ep0();
            return;
        }
        usb_config = ep0.bVal0;
        usb_alt = 0;
        CyFx3BootUsbAckSetup();
        return;
    case 0x0A: /* GET_INTERFACE */
        if (!usb_config) {
            stall_ep0();
            return;
        }
        send_in(&usb_alt, 1);
        return;
    case 0x0B: /* SET_INTERFACE */
        if (!usb_config || ep0.bVal0 != 0) {
            stall_ep0();
            return;
        }
        CyFx3BootUsbAckSetup();
        return;
    default:
        stall_ep0();
        return;
    }
}

static void vendor_request(void)
{
    uint32_t addr = ((uint32_t)ep0.bIdx1 << 24) | ((uint32_t)ep0.bIdx0 << 16) |
                    ((uint32_t)ep0.bVal1 << 8) | ep0.bVal0;
    uint32_t len = ep0.wLen;
    int dir_in = (ep0.bmReqType & 0x80) != 0;
    uint8_t *buf;
    int itcm;

    if (ep0.bReq != VREQ_RAM) {
        stall_ep0();
        return;
    }
    if (len == 0) {
        /* Jump request: performed from the main loop after the status stage completes. */
        if (dir_in || jump_pending || !loader_range_ok(addr, 4)) {
            stall_ep0();
            return;
        }
        CyFx3BootUsbAckSetup();
        jump_entry = addr;
        jump_pending = 1;
        return;
    }
    if (len > USB_SCRATCH_SIZE || !loader_range_ok(addr, len)) {
        stall_ep0();
        return;
    }
    /* The USB DMA reaches SYSMEM only: ITCM goes through the scratch buffer. */
    itcm = addr < LOADER_ITCM_END;
    buf = itcm ? USB_SCRATCH : (uint8_t *)addr;
    if (dir_in && itcm)
        copy_bytes(buf, (const uint8_t *)addr, len);
    CyFx3BootUsbAckSetup();
    if (CyFx3BootUsbDmaXferData(dir_in ? 0x80 : 0x00, (uint32_t)buf, len, XFER_TIMEOUT) !=
        CY_FX3_BOOT_SUCCESS) {
        stall_ep0();
        return;
    }
    if (!dir_in && itcm)
        copy_bytes((uint8_t *)addr, buf, len);
}

static void setup_cb(uint32_t setup0, uint32_t setup1)
{
    uint32_t *p = (uint32_t *)&ep0;

    p[0] = setup0;
    p[1] = setup1;
    ep0.pData = USB_SCRATCH;

    switch (ep0.bmReqType & 0x60) {
    case 0x00:
        standard_request();
        break;
    case 0x40:
        vendor_request();
        break;
    default:
        stall_ep0();
        break;
    }
}

static void event_cb(CyFx3BootUsbEventType_t ev)
{
    if (ev == CY_FX3_BOOT_USB_RESET || ev == CY_FX3_BOOT_USB_DISCONNECT ||
        ev == CY_FX3_BOOT_USB_CONNECT) {
        usb_config = 0;
        usb_alt = 0;
    }
}

static void fatal(void)
{
    /* Do not clear the watchdog: let it reset the device into stock firmware. */
    for (;;)
        ;
}

int main(void)
{
    CyFx3BootErrorCode_t st;

    CyFx3BootDeviceInit(CyTrue);
    /* CyFx3BootWatchdogClear() is a no-op until a period is configured, and DeviceInit sets
     * one only when WDT_CS bit 31 is clear. Re-arm the 30 s period here so the main loop's
     * clears keep the loader alive and a hang still resets into stock. */
    CyFx3BootWatchdogConfigure(CyTrue, 30000);
    CyFx3BootWatchdogClear();

    /* Force re-enumeration with the loader's own identity. */
    st = CyFx3BootUsbStart(CyFalse, event_cb);
    if (st != CY_FX3_BOOT_SUCCESS && st != CY_FX3_BOOT_ERROR_NO_REENUM_REQUIRED)
        fatal();
    CyFx3BootRegisterSetupCallback(setup_cb);

    if (CyFx3BootUsbSetDesc(CY_U3P_USB_SET_HS_DEVICE_DESCR, 0, (uint8_t *)ldr_dev_desc) ||
        CyFx3BootUsbSetDesc(CY_U3P_USB_SET_DEVQUAL_DESCR, 0, (uint8_t *)ldr_devqual_desc) ||
        CyFx3BootUsbSetDesc(CY_U3P_USB_SET_HS_CONFIG_DESCR, 0, (uint8_t *)ldr_cfg_desc) ||
        CyFx3BootUsbSetDesc(CY_U3P_USB_SET_FS_CONFIG_DESCR, 0, (uint8_t *)ldr_cfg_desc) ||
        CyFx3BootUsbSetDesc(CY_U3P_USB_SET_STRING_DESCR, 0, (uint8_t *)ldr_str_langid) ||
        CyFx3BootUsbSetDesc(CY_U3P_USB_SET_STRING_DESCR, 1, (uint8_t *)ldr_str_manufacturer) ||
        CyFx3BootUsbSetDesc(CY_U3P_USB_SET_STRING_DESCR, 2, (uint8_t *)ldr_str_product))
        fatal();

    CyFx3BootUsbConnect(CyTrue, CyFalse); /* HS/FS only */

    for (;;) {
        CyFx3BootWatchdogClear();
        CyFx3BootUsbEp0StatusCheck();
        if (jump_pending) {
            uint32_t entry = jump_entry;
            int i;
            for (i = 0; i < 10; i++) /* let the host see the status stage */
                CyFx3BootBusyWait(1000);
            CyFx3BootUsbConnect(CyFalse, CyTrue);
            /* Hand over with the watchdog off: our app re-arms its own guard first thing, and
             * a RAM-loaded stock image never clears it (it reset ~30 s in, which would cut a
             * 194 s flash short). A hung RAM image is recovered by a replug. */
            CyFx3BootWatchdogConfigure(CyFalse, 0);
            CyFx3BootJumpToProgramEntry(entry);
            fatal(); /* not reached */
        }
    }
    return 0;
}
