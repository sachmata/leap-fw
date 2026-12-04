// leapcam: open-source userspace driver for the original Leap Motion Controller
// (USB f182:0003, firmware 1.7.0). No Ultraleap code.
//
// Protocol (from usbmon captures of leapd 6.2.0, see ../captures):
//   - Plain UVC 1.0 over a bulk endpoint (0x83), interface 0 = control,
//     interface 1 = streaming. GET_DEF(PROBE) is unsupported, so GET_MAX(PROBE)
//     serves as the template.
//   - Frame indices: 1=640x480 2=640x240 3=640x120 4=752x480 5=752x240 6=752x120.
//     Frames are YUYV-sized; byte 2n is the left camera, 2n+1 the right.
//   - Repurposed controls: CT zoom (unit 2, sel 0x0b) = exposure in us,
//     PU gain (unit 5, sel 0x04) = analog gain 16..63,
//     PU contrast (unit 5, sel 0x03) = (selector | value << 6) for
//       0 HDR, 1 180deg rotate, 2/3/4 left/centre/right LED.
//
// Usage: leapcam [-f frame_index] [-i interval_100ns] [-e exposure_us]
//                [-g gain] [-t seconds (0=forever)] [-o out_prefix] [-L 0|1]
//                [-s (stream side-by-side gray8 to stdout)] [-C (dump calib JSON)]
//                [-c (live control: read newline-terminated commands on stdin while
//                     streaming: "e <us>" exposure, "g <16..63>" gain, "L <0|1>" LEDs;
//                     each is acked on stderr as "ctl: <c> <value>", bad lines as
//                     "ctl: ignored '<line>'", a failed USB write as
//                     "ctl: failed <c> <value>: <error>"; "s" prints the live counters
//                     as "stats: good <N> bad <M> payload errors <K>"; stdin EOF stops
//                     cleanly, and stdin already closed before VS_COMMIT exits without
//                     streaming ("ctl: stdin closed before streaming"))]

#include <errno.h>
#include <libusb.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VID 0xf182
#define PID 0x0003
#define EP_VIDEO 0x83
#define XFER_SIZE 16384
#define NXFERS 16

#define UVC_SET_CUR 0x01
#define UVC_GET_CUR 0x81
#define UVC_GET_MAX 0x83
#define VS_PROBE 0x01
#define VS_COMMIT 0x02
#define UNIT_CT 2
#define UNIT_PU 5

static const struct { int w, h; } FRAMES[] = {
    {0, 0}, {640, 480}, {640, 240}, {640, 120}, {752, 480}, {752, 240}, {752, 120}};

static libusb_device_handle *dev;
static volatile int running = 1;

static uint8_t *frame;           // assembly buffer
static uint8_t *sbs_buf;         // side-by-side stereo output buffer (for -s)
static size_t frame_len, frame_size;
static int last_fid = -1;
static long frames_ok, frames_bad, payload_errs;
static int save_next;             // save the frame after this many good ones
static int stream_stdout;         // -s: write side-by-side (2*W x H) gray8 to stdout
static const char *out_prefix = "leapcam";

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int uvc_ctrl(uint8_t req, uint8_t sel, uint8_t unit, uint8_t intf, uint8_t *buf, uint16_t len) {
    uint8_t bm = (req & 0x80) ? 0xa1 : 0x21;
    return libusb_control_transfer(dev, bm, req, sel << 8, (unit << 8) | intf, buf, len, 1000);
}

static int set_u32(uint8_t sel, uint8_t unit, uint32_t v) {
    uint8_t b[4] = {v, v >> 8, v >> 16, v >> 24};
    return uvc_ctrl(UVC_SET_CUR, sel, unit, 0, b, 4);
}

static int get_u32(uint8_t sel, uint8_t unit, uint32_t *out) {
    uint8_t b[4] = {0};
    int r = uvc_ctrl(UVC_GET_CUR, sel, unit, 0, b, 4);
    if (r < 0) return r;
    *out = b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24);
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

