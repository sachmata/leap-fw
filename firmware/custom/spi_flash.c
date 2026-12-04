#include "spi_flash.h"
#include "cyu3spi.h"
#include "cyu3dma.h"
#include "cyu3os.h"
#include "cyu3utils.h"
#include <string.h>

static uint8_t        g_page_buf[256] __attribute__ ((aligned (32)));
static uint32_t       g_stream_addr = 0;
static CyU3PDmaChannel g_spi_tx_ch;
static CyU3PDmaChannel g_spi_rx_ch;
static uint8_t        g_spi_ready = 0;

static CyU3PReturnStatus_t spi_wait_ready(void)
{
    uint8_t cmd = 0x05; /* RDSR */
    uint8_t sr[2] = {0, 0};

    do {
        CyU3PSpiSetSsnLine(CyFalse);
        CyU3PSpiTransmitWords(&cmd, 1);
        CyU3PSpiReceiveWords(sr, 2);
        CyU3PSpiSetSsnLine(CyTrue);
        if (sr[0] & 0x01)
            CyU3PThreadSleep(5);
    } while (sr[0] & 0x01);

    return CY_U3P_SUCCESS;
}

static void spi_write_enable(void)
{
    uint8_t cmd = 0x06; /* WREN */
    CyU3PSpiSetSsnLine(CyFalse);
    CyU3PSpiTransmitWords(&cmd, 1);
    CyU3PSpiSetSsnLine(CyTrue);
}

CyU3PReturnStatus_t SpiFlashInit(void)
{
    if (g_spi_ready)
        return CY_U3P_SUCCESS;

    CyU3PSpiConfig_t cfg;
    CyU3PReturnStatus_t st = CyU3PSpiInit();
    if (st != CY_U3P_SUCCESS)
        return st;

    CyU3PMemSet((uint8_t *)&cfg, 0, sizeof(cfg));
    cfg.isLsbFirst = CyFalse;
    cfg.cpol       = CyTrue;
    cfg.cpha       = CyTrue;
    cfg.ssnPol     = CyFalse;
    cfg.ssnCtrl    = CY_U3P_SPI_SSN_CTRL_FW;
    cfg.leadTime   = CY_U3P_SPI_SSN_LAG_LEAD_HALF_CLK;
    cfg.lagTime    = CY_U3P_SPI_SSN_LAG_LEAD_HALF_CLK;
    cfg.clock      = 25000000;
    cfg.wordLen    = 8;

    st = CyU3PSpiSetConfig(&cfg, NULL);
    if (st != CY_U3P_SUCCESS) {
        CyU3PSpiDeInit();
        return st;
    }

    /* DMA channels matching stock 0x40007074..0x400070f8 (256-byte page transfers) */
    CyU3PDmaChannelConfig_t dcfg;
    CyU3PMemSet((uint8_t *)&dcfg, 0, sizeof(dcfg));
    dcfg.size      = 256;
    dcfg.count     = 0;
    dcfg.dmaMode   = CY_U3P_DMA_MODE_BYTE;
    dcfg.prodSckId = CY_U3P_CPU_SOCKET_PROD;
    dcfg.consSckId = CY_U3P_LPP_SOCKET_SPI_CONS;
    st = CyU3PDmaChannelCreate(&g_spi_tx_ch, CY_U3P_DMA_TYPE_MANUAL_OUT, &dcfg);
    if (st != CY_U3P_SUCCESS) {
        CyU3PSpiDeInit();
        return st;
    }

    dcfg.prodSckId = CY_U3P_LPP_SOCKET_SPI_PROD;
    dcfg.consSckId = CY_U3P_CPU_SOCKET_CONS;
    st = CyU3PDmaChannelCreate(&g_spi_rx_ch, CY_U3P_DMA_TYPE_MANUAL_IN, &dcfg);
    if (st != CY_U3P_SUCCESS) {
        CyU3PDmaChannelDestroy(&g_spi_tx_ch);
        CyU3PSpiDeInit();
        return st;
    }

    g_spi_ready = 1;
    return CY_U3P_SUCCESS;
}

void SpiFlashDeInit(void)
{
    if (!g_spi_ready)
        return;
    CyU3PDmaChannelDestroy(&g_spi_tx_ch);
    CyU3PDmaChannelDestroy(&g_spi_rx_ch);
    CyU3PSpiDeInit();
    g_spi_ready = 0;
}

