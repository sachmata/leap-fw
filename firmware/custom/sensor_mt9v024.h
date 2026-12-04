#ifndef LMC1_SENSOR_MT9V024_H
#define LMC1_SENSOR_MT9V024_H

#include "cyu3types.h"
#include "cyu3error.h"

/* FX3 GPIO assignments (verified in Pass 1 RE) */
#define GPIO_SENSOR_ADDR_SEL    17  /* HIGH -> Sensor 0 at 0x98, LOW -> both at 0x90 */
#define GPIO_SENSOR_STANDBY     18
#define GPIO_BOARD_ENABLE       19
#define GPIO_IR_LED_0           20  /* PU Contrast sel 2 */
#define GPIO_IR_LED_1           21  /* PU Contrast sel 3 */
#define GPIO_SENSOR_RESET_N     22  /* Active-LOW reset */
#define GPIO_STATUS_LED_A       23
#define GPIO_STATUS_LED_B       24
#define GPIO_IR_LED_2           25  /* PU Contrast sel 4 */

/* MT9V024 I2C addresses (8-bit) */
#define MT9V024_ADDR_BROADCAST_W 0x90
#define MT9V024_ADDR_S1_W        0x90
#define MT9V024_ADDR_S1_R        0x91
#define MT9V024_ADDR_S0_W        0x98
#define MT9V024_ADDR_S0_R        0x99

CyU3PReturnStatus_t SensorI2cInit(void);
CyU3PReturnStatus_t SensorWriteReg(uint8_t reg, uint16_t val);
CyU3PReturnStatus_t SensorReadReg(uint8_t sensor_id, uint8_t reg, uint8_t out_be[2]);

void SensorHardwareReset(void);
void SensorReadFuseIds(uint8_t reg_array[256]);
void SensorInitDefaults(uint8_t hw_flags);

void SensorSetFrameMode(uint8_t frame_index);
void SensorSetFrameInterval(uint32_t interval_100ns);
void SensorSetFpsScale(uint32_t scale);
void SensorSetExposureUs(uint16_t exposure_us);
void SensorSetAnalogGain(uint16_t gain);
void SensorSetDigitalGain(uint16_t gain);
void SensorSetHDR(uint8_t enable);
void SensorSetFlip(uint8_t flip);
void SensorSetCompanding(uint8_t mode);
void SensorSetDarkLevel(uint8_t level);
void SensorSetRowCenter(uint16_t center);
void SensorSetRowBinShift(uint16_t shift);

void SensorApplyGeometryAndTiming(uint8_t full_update);
void SensorApplyExposure(void);

uint16_t SensorGetExposureUs(void);
uint16_t SensorGetAnalogGain(void);
uint16_t SensorGetDigitalGain(void);
uint16_t SensorGetHDR(void);
uint16_t SensorGetCompanding(void);
uint32_t SensorGetFpsScale(void);
uint16_t SensorGetRowCenter(void);
uint16_t SensorGetRowBinShift(void);
void SensorGetGeometry(uint8_t out[20]);   /* XU 6 GEOMETRY, see common/uvc_xu.h */
uint32_t SensorFrameLeadUs(uint32_t first_buffer_bytes);  /* see common/frame_meta.h */

#endif /* LMC1_SENSOR_MT9V024_H */
