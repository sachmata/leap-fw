/*
 * fx3flash.c - Native Linux libusb-1.0 RAM loader & SPI flash backup/restore
 *              for Cypress EZ-USB FX3 (Leap Motion Controller LMC1).
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -Ifirmware/common -o tools/fx3flash tools/fx3flash.c $(pkg-config --cflags --libs libusb-1.0)
 *
 * Protocols (verified against Leap's FirmwareReset.exe and CyBootProgrammer):
 *   - FX3 ROM BootLoader (04b4:00f3):
 *       bRequest 0xA0 (OUT, 0x40): download RAM chunks (<= 2048 B),
 *         wValue = addr & 0xFFFF, wIndex = addr >> 16.
 *         Zero-length 0xA0 with entry address jumps to loaded image.
 *   - CyBootProgrammer (04b4:4720, loaded into RAM via 0xA0):
 *       bRequest 0xB0 (IN,  0xC0): read 8-byte Firmware ID.
 *       bRequest 0xC3 (IN,  0xC0): SPI flash read,  wIndex = addr / 256, len <= 2048.
 *       bRequest 0xC2 (OUT, 0x40): SPI flash write, wIndex = addr / 256, len <= 2048.
 *       bRequest 0xC4 (OUT, 0x40): SPI erase 64 KB sector, wValue = 1, wIndex = sector.
 *       bRequest 0xC4 (IN,  0xC0): SPI erase status (1 byte), wValue = 0, wIndex = sector;
 *                                  poll until 0x00.
 *   - OpenLMC1 launcher app (f182:0003, custom firmware, version reg 0x62..0x63 = 99 02,
 *     firmware/common/launcher_proto.h):
 *       bRequest 0xE0 (OUT, 0x40): RAM write inside the launch window [0x40068000, 0x40070000),
 *         wValue = addr & 0xFFFF, wIndex = addr >> 16, len <= 2048.
 *       bRequest 0xE1 (OUT, 0x40, no data): jump to wIndex << 16 | wValue (inside the window).
 *   - OpenLMC1 RAM loader (f182:0b00, firmware/loader): same 0xA0 protocol as the ROM loader,
 *       restricted to ITCM [0x100, 0x4000) and SYSMEM [0x40003000, 0x40068000).
 */

#include <errno.h>
#include <libusb-1.0/libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ram_window.h"
#include "launcher_proto.h"
#include "flash_policy.h"

#define VID_CYPRESS     0x04b4
#define PID_FX3_BOOT    0x00f3
#define PID_FX3_PROG    0x4720
#define VID_LEAP        0xf182
#define PID_LMC1        0x0003
#define PID_RAM_LOADER  0x0b00

#define UVC_SET_CUR     0x01
#define UVC_GET_CUR     0x81
#define UNIT_PU         5
#define REQ_APP_RAM_WRITE VREQ_LAUNCH_WRITE
#define REQ_APP_JUMP      VREQ_LAUNCH_JUMP

#define REQ_RAM_WRITE   0xA0
#define REQ_FW_ID       0xB0
#define REQ_SPI_WRITE   0xC2
#define REQ_SPI_READ    0xC3
#define REQ_SPI_ERASE   0xC4

