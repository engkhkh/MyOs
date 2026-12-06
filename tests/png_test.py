#!/usr/bin/env python3
"""Check png_write.c (screenshots, Photos' "Save a copy"): its PNGs must decode, with
Pillow, to exactly the pixels that went in - RGB and RGBA, flat and noisy pictures."""
import ctypes, io, os, random, subprocess, sys, tempfile
from PIL import Image
HERE = os.path.dirname(os.path.abspath(__file__))
lib = os.path.join(tempfile.mkdtemp(), 'libpng_myos.so')
subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', '-DPNG_HOST', HERE + '/../png_write.c', '-o', lib])
L = ctypes.CDLL(lib)
L.png_encode_rgba.restype = ctypes.POINTER(ctypes.c_uint8)
results = []
def check(name, ok, detail=''):
    results.append(ok); print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '  ' + str(detail)))
bad = 0
for i in range(24):
    w, h, alpha = random.randint(1, 300), random.randint(1, 200), i % 2
    kind = i % 4
    px = []
    for y in range(h):
        for x in range(w):
            if kind < 2: v = random.getrandbits(32)                       # noise
            else: v = ((x // 17) * 0x203040 + (y // 9) * 0x10101) & 0xFFFFFF | (0xFF000000 if kind == 2 else ((x * 3) & 255) << 24)
            px.append(v)
    arr = (ctypes.c_uint32 * len(px))(*px)
    n = ctypes.c_int()
    p = L.png_encode_rgba(arr, w, h, alpha, ctypes.byref(n))
    data = ctypes.string_at(p, n.value)
    im = Image.open(io.BytesIO(data)); im.load()
    got = list(im.getdata())
    want = [((v >> 16) & 255, (v >> 8) & 255, v & 255) + (((v >> 24) & 255,) if alpha else ()) for v in px]
    bad += im.size != (w, h) or got != want or im.mode != ('RGBA' if alpha else 'RGB')
check('PNG writer: 24 pictures (RGB and RGBA, flat and noisy) decode to the exact pixels', bad == 0, bad)
print('%d of %d PNG checks passed' % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
