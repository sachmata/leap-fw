#ifndef LMC1_SPI_FLASH_FAST_H
#define LMC1_SPI_FLASH_FAST_H

#include "cyu3types.h"
#include "cyu3error.h"

/*
 * Fast slot flash helpers for the 0xE4-0xE7 protocol (spec 2026-12-01-resident-fw §5.1).
 * Register-mode SPI with a tight busy poll (spi_flash.c sleeps 5 ms per poll, ~9 s over a slot).
 * The caller brackets a session with SpiFlashInit()/SpiFlashDeInit(). Every helper checks
 * flash_abs_allowed() against the boot slot stage-1 left at 0x4007F000 and refuses with
 * CY_U3P_ERROR_BAD_ARGUMENT, so nothing outside the inactive slot can be touched.
 */
CyU3PReturnStatus_t FastFlashErase(uint8_t slot);
CyU3PReturnStatus_t FastFlashProgram(uint32_t abs, const uint8_t *buf, uint32_t len);
CyU3PReturnStatus_t FastFlashRead(uint32_t abs, uint8_t *buf, uint32_t len);
CyU3PReturnStatus_t FastFlashProgramByte(uint32_t abs, uint8_t v);

#endif /* LMC1_SPI_FLASH_FAST_H */