#define SPI_PAGE_SIZE   256u
#define SPI_SECTOR_SIZE 65536u
#define MAX_XFER_SIZE   2048u
#define DEFAULT_FLASH_SIZE 0x400000u /* 4 MB (Macronix MX25L3206E, 32 Mbit) */
#define FW_REGION_LIMIT 0x30000u     /* 192 KB: 0x00000 bootstrap + 0x10000 app */
#define USB_TIMEOUT_MS  5000

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t *read_file_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open '%s': %s\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) {
        fprintf(stderr, "error: '%s' is empty or unreadable\n", path);
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "error: short read on '%s'\n", path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static int validate_fx3_img(const uint8_t *img, size_t len, uint32_t *out_entry) {
    if (len < 16) {
        fprintf(stderr, "error: image too small (%zu bytes)\n", len);
        return -1;
    }
    if (img[0] != 'C' || img[1] != 'Y' || img[3] != 0xB0) {
        fprintf(stderr, "error: bad FX3 image header: %02x %02x %02x %02x (expected 43 59 xx b0)\n",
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
            fprintf(stderr, "error: truncated section at 0x%08x (%zu bytes)\n", daddr, nbytes);
            return -1;
        }
        for (uint32_t i = 0; i < dlen; i++) {
            sum += rd_le32(img + pos + (size_t)i * 4u);
        }
        pos += nbytes;
    }
    fprintf(stderr, "error: missing terminating section in FX3 image\n");
    return -1;
}

enum jump_result { JUMP_ACKED, JUMP_REFUSED, JUMP_UNCERTAIN };

/* Outcome of the zero-length 0xA0 jump request. The OpenLMC1 RAM loader ACKs a valid jump
 * before disconnecting, so a STALL means it refused the entry. The ROM loader may disconnect
 * before the status stage, so PIPE / NO_DEVICE are normal there. */
static enum jump_result classify_jump(int r, int via_loader) {
    if (r >= 0) return JUMP_ACKED;
    if (via_loader) return (r == LIBUSB_ERROR_PIPE) ? JUMP_REFUSED : JUMP_UNCERTAIN;
    return (r == LIBUSB_ERROR_PIPE || r == LIBUSB_ERROR_NO_DEVICE) ? JUMP_ACKED : JUMP_UNCERTAIN;
}

/* Stage-1 (CyUVCBootstrap) section rule, as tools/fx3img.py stage1: 0 < bytes <= 1 MB and not
 * overlapping its own region 0x40078000-0x4007ffff. A rejected slot image would make stage-1
 * fall back to the other slot. */
static int stage1_section_ok(uint32_t addr, uint32_t nbytes) {
    if (nbytes == 0 || nbytes > 0x100000u) return 0;
    return !((uint64_t)addr + nbytes > 0x40077FFFu && addr <= 0x4007FFFFu);
}

enum img_target { TARGET_LAUNCH_WINDOW, TARGET_LOADER_RANGES, TARGET_SLOT };

/* Every section (and the entry) must lie inside the target's allowed RAM, checked before any
 * device is opened. Assumes validate_fx3_img() already succeeded. */
static int check_img_ranges(const uint8_t *img, size_t len, uint32_t entry, enum img_target t) {
    const char *allowed = (t == TARGET_LAUNCH_WINDOW)
        ? "launch window [0x40068000, 0x40070000)"
        : (t == TARGET_SLOT) ? "stage-1 rules (<= 1 MB, clear of 0x40078000-0x4007ffff)"
        : "loader ranges [0x00000100, 0x00004000) / [0x40003000, 0x40068000)";
    int bad = 0;
    size_t pos = 4;
    while (pos + 8 <= len) {
        uint32_t dlen = rd_le32(img + pos);
        uint32_t daddr = rd_le32(img + pos + 4);
        pos += 8;
        if (dlen == 0) break;
        uint32_t nbytes = dlen * 4u;
        int ok = (t == TARGET_LAUNCH_WINDOW) ? launcher_range_ok(daddr, nbytes)
               : (t == TARGET_SLOT) ? stage1_section_ok(daddr, nbytes)
               : loader_range_ok(daddr, nbytes);
        if (!ok) {
            fprintf(stderr, "error: section 0x%08x (%u B) is outside the %s\n", daddr, nbytes, allowed);
            bad = 1;
        }
        pos += nbytes;
    }
    int entry_ok = (t == TARGET_LAUNCH_WINDOW) ? launcher_entry_ok(entry)
                 : (t == TARGET_SLOT) ? stage1_section_ok(entry, 4)
                 : loader_range_ok(entry, 4);
    if (!entry_ok) {
        fprintf(stderr, "error: entry 0x%08x is outside the %s\n", entry, allowed);
        bad = 1;
    }
    return bad ? -1 : 0;
}

/* Upload every section with `req` (0xA0 loader / 0xE0 launcher). Returns 0 only if every chunk
 * was accepted in full; the caller sends the jump only then. */
static int upload_sections(libusb_device_handle *h, uint8_t req, const uint8_t *img, size_t len) {
    size_t pos = 4;
    while (pos + 8 <= len) {
        uint32_t dlen = rd_le32(img + pos);
        uint32_t daddr = rd_le32(img + pos + 4);
        pos += 8;
        if (dlen == 0) break;

        size_t rem = (size_t)dlen * 4u;
        const uint8_t *src = img + pos;
        uint32_t cur = daddr;
        printf("  loading 0x%08x (%zu B)...\n", daddr, rem);
        while (rem > 0) {
            uint16_t chunk = (rem > MAX_XFER_SIZE) ? MAX_XFER_SIZE : (uint16_t)rem;
            int r = libusb_control_transfer(
                h, 0x40, req,
                (uint16_t)(cur & 0xFFFFu), (uint16_t)(cur >> 16),
                (unsigned char *)src, chunk, USB_TIMEOUT_MS);
            if (r != chunk) {
                fprintf(stderr, "error: RAM write (0x%02x) failed at 0x%08x: %s\n", req,
                        cur, r < 0 ? libusb_error_name(r) : "short transfer");
                if (r == LIBUSB_ERROR_PIPE && req == REQ_APP_RAM_WRITE)
                    fprintf(stderr, "       (request stalled: firmware without launcher support?)\n");
                fprintf(stderr, "       no jump sent; replug the device to return to stock.\n");
                return -1;
            }
            src += chunk;
            cur += chunk;
            rem -= chunk;
        }
        pos += (size_t)dlen * 4u;
    }
    return 0;
}

static int wait_for_device(libusb_context *ctx, uint16_t vid, uint16_t pid, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 100) {
        libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, vid, pid);
        if (h) {
            libusb_close(h);
            return 0;
        }
        usleep(100000);
    }
    return -1;
}

