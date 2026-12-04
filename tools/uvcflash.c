/*
 * uvcflash.c - Native Linux libusb-1.0 live UVC A/B flasher & slot switcher
 *              for Leap Motion Controller LMC1 (f182:0003).
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -o tools/uvcflash tools/uvcflash.c -lusb-1.0
 *
 * Protocol (verified against CyPeripheral v1.7.0 ARM9 firmware & FirmwareReset.exe):
 *   - UVC register R/W: PU (unit 5) sel 0x08 (addr) + sel 0x07 (data, 8-bit).
 *   - reg[0x00..0x0d]: serial string.
 *   - reg[0x60]:       active SPI flash A/B slot (0x01 = 0x010000, 0x08 = 0x080000).
 *   - reg[0x62..0x63]: firmware version (e.g. 0x11 0x00 = v1.7.0).
 *   - SHA-1 handshake on regs 0x10..0x2f (same as leapcam/leapcam.c).
 *   - Live A/B flash into inactive slot (9 - reg[0x60]):
 *       1. Write 0xe2817da6 (LE) to reg[0x28..0x2b].
 *       2. Poll reg[0x28] until 0xff (inactive 128 KB slot erased, flash_mode=1).
 *       3. Stream decrypted 128 KB CyPeripheral .img (byte 0 = 0xff, padded to 256 B)
 *          as 16-bit LE words via UVC SET_CUR on CT (unit 2) sel 0x06.
 *       4. Firmware verifies checksum, commits 'C'/'A', and reboots.
 *   - Instant A/B slot flip (without re-flashing):
 *       Write 0x91f15151 (LE) to reg[0x28..0x2b] -> flips 'C' <-> 'A' and reboots.
 */

#include <errno.h>
#include <libusb-1.0/libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "launcher_proto.h"

#define VID_LEAP        0xf182
#define PID_LMC1        0x0003

#define UVC_SET_CUR     0x01
#define UVC_GET_CUR     0x81
#define UNIT_CT         2
#define UNIT_PU         5
#define CT_FLASH_SEL    0x06  /* CT_FOCUS_ABSOLUTE_CONTROL -> 16-bit flash word */

#define MAGIC_ERASE_INACTIVE 0xe2817da6u
#define MAGIC_FLIP_AB_SLOT   0x91f15151u
#define SLOT_SIZE            0x20000u /* 128 KB */
#define PAGE_SIZE            256u
#define USB_TIMEOUT_MS       2000

static libusb_device_handle *dev;

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int uvc_ctrl(uint8_t req, uint8_t sel, uint8_t unit, uint8_t *buf, uint16_t len) {
    uint8_t bm = (req & 0x80) ? 0xa1 : 0x21;
    return libusb_control_transfer(dev, bm, req, (uint16_t)(sel << 8),
                                   (uint16_t)(unit << 8), buf, len, USB_TIMEOUT_MS);
}

static int set_u32(uint8_t sel, uint8_t unit, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    return uvc_ctrl(UVC_SET_CUR, sel, unit, b, 4);
}

static int set_u16(uint8_t sel, uint8_t unit, uint16_t v) {
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    return uvc_ctrl(UVC_SET_CUR, sel, unit, b, 2);
}

static int get_u32(uint8_t sel, uint8_t unit, uint32_t *out) {
    uint8_t b[4] = {0};
    int r = uvc_ctrl(UVC_GET_CUR, sel, unit, b, 4);
    if (r < 0) return r;
    *out = rd_le32(b);
    return r;
}

static int reg_read(uint8_t addr) {
    int r = set_u32(0x08, UNIT_PU, addr);
    if (r < 0) return r;
    uint32_t v = 0;
    r = get_u32(0x07, UNIT_PU, &v);
    if (r < 0) return r;
    return (int)(v & 0xff);
}

static int reg_write(uint8_t addr, uint8_t val) {
    int r = set_u32(0x08, UNIT_PU, addr);
    if (r < 0) return r;
    return set_u32(0x07, UNIT_PU, val);
}

static int reg_write_u32(uint8_t addr, uint32_t val) {
    for (int i = 0; i < 4; i++) {
        int r = reg_write((uint8_t)(addr + i), (uint8_t)((val >> (8 * i)) & 0xff));
        if (r < 0) return r;
    }
    return 0;
}

