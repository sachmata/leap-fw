#!/usr/bin/env python3
"""Decode control transfers from a usbcap.py JSONL capture into a readable timeline.
Usage: decode_ctrl.py capture.jsonl [devnum ...]"""
import json, sys
REQ = {0x81: 'GET_CUR', 0x82: 'GET_MIN', 0x83: 'GET_MAX', 0x84: 'GET_RES', 0x85: 'GET_LEN',
       0x86: 'GET_INFO', 0x87: 'GET_DEF', 0x01: 'SET_CUR'}
STD = {0: 'GET_STATUS', 1: 'CLEAR_FEATURE', 3: 'SET_FEATURE', 5: 'SET_ADDRESS', 6: 'GET_DESCRIPTOR',
       8: 'GET_CONFIGURATION', 9: 'SET_CONFIGURATION', 10: 'GET_INTERFACE', 11: 'SET_INTERFACE'}
def name(bm, br, wv, wi):
    kind = (bm >> 5) & 3
    if kind == 0:
        return STD.get(br, hex(br)) + (f' type={wv>>8} idx={wv&0xff}' if br == 6 else f' wValue=0x{wv:04x} wIndex=0x{wi:04x}')
    if kind == 1:
        return f'{REQ.get(br, hex(br))} sel=0x{wv>>8:02x} unit={wi>>8} if={wi&0xff}'
    return f'VENDOR req=0x{br:02x} wValue=0x{wv:04x} wIndex=0x{wi:04x}'
ev = [json.loads(l) for l in open(sys.argv[1])]
devs = {int(d) for d in sys.argv[2:]}
t0 = ev[0]['t']; pend = {}
for e in ev:
    if e['x'] == 'bulk':
        continue
    if devs and e['dev'] not in devs and e['dev'] != 0:
        continue
    if e['x'] == 'ctrl' and e['ev'] == 'S' and 'setup' in e:
        s = bytes.fromhex(e['setup']); bm, br = s[0], s[1]
        wv, wi, wl = (int.from_bytes(s[i:i+2], 'little') for i in (2, 4, 6))
        pend[e['id']] = (e['t'], e['dev'], bm, name(bm, br, wv, wi), wl, e.get('data', ''))
    elif e['ev'] == 'C' and e['id'] in pend:
        t, dev, bm, n, wl, out = pend.pop(e['id'])
        data = e.get('data', '') if bm & 0x80 else out
        print(f'{t-t0:8.3f} dev{dev:<3} {"IN " if bm & 0x80 else "OUT"} {n:<44} len={wl:<4} st={e["st"]:<4} {data[:96]}')
