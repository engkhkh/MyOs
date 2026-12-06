#!/usr/bin/env python3
"""Check zip.c's DEFLATE squeezer and CRC-32 on the PC: Python's zlib must unpack
exactly what went in, and MyOS's own inflate (image.c) must too."""
import ctypes, os, random, subprocess, sys, tempfile, zlib
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = HERE + '/..'
lib = os.path.join(tempfile.mkdtemp(), 'libzip_myos.so')
subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', '-DZIP_HOST', ROOT + '/zip.c', ROOT + '/image.c', ROOT + '/jpeg.c', '-I', ROOT, '-o', lib])
L = ctypes.CDLL(lib)
L.zip_crc32.restype = ctypes.c_uint32
results = []
def check(name, ok, detail=''):
    results.append(ok); print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '  ' + str(detail)))
words = open(ROOT + '/README.md', 'rb').read()
samples = [b'', b'a', b'abc' * 1000, bytes(70000), os.urandom(5000), words, words * 20,
           bytes(random.choice(b'ACGT') for _ in range(100000)), open(ROOT + '/wm.c', 'rb').read()]
bad = bad_own = bad_crc = 0; ratio = []
keep = []
def alloc(n):
    b = ctypes.create_string_buffer(n + 16); keep.append(b); return ctypes.addressof(b)
A = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_uint32)(alloc)
F = ctypes.CFUNCTYPE(None, ctypes.c_void_p)(lambda p: None)
for d in samples:
    cap = len(d) * 2 + 1024
    out = ctypes.create_string_buffer(cap)
    n = L.zip_deflate(d, len(d), out, cap)
    z = out.raw[:n]
    try: bad += zlib.decompress(z, -15) != d
    except Exception as e: bad += 1
    back = ctypes.create_string_buffer(len(d) + 1); got = ctypes.c_uint32()
    r = L.inflate_raw(z, len(z), back, len(d), ctypes.byref(got), A, F)
    bad_own += r != 0 or got.value != len(d) or back.raw[:len(d)] != d
    bad_crc += L.zip_crc32(d, len(d)) != zlib.crc32(d)
    if len(d) > 1000: ratio.append((len(d), n, len(zlib.compress(d, 6)) - 6))
check('DEFLATE: zlib unpacks exactly what MyOS squeezed (9 kinds of data, up to 1.2 MB)', bad == 0, bad)
check("DEFLATE: MyOS's own inflate unpacks it too", bad_own == 0, bad_own)
check('CRC-32 matches zlib', bad_crc == 0, bad_crc)
txt = [r for r in ratio if r[0] == len(words) * 20][0]
check('text squeezes well (README x 20: %d -> %d bytes; zlib -6: %d)' % txt, txt[1] < txt[0] // 5, txt)
print('%d of %d ZIP checks passed' % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
