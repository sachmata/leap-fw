#ifndef LMC1_SPI_FLASH_H
#define LMC1_SPI_FLASH_H

#include "cyu3types.h"
#include "cyu3error.h"

/* Verified SPI flash map (Pass 2 RE) */
#define SPI_ADDR_SERIAL_PAGE     0x00FF00u /* 98 B -> reg[0x00..0x61] */
#define SPI_ADDR_CALIB_PRIMARY   0x0F0000u /* 156 B at +0x64 -> reg[0x64..0xFF] */
#define SPI_ADDR_CALIB_LEGACY    0x040000u

CyU3PReturnStatus_t SpiFlashInit(void);
void SpiFlashDeInit(void);

CyU3PReturnStatus_t SpiFlashReadPage(uint32_t addr, uint8_t buf[256]);
CyU3PReturnStatus_t SpiFlashWritePage(uint32_t addr, const uint8_t buf[256]);
CyU3PReturnStatus_t SpiFlashEraseBlock64K(uint8_t sector64k);

void SpiFlashLoadSerialAndCalib(uint8_t reg_array[256]);
void SpiFlashSetSlotActive(uint8_t slot, uint8_t active);
void SpiFlashEraseSlot(uint8_t slot);
void SpiFlashWriteStreamWord(uint16_t word);

#endif /* LMC1_SPI_FLASH_H */
