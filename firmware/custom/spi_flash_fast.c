#include "spi_flash_fast.h"
#include "cyu3spi.h"
#include "cyu3utils.h"
#include "cyu3os.h"
#include "../common/flash_policy.h"

#define BOOT_SLOT_BYTE      (*(volatile uint8_t *)0x4007F000u)
#define BLOCK_ERASE_MS      2500u  /* 1 ms sleeps per 64 KB block (MX25L3206E max 2 s) */
#define PAGE_PROG_POLLS     500u   /* x 20 us  = 10 ms per page (max 3 ms) */

static int allowed(uint32_t abs, uint32_t len)
{
    return flash_abs_allowed(abs, len, BOOT_SLOT_BYTE);
}

static void cmd_only(uint8_t c)
{
    CyU3PSpiSetSsnLine(CyFalse);
    CyU3PSpiTransmitWords(&c, 1);
    CyU3PSpiSetSsnLine(CyTrue);
}

static CyU3PReturnStatus_t wait_ready(uint32_t polls, uint32_t us)
{
    uint8_t cmd = 0x05; /* RDSR */
    uint8_t sr = 0xFF;

    while (polls--) {
        CyU3PSpiSetSsnLine(CyFalse);
        CyU3PSpiTransmitWords(&cmd, 1);
        CyU3PSpiReceiveWords(&sr, 1);
        CyU3PSpiSetSsnLine(CyTrue);
        if (!(sr & 0x01))
            return CY_U3P_SUCCESS;
        CyU3PBusyWait((uint16_t)us);
    }
    return CY_U3P_ERROR_TIMEOUT;
}

/* Erase poll: sleep between reads so the app thread (same priority, no time slicing) keeps
 * running and feeding the watchdog during the ~0.7 s per block. */
static CyU3PReturnStatus_t wait_ready_sleeping(uint32_t max_ms)
{
    uint8_t cmd = 0x05; /* RDSR */
    uint8_t sr = 0xFF;

    while (max_ms--) {
        CyU3PSpiSetSsnLine(CyFalse);
        CyU3PSpiTransmitWords(&cmd, 1);
        CyU3PSpiReceiveWords(&sr, 1);
        CyU3PSpiSetSsnLine(CyTrue);
        if (!(sr & 0x01))
            return CY_U3P_SUCCESS;
        CyU3PThreadSleep(1);
    }
    return CY_U3P_ERROR_TIMEOUT;
}

static CyU3PReturnStatus_t addr_cmd(uint8_t op, uint32_t abs, int dummy)
{
    uint8_t c[5] = { op, (uint8_t)(abs >> 16), (uint8_t)(abs >> 8), (uint8_t)abs, 0 };
    return CyU3PSpiTransmitWords(c, dummy ? 5u : 4u);
}

CyU3PReturnStatus_t FastFlashErase(uint8_t slot)
{
    CyU3PReturnStatus_t st = CY_U3P_SUCCESS;
    uint32_t i;

    if (!allowed((uint32_t)slot << 16, FLASH_SLOT_SIZE))
        return CY_U3P_ERROR_BAD_ARGUMENT;
    for (i = 0; i < FLASH_SLOT_BLOCKS && st == CY_U3P_SUCCESS; i++) {
        st = wait_ready(PAGE_PROG_POLLS, 20);
        if (st != CY_U3P_SUCCESS)
            break;
        cmd_only(0x06); /* WREN */
        CyU3PSpiSetSsnLine(CyFalse);
        st = addr_cmd(0xD8, (uint32_t)(slot + i) << 16, 0); /* 64 KB block erase */
        CyU3PSpiSetSsnLine(CyTrue);
        if (st == CY_U3P_SUCCESS)
            st = wait_ready_sleeping(BLOCK_ERASE_MS);
    }
    return st;
}

CyU3PReturnStatus_t FastFlashProgram(uint32_t abs, const uint8_t *buf, uint32_t len)
{
    CyU3PReturnStatus_t st = CY_U3P_SUCCESS;
    uint32_t done;

    if (!allowed(abs, len) || abs % FLASH_PAGE || len % FLASH_PAGE)
        return CY_U3P_ERROR_BAD_ARGUMENT;
    for (done = 0; done < len && st == CY_U3P_SUCCESS; done += FLASH_PAGE) {
        st = wait_ready(PAGE_PROG_POLLS, 20);
        if (st != CY_U3P_SUCCESS)
            break;
        cmd_only(0x06); /* WREN */
        CyU3PSpiSetSsnLine(CyFalse);
        st = addr_cmd(0x02, abs + done, 0); /* page program */
        if (st == CY_U3P_SUCCESS)
            st = CyU3PSpiTransmitWords((uint8_t *)(buf + done), FLASH_PAGE);
        CyU3PSpiSetSsnLine(CyTrue);
    }
    if (st == CY_U3P_SUCCESS)
        st = wait_ready(PAGE_PROG_POLLS, 20);
    return st;
}

CyU3PReturnStatus_t FastFlashRead(uint32_t abs, uint8_t *buf, uint32_t len)
{
    CyU3PReturnStatus_t st;

    if (!allowed(abs, len))
        return CY_U3P_ERROR_BAD_ARGUMENT;
    st = wait_ready(PAGE_PROG_POLLS, 20);
    if (st != CY_U3P_SUCCESS)
        return st;
    CyU3PSpiSetSsnLine(CyFalse);
    st = addr_cmd(0x0B, abs, 1); /* fast read + dummy byte */
    if (st == CY_U3P_SUCCESS)
        st = CyU3PSpiReceiveWords(buf, len);
    CyU3PSpiSetSsnLine(CyTrue);
    return st;
}

CyU3PReturnStatus_t FastFlashProgramByte(uint32_t abs, uint8_t v)
{
    CyU3PReturnStatus_t st;

    if (!allowed(abs, 1))
        return CY_U3P_ERROR_BAD_ARGUMENT;
    st = wait_ready(PAGE_PROG_POLLS, 20);
    if (st != CY_U3P_SUCCESS)
        return st;
    cmd_only(0x06); /* WREN */
    CyU3PSpiSetSsnLine(CyFalse);
    st = addr_cmd(0x02, abs, 0);
    if (st == CY_U3P_SUCCESS)
        st = CyU3PSpiTransmitWords(&v, 1);
    CyU3PSpiSetSsnLine(CyTrue);
    if (st == CY_U3P_SUCCESS)
        st = wait_ready(PAGE_PROG_POLLS, 20);
    return st;
}
