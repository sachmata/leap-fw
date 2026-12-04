/* USB 2.0 descriptors of the OpenLMC1 RAM loader: f182:0b00, one vendor interface, EP0 only. */
#include <stdint.h>

#define LOADER_VID 0xF182u
#define LOADER_PID 0x0B00u

const uint8_t ldr_dev_desc[18] __attribute__((aligned(4))) = {
    18, 0x01, 0x00, 0x02,       /* USB 2.00 */
    0x00, 0x00, 0x00, 64,       /* class per interface, EP0 64 B */
    LOADER_VID & 0xFF, LOADER_VID >> 8, LOADER_PID & 0xFF, LOADER_PID >> 8,
    0x00, 0x01,                 /* bcdDevice 1.00 */
    1, 2, 0, 1,                 /* iManufacturer, iProduct, no serial, 1 configuration */
};

const uint8_t ldr_devqual_desc[10] __attribute__((aligned(4))) = {
    10, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 64, 1, 0,
};

/* Same layout for HS and FS: configuration + one vendor interface with no endpoints. */
const uint8_t ldr_cfg_desc[18] __attribute__((aligned(4))) = {
    9, 0x02, 18, 0, 1, 1, 0, 0x80, 50,   /* bus powered, 100 mA */
    9, 0x04, 0, 0, 0, 0xFF, 0x00, 0x00, 0,
};

const uint8_t ldr_str_langid[4] __attribute__((aligned(4))) = { 4, 0x03, 0x09, 0x04 };

const uint8_t ldr_str_manufacturer[18] __attribute__((aligned(4))) = {
    18, 0x03, 'O', 0, 'p', 0, 'e', 0, 'n', 0, 'L', 0, 'M', 0, 'C', 0, '1', 0,
};

const uint8_t ldr_str_product[40] __attribute__((aligned(4))) = {
    40, 0x03, 'O', 0, 'p', 0, 'e', 0, 'n', 0, 'L', 0, 'M', 0, 'C', 0, '1', 0, ' ', 0,
    'R', 0, 'A', 0, 'M', 0, ' ', 0, 'L', 0, 'o', 0, 'a', 0, 'd', 0, 'e', 0, 'r', 0,
};
