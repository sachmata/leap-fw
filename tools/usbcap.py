#!/usr/bin/env python3
"""Minimal usbmon binary-interface capture (no tcpdump/wireshark needed).

Writes one JSON object per URB event to stdout-file: control transfers in full
(setup + data), bulk/iso as length + first bytes only, interrupt skipped.
Usage: usbcap.py <busnum> <seconds> <out.jsonl>
"""
import ctypes, fcntl, json, struct, sys, time

MON_IOC_MAGIC = 0x92
def _IOW(nr, size): return (1 << 30) | (size << 16) | (MON_IOC_MAGIC << 8) | nr
def _IO(nr): return (MON_IOC_MAGIC << 8) | nr
MON_IOCT_RING_SIZE = _IO(4)
MON_IOCX_GETX = _IOW(10, 24)          # struct mon_bin_get (3 x 8 bytes on 64-bit)

HDR = struct.Struct('<QBBBBHbbqiiII8siiII')   # struct mon_bin_hdr, 64 bytes
assert HDR.size == 64
XFER = {0: 'iso', 1: 'intr', 2: 'ctrl', 3: 'bulk'}

def main():
    bus, secs, out = int(sys.argv[1]), float(sys.argv[2]), sys.argv[3]
    fd = open(f'/dev/usbmon{bus}', 'rb', buffering=0)
    try:
        fcntl.ioctl(fd, MON_IOCT_RING_SIZE, 16 * 1024 * 1024)
    except OSError as e:
        print('ring size not changed:', e, file=sys.stderr)
    hdr = ctypes.create_string_buffer(64)
    data = ctypes.create_string_buffer(65536)
    get = struct.pack('<QQQ', ctypes.addressof(hdr), ctypes.addressof(data), len(data))
    getbuf = ctypes.create_string_buffer(get, 24)
    t_end = time.time() + secs
    n = 0
    with open(out, 'w') as f:
        while time.time() < t_end:
            fcntl.ioctl(fd, MON_IOCX_GETX, getbuf)          # blocks until an event
            (urb_id, typ, xfer, ep, dev, busn, fsetup, fdata, ts_s, ts_us, status,
             len_urb, len_cap, setup, interval, start_frame, xflags, ndesc) = HDR.unpack(hdr.raw)
            if XFER.get(xfer) == 'intr':
                continue
            ev = {'t': ts_s + ts_us / 1e6, 'id': urb_id, 'ev': chr(typ), 'x': XFER.get(xfer, xfer),
                  'ep': ep, 'dev': dev, 'st': status, 'len': len_urb, 'cap': len_cap}
            if xfer == 2 and fsetup == 0:
                ev['setup'] = setup.hex()
            if len_cap:
                ev['data'] = data.raw[:len_cap if xfer == 2 else min(len_cap, 32)].hex()
            f.write(json.dumps(ev) + '\n')
            n += 1
    print(f'{n} events -> {out}', file=sys.stderr)

if __name__ == '__main__':
    main()
