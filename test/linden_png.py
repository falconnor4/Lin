# Writes test PNGs (and the pixels they hold) for test/linden_assets.sh: RGBA with every filter, stored and
# compressed, and a 4-bit palette with transparency.  usage: python3 test/linden_png.py <dir>
import zlib, struct, sys, random
def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
def png(path, w, h, ctype, depth, rows, plte=None, trns=None, level=9, filt=None):
    raw = b''
    for y, r in enumerate(rows): raw += bytes([filt[y] if filt else 0]) + r
    d = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, depth, ctype, 0, 0, 0))
    if plte: d += chunk(b'PLTE', plte)
    if trns: d += chunk(b'tRNS', trns)
    d += chunk(b'IDAT', zlib.compress(raw, level)) + chunk(b'IEND', b'')
    open(path, 'wb').write(d)
random.seed(1)
W, H = 40, 24
# truth: RGB with holes, as ints (None = hole)
truth = [[None if (x + y) % 7 == 0 else (random.randrange(256), random.randrange(256), random.randrange(256)) for x in range(W)] for y in range(H)]
# RGBA, filters cycling 0..4 (encoder writes raw bytes; filter byte must match encoding: apply filters ourselves)
def filt_rows(rows, bpp, ftypes):
    out = []; prev = bytes(len(rows[0]))
    for r, ft in zip(rows, ftypes):
        o = bytearray()
        for i in range(len(r)):
            a = r[i - bpp] if i >= bpp else 0; b = prev[i]; c = prev[i - bpp] if i >= bpp else 0
            if ft == 0: p = 0
            elif ft == 1: p = a
            elif ft == 2: p = b
            elif ft == 3: p = (a + b) // 2
            else:
                pp = a + b - c; pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - c)
                p = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
            o.append((r[i] - p) & 255)
        out.append(bytes(o)); prev = r
    return out
rgba = [bytes(sum(([*px, 255] if px else [9, 9, 9, 0] for px in row), [])) for row in truth]
ft = [y % 5 for y in range(H)]
png(sys.argv[1] + '/rgba.png', W, H, 6, 8, filt_rows(rgba, 4, ft), filt=ft)
png(sys.argv[1] + '/rgba0.png', W, H, 6, 8, rgba, level=0)
# palette 4-bit with tRNS: 16 colours, index 0 transparent
pal = [(i * 16, 255 - i * 16, (i * 37) % 256) for i in range(16)]
idx = [[(x * 3 + y) % 16 for x in range(W)] for y in range(H)]
rows4 = [bytes((r[i] << 4) | r[i + 1] for i in range(0, W, 2)) for r in idx]
png(sys.argv[1] + '/pal4.png', W, H, 3, 4, rows4, plte=bytes(sum((list(c) for c in pal), [])), trns=bytes([0] + [255] * 15))
with open(sys.argv[1] + '/truth.txt', 'w') as f:
    f.write(repr((truth, [[None if i == 0 else pal[i] for i in r] for r in idx])))
