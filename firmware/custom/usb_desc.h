#ifndef LMC1_USB_DESC_H
#define LMC1_USB_DESC_H

#include "cyu3types.h"

extern const uint8_t CyFxUSB20DeviceDscr[];
extern const uint8_t CyFxUSB30DeviceDscr[];
extern const uint8_t CyFxUSBDeviceQualDscr[];
extern const uint8_t CyFxUSBFSConfigDscr[];
extern const uint8_t CyFxUSBHSConfigDscr[];
extern const uint8_t CyFxUSBBOSDscr[];
extern const uint8_t CyFxUSBSSConfigDscr[];
extern const uint8_t CyFxUSBStringLangIDDscr[];
extern const uint8_t CyFxUSBManufactureDscr[];
extern const uint8_t CyFxUSBProductDscr[];
/* fastest frame interval (100 ns) per frame index 1..6, as the descriptors advertise */
extern const uint32_t LmcMinFrameIntervalHS[6];
extern const uint32_t LmcMinFrameIntervalSS[6];

#endif /* LMC1_USB_DESC_H */