static int app_reg_read(libusb_device_handle *h, uint8_t addr) {
    uint8_t b[4] = {addr, 0, 0, 0};
    int r = libusb_control_transfer(h, 0x21, UVC_SET_CUR, 0x08 << 8, UNIT_PU << 8, b, 4, USB_TIMEOUT_MS);
    if (r < 0) return r;
    memset(b, 0, sizeof(b));
    r = libusb_control_transfer(h, 0xa1, UVC_GET_CUR, 0x07 << 8, UNIT_PU << 8, b, 4, USB_TIMEOUT_MS);
    if (r < 0) return r;
    return b[0];
}

static int cmd_launch(libusb_context *ctx, const char *img_path) {
    size_t len = 0;
    uint8_t *img = read_file_all(img_path, &len);
    if (!img) return 1;
    uint32_t entry = 0;
    if (validate_fx3_img(img, len, &entry) != 0 ||
        check_img_ranges(img, len, entry, TARGET_LAUNCH_WINDOW) != 0) {
        free(img);
        return 1;
    }
    printf("Validated loader image '%s' (%zu B, entry=0x%08x)\n", img_path, len, entry);

    libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, VID_LEAP, PID_LMC1);
    if (!h) {
        fprintf(stderr, "error: LMC1 (%04x:%04x) not found (or permission denied)\n", VID_LEAP, PID_LMC1);
        free(img);
        return 1;
    }
    libusb_set_auto_detach_kernel_driver(h, 1);
    int r = libusb_claim_interface(h, 0);
    if (r != 0) {
        fprintf(stderr, "error: claim interface 0 failed: %s (is leapd/uvcvideo busy?)\n",
                libusb_error_name(r));
        libusb_close(h);
        free(img);
        return 1;
    }
    int v0 = app_reg_read(h, 0x62), v1 = app_reg_read(h, 0x63);
    if (!launcher_has_launch(v0, v1)) {
        fprintf(stderr, "error: device is not running OpenLMC1 launcher (version reg %02x %02x, want %02x 02+);\n"
                        "       nothing written. Flip to the custom slot first (uvcflash flip).\n",
                v0 < 0 ? 0 : v0, v1 < 0 ? 0 : v1, LAUNCHER_VERSION_HI);
        libusb_release_interface(h, 0);
        libusb_close(h);
        free(img);
        return 1;
    }

    if (upload_sections(h, REQ_APP_RAM_WRITE, img, len) != 0) {
        libusb_release_interface(h, 0);
        libusb_close(h);
        free(img);
        return 1;
    }
    printf("  handing over to loader at 0x%08x...\n", entry);
    r = libusb_control_transfer(h, 0x40, REQ_APP_JUMP, (uint16_t)(entry & 0xFFFFu),
                                (uint16_t)(entry >> 16), NULL, 0, USB_TIMEOUT_MS);
    if (r < 0 && r != LIBUSB_ERROR_NO_DEVICE && r != LIBUSB_ERROR_IO) {
        fprintf(stderr, "error: jump request (0xE1) failed: %s\n", libusb_error_name(r));
        libusb_release_interface(h, 0);
        libusb_close(h);
        free(img);
        return 1;
    }
    libusb_release_interface(h, 0);
    libusb_close(h);
    free(img);

    if (wait_for_device(ctx, VID_LEAP, PID_RAM_LOADER, 5000) != 0) {
        fprintf(stderr, "error: RAM loader (%04x:%04x) did not enumerate within 5 s;\n"
                        "       replug the device to return to stock.\n", VID_LEAP, PID_RAM_LOADER);
        return 1;
    }
    printf("loader up (%04x:%04x)\n", VID_LEAP, PID_RAM_LOADER);
    return 0;
}

