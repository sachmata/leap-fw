#include "sensor_mt9v024.h"
#include "../common/uvc_xu.h"
#include "../common/frame_meta.h"
#include "cyu3i2c.h"
#include "cyu3gpio.h"
#include "cyu3os.h"
#include "cyu3usb.h"

/* Sensor state (no g_bw_pct throttling — full 100% bandwidth always) */
static struct {
    uint32_t frame_interval_100ns;
    uint32_t fps_scale;
    uint16_t exposure_us;
    uint16_t analog_gain;
    uint16_t digital_gain;
    uint16_t width;
    uint16_t height;
    uint16_t row_center;
    uint16_t row_bin_shift;
    uint16_t hblank;
    uint8_t  hdr_enable;
    uint8_t  flip_bits;      /* 0x30 = Row+Col flip, 0x00 = normal */
    uint8_t  companding;
    uint8_t  hw_flags;
} g_sensor = {
    .frame_interval_100ns = 86956, /* 115 fps */
    .fps_scale            = 1000,
    .exposure_us          = 300,
    .analog_gain          = 16,
    .digital_gain         = 4,
    .width                = 640,
    .height               = 240,
    .row_center           = 240,
    .row_bin_shift        = 0,
    .hblank               = 224,
    .hdr_enable           = 0,
    .flip_bits            = 0x30,
    .companding           = 1,
    .hw_flags             = 0,
};

CyU3PReturnStatus_t SensorI2cInit(void)
{
    CyU3PI2cConfig_t cfg;
    CyU3PReturnStatus_t st = CyU3PI2cInit();
    if (st != CY_U3P_SUCCESS)
        return st;

    cfg.bitRate    = 400000;
    cfg.busTimeout = 0xFFFFFFFF;
    cfg.dmaTimeout = 0xFFFF;
    cfg.isDma      = CyFalse;
    return CyU3PI2cSetConfig(&cfg, NULL);
}

CyU3PReturnStatus_t SensorWriteReg(uint8_t reg, uint16_t val)
{
    CyU3PI2cPreamble_t pre;
    uint8_t buf[2];

    pre.buffer[0] = MT9V024_ADDR_BROADCAST_W;
    pre.buffer[1] = reg;
    pre.length    = 2;
    pre.ctrlMask  = 0x0000;

    buf[0] = (uint8_t)(val >> 8);
    buf[1] = (uint8_t)(val & 0xFF);

    CyU3PReturnStatus_t st = CyU3PI2cTransmitBytes(&pre, buf, 2, 0);
    CyU3PThreadRelinquish();
    return st;
}

CyU3PReturnStatus_t SensorReadReg(uint8_t sensor_id, uint8_t reg, uint8_t out_be[2])
{
    CyU3PI2cPreamble_t pre;

    if (sensor_id == 0) {
        pre.buffer[0] = MT9V024_ADDR_S0_W;
        pre.buffer[1] = reg;
        pre.buffer[2] = MT9V024_ADDR_S0_R;
    } else {
        pre.buffer[0] = MT9V024_ADDR_S1_W;
        pre.buffer[1] = reg;
        pre.buffer[2] = MT9V024_ADDR_S1_R;
    }
    pre.length   = 3;
    pre.ctrlMask = 0x0002; /* Repeated start after byte 1 */

    CyU3PReturnStatus_t st = CyU3PI2cReceiveBytes(&pre, out_be, 2, 0);
    CyU3PThreadRelinquish();
    return st;
}

void SensorHardwareReset(void)
{
    CyU3PGpioSetValue(GPIO_SENSOR_RESET_N, CyFalse);
    CyU3PThreadSleep(2);
    CyU3PGpioSetValue(GPIO_SENSOR_RESET_N, CyTrue);
    CyU3PThreadSleep(2);
}

void SensorReadFuseIds(uint8_t reg_array[256])
{
    /* Drive GPIO 17 HIGH so Sensor 0 shifts to 0x98 while Sensor 1 stays at 0x90 */
    CyU3PGpioSetValue(GPIO_SENSOR_ADDR_SEL, CyTrue);
    for (uint8_t i = 0; i < 4; i++) {
        SensorReadReg(0, (uint8_t)(0x68 + i), &reg_array[0x50 + i * 2]);
        SensorReadReg(1, (uint8_t)(0x68 + i), &reg_array[0x58 + i * 2]);
    }
    /* Return GPIO 17 LOW so both sensors share 0x90 for simultaneous broadcast writes */
    CyU3PGpioSetValue(GPIO_SENSOR_ADDR_SEL, CyFalse);
}

void SensorSetDarkLevel(uint8_t level)
{
    uint16_t thresh = ((uint16_t)((level + 3) & 0xFF) << 8) | (uint16_t)((level - 3) & 0xFF);
    SensorWriteReg(0x46, thresh);
    SensorWriteReg(0x71, (uint16_t)((level + 2) & 0xFF));
}