// Minimal self-contained SHA-1 (RFC 3174) for the LMC1 register handshake.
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
                for (int j = 0; j < 8; j++) blk[63 - j] = bits >> (8 * j);
                done = 1;
            }
            i = len;
        }
        uint32_t w[80];
        for (int t = 0; t < 16; t++)
            w[t] = ((uint32_t)blk[4*t] << 24) | (blk[4*t+1] << 16) | (blk[4*t+2] << 8) | blk[4*t+3];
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
        out[4*t] = h[t] >> 24; out[4*t+1] = h[t] >> 16;
        out[4*t+2] = h[t] >> 8; out[4*t+3] = h[t];
    }
}

// LMC1 register handshake (works on any LMC1 unit):
//   msg = serial[0..13] (zero-padded) || "ps" || challenge[0..3]
//   H = SHA1(msg); write challenge -> 0x10..0x13, (H[0..3] ^ 0x08423430) -> 0x2c..0x2f,
//   verify device response 0x14..0x1f == H[0..11], write H[12..19] -> 0x20..0x27.
static int authenticate_device(void) {
    int r62 = reg_read(0x62), r63 = reg_read(0x63);
    uint8_t msg[20] = {0};
    char serial[15] = {0};
    for (int i = 0; i < 14; i++) {
        int c = reg_read(i);
        if (c < 0) return -1;
        serial[i] = (char)c;
        if (c == 0) break;
        msg[i] = (uint8_t)c;
    }
    msg[14] = 'p';
    msg[15] = 's';

    // Fresh 4-byte challenge (with bit 15 of first 16-bit LE word set, matching leapd)
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint32_t chal = (uint32_t)(ts.tv_nsec ^ (ts.tv_sec * 2654435761u) ^ getpid());
    chal |= 0x00008000u;
    msg[16] = chal; msg[17] = chal >> 8; msg[18] = chal >> 16; msg[19] = chal >> 24;

    uint8_t h[20];
    sha1(msg, 20, h);

    for (int i = 0; i < 4; i++) reg_write(0x10 + i, msg[16 + i]);
    uint32_t w2c = (h[0] | (h[1] << 8) | (h[2] << 16) | ((uint32_t)h[3] << 24)) ^ 0x08423430u;
    for (int i = 0; i < 4; i++) reg_write(0x2c + i, (w2c >> (8 * i)) & 0xff);

    uint8_t resp[12];
    for (int i = 0; i < 12; i++) resp[i] = (uint8_t)reg_read(0x14 + i);
    for (int i = 0; i < 8; i++) reg_write(0x20 + i, h[12 + i]);

    int ok = (memcmp(resp, h, 12) == 0);
    fprintf(stderr, "device: reg[0x62..63]=%02x %02x serial=\"%s\" auth=%s (chal=%08x)\n",
            r62, r63, serial, ok ? "OK" : "MISMATCH", chal);
    return ok ? 0 : -1;
}