static int cmd_info(libusb_context *ctx) {
    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    if (n < 0) {
        fprintf(stderr, "error: libusb_get_device_list: %s\n", libusb_error_name((int)n));
        return 1;
    }
    int found = 0;
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
        const char *role = NULL;
        if (dd.idVendor == VID_CYPRESS && dd.idProduct == PID_FX3_BOOT)
            role = "FX3 ROM BootLoader (RAM download ready)";
        else if (dd.idVendor == VID_CYPRESS && dd.idProduct == PID_FX3_PROG)
            role = "FX3 CyBootProgrammer (SPI read/write ready)";
        else if (dd.idVendor == VID_LEAP && dd.idProduct == PID_LMC1)
            role = "Leap Motion Controller (normal UVC firmware)";
        if (!role) continue;

        found++;
        printf("bus %03u dev %03u: %04x:%04x  %s\n",
               libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]),
               dd.idVendor, dd.idProduct, role);

        if (dd.idVendor == VID_CYPRESS && dd.idProduct == PID_FX3_PROG) {
            libusb_device_handle *h = NULL;
            int r = libusb_open(list[i], &h);
            if (r == 0) {
                uint8_t id[8] = {0};
                int got = libusb_control_transfer(h, 0xC0, REQ_FW_ID, 0, 0, id, sizeof(id), USB_TIMEOUT_MS);
                if (got > 0) {
                    printf("  CyBootProgrammer FW ID (%d B):", got);
                    for (int k = 0; k < got; k++) printf(" %02x", id[k]);
                    printf("  (\"");
                    for (int k = 0; k < got; k++)
                        putchar((id[k] >= 0x20 && id[k] < 0x7f) ? id[k] : '.');
                    printf("\")\n");
                }
                libusb_close(h);
            } else {
                printf("  (could not open: %s)\n", libusb_error_name(r));
            }
        }
    }
    libusb_free_device_list(list, 1);
    if (!found) {
        printf("No FX3 bootloader (04b4:00f3), BootProgrammer (04b4:4720), or LMC1 (f182:0003) found.\n");
    }
    return 0;
}

static int cmd_ram(libusb_context *ctx, const char *img_path, int via_loader) {
    size_t len = 0;
    uint8_t *img = read_file_all(img_path, &len);
    if (!img) return 1;

    uint32_t entry = 0;
    if (validate_fx3_img(img, len, &entry) != 0) {
        free(img);
        return 1;
    }
    if (via_loader && check_img_ranges(img, len, entry, TARGET_LOADER_RANGES) != 0) {
        free(img);
        return 1;
    }
    printf("Validated FX3 image '%s' (%zu B, entry=0x%08x)\n", img_path, len, entry);

    uint16_t vid = via_loader ? VID_LEAP : VID_CYPRESS;
    uint16_t pid = via_loader ? PID_RAM_LOADER : PID_FX3_BOOT;
    libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, vid, pid);
    if (!h) {
        fprintf(stderr, "error: %s (%04x:%04x) not found (or permission denied)\n",
                via_loader ? "OpenLMC1 RAM loader" : "FX3 ROM BootLoader", vid, pid);
        free(img);
        return 1;
    }

    if (upload_sections(h, REQ_RAM_WRITE, img, len) != 0) {
        libusb_close(h);
        free(img);
        return 1;
    }

    printf("  jumping to entry 0x%08x...\n", entry);
    int r = libusb_control_transfer(
        h, 0x40, REQ_RAM_WRITE,
        (uint16_t)(entry & 0xFFFFu), (uint16_t)(entry >> 16),
        NULL, 0, USB_TIMEOUT_MS);
    enum jump_result jr = classify_jump(r, via_loader);
    libusb_close(h);
    free(img);
    if (jr == JUMP_REFUSED) {
        fprintf(stderr, "error: RAM loader refused the jump to 0x%08x (request stalled)\n", entry);
        return 1;
    }
    if (jr == JUMP_UNCERTAIN)
        fprintf(stderr, "warning: entry jump returned %s (may still have succeeded)\n",
                libusb_error_name(r));
    if (via_loader) {
        /* Success means the loaded app enumerates (custom firmware keeps f182:0003). */
        if (wait_for_device(ctx, VID_LEAP, PID_LMC1, 5000) != 0) {
            fprintf(stderr, "error: loaded image did not enumerate as %04x:%04x within 5 s;\n"
                            "       replug the device to return to stock.\n", VID_LEAP, PID_LMC1);
            return 1;
        }
        printf("RAM download complete; %04x:%04x is up.\n", VID_LEAP, PID_LMC1);
        return 0;
    }
    printf("RAM download complete. Wait ~1s for re-enumeration.\n");
    return 0;
}