void SensorSetCompanding(uint8_t mode)
{
    g_sensor.companding = mode ? 1 : 0;
    if (g_sensor.companding) {
        SensorWriteReg(0x1C, 0x0203);
        SensorWriteReg(0x2C, 0x0007);
    } else {
        SensorWriteReg(0x1C, 0x0202);
        SensorWriteReg(0x2C, 0x0004);
    }
}

void SensorInitDefaults(uint8_t hw_flags)
{
    g_sensor.hw_flags = hw_flags;
    CyU3PGpioSetValue(GPIO_SENSOR_STANDBY, CyFalse);

    SensorWriteReg(0xAF, 0x0000); /* Disable AEC/AGC */
    SensorWriteReg(0x70, 0x0003); /* Row noise correction enable */
    SensorWriteReg(0x71, 0x0022); /* Row noise constant */
    SensorWriteReg(0x46, 0x231D); /* Dark avg thresholds */
    SensorWriteReg(0x4C, 0x0001); /* Manual black-level calib override */
    SensorWriteReg(0x47, 0x00A0); /* Black-level calib step */
    SensorWriteReg(0x35, 0x0010); /* Analog gain = 16 (1.0x) */
    SensorSetCompanding(1);

    /* Apply board-default flip & dark level from reg[0x61] */
    SensorSetFlip(0);
    SensorSetDarkLevel((hw_flags & 0x08) ? 15 : 32);
}

void SensorApplyExposure(void)
{
    uint32_t row_clks = (uint32_t)g_sensor.width + (uint32_t)g_sensor.hblank;
    uint32_t total_clks = (uint32_t)g_sensor.exposure_us * 27u; /* 27 MHz pixel clock */

    if (g_sensor.hdr_enable) {
        uint32_t clks1 = (total_clks * 8u) / 9u;
        uint32_t clks2 = (total_clks * 89u) / 90u;
        SensorWriteReg(0x08, (uint16_t)(clks1 / row_clks));
        SensorWriteReg(0xD3, (uint16_t)(clks1 % row_clks));
        SensorWriteReg(0x09, (uint16_t)(clks2 / row_clks));
        SensorWriteReg(0xD4, (uint16_t)(clks2 % row_clks));
    }

    SensorWriteReg(0x0B, (uint16_t)(total_clks / row_clks));
    SensorWriteReg(0xD5, (uint16_t)(total_clks % row_clks));
}

void SensorApplyGeometryAndTiming(uint8_t full_update)
{
    uint16_t eff_height = (uint16_t)(480u >> g_sensor.row_bin_shift);
    uint16_t center = g_sensor.flip_bits ? (uint16_t)(484u - g_sensor.row_center)
                                         : (uint16_t)(g_sensor.row_center + 4u);
    uint16_t row_start = (uint16_t)(center - (eff_height >> 1));

    if (full_update) {
        uint16_t col_start = (uint16_t)(((752u - g_sensor.width) >> 1) + 1u);
        SensorWriteReg(0x04, g_sensor.width);
        SensorWriteReg(0x01, col_start);
    }

    SensorWriteReg(0x02, row_start);

    if (full_update) {
        uint16_t bin_ratio = eff_height / g_sensor.height;
        uint8_t bin_bits = 0;
        if (bin_ratio == 2) bin_bits = 1;
        else if (bin_ratio >= 4) bin_bits = 2;

        SensorWriteReg(0x03, eff_height);
        SensorWriteReg(0x0D, (uint16_t)(0x0300u | g_sensor.flip_bits | bin_bits));
    }

    /* Compute HBLANK for USB speed (always 100% bandwidth, no throttling) */
    uint32_t max_bw = (CyU3PUsbGetSpeed() == CY_U3P_SUPER_SPEED) ? 200000u : 20000u;
    int32_t line_clks = (int32_t)((27000u * (uint32_t)g_sensor.width) / max_bw);
    int32_t hblank = line_clks - (int32_t)g_sensor.width;
    int32_t min_hb = 704 - (int32_t)g_sensor.width;
    if (min_hb < 61) min_hb = 61;
    if (hblank < min_hb) hblank = min_hb;
    if (hblank > 1023) hblank = 1023;
    g_sensor.hblank = (uint16_t)hblank;

    if (full_update) {
        SensorWriteReg(0x05, g_sensor.hblank);
    }

    /* Compute VBLANK using actual (width + hblank) line length */
    uint32_t scale = g_sensor.fps_scale ? g_sensor.fps_scale : 1000u;
    uint32_t frame_clks = (g_sensor.frame_interval_100ns * 2700u) / scale;
    uint32_t actual_line_clks = (uint32_t)g_sensor.width + (uint32_t)g_sensor.hblank;
    int32_t total_rows = (frame_clks > 4u) ? (int32_t)((frame_clks - 4u) / actual_line_clks) : (int32_t)g_sensor.height;
    int32_t vblank = total_rows - (int32_t)g_sensor.height;
    if (vblank < 4) vblank = 4;
    if (vblank > 3000) vblank = 3000;

    if (full_update) {
        SensorWriteReg(0x06, (uint16_t)vblank);
        SensorApplyExposure();
    }
}

