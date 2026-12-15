#!/usr/bin/env python3
"""Walk the USB descriptors embedded in fx2-marvin.bin (static parse only).
Usage: python3 -I parse_desc.py image.bin"""
import sys
img = open(sys.argv[1], 'rb').read()
TYPES = {1: 'DEVICE', 2: 'CONFIG', 3: 'STRING', 4: 'INTERFACE', 5: 'ENDPOINT', 6: 'DEV_QUALIFIER', 7: 'OTHER_SPEED'}
XFER = ['control', 'iso', 'bulk', 'interrupt']

def walk(start, total=None):
    a = start
    end = start + (total or img[start])
    while a < end:
        ln, ty = img[a], img[a + 1]
        d = img[a:a + ln]
        name = TYPES.get(ty, hex(ty))
        if ty == 1:
            s = (f'bcdUSB={d[3]:x}.{d[2]:02x} class={d[4]:02x}/{d[5]:02x}/{d[6]:02x} mps0={d[7]} '
                 f'VID={d[9]:02x}{d[8]:02x} PID={d[11]:02x}{d[10]:02x} bcdDevice={d[13]:02x}{d[12]:02x} '
                 f'iMfr={d[14]} iProd={d[15]} iSer={d[16]} nConf={d[17]}')
        elif ty == 6:
            s = f'bcdUSB={d[3]:x}.{d[2]:02x} class={d[4]:02x}/{d[5]:02x}/{d[6]:02x} mps0={d[7]} nConf={d[8]}'
        elif ty in (2, 7):
            tot = d[2] | d[3] << 8
            s = f'wTotalLength={tot} nIf={d[4]} cfgValue={d[5]} iCfg={d[6]} bmAttributes={d[7]:#04x} MaxPower={d[8]*2}mA'
        elif ty == 4:
            s = f'if={d[2]} alt={d[3]} nEP={d[4]} class={d[5]:02x}/{d[6]:02x}/{d[7]:02x}'
        elif ty == 5:
            s = f'EP {d[2]:#04x} {"IN " if d[2] & 0x80 else "OUT"} {XFER[d[3] & 3]} wMaxPacket={d[4] | d[5] << 8} interval={d[6]}'
        else:
            s = d.hex()
        print(f'  0x{a:04x}: {name:<13} {s}')
        a += ln

print('Device descriptor @0x0060'); walk(0x60)
print('Device qualifier @0x0072'); walk(0x72)
print('High-speed config @0x007c'); walk(0x7c, img[0x7e] | img[0x7f] << 8)
print('Full-speed config @0x0120'); walk(0x120, img[0x122] | img[0x123] << 8)
print('Strings @0x0140')
a = 0x140; i = 0
while img[a + 1] == 3 and img[a]:
    ln = img[a]
    body = img[a + 2:a + ln]
    txt = body.hex() if i == 0 else body.decode('utf-16le')
    print(f'  0x{a:04x}: string {i}: {txt}')
    a += ln; i += 1
print('Bytes 0x0078..0x007f (what the A0 vendor read at wValue 0x78+i returns, before ISR patching):',
      img[0x78:0x80].hex())