static int spi_read_region(libusb_device_handle *h, uint32_t offset, uint8_t *buf, uint32_t len) {
    if (offset % SPI_PAGE_SIZE != 0) {
        fprintf(stderr, "error: SPI read offset 0x%x must be %u-byte aligned\n", offset, SPI_PAGE_SIZE);
        return -1;
    }
    uint32_t done = 0;
    while (done < len) {
        uint32_t rem = len - done;
        uint16_t chunk = (rem > MAX_XFER_SIZE) ? MAX_XFER_SIZE : (uint16_t)rem;
        uint16_t page = (uint16_t)((offset + done) / SPI_PAGE_SIZE);
        int r = libusb_control_transfer(
            h, 0xC0, REQ_SPI_READ, 0, page, buf + done, chunk, USB_TIMEOUT_MS);
        if (r != chunk) {
            fprintf(stderr, "\nerror: SPI read failed at 0x%06x: %s\n",
                    offset + done, r < 0 ? libusb_error_name(r) : "short transfer");
            return -1;
        }
        done += chunk;
        if ((done & 0xFFFFu) == 0 || done == len) {
            fprintf(stderr, "\r  read %u / %u bytes (0x%06x)", done, len, offset + done);
            fflush(stderr);
        }
    }
    fprintf(stderr, "\n");
    return 0;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Fast verified update of the INACTIVE slot through the custom firmware (99 03+), requests
 * 0xE4-0xE8 (firmware/common/launcher_proto.h, rules in flash_policy.h). The flag byte is
 * committed only after a full readback matches, so a failed run leaves 0xFF there and stage-1
 * keeps booting the current slot. */
static int cmd_slot_flash(libusb_context *ctx, const char *img_path, int confirm, int reset,
                          int allow_slot1, int dry_run) {
    size_t len = 0;
    uint32_t entry = 0;
    int rc = 1;
    uint8_t *img = read_file_all(img_path, &len);
    if (!img) return 1;
    if (validate_fx3_img(img, len, &entry) != 0 || check_img_ranges(img, len, entry, TARGET_SLOT) != 0)
        goto out;
    if (len > FLASH_SLOT_SIZE) {
        fprintf(stderr, "error: image is %zu B, larger than a slot (%u B)\n", len, FLASH_SLOT_SIZE);
        goto out;
    }
    if (!confirm && !dry_run) {
        fprintf(stderr, "error: refusing to write flash without --yes-write-flash\n");
        goto out;
    }

    size_t padded = (len + FLASH_PAGE - 1) / FLASH_PAGE * FLASH_PAGE;
    uint8_t *buf = malloc(padded), *rb = malloc(padded);
    if (!buf || !rb) { free(buf); free(rb); fprintf(stderr, "error: out of memory\n"); goto out; }
    memset(buf, 0xFF, padded);
    memcpy(buf, img, len);
    buf[0] = 0xFF; /* the device programs the flag byte only on COMMIT */

    int r;
    libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, VID_LEAP, PID_LMC1);
    if (!h) { fprintf(stderr, "error: f182:0003 not found\n"); goto out_buf; }
    /* The register reads are UVC class requests to interface 0: usbfs only passes them while we
     * hold it, and holding it keeps uvcvideo/leapd from starting a stream mid-flash. */
    libusb_set_auto_detach_kernel_driver(h, 1);
    r = libusb_claim_interface(h, 0);
    if (r != 0) {
        fprintf(stderr, "error: claim interface 0 failed: %s (is leapd busy?)\n", libusb_error_name(r));
        libusb_close(h);
        h = NULL;
        goto out_buf;
    }
    int vhi = app_reg_read(h, 0x62), vlo = app_reg_read(h, 0x63), boot = app_reg_read(h, 0x60);
    if (!launcher_has_slot_flash(vhi, vlo)) {
        fprintf(stderr, "error: device firmware %02x %02x has no fast slot flash (needs 99 03+)\n",
                vhi & 0xFF, vlo & 0xFF);
        goto out_dev;
    }
    uint8_t target = (boot >= 0) ? flash_target_slot((uint8_t)boot) : 0;
    if (!target) {
        fprintf(stderr, "error: unknown boot slot 0x%02x\n", boot & 0xFF);
        goto out_dev;
    }
    if (!slot_flash_target_ok(target, allow_slot1)) {
        fprintf(stderr, "error: the inactive slot is Slot 1 (0x080000), the resident fallback. Writing it\n"
                        "       needs --slot1, and only with an image that has already booted from Slot 0.\n");
        goto out_dev;
    }
    printf("%s Slot %d (0x%06x, inactive); booted from Slot %d\n", dry_run ? "would write" : "writing",
           target == 1 ? 0 : 1, (unsigned)target << 16, target == 1 ? 1 : 0);
    if (dry_run) {
        printf("dry run: device %02x %02x, %zu B image (%zu B padded); nothing written\n",
               vhi & 0xFF, vlo & 0xFF, len, padded);
        rc = 0;
        goto out_dev;
    }

    double t0 = now_s();
    r = libusb_control_transfer(h, 0x40, VREQ_FLASH_ERASE, 0, 0, NULL, 0, 20000);
    if (r < 0) { fprintf(stderr, "error: erase: %s\n", libusb_error_name(r)); goto out_dev; }
    double t1 = now_s();
    for (size_t off = 0; off < padded; off += FLASH_XFER_MAX) {
        uint16_t n = (uint16_t)((padded - off > FLASH_XFER_MAX) ? FLASH_XFER_MAX : padded - off);
        r = libusb_control_transfer(h, 0x40, VREQ_FLASH_WRITE, (uint16_t)(off & 0xFFFF),
                                    (uint16_t)(off >> 16), buf + off, n, 2000);
        if (r != n) {
            fprintf(stderr, "error: write at slot offset 0x%zx: %s\n", off,
                    r < 0 ? libusb_error_name(r) : "short");
            goto out_dev;
        }
    }
    double t2 = now_s();
    for (size_t off = 0; off < padded; off += FLASH_XFER_MAX) {
        uint16_t n = (uint16_t)((padded - off > FLASH_XFER_MAX) ? FLASH_XFER_MAX : padded - off);
        r = libusb_control_transfer(h, 0xC0, VREQ_FLASH_READ, (uint16_t)(off & 0xFFFF),
                                    (uint16_t)(off >> 16), rb + off, n, 2000);
        if (r != n) {
            fprintf(stderr, "error: readback at slot offset 0x%zx: %s\n", off,
                    r < 0 ? libusb_error_name(r) : "short");
            goto out_dev;
        }
    }
    for (size_t i = 0; i < padded; i++) {
        if (rb[i] != buf[i]) {
            fprintf(stderr, "error: verify mismatch at slot offset 0x%zx (wrote %02x, read %02x); "
                    "not committed, the slot stays unbootable\n", i, buf[i], rb[i]);
            goto out_dev;
        }
    }
    double t3 = now_s();
    uint8_t flag = 0;
    r = libusb_control_transfer(h, 0x40, VREQ_FLASH_COMMIT, 0, 0, NULL, 0, 2000);
    if (r < 0) { fprintf(stderr, "error: commit: %s\n", libusb_error_name(r)); goto out_dev; }
    r = libusb_control_transfer(h, 0xC0, VREQ_FLASH_READ, 0, 0, &flag, 1, 2000);
    if (r != 1 || flag != 'C') {
        fprintf(stderr, "error: flag byte after commit reads 0x%02x (expected 'C')\n", flag);
        goto out_dev;
    }
    printf("OK %zu B: erase %.1f s, write %.1f s, verify %.1f s, total %.1f s\n", len,
           t1 - t0, t2 - t1, t3 - t2, now_s() - t0);
    rc = 0;
    if (reset) {
        r = libusb_control_transfer(h, 0x40, VREQ_DEV_RESET, 0, 0, NULL, 0, 2000);
        libusb_release_interface(h, 0);
        libusb_close(h);
        h = NULL;
        if (r < 0 && r != LIBUSB_ERROR_NO_DEVICE && r != LIBUSB_ERROR_PIPE && r != LIBUSB_ERROR_IO)
            fprintf(stderr, "warning: reset request: %s\n", libusb_error_name(r));
        usleep(1000000);
        if (wait_for_device(ctx, VID_LEAP, PID_LMC1, 10000) != 0) {
            fprintf(stderr, "error: f182:0003 did not come back within 10 s\n");
            rc = 1;
            goto out_buf;
        }
        h = libusb_open_device_with_vid_pid(ctx, VID_LEAP, PID_LMC1);
        if (h && (libusb_set_auto_detach_kernel_driver(h, 1), libusb_claim_interface(h, 0)) == 0) {
            int b = app_reg_read(h, 0x60), hi = app_reg_read(h, 0x62), lo = app_reg_read(h, 0x63);
            printf("rebooted: active slot 0x%02x, version %02x %02x\n", b & 0xFF, hi & 0xFF, lo & 0xFF);
        }
    }
out_dev:
    if (h) {
        libusb_release_interface(h, 0);
        libusb_close(h);
    }
out_buf:
    free(buf);
    free(rb);
out:
    free(img);
    return rc;
}