void SensorSetFrameMode(uint8_t frame_index)
{
    switch (frame_index) {
        case 1: g_sensor.width = 640; g_sensor.height = 480; break;
        case 2: g_sensor.width = 640; g_sensor.height = 240; break;
        case 3: g_sensor.width = 640; g_sensor.height = 120; break;
        case 4: g_sensor.width = 752; g_sensor.height = 480; break;
        case 5: g_sensor.width = 752; g_sensor.height = 240; break;
        case 6: g_sensor.width = 752; g_sensor.height = 120; break;
        default: g_sensor.width = 640; g_sensor.height = 240; break;
    }
    SensorApplyGeometryAndTiming(1);
}

void SensorSetFrameInterval(uint32_t interval_100ns)
{
    if (interval_100ns > 0)
        g_sensor.frame_interval_100ns = interval_100ns;
}

void SensorSetFpsScale(uint32_t scale)
{
    if (scale > 0) {
        g_sensor.fps_scale = scale;
        SensorApplyGeometryAndTiming(1);
    }
}

void SensorSetExposureUs(uint16_t exposure_us)
{
    g_sensor.exposure_us = exposure_us;
    SensorApplyExposure();
}

void SensorSetAnalogGain(uint16_t gain)
{
    if (gain < 16) gain = 16;
    if (gain > 63) gain = 63;
    g_sensor.analog_gain = gain;
    SensorWriteReg(0x35, gain & 0xFF);
}

void SensorSetDigitalGain(uint16_t gain)
{
    if (gain < 4) gain = 4;
    if (gain > 15) gain = 15;
    g_sensor.digital_gain = gain;
    for (uint8_t reg = 0x80; reg <= 0x98; reg++) {
        SensorWriteReg(reg, gain & 0xFF);
    }
}

void SensorSetHDR(uint8_t enable)
{
    g_sensor.hdr_enable = enable ? 1 : 0;
    if (g_sensor.hdr_enable) {
        SensorWriteReg(0x0F, 0x0101);
        SensorWriteReg(0x31, 0x003F);
        SensorWriteReg(0x32, 0x0021);
        SensorWriteReg(0x33, 0x0006);
        SensorWriteReg(0x0A, 0x0000);
    } else {
        SensorWriteReg(0x0F, 0x0100);
        SensorWriteReg(0x0A, 0x0164);
    }
    SensorApplyExposure();
}

void SensorSetFlip(uint8_t flip)
{
    uint8_t hw_flip = (g_sensor.hw_flags & 0x04) ? 1 : 0;
    uint8_t eff = (flip ? 1 : 0) ^ hw_flip;
    g_sensor.flip_bits = eff ? 0x00 : 0x30;
    SensorApplyGeometryAndTiming(1);
}

void SensorSetRowCenter(uint16_t center)
{
    g_sensor.row_center = center;
    SensorApplyGeometryAndTiming(0);
}

void SensorSetRowBinShift(uint16_t shift)
{
    if (shift > 2) shift = 2;
    g_sensor.row_bin_shift = shift;
    SensorApplyGeometryAndTiming(1);
    SensorWriteReg(0x0C, 0x0001); /* Soft reset to latch ROI */
}

uint16_t SensorGetExposureUs(void)  { return g_sensor.exposure_us; }
uint16_t SensorGetAnalogGain(void)  { return g_sensor.analog_gain; }
uint16_t SensorGetDigitalGain(void) { return g_sensor.digital_gain; }
uint16_t SensorGetHDR(void)         { return g_sensor.hdr_enable; }
uint16_t SensorGetCompanding(void)  { return g_sensor.companding; }
uint32_t SensorGetFpsScale(void)    { return g_sensor.fps_scale; }
uint16_t SensorGetRowCenter(void)   { return g_sensor.row_center; }
uint16_t SensorGetRowBinShift(void) { return g_sensor.row_bin_shift; }

/* XU 6 GEOMETRY control: the current readout window (firmware/common/uvc_xu.h). Post-guard. */
void SensorGetGeometry(uint8_t out[XU_GEOM_LEN])
{
    sensor_window_t w = sensor_window(g_sensor.width, g_sensor.height, g_sensor.row_center,
                                      g_sensor.row_bin_shift, g_sensor.flip_bits);
    xu_pack_geometry(out, &w, g_sensor.width, g_sensor.height, g_sensor.flip_bits,
                     g_sensor.row_center);
}

/* us from the end of the previous frame to the end of a first DMA buffer of first_buffer_bytes
 * (L/R interleaved, 2 bytes per output pixel column pair); see frame_lead_us. Post-guard. */
uint32_t SensorFrameLeadUs(uint32_t first_buffer_bytes)
{
    uint32_t vblank = sensor_vblank_rows(g_sensor.frame_interval_100ns, g_sensor.fps_scale,
                                         g_sensor.width, g_sensor.hblank, g_sensor.height);
    uint32_t rows = first_buffer_bytes / (2u * (uint32_t)g_sensor.width);
    return frame_lead_us(vblank, (uint32_t)g_sensor.width + g_sensor.hblank, rows);
}
