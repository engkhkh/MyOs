#!/usr/bin/env python3
"""Check zip.c's DEFLATE squeezer and CRC-32 on the PC: Python's zlib must unpack
exactly what went in, and MyOS's own inflate (image.c) must too."""
import ctypes, os, random, subprocess, sys, tempfile, zlib
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = HERE + '/..'
lib = os.path.join(tempfile.mkdtemp(), 'libzip_myos.so')
subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', '-DZIP_HOST', ROOT + '/zip.c', ROOT + '/image.c', ROOT + '/jpeg.c', ROOT + '/apps/crypto.c', '-I', ROOT, '-o', lib])
L = ctypes.CDLL(lib)
L.zip_crc32.restype = ctypes.c_uint32
results = []
def check(name, ok, detail=''):
    results.append(ok); print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '  ' + str(detail)))
words = open(ROOT + '/README.md', 'rb').read()[:16000]   # (under deflate's 32 KB reach, so 20 copies still repeat within it)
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

# ---------------- 3.8: passwords ----------------
import hashlib, struct, io, zipfile, shutil
try:
    import pyzipper
except ImportError:
    pyzipper = None
# PBKDF2-HMAC-SHA1 and AES-256 against Python
bad = 0
for pw, salt, it, n in ((b'password', b'salt', 1, 20), (b'password', b'salt', 4096, 20), (b'pass\0word', b'sa\0lt', 1000, 66), (bytes(100), b'x' * 16, 1000, 34)):
    out = ctypes.create_string_buffer(n)
    L.pbkdf2_sha1(pw, len(pw), salt, len(salt), it, out, n)
    bad += out.raw != hashlib.pbkdf2_hmac('sha1', pw, salt, it, n)
check('PBKDF2-HMAC-SHA1 matches Python (4 cases, up to 66 bytes)', bad == 0, bad)
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
bad = 0
for klen in (16, 24, 32):
    for _ in range(20):
        key, blk = os.urandom(klen), os.urandom(16)
        a = ctypes.create_string_buffer(248); out = ctypes.create_string_buffer(16)
        L.aes_init(a, key, klen); L.aes_encrypt(a, blk, out)
        e = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
        bad += out.raw != e.update(blk) + e.finalize()
check('AES-128/192/256 match the cryptography library (60 blocks)', bad == 0, bad)

def raw_entries(data):
    '''name -> (flags, method, crc, compressed bytes, extra) straight from the file'''
    z = zipfile.ZipFile(io.BytesIO(data)); out = {}
    for i in z.infolist():
        o = i.header_offset; nl, xl = struct.unpack('<HH', data[o + 26:o + 30])
        out[i.filename] = (i.flag_bits, i.compress_type, i.CRC, data[o + 30 + nl + xl:o + 30 + nl + xl + i.compress_size], i.extra)
    return out
def plain(method, c, size):
    return c if method == 0 else zlib.decompress(c, -15)
text = words * 3
if pyzipper:
    for bits, strength in ((256, 3), (128, 1)):
        buf = io.BytesIO()
        with pyzipper.AESZipFile(buf, 'w', compression=pyzipper.ZIP_DEFLATED, encryption=pyzipper.WZ_AES) as z:
            z.setpassword(b'open sesame'); z.setencryption(pyzipper.WZ_AES, nbits=bits); z.writestr('a.txt', text)
        fl, m, crc, c, x = raw_entries(buf.getvalue())['a.txt']
        out = ctypes.create_string_buffer(len(c)); n = ctypes.c_uint32()
        r = L.zip_aes_open(b'open sesame', strength, c, len(c), out, ctypes.byref(n))
        ok = r == 0 and plain(8, out.raw[:n.value], len(text)) == text
        r2 = L.zip_aes_open(b'open sesamE', strength, c, len(c), out, ctypes.byref(n))
        cc = bytearray(c); cc[40] ^= 1
        r3 = L.zip_aes_open(b'open sesame', strength, bytes(cc), len(c), out, ctypes.byref(n))
        check('AES-%d ZIP from pyzipper (WinZip AE): right password opens, wrong is -2, a changed byte is -3' % bits, ok and r2 == -2 and r3 == -3, (r, r2, r3))
    # MyOS seals -> a hand-built ZIP -> pyzipper must open it
    comp = zlib.compressobj(6, zlib.DEFLATED, -15); d = comp.compress(text) + comp.flush()
    salt = os.urandom(16); out = ctypes.create_string_buffer(len(d) + 28)
    n = L.zip_aes_seal(b'MyOS 3.8', salt, d, len(d), out); sealed = out.raw[:n]
    name = b'from_myos.txt'; extra = struct.pack('<HHH2sBH', 0x9901, 7, 2, b'AE', 3, 8)
    lh = struct.pack('<IHHHHHIIIHH', 0x04034b50, 51, 1, 99, 0, 0x21, 0, n, len(text), len(name), len(extra)) + name + extra
    cd = struct.pack('<IHHHHHHIIIHHHHHII', 0x02014b50, 51, 51, 1, 99, 0, 0x21, 0, n, len(text), len(name), len(extra), 0, 0, 0, 0x20, 0) + name + extra
    zipb = lh + sealed + cd + struct.pack('<IHHHHIIH', 0x06054b50, 0, 0, 1, 1, len(cd), len(lh) + n, 0)
    try:
        with pyzipper.AESZipFile(io.BytesIO(zipb)) as z:
            z.setpassword(b'MyOS 3.8'); got = z.read('from_myos.txt')
        ok = got == text
    except Exception as e:
        ok, got = False, str(e)
    check('MyOS AES-256 (AE-2) opens in pyzipper with the password', ok, str(got)[:80])
else:
    check('pyzipper is installed (pip install pyzipper) for the AES checks', False)
# ZipCrypto from Info-ZIP's zip -P
if shutil.which('zip'):
    tmp = tempfile.mkdtemp(); open(tmp + '/t.txt', 'wb').write(text); open(tmp + '/s.txt', 'wb').write(b'short')
    subprocess.check_call(['zip', '-q', '-P', 'old school', tmp + '/zc.zip', 't.txt', 's.txt'], cwd=tmp)
    ents = raw_entries(open(tmp + '/zc.zip', 'rb').read()); ok = True; wrong = 0
    for nm, want in (('t.txt', text), ('s.txt', b'short')):
        fl, m, crc, c, x = ents[nm]
        chk = (crc >> 24) & 255
        if fl & 8:
            info = zipfile.ZipFile(tmp + '/zc.zip').getinfo(nm); chk = (info._raw_time >> 8) & 255
        out = ctypes.create_string_buffer(len(c))
        r = L.zip_zc_open(b'old school', c, len(c), chk, out)
        ok &= r == 0 and plain(m, out.raw[:len(c) - 12], len(want)) == want
        wrong += L.zip_zc_open(b'new school', c, len(c), chk, None) == -2
    check('ZipCrypto (zip -P, the old Windows kind): opens with the password; a wrong one is caught', ok and wrong >= 1, (ok, wrong))
print('%d of %d ZIP checks passed' % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