static int cmd_dump(libusb_context *ctx, const char *out_path, uint32_t offset, uint32_t len) {
    if (offset % SPI_PAGE_SIZE != 0 || len == 0) {
        fprintf(stderr, "error: offset must be %u-byte aligned and length > 0\n", SPI_PAGE_SIZE);
        return 1;
    }
    libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, VID_CYPRESS, PID_FX3_PROG);
    if (!h) {
        fprintf(stderr, "error: CyBootProgrammer (%04x:%04x) not found. Load CyBootProgrammer.img with 'ram' first.\n",
                VID_CYPRESS, PID_FX3_PROG);
        return 1;
    }

    uint8_t *buf = malloc(len);
    if (!buf) { libusb_close(h); return 1; }

    printf("Dumping SPI flash 0x%06x..0x%06x (%u B) to '%s'...\n",
           offset, offset + len, len, out_path);
    int rc = spi_read_region(h, offset, buf, len);
    libusb_close(h);
    if (rc != 0) {
        free(buf);
        return 1;
    }

    FILE *f = fopen(out_path, "wb");
    if (!f || fwrite(buf, 1, len, f) != len) {
        fprintf(stderr, "error: failed writing '%s': %s\n", out_path, strerror(errno));
        if (f) fclose(f);
        free(buf);
        return 1;
    }
    fclose(f);
    free(buf);
    printf("Saved %u bytes to '%s'.\n", len, out_path);
    return 0;
}