static void sha1(const uint8_t *msg, size_t len, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint8_t blk[64];
    size_t i = 0;
    for (int done = 0; !done; ) {
        size_t rem = len - i;
        if (rem >= 64) {
            memcpy(blk, msg + i, 64);
            i += 64;
        } else {
            memset(blk, 0, 64);
            if (rem) memcpy(blk, msg + i, rem);
            blk[rem] = 0x80;
            if (rem < 56) {
                uint64_t bits = (uint64_t)len * 8;
                for (int j = 0; j < 8; j++) blk[63 - j] = (uint8_t)(bits >> (8 * j));
                done = 1;
            }
            i = len;
        }
        uint32_t w[80];
        for (int t = 0; t < 16; t++)
            w[t] = ((uint32_t)blk[4*t] << 24) | ((uint32_t)blk[4*t+1] << 16) |
                   ((uint32_t)blk[4*t+2] << 8) | blk[4*t+3];
        for (int t = 16; t < 80; t++) {
            uint32_t x = w[t-3] ^ w[t-8] ^ w[t-14] ^ w[t-16];
            w[t] = (x << 1) | (x >> 31);
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int t = 0; t < 80; t++) {
            uint32_t f, k;
            if (t < 20)      { f = (b & c) | (~b & d);           k = 0x5A827999; }
            else if (t < 40) { f = b ^ c ^ d;                    k = 0x6ED9EBA1; }
            else if (t < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;                    k = 0xCA62C1D6; }
            uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[t];
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int t = 0; t < 5; t++) {
        out[4*t] = (uint8_t)(h[t] >> 24); out[4*t+1] = (uint8_t)(h[t] >> 16);
        out[4*t+2] = (uint8_t)(h[t] >> 8); out[4*t+3] = (uint8_t)h[t];
    }
}

static int authenticate_device(void) {
    uint8_t msg[20] = {0};
    for (int i = 0; i < 14; i++) {
        int c = reg_read((uint8_t)i);
        if (c < 0) return -1;
        if (c == 0) break;
        msg[i] = (uint8_t)c;
    }
    msg[14] = 'p';
    msg[15] = 's';

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint32_t chal = (uint32_t)(ts.tv_nsec ^ (ts.tv_sec * 2654435761u) ^ getpid());
    chal |= 0x00008000u;
    msg[16] = (uint8_t)chal;
    msg[17] = (uint8_t)(chal >> 8);
    msg[18] = (uint8_t)(chal >> 16);
    msg[19] = (uint8_t)(chal >> 24);

    uint8_t h[20];
    sha1(msg, 20, h);

    for (int i = 0; i < 4; i++) reg_write((uint8_t)(0x10 + i), msg[16 + i]);
    uint32_t w2c = rd_le32(h) ^ 0x08423430u;
    reg_write_u32(0x2c, w2c);

    uint8_t resp[12];
    for (int i = 0; i < 12; i++) {
        int v = reg_read((uint8_t)(0x14 + i));
        if (v < 0) return -1;
        resp[i] = (uint8_t)v;
    }
    for (int i = 0; i < 8; i++) reg_write((uint8_t)(0x20 + i), h[12 + i]);
    return (memcmp(resp, h, 12) == 0) ? 0 : -1;
}

static int validate_periph_img(const uint8_t *img, size_t len, uint32_t *out_entry) {
    if (len < 16 || len > SLOT_SIZE) {
        fprintf(stderr, "error: image size %zu B out of range (must be 16..%u B)\n", len, SLOT_SIZE);
        return -1;
    }
    if ((img[0] != 'C' && img[0] != 0xFF) || img[1] != 'Y' || img[3] != 0xB0) {
        fprintf(stderr, "error: bad FX3 CyPeripheral header: %02x %02x %02x %02x (expected [43|ff] 59 xx b0)\n",
                img[0], img[1], img[2], img[3]);
        return -1;
    }
    size_t pos = 4;
    uint32_t sum = 0;
    while (pos + 8 <= len) {
        uint32_t dlen = rd_le32(img + pos);
        uint32_t daddr = rd_le32(img + pos + 4);
        pos += 8;
        if (dlen == 0) {
            if (pos + 4 > len) {
                fprintf(stderr, "error: truncated checksum in FX3 image\n");
                return -1;
            }
            uint32_t stored = rd_le32(img + pos);
            if (sum != stored) {
                fprintf(stderr, "error: FX3 image checksum mismatch: computed 0x%08x != stored 0x%08x\n",
                        sum, stored);
                return -1;
            }
            *out_entry = daddr;
            return 0;
        }
        size_t nbytes = (size_t)dlen * 4u;
        if (pos + nbytes > len) {
            fprintf(stderr, "error: truncated section at 0x%08x (%zu B)\n", daddr, nbytes);
            return -1;
        }
        for (uint32_t i = 0; i < dlen; i++)
            sum += rd_le32(img + pos + (size_t)i * 4u);
        pos += nbytes;
    }
    fprintf(stderr, "error: missing terminating section in FX3 image\n");
    return -1;
}

static int open_lmc1(libusb_context *ctx) {
    dev = libusb_open_device_with_vid_pid(ctx, VID_LEAP, PID_LMC1);
    if (!dev) {
        fprintf(stderr, "error: Leap Motion Controller (%04x:%04x) not found (or permission denied)\n",
                VID_LEAP, PID_LMC1);
        return -1;
    }
    libusb_set_auto_detach_kernel_driver(dev, 1);
    int r = libusb_claim_interface(dev, 0);
    if (r < 0) {
        fprintf(stderr, "error: claim interface 0 failed: %s (is leapd/uvcvideo busy?)\n",
                libusb_error_name(r));
        libusb_close(dev);
        dev = NULL;
        return -1;
    }
    return 0;
}

static int cmd_status(void) {
    char serial[15] = {0};
    for (int i = 0; i < 14; i++) {
        int c = reg_read((uint8_t)i);
        if (c < 0) {
            fprintf(stderr, "error: reg_read(%d) failed: %s\n", i, libusb_error_name(c));
            return 1;
        }
        serial[i] = (char)c;
        if (c == 0) break;
    }
    int slot = reg_read(0x60);
    int r61 = reg_read(0x61);
    int r62 = reg_read(0x62);
    int r63 = reg_read(0x63);
    int c0 = reg_read(0x64), c1 = reg_read(0x65), c2 = reg_read(0x66);

    const char *slot_desc = (slot == 1) ? "Slot 0 (0x010000), inactive = Slot 1 (0x080000)" :
                            (slot == 8) ? "Slot 1 (0x080000), inactive = Slot 0 (0x010000)" :
                                          "unknown";
    printf("Serial:      %s\n", serial);
    printf("Active slot: 0x%02x  (%s)\n", slot, slot_desc);
    printf("Version reg: reg[0x61..0x63] = %02x %02x %02x  (fw=%u.%u)\n",
           r61, r62, r63, (unsigned)(r62 >> 4), (unsigned)(r62 & 0x0f));
    printf("Calibration: magic='%c%c' ver=%d\n",
           (c0 >= 0x20 && c0 < 0x7f) ? c0 : '.',
           (c1 >= 0x20 && c1 < 0x7f) ? c1 : '.', c2);
    return 0;
}

/* The stock magics this tool drives are gone from the custom firmware (99 xx): refuse instead of
 * "succeeding" without writing anything. */
static int refuse_custom_fw(void) {
    int hi = reg_read(0x62);
    if (!stock_flash_writer_ok(hi)) {
        fprintf(stderr, "error: device runs %s (version reg 0x62 = %02x); uvcflash only works with stock.\n"
                        "       Use ./tools/fx3flash slot-flash for the custom firmware.\n",
                hi < 0 ? "an unreadable firmware" : "the custom firmware", hi < 0 ? 0 : hi);
        return 1;
    }
    return 0;
}

static int cmd_flip(int confirm) {
    if (!confirm) {
        fprintf(stderr, "REFUSED: pass --yes-flip-slot to flip the active A/B slot and reboot.\n");
        return 1;
    }
    if (refuse_custom_fw() != 0)
        return 1;
    int slot = reg_read(0x60);
    if (slot != 1 && slot != 8) {
        fprintf(stderr, "error: unexpected active slot 0x%02x (expected 0x01 or 0x08)\n", slot);
        return 1;
    }
    if (authenticate_device() != 0) {
        fprintf(stderr, "warning: SHA-1 auth mismatch (continuing; unlocked firmware may not require auth)\n");
    }
    printf("Flipping active slot 0x%02x -> 0x%02x and rebooting...\n", slot, 9 - slot);
    reg_write(0x30, 2); /* Re-initialize SPI controller (de-inited after boot) */
    int r = reg_write_u32(0x28, MAGIC_FLIP_AB_SLOT);
    if (r < 0 && r != LIBUSB_ERROR_NO_DEVICE && r != LIBUSB_ERROR_PIPE) {
        fprintf(stderr, "error: flip command failed: %s\n", libusb_error_name(r));
        return 1;
    }
    printf("Slot flip sent. Wait ~2s for re-enumeration and run 'status'.\n");
    return 0;
}

static int cmd_flash(const char *img_path, int confirm) {
    if (!confirm) {
        fprintf(stderr, "REFUSED: pass --yes-write-flash to flash the inactive A/B slot.\n");
        return 1;
    }
    FILE *f = fopen(img_path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open '%s': %s\n", img_path, strerror(errno));
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    if (sz <= 0 || (size_t)sz > SLOT_SIZE) {
        fprintf(stderr, "error: '%s' size %ld invalid (must be 1..%u B)\n", img_path, sz, SLOT_SIZE);
        fclose(f);
        return 1;
    }
    size_t padded = ((size_t)sz + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
    uint8_t *buf = malloc(padded);
    if (!buf) { fclose(f); return 1; }
    memset(buf, 0xFF, padded);
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "error: short read on '%s'\n", img_path);
        fclose(f); free(buf);
        return 1;
    }
    fclose(f);

    uint32_t entry = 0;
    if (validate_periph_img(buf, (size_t)sz, &entry) != 0) {
        free(buf);
        return 1;
    }
    /* Match CyPeripheral.ldat convention: byte 0 = 0xFF so firmware commits 'C' last. */
    buf[0] = 0xFF;

    if (refuse_custom_fw() != 0) {
        free(buf);
        return 1;
    }
    int slot = reg_read(0x60);
    if (slot != 1 && slot != 8) {
        fprintf(stderr, "error: unexpected active slot 0x%02x (expected 0x01 or 0x08)\n", slot);
        free(buf);
        return 1;
    }
    printf("Validated '%s' (%ld B, padded %zu B, entry=0x%08x)\n", img_path, sz, padded, entry);
    printf("Active slot = 0x%02x -> flashing inactive slot 0x%02x (0x%06x)...\n",
           slot, 9 - slot, (unsigned)(9 - slot) << 16);

    if (authenticate_device() != 0) {
        fprintf(stderr, "warning: SHA-1 auth mismatch (continuing; unlocked firmware may not require auth)\n");
    }

    printf("Erasing inactive slot (writing magic 0x%08x to reg 0x28)...\n", MAGIC_ERASE_INACTIVE);
    int r = reg_write_u32(0x28, MAGIC_ERASE_INACTIVE);
    if (r < 0) {
        fprintf(stderr, "error: erase arm failed: %s\n", libusb_error_name(r));
        free(buf);
        return 1;
    }

    int ready = 0;
    for (int i = 0; i < 1000; i++) {
        int v = reg_read(0x28);
        if (v == 0xFF) { ready = 1; break; }
        usleep(10000); /* 10 ms */
    }
    if (!ready) {
        fprintf(stderr, "error: timed out waiting for reg[0x28] == 0xff (erase complete)\n");
        free(buf);
        return 1;
    }
    printf("Inactive slot erased. Streaming %zu bytes (%zu words) via CT sel 0x06...\n",
           padded, padded / 2);

    size_t nwords = padded / 2;
    for (size_t i = 0; i < nwords; i++) {
        uint16_t word = (uint16_t)(buf[2 * i] | (buf[2 * i + 1] << 8));
        r = set_u16(CT_FLASH_SEL, UNIT_CT, word);
        if (r < 0) {
            /* Device may disconnect/reboot right on the very last word */
            if (i + 1 == nwords && (r == LIBUSB_ERROR_NO_DEVICE || r == LIBUSB_ERROR_PIPE))
                break;
            fprintf(stderr, "\nerror: word %zu/%zu write failed: %s\n",
                    i, nwords, libusb_error_name(r));
            free(buf);
            return 1;
        }
        if (((i + 1) & 0x7FFu) == 0 || i + 1 == nwords) {
            fprintf(stderr, "\r  %zu / %zu bytes (%zu%%)",
                    (i + 1) * 2, padded, ((i + 1) * 100) / nwords);
            fflush(stderr);
        }
    }
    fprintf(stderr, "\n");
    free(buf);
    usleep(100000); /* 100 ms */
    printf("Flash stream complete! Unplug/replug (or wait for reboot) and run 'status'.\n");
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage:\n"
        "  %s status                                   # read-only: serial, active A/B slot, version\n"
        "  %s flash <CyPeripheral.img> --yes-write-flash  # flash inactive A/B slot over UVC\n"
        "  %s flip  --yes-flip-slot                    # switch active A/B slot & reboot\n",
        prog, prog, prog);
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage(argv[0]);
        return argc < 2 ? 1 : 0;
    }

    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) != 0) return 1;
    if (open_lmc1(ctx) != 0) { libusb_exit(ctx); return 1; }

    int rc = 1;
    if (strcmp(argv[1], "status") == 0) {
        rc = cmd_status();
    } else if (strcmp(argv[1], "flip") == 0) {
        int confirm = (argc >= 3 && strcmp(argv[2], "--yes-flip-slot") == 0);
        rc = cmd_flip(confirm);
    } else if (strcmp(argv[1], "flash") == 0 && argc >= 3) {
        int confirm = (argc >= 4 && strcmp(argv[3], "--yes-write-flash") == 0);
        rc = cmd_flash(argv[2], confirm);
    } else {
        usage(argv[0]);
    }

    if (dev) {
        libusb_release_interface(dev, 0);
        libusb_close(dev);
    }
    libusb_exit(ctx);
    return rc;
}