static float le_f32(const uint8_t *p) {
    uint32_t u = p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static int dump_calibration_json(void) {
    uint8_t cal[156];
    for (int i = 0; i < 156; i++) {
        int v = reg_read(0x64 + i);
        if (v < 0) return -1;
        cal[i] = (uint8_t)v;
    }
    uint32_t sum = 0;
    for (int i = 0; i < 152; i += 4)
        sum += cal[i] | (cal[i+1] << 8) | (cal[i+2] << 16) | ((uint32_t)cal[i+3] << 24);
    uint32_t stored = cal[152] | (cal[153] << 8) | (cal[154] << 16) | ((uint32_t)cal[155] << 24);
    printf("{\n");
    printf("  \"magic\": \"%c%c\", \"version\": %u, \"checksum_ok\": %s,\n",
           cal[0], cal[1], cal[2], (sum == stored) ? "true" : "false");
    printf("  \"baseline_mm\": %.6g,\n", le_f32(cal + 0x08));
    const char *names[2] = {"left", "right"};
    for (int c = 0; c < 2; c++) {
        const uint8_t *b = cal + 0x10 + c * 0x44;
        printf("  \"%s\": {\n", names[c]);
        printf("    \"focal_px\": %.6g, \"cx_off\": %.6g, \"cy_off\": %.6g,\n",
               le_f32(b + 0x00), le_f32(b + 0x04), le_f32(b + 0x08));
        printf("    \"p\": [%.6g, %.6g],\n", le_f32(b + 0x0c), le_f32(b + 0x10));
        printf("    \"k\": [%.6g, %.6g, %.6g, %.6g, %.6g, %.6g],\n",
               le_f32(b + 0x14), le_f32(b + 0x18), le_f32(b + 0x1c),
               le_f32(b + 0x20), le_f32(b + 0x24), le_f32(b + 0x28));
        printf("    \"fov_deg\": %.6g,\n", le_f32(b + 0x2c));
        printf("    \"rot\": [%.6g, %.6g, %.6g]\n",
               le_f32(b + 0x38), le_f32(b + 0x3c), le_f32(b + 0x40));
        printf("  }%s\n", c == 0 ? "," : "");
    }
    printf("}\n");
    return (cal[0] == 'C' && cal[1] == 'A' && sum == stored) ? 0 : -1;
}

static int frame_w, frame_h;      // per-camera dimensions

static void save_pgm_pair(void) {
    char name[256];
    size_t px = (size_t)frame_w * frame_h;
    for (int cam = 0; cam < 2; cam++) {
        snprintf(name, sizeof name, "%s_%s.pgm", out_prefix, cam ? "right" : "left");
        FILE *f = fopen(name, "wb");
        if (!f) continue;
        fprintf(f, "P5 %d %d 255\n", frame_w, frame_h);
        for (size_t i = 0; i < px; i++) fputc(frame[2 * i + cam], f);
        fclose(f);
    }
    fprintf(stderr, "saved %s_left.pgm / %s_right.pgm (%dx%d)\n", out_prefix, out_prefix, frame_w, frame_h);
}

static void write_sbs_frame(void) {
    // Deinterleave L/R into side-by-side (2*frame_w x frame_h) gray8 buffer
    for (int y = 0; y < frame_h; y++) {
        const uint8_t *src = frame + (size_t)y * frame_w * 2;
        uint8_t *dst_l = sbs_buf + (size_t)y * frame_w * 2;
        uint8_t *dst_r = dst_l + frame_w;
        for (int x = 0; x < frame_w; x++) {
            dst_l[x] = src[2 * x];
            dst_r[x] = src[2 * x + 1];
        }
    }
    if (fwrite(sbs_buf, 1, frame_size, stdout) != frame_size) running = 0;
}

static void finish_frame(void) {
    if (frame_len == frame_size) {
        frames_ok++;
        if (stream_stdout) write_sbs_frame();
        else if (save_next > 0 && --save_next == 0) save_pgm_pair();
    } else if (frame_len) {
        frames_bad++;
    }
    frame_len = 0;
}

static void LIBUSB_CALL on_xfer(struct libusb_transfer *t) {
    if (t->status == LIBUSB_TRANSFER_COMPLETED && t->actual_length >= 2) {
        const uint8_t *p = t->buffer;
        int hlen = p[0], info = p[1];
        if (hlen >= 2 && hlen <= t->actual_length) {
            int fid = info & 1;
            if (info & 0x40) payload_errs++;
            if (last_fid >= 0 && fid != last_fid) finish_frame();
            last_fid = fid;
            size_t n = t->actual_length - hlen;
            if (frame_len + n <= frame_size) memcpy(frame + frame_len, p + hlen, n);
            frame_len += n;
            if (info & 0x02) { finish_frame(); last_fid = -1; }   // EOF
        }
    } else if (t->status != LIBUSB_TRANSFER_COMPLETED && t->status != LIBUSB_TRANSFER_CANCELLED) {
        fprintf(stderr, "transfer status %d\n", t->status);
    }
    if (running && t->status != LIBUSB_TRANSFER_CANCELLED && t->status != LIBUSB_TRANSFER_NO_DEVICE)
        libusb_submit_transfer(t);
}

// ---- -c: live control lines on stdin -------------------------------------
#define CTL_LINE_MAX 128
static int ctl_enabled;

// Apply one complete control line (no newline). Acks go to stderr only,
// because stdout carries frame data with -s. "ctl: <c> <v>" means every
// control write succeeded; otherwise "ctl: failed <c> <v>: <libusb error>".
static void ctl_apply(const char *line) {
    char c = line[0], *end;
    if (c == 's' && line[1] == 0) {  // exact counters now, not the last per-second line
        fprintf(stderr, "stats: good %ld bad %ld payload errors %ld\n",
                frames_ok, frames_bad, payload_errs);
        return;
    }
    if (c && (line[1] == ' ')) {
        errno = 0;
        long v = strtol(line + 2, &end, 10);
        if (end != line + 2 && *end == 0 && errno == 0) {
            int r = 0, known = 1;
            if (c == 'e' && v >= 0 && v <= 1000000) {
                r = set_u32(0x0b, UNIT_CT, (uint32_t)v);
            } else if (c == 'g' && v >= 16 && v <= 63) {
                r = set_u32(0x04, UNIT_PU, (uint32_t)v);
            } else if (c == 'L' && (v == 0 || v == 1)) {
                for (int s = 2; s <= 4; s++) {
                    int rr = set_u32(0x03, UNIT_PU, s | (uint32_t)v << 6);
                    if (rr < 0 && r >= 0) r = rr;
                }
            } else known = 0;
            if (known) {
                if (r < 0) fprintf(stderr, "ctl: failed %c %ld: %s\n", c, v, libusb_error_name(r));
                else fprintf(stderr, "ctl: %c %ld\n", c, v);
                return;
            }
        }
    }
    fprintf(stderr, "ctl: ignored '%s'\n", line);
}

// Feed bytes into the line buffer; calls apply() for each complete line.
// State persists across calls so lines may arrive split over several reads.
static void ctl_feed(const char *data, size_t n, void (*apply)(const char *)) {
    static char buf[CTL_LINE_MAX];
    static size_t len;
    static int overflow;
    for (size_t i = 0; i < n; i++) {
        char ch = data[i];
        if (ch == '\n') {
            if (overflow) {
                fprintf(stderr, "ctl: ignored '<line too long>'\n");
            } else {
                buf[len] = 0;
                if (len && buf[len - 1] == '\r') buf[--len] = 0;
                if (len) apply(buf);
            }
            len = 0; overflow = 0;
        } else if (!overflow) {
            if (len < CTL_LINE_MAX - 1) buf[len++] = ch;
            else overflow = 1;
        }
    }
}

// Check stdin without blocking (poll, 0 ms) and do at most one read per call.
// EOF, a hard error, POLLERR or POLLNVAL means stop; EINTR retries next pass.
static void ctl_poll(void) {
    struct pollfd pf = {STDIN_FILENO, POLLIN, 0};
    if (poll(&pf, 1, 0) <= 0) return;
    if (pf.revents & (POLLERR | POLLNVAL)) { running = 0; return; }
    if (!(pf.revents & (POLLIN | POLLHUP))) return;
    char tmp[256];
    ssize_t n = read(STDIN_FILENO, tmp, sizeof tmp);
    if (n > 0) ctl_feed(tmp, (size_t)n, ctl_apply);
    else if (n == 0 || errno != EINTR) running = 0;
}

// Before VS_COMMIT: has the parent already closed stdin (e.g. it died during auth/probe)?
// Hangup/error, or readable with 0 bytes available (EOF on a file), means yes. Pending
// command bytes are left unread for ctl_poll.
static int ctl_stdin_closed(void) {
    struct pollfd pf = {STDIN_FILENO, POLLIN, 0};
    if (poll(&pf, 1, 0) <= 0) return 0;
    if (pf.revents & (POLLHUP | POLLERR | POLLNVAL)) return 1;
    int avail;
    return (pf.revents & POLLIN) && ioctl(STDIN_FILENO, FIONREAD, &avail) == 0 && avail == 0;
}

static void on_sigint(int s) { (void)s; running = 0; }

int main(int argc, char **argv) {
    int findex = 2, exposure = -1, gain = -1, leds = -1, dump_calib = 0;
    uint32_t interval = 0;
    double secs = 5;
    int opt;
    while ((opt = getopt(argc, argv, "f:i:e:g:t:o:L:sCc")) != -1) {
        switch (opt) {
        case 'f': findex = atoi(optarg); break;
        case 'i': interval = strtoul(optarg, NULL, 0); break;
        case 'e': exposure = atoi(optarg); break;
        case 'g': gain = atoi(optarg); break;
        case 't': secs = atof(optarg); break;
        case 'o': out_prefix = optarg; break;
        case 'L': leds = atoi(optarg); break;
        case 's': stream_stdout = 1; break;
        case 'C': dump_calib = 1; break;
        case 'c': ctl_enabled = 1; break;
        default:
            fprintf(stderr, "usage: %s [-f frame 1-6] [-i interval_100ns] [-e exposure_us] [-g gain 16-63] "
                            "[-L leds 0|1] [-t seconds (0=forever)] [-o out_prefix] [-s] [-C] [-c]\n", argv[0]);
            return 2;
        }
    }
    if (findex < 1 || findex > 6) { fprintf(stderr, "frame index must be 1..6\n"); return 2; }

    if (libusb_init(NULL)) return 1;
    dev = libusb_open_device_with_vid_pid(NULL, VID, PID);
    if (!dev) { fprintf(stderr, "Leap Motion Controller not found or no permission\n"); return 1; }
    libusb_set_auto_detach_kernel_driver(dev, 1);
    for (int i = 0; i < 2; i++) {
        int r = libusb_claim_interface(dev, i);
        if (r) {
            fprintf(stderr, "claim interface %d: %s (is ultraleap-hand-tracking-service running?)\n",
                    i, libusb_error_name(r));
            return 1;
        }
    }
    libusb_set_interface_alt_setting(dev, 1, 0);

    if (dump_calib) {
        int rc = dump_calibration_json();
        for (int i = 0; i < 2; i++) libusb_release_interface(dev, i);
        libusb_close(dev);
        libusb_exit(NULL);
        return rc < 0 ? 1 : 0;
    }

    if (authenticate_device() < 0) {
        fprintf(stderr, "warning: SHA-1 auth mismatch (continuing; custom/unlocked firmware does not require auth)\n");
    }

    // leapd's control writes, sent before probe/commit (values from the capture)
    set_u32(0x0b, UNIT_CT, exposure >= 0 ? exposure : 511);
    set_u32(0x04, UNIT_PU, gain >= 0 ? gain : 31);
    set_u32(0x0a, UNIT_PU, 0);
    set_u32(0x03, UNIT_PU, 1);

    // Probe/commit, as leapd does: GET_MAX as template, then frame + interval
    uint8_t probe[26];
    int r = uvc_ctrl(UVC_GET_MAX, VS_PROBE, 0, 1, probe, sizeof probe);
    if (r != (int)sizeof probe) { fprintf(stderr, "GET_MAX(PROBE): %s\n", libusb_error_name(r)); return 1; }
    uint32_t min_interval = probe[4] | probe[5] << 8 | probe[6] << 16 | (uint32_t)probe[7] << 24;
    probe[0] = 1; probe[1] = 0;            // bmHint: keep dwFrameInterval
    probe[2] = 1;                          // bFormatIndex
    probe[3] = findex;                     // bFrameIndex
    if (!interval) interval = 86956;       // what leapd uses for 640x240 (115 fps)
    for (int i = 0; i < 4; i++) probe[4 + i] = interval >> (8 * i);
    if (uvc_ctrl(UVC_SET_CUR, VS_PROBE, 0, 1, probe, sizeof probe) < 0 ||
        uvc_ctrl(UVC_GET_CUR, VS_PROBE, 0, 1, probe, sizeof probe) < 0) {
        fprintf(stderr, "probe failed\n"); return 1;
    }
    uint32_t got_interval = probe[4] | probe[5] << 8 | probe[6] << 16 | (uint32_t)probe[7] << 24;
    uint32_t max_frame = probe[18] | probe[19] << 8 | probe[20] << 16 | (uint32_t)probe[21] << 24;
    uint32_t max_payload = probe[22] | probe[23] << 8 | probe[24] << 16 | (uint32_t)probe[25] << 24;
    probe[0] = 0;
    if (ctl_enabled && ctl_stdin_closed()) {  // don't spend a stream start for a dead parent
        fprintf(stderr, "ctl: stdin closed before streaming\n");
        for (int i = 0; i < 2; i++) libusb_release_interface(dev, i);
        libusb_close(dev);
        libusb_exit(NULL);
        return 1;
    }
    if (uvc_ctrl(UVC_SET_CUR, VS_COMMIT, 0, 1, probe, sizeof probe) < 0) { fprintf(stderr, "commit failed\n"); return 1; }

    frame_w = FRAMES[findex].w; frame_h = FRAMES[findex].h;
    frame_size = (size_t)frame_w * frame_h * 2;
    frame = malloc(frame_size + XFER_SIZE);
    sbs_buf = malloc(frame_size);
    fprintf(stderr, "stream: frame %d (%dx%d per camera), interval %u x100ns (%.1f fps requested, device min %u), "
                    "maxFrame %u maxPayload %u\n",
            findex, FRAMES[findex].w, FRAMES[findex].h, got_interval, 1e7 / got_interval, min_interval,
            max_frame, max_payload);

    if (leds >= 0)
        for (int s = 2; s <= 4; s++) set_u32(0x03, UNIT_PU, s | (leds ? 1 : 0) << 6);

    struct libusb_transfer *xf[NXFERS];
    for (int i = 0; i < NXFERS; i++) {
        xf[i] = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(xf[i], dev, EP_VIDEO, malloc(XFER_SIZE), XFER_SIZE, on_xfer, NULL, 1000);
        libusb_submit_transfer(xf[i]);
    }
    signal(SIGINT, on_sigint);
    signal(SIGPIPE, on_sigint);
    save_next = 30;   // skip the first frames while exposure settles
    double t0 = now(), tlast = t0;
    long last_ok = 0;
    while (running && (secs <= 0 || now() - t0 < secs)) {
        struct timeval tv = {0, 100000};
        libusb_handle_events_timeout(NULL, &tv);
        if (ctl_enabled) ctl_poll();
        double t = now();
        if (t - tlast >= 1.0) {
            fprintf(stderr, "%.0fs: %.1f fps  (good %ld, bad %ld, payload errors %ld)\n", t - t0,
                    (frames_ok - last_ok) / (t - tlast), frames_ok, frames_bad, payload_errs);
            last_ok = frames_ok; tlast = t;
        }
    }
    running = 0;
    for (int i = 0; i < NXFERS; i++) libusb_cancel_transfer(xf[i]);
    struct timeval tv = {0, 200000};
    libusb_handle_events_timeout(NULL, &tv);
    double el = now() - t0;
    fprintf(stream_stdout ? stderr : stdout,
            "total: %ld good frames in %.1f s = %.1f fps, %ld bad, %ld payload errors\n",
            frames_ok, el, frames_ok / el, frames_bad, payload_errs);
    libusb_set_interface_alt_setting(dev, 1, 0);
    for (int i = 0; i < 2; i++) libusb_release_interface(dev, i);
    libusb_close(dev);
    libusb_exit(NULL);
    return 0;
}