static int spi_erase_sector(libusb_device_handle *h, uint16_t sector) {
    int r = libusb_control_transfer(h, 0x40, REQ_SPI_ERASE, 1, sector, NULL, 0, USB_TIMEOUT_MS);
    if (r < 0) {
        fprintf(stderr, "error: SPI erase command failed for sector %u: %s\n",
                sector, libusb_error_name(r));
        return -1;
    }
    for (int attempt = 0; attempt < 500; attempt++) {
        uint8_t status = 1;
        r = libusb_control_transfer(h, 0xC0, REQ_SPI_ERASE, 0, sector, &status, 1, USB_TIMEOUT_MS);
        if (r != 1) {
            fprintf(stderr, "error: SPI erase status poll failed for sector %u: %s\n",
                    sector, r < 0 ? libusb_error_name(r) : "short transfer");
            return -1;
        }
        if (status == 0) return 0;
        usleep(10000); /* 10 ms */
    }
    fprintf(stderr, "error: SPI erase timed out on sector %u\n", sector);
    return -1;
}

static int cmd_flash(libusb_context *ctx, const char *in_path, uint32_t offset,
                     int confirm_write, int allow_full_chip) {
    if (!confirm_write) {
        fprintf(stderr, "REFUSED: pass --yes-write-flash to actually erase and write SPI flash.\n");
        return 1;
    }
    if (offset % SPI_SECTOR_SIZE != 0) {
        fprintf(stderr, "error: flash offset 0x%x must be 64 KB (0x10000) sector-aligned\n", offset);
        return 1;
    }

    size_t raw_len = 0;
    uint8_t *raw = read_file_all(in_path, &raw_len);
    if (!raw) return 1;

    uint32_t padded_len = (uint32_t)((raw_len + SPI_PAGE_SIZE - 1u) & ~(SPI_PAGE_SIZE - 1u));
    if (offset + padded_len > FW_REGION_LIMIT && !allow_full_chip) {
        fprintf(stderr,
                "REFUSED: write range 0x%06x..0x%06x exceeds 0x%06x (192 KB firmware area)\n"
                "and could overwrite per-unit factory calibration.\n"
                "Pass --allow-full-chip ONLY if you are restoring a verified full-chip backup.\n",
                offset, offset + padded_len, FW_REGION_LIMIT);
        free(raw);
        return 1;
    }

    uint8_t *buf = malloc(padded_len);
    uint8_t *verify = malloc(padded_len);
    if (!buf || !verify) {
        free(raw); free(buf); free(verify);
        return 1;
    }
    memset(buf, 0xFF, padded_len);
    memcpy(buf, raw, raw_len);
    free(raw);

    libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, VID_CYPRESS, PID_FX3_PROG);
    if (!h) {
        fprintf(stderr, "error: CyBootProgrammer (%04x:%04x) not found. Load CyBootProgrammer.img with 'ram' first.\n",
                VID_CYPRESS, PID_FX3_PROG);
        free(buf); free(verify);
        return 1;
    }

    uint32_t first_sec = offset / SPI_SECTOR_SIZE;
    uint32_t num_sec = (padded_len + SPI_SECTOR_SIZE - 1u) / SPI_SECTOR_SIZE;
    printf("Erasing %u sector(s) (0x%06x..0x%06x)...\n",
           num_sec, first_sec * SPI_SECTOR_SIZE, (first_sec + num_sec) * SPI_SECTOR_SIZE);
    for (uint32_t s = 0; s < num_sec; s++) {
        printf("  erasing sector %u (0x%06x)...\n", first_sec + s, (first_sec + s) * SPI_SECTOR_SIZE);
        if (spi_erase_sector(h, (uint16_t)(first_sec + s)) != 0) {
            libusb_close(h); free(buf); free(verify);
            return 1;
        }
    }

    printf("Writing %u bytes to 0x%06x...\n", padded_len, offset);
    uint32_t done = 0;
    while (done < padded_len) {
        uint32_t rem = padded_len - done;
        uint16_t chunk = (rem > MAX_XFER_SIZE) ? MAX_XFER_SIZE : (uint16_t)rem;
        uint16_t page = (uint16_t)((offset + done) / SPI_PAGE_SIZE);
        int r = libusb_control_transfer(
            h, 0x40, REQ_SPI_WRITE, 0, page, buf + done, chunk, USB_TIMEOUT_MS);
        if (r != chunk) {
            fprintf(stderr, "\nerror: SPI write failed at 0x%06x: %s\n",
                    offset + done, r < 0 ? libusb_error_name(r) : "short transfer");
            libusb_close(h); free(buf); free(verify);
            return 1;
        }
        done += chunk;
        if ((done & 0xFFFFu) == 0 || done == padded_len) {
            fprintf(stderr, "\r  wrote %u / %u bytes (0x%06x)", done, padded_len, offset + done);
            fflush(stderr);
        }
    }
    fprintf(stderr, "\n");

    printf("Verifying %u bytes...\n", padded_len);
    if (spi_read_region(h, offset, verify, padded_len) != 0) {
        libusb_close(h); free(buf); free(verify);
        return 1;
    }
    libusb_close(h);

    for (uint32_t i = 0; i < padded_len; i++) {
        if (buf[i] != verify[i]) {
            fprintf(stderr, "VERIFY FAILED at 0x%06x: wrote 0x%02x, read back 0x%02x\n",
                    offset + i, buf[i], verify[i]);
            free(buf); free(verify);
            return 1;
        }
    }
    printf("Verify OK (%u bytes match).\n", padded_len);
    free(buf);
    free(verify);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage:\n"
        "  %s info\n"
        "  %s ram <image.img>                 # via FX3 ROM BootLoader (04b4:00f3)\n"
        "  %s ram --loader <image.img>        # via OpenLMC1 RAM loader (f182:0b00)\n"
        "  %s launch <loader.img>             # custom app (f182:0003) -> RAM loader\n"
        "  %s dump <out.bin> [offset=0] [length=0x400000]\n"
        "  %s flash <in.bin> [offset=0] --yes-write-flash [--allow-full-chip]\n"
        "  %s slot-flash <image.img> --yes-write-flash [--no-reset] [--slot1]   # custom fw 99 03+: inactive slot\n"
        "  %s slot-flash <image.img> --dry-run       # all device checks, nothing written\n"
        "\n"
        "Typical USB recovery / backup workflow:\n"
        "  1. Put FX3 into ROM BootLoader (04b4:00f3).\n"
        "  2. %s ram CyBootProgrammer.img      # loads flasher into RAM -> 04b4:4720\n"
        "  3. %s dump flash_backup_1.bin       # read-only 4 MB backup (run twice & sha256sum!)\n"
        "  4. %s flash CyUVCBootstrap.img 0 --yes-write-flash  # restores stock 1.7.0 (192 KB)\n"
        "\n"
        "RAM-only test cycle (custom launcher app in the active slot, nothing written to flash):\n"
        "  %s launch firmware/loader/build/loader.img\n"
        "  %s ram --loader firmware/custom/build/lmc1_fw.img\n"
        "  replug -> stock firmware\n",
        prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage(argv[0]);
        return argc < 2 ? 1 : 0;
    }

    libusb_context *ctx = NULL;
    int r = libusb_init(&ctx);
    if (r != 0) {
        fprintf(stderr, "error: libusb_init: %s\n", libusb_error_name(r));
        return 1;
    }

    int rc = 1;
    if (strcmp(argv[1], "info") == 0) {
        rc = cmd_info(ctx);
    } else if (strcmp(argv[1], "ram") == 0 && argc == 3) {
        rc = cmd_ram(ctx, argv[2], 0);
    } else if (strcmp(argv[1], "ram") == 0 && argc == 4 && strcmp(argv[2], "--loader") == 0) {
        rc = cmd_ram(ctx, argv[3], 1);
    } else if (strcmp(argv[1], "launch") == 0 && argc == 3) {
        rc = cmd_launch(ctx, argv[2]);
    } else if (strcmp(argv[1], "dump") == 0 && argc >= 3 && argc <= 5) {
        uint32_t offset = (argc >= 4) ? (uint32_t)strtoul(argv[3], NULL, 0) : 0;
        uint32_t len = (argc >= 5) ? (uint32_t)strtoul(argv[4], NULL, 0) : DEFAULT_FLASH_SIZE;
        rc = cmd_dump(ctx, argv[2], offset, len);
    } else if (strcmp(argv[1], "slot-flash") == 0 && argc >= 3) {
        int confirm = 0, reset = 1, bad = 0, slot1 = 0, dry = 0;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--yes-write-flash") == 0) confirm = 1;
            else if (strcmp(argv[i], "--no-reset") == 0) reset = 0;
            else if (strcmp(argv[i], "--slot1") == 0) slot1 = 1;
            else if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
            else bad = 1;
        }
        if (bad) { usage(argv[0]); rc = 1; }
        else rc = cmd_slot_flash(ctx, argv[2], confirm, reset, slot1, dry);
    } else if (strcmp(argv[1], "flash") == 0 && argc >= 3) {
        const char *in_path = argv[2];
        uint32_t offset = 0;
        int confirm = 0, full_chip = 0;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--yes-write-flash") == 0) confirm = 1;
            else if (strcmp(argv[i], "--allow-full-chip") == 0) full_chip = 1;
            else offset = (uint32_t)strtoul(argv[i], NULL, 0);
        }
        rc = cmd_flash(ctx, in_path, offset, confirm, full_chip);
    } else {
        usage(argv[0]);
        rc = 1;
    }

    libusb_exit(ctx);
    return rc;
}