CyU3PReturnStatus_t SpiFlashReadPage(uint32_t addr, uint8_t buf[256])
{
    uint8_t cmd[5] = {
        0x0B, /* FAST_READ */
        (uint8_t)(addr >> 16),
        (uint8_t)(addr >> 8),
        (uint8_t)(addr & 0xFF),
        0x00  /* dummy */
    };
    CyU3PDmaBuffer_t dbuf = { .buffer = buf, .size = 256, .count = 256, .status = 0 };

    spi_wait_ready();
    CyU3PSpiSetSsnLine(CyFalse);
    CyU3PReturnStatus_t st = CyU3PSpiTransmitWords(cmd, 5);
    if (st == CY_U3P_SUCCESS) {
        CyU3PSpiSetBlockXfer(0, 256);
        st = CyU3PDmaChannelSetupRecvBuffer(&g_spi_rx_ch, &dbuf);
        if (st == CY_U3P_SUCCESS)
            st = CyU3PDmaChannelWaitForCompletion(&g_spi_rx_ch, 5000);
    }
    CyU3PSpiSetSsnLine(CyTrue);
    CyU3PSpiDisableBlockXfer(CyFalse, CyTrue);
    return st;
}

CyU3PReturnStatus_t SpiFlashWritePage(uint32_t addr, const uint8_t buf[256])
{
    uint8_t cmd[4] = {
        0x02, /* PP */
        (uint8_t)(addr >> 16),
        (uint8_t)(addr >> 8),
        (uint8_t)(addr & 0xFF),
    };
    CyU3PDmaBuffer_t dbuf = { .buffer = (uint8_t *)buf, .size = 256, .count = 256, .status = 0 };

    spi_wait_ready();
    spi_write_enable();
    CyU3PSpiSetSsnLine(CyFalse);
    CyU3PReturnStatus_t st = CyU3PSpiTransmitWords(cmd, 4);
    if (st == CY_U3P_SUCCESS) {
        CyU3PSpiSetBlockXfer(256, 0);
        st = CyU3PDmaChannelSetupSendBuffer(&g_spi_tx_ch, &dbuf);
        if (st == CY_U3P_SUCCESS)
            st = CyU3PDmaChannelWaitForCompletion(&g_spi_tx_ch, 5000);
    }
    CyU3PSpiSetSsnLine(CyTrue);
    CyU3PSpiDisableBlockXfer(CyTrue, CyFalse);
    spi_wait_ready();
    return st;
}

CyU3PReturnStatus_t SpiFlashEraseBlock64K(uint8_t sector64k)
{
    uint8_t cmd[4] = { 0xD8, sector64k, 0x00, 0x00 };

    spi_wait_ready();
    spi_write_enable();
    CyU3PSpiSetSsnLine(CyFalse);
    CyU3PReturnStatus_t st = CyU3PSpiTransmitWords(cmd, 4);
    CyU3PSpiSetSsnLine(CyTrue);
    spi_wait_ready();
    return st;
}

void SpiFlashLoadSerialAndCalib(uint8_t reg_array[256])
{
    if (SpiFlashInit() != CY_U3P_SUCCESS)
        return;

    /* Serial & HW flags: 98 B at 0x00FF00 -> reg[0x00..0x61] */
    if (SpiFlashReadPage(SPI_ADDR_SERIAL_PAGE, g_page_buf) == CY_U3P_SUCCESS) {
        CyU3PMemCopy(&reg_array[0x00], g_page_buf, 98);
    }

    /* Factory calibration: 156 B at 0x0F0064 (fallback 0x040064) -> reg[0x64..0xFF] */
    if (SpiFlashReadPage(SPI_ADDR_CALIB_PRIMARY, g_page_buf) == CY_U3P_SUCCESS) {
        if (g_page_buf[0x64] != 'C' || g_page_buf[0x65] != 'A') {
            SpiFlashReadPage(SPI_ADDR_CALIB_LEGACY, g_page_buf);
        }
        CyU3PMemCopy(&reg_array[0x64], &g_page_buf[0x64], 156);
    }

    SpiFlashDeInit();
}

void SpiFlashSetSlotActive(uint8_t slot, uint8_t active)
{
    uint8_t cmd[4] = { 0x02, slot, 0x00, 0x00 };
    uint8_t flag   = active ? 'C' : 0xFD; /* 'C' (0x43) & 0xFD = 'A' (0x41) */

    spi_wait_ready();
    spi_write_enable();
    CyU3PSpiSetSsnLine(CyFalse);
    CyU3PSpiTransmitWords(cmd, 4);
    CyU3PSpiTransmitWords(&flag, 1);
    CyU3PSpiSetSsnLine(CyTrue);
    spi_wait_ready();
}

void SpiFlashEraseSlot(uint8_t slot)
{
    for (uint8_t i = 0; i < 7; i++) {
        SpiFlashEraseBlock64K((uint8_t)(slot + i));
    }
    g_stream_addr = (uint32_t)slot << 16;
}

void SpiFlashWriteStreamWord(uint16_t word)
{
    uint32_t off = g_stream_addr & 0xFFu;
    g_page_buf[off]     = (uint8_t)(word & 0xFFu);
    g_page_buf[off + 1] = (uint8_t)(word >> 8);
    g_stream_addr += 2u;

    if ((g_stream_addr & 0xFFu) == 0) {
        SpiFlashWritePage(g_stream_addr - 256u, g_page_buf);
    }
}
