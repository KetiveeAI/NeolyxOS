# mp3flip.py in out intensity|mixed : set the intensity bit of every joint stereo frame, or the
# mixed_block_flag of every short-block granule. The result is a legal stream with odd sound.
import sys
d = bytearray(open(sys.argv[1], 'rb').read()); what = sys.argv[3]
BR1 = [0,32,40,48,56,64,80,96,112,128,160,192,224,256,320]; BR2 = [0,8,16,24,32,40,48,56,64,80,96,112,128,144,160]
i = 0; n = 0; first = True
def setbit(base, bit): d[base + bit // 8] |= 0x80 >> (bit % 8)
def getbits(base, bit, cnt):
    v = 0
    for k in range(cnt): v = (v << 1) | ((d[base + (bit + k) // 8] >> (7 - (bit + k) % 8)) & 1)
    return v
while i + 4 <= len(d):
    if d[i] != 0xFF or (d[i+1] & 0xE0) != 0xE0: i += 1; continue
    ver = (d[i+1] >> 3) & 3; lay = (d[i+1] >> 1) & 3; bri = d[i+2] >> 4; sri = (d[i+2] >> 2) & 3
    if ver == 1 or lay != 1 or bri in (0, 15) or sri == 3: i += 1; continue
    v1 = ver == 3; rate = [44100, 48000, 32000][sri] >> (0 if v1 else 1 if ver == 2 else 2)
    br = (BR1 if v1 else BR2)[bri] * 1000; pad = (d[i+2] >> 1) & 1
    size = (144 if v1 else 72) * br // rate + pad
    mode = d[i+3] >> 6; ch = 1 if mode == 3 else 2; crc = 0 if d[i+1] & 1 else 2
    if first: first = False; i += size; continue      # leave the Xing frame alone
    if what == 'intensity':
        if mode == 1: d[i+3] |= 0x10; n += 1
    else:
        s = i + 4 + crc
        if v1: head = 18 if ch == 1 else 20; per = 59; ws = 33; ngr = 2
        else: head = 9 if ch == 1 else 10; per = 63; ws = 38; ngr = 1
        for g in range(ngr * ch):
            b = head + g * per
            if getbits(s, b + ws, 1) and getbits(s, b + ws + 1, 2) == 2: setbit(s, b + ws + 3); n += 1
    i += size
open(sys.argv[2], 'wb').write(d); print("changed", n, file=sys.stderr)
