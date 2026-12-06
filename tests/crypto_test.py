#!/usr/bin/env python3
"""Check MyOS's crypto (apps/crypto.c) against Python's `cryptography` (OpenSSL).

Builds apps/crypto.c as a shared library for the PC and compares every function
on many random inputs; signatures are also checked to be refused when changed.
Usage: python3 tests/crypto_test.py [rounds]   -> prints PASS/FAIL lines."""
import ctypes, hashlib, hmac, os, random, subprocess, sys, tempfile
from cryptography.hazmat.primitives.ciphers.aead import AESGCM, ChaCha20Poly1305
from cryptography.hazmat.primitives.asymmetric import x25519, rsa, ec, padding, utils
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.kdf.hkdf import HKDFExpand

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'apps', 'crypto.c')
ROUNDS = int(sys.argv[1]) if len(sys.argv) > 1 else 40
lib_path = os.path.join(tempfile.mkdtemp(), 'libmyoscrypto.so')
subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', SRC, '-o', lib_path])
L = ctypes.CDLL(lib_path)
B = ctypes.create_string_buffer
results = []

def check(name, ok, detail=''):
    results.append(ok)
    print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '  ' + str(detail)))

def rnd(n): return os.urandom(n)

def my_hash(fn, data, n):
    out = B(n); fn(data, len(data), out); return out.raw

# hashes
bad = 0
for i in range(ROUNDS * 5):
    d = rnd(random.choice([0, 1, 55, 56, 63, 64, 65, 111, 112, 127, 128, 129, random.randrange(1000)]))
    bad += my_hash(L.sha256, d, 32) != hashlib.sha256(d).digest()
    bad += my_hash(L.sha384, d, 48) != hashlib.sha384(d).digest()
    bad += my_hash(L.sha512, d, 64) != hashlib.sha512(d).digest()
check('SHA-256 / SHA-384 / SHA-512 match hashlib', bad == 0, bad)
bad = 0
for n in list(range(0, 130)) + [1000, 4096]:
    d = rnd(n); bad += my_hash(L.sha1, d, 20) != hashlib.sha1(d).digest()
check('SHA-1 (for OCSP) matches hashlib at every length up to 129', bad == 0, bad)

bad = 0
for i in range(ROUNDS):
    k, d = rnd(random.randrange(1, 100)), rnd(random.randrange(300))
    out = B(32); L.hmac_sha256(k, len(k), d, len(d), out)
    bad += out.raw != hmac.new(k, d, 'sha256').digest()
    prk, info, n = rnd(32), rnd(random.randrange(60)), random.randrange(1, 100)
    out = B(n); L.hkdf_expand(prk, info, len(info), out, n)
    bad += out.raw != HKDFExpand(hashes.SHA256(), n, info).derive(prk)
check('HMAC-SHA256 and HKDF-Expand match', bad == 0, bad)

# RFC 8448 (TLS 1.3 traces): derive "derived" from the early secret
early = bytes.fromhex('33ad0a1c607ec03b09e6cd9893680ce210adf300aa1f2660e1b22e10f170f92a')
out = B(32); L.hkdf_expand_label(early, b'derived', hashlib.sha256(b'').digest(), 32, out, 32)
check('HKDF-Expand-Label matches RFC 8448', out.raw.hex() == '6f2615a108c702c5678f54fc9dbab69716c076189c48250cebeac3576c3611ba', out.raw.hex())

# AEADs
bad = bad_tamper = 0
for i in range(ROUNDS):
    for kind in ('gcm', 'chacha'):
        key = rnd(16 if kind == 'gcm' else 32); nonce = rnd(12)
        aad, pt = rnd(random.randrange(30)), rnd(random.choice([0, 1, 15, 16, 17, 64, random.randrange(3000)]))
        ref = (AESGCM(key) if kind == 'gcm' else ChaCha20Poly1305(key)).encrypt(nonce, pt, aad)
        buf, tag = B(pt, len(pt) or 1), B(16)
        seal = L.aes128_gcm_seal if kind == 'gcm' else L.chacha20_poly1305_seal
        opn = L.aes128_gcm_open if kind == 'gcm' else L.chacha20_poly1305_open
        seal(key, nonce, aad, len(aad), buf, len(pt), tag)
        bad += buf.raw[:len(pt)] + tag.raw != ref
        ok = opn(key, nonce, aad, len(aad), buf, len(pt), tag)
        bad += not ok or buf.raw[:len(pt)] != pt
        t2 = bytearray(ref); t2[random.randrange(len(t2))] ^= 1 << random.randrange(8)
        c = B(bytes(t2[:len(pt)]), len(pt) or 1)
        bad_tamper += opn(key, nonce, aad, len(aad), c, len(pt), bytes(t2[len(pt):])) != 0
check('AES-128-GCM and ChaCha20-Poly1305: same output as OpenSSL, decrypt back', bad == 0, bad)
check('AEAD: a changed bit is always refused', bad_tamper == 0, bad_tamper)

# X25519
bad = 0
for i in range(ROUNDS):
    a = x25519.X25519PrivateKey.generate(); b = x25519.X25519PrivateKey.generate()
    from cryptography.hazmat.primitives import serialization as S
    araw = a.private_bytes(S.Encoding.Raw, S.PrivateFormat.Raw, S.NoEncryption())
    bpub = b.public_key().public_bytes(S.Encoding.Raw, S.PublicFormat.Raw)
    out = B(32); L.x25519(out, araw, bpub)
    bad += out.raw != a.exchange(b.public_key())
    out = B(32); L.x25519_base(out, araw)
    bad += out.raw != a.public_key().public_bytes(S.Encoding.Raw, S.PublicFormat.Raw)
check('X25519 key exchange matches', bad == 0, bad)

# RSA
HS = {1: hashes.SHA256(), 2: hashes.SHA384(), 3: hashes.SHA512()}
HL = {1: hashlib.sha256, 2: hashlib.sha384, 3: hashlib.sha512}
def ib(x): return x.to_bytes((x.bit_length() + 7) // 8, 'big')
bad = bad_tamper = 0
for bits in (1024, 2048, 3072, 4096):
    if bits == 1024: hids = [1, 2]
    else: hids = [1, 2, 3]
    for i in range(max(2, ROUNDS // 10)):
        k = rsa.generate_private_key(public_exponent=65537, key_size=bits)
        n, e = ib(k.public_key().public_numbers().n), ib(65537)
        hid = random.choice(hids); msg = rnd(100); h = HL[hid](msg).digest()
        s1 = k.sign(msg, padding.PKCS1v15(), HS[hid])
        s2 = k.sign(msg, padding.PSS(padding.MGF1(HS[hid]), padding.PSS.DIGEST_LENGTH), HS[hid])
        bad += L.rsa_pkcs1_verify(n, len(n), e, len(e), s1, len(s1), hid, h) != 1
        bad += L.rsa_pss_verify(n, len(n), e, len(e), s2, len(s2), hid, h) != 1
        h2 = bytearray(h); h2[0] ^= 1; h2 = bytes(h2)
        bad_tamper += L.rsa_pkcs1_verify(n, len(n), e, len(e), s1, len(s1), hid, h2) != 0
        bad_tamper += L.rsa_pss_verify(n, len(n), e, len(e), s2, len(s2), hid, h2) != 0
        bad_tamper += L.rsa_pkcs1_verify(n, len(n), e, len(e), s2, len(s2), hid, h) != 0   # wrong padding
check('RSA 1024-4096: PKCS#1 v1.5 and PSS signatures accepted', bad == 0, bad)
check('RSA: changed hash or wrong padding refused', bad_tamper == 0, bad_tamper)

# ECDSA
bad = bad_tamper = 0
for curve, cobj, cb in ((256, ec.SECP256R1(), 32), (384, ec.SECP384R1(), 48)):
    for i in range(ROUNDS // 2):
        k = ec.generate_private_key(cobj)
        from cryptography.hazmat.primitives import serialization as S
        pub = k.public_key().public_bytes(S.Encoding.X962, S.PublicFormat.UncompressedPoint)
        hid = random.choice([1, 2]); msg = rnd(50); h = HL[hid](msg).digest()
        r, s = utils.decode_dss_signature(k.sign(msg, ec.ECDSA(HS[hid])))
        rb, sb = ib(r), ib(s)
        bad += L.ecdsa_verify(curve, pub, len(pub), h, len(h), rb, len(rb), sb, len(sb)) != 1
        h2 = bytearray(h); h2[0] ^= 1; h2 = bytes(h2)   # (the first bytes: P-256 uses only 32 of SHA-384)
        bad_tamper += L.ecdsa_verify(curve, pub, len(pub), h2, len(h2), rb, len(rb), sb, len(sb)) != 0
        s2 = ib(s ^ 2)
        bad_tamper += L.ecdsa_verify(curve, pub, len(pub), h, len(h), rb, len(rb), s2, len(s2)) != 0
        p2 = bytearray(pub); p2[5] ^= 1
        bad_tamper += L.ecdsa_verify(curve, bytes(p2), len(p2), h, len(h), rb, len(rb), sb, len(sb)) != 0
check('ECDSA P-256 / P-384 signatures accepted', bad == 0, bad)
check('ECDSA: changed hash, signature or key refused', bad_tamper == 0, bad_tamper)

# P-256 key exchange (TLS with servers that don't have X25519)
from cryptography.hazmat.primitives import serialization as S
bad = bad_reject = 0
for i in range(ROUNDS):
    a = ec.generate_private_key(ec.SECP256R1()); b = ec.generate_private_key(ec.SECP256R1())
    apriv = a.private_numbers().private_value.to_bytes(32, 'big')
    bpub = b.public_key().public_bytes(S.Encoding.X962, S.PublicFormat.UncompressedPoint)
    pub = B(65); bad += L.p256_public(pub, apriv) != 1 or pub.raw != a.public_key().public_bytes(S.Encoding.X962, S.PublicFormat.UncompressedPoint)
    out = B(32); bad += L.p256_ecdh(out, apriv, bpub, 65) != 1 or out.raw != a.exchange(ec.ECDH(), b.public_key())
    off = bytearray(bpub); off[40] ^= 1
    bad_reject += L.p256_ecdh(out, apriv, bytes(off), 65) != 0
bad_reject += L.p256_scalar_ok(b'\0' * 32) != 0
bad_reject += L.p256_scalar_ok(bytes.fromhex('ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551')) != 0   # = n
check('P-256 key exchange (ECDH) matches', bad == 0, bad)
check('P-256: a point off the curve and bad secrets are refused', bad_reject == 0, bad_reject)

# TLS 1.2 PRF, against a direct reading of RFC 5246 section 5
def prf(secret, label, seed, n):
    out, a = b'', label + seed
    a = hmac.new(secret, a, 'sha256').digest()
    while len(out) < n:
        out += hmac.new(secret, a + label + seed, 'sha256').digest()
        a = hmac.new(secret, a, 'sha256').digest()
    return out[:n]
bad = 0
for i in range(ROUNDS):
    sec, seed, n = rnd(random.choice([32, 48])), rnd(64), random.choice([12, 48, 72, 104])
    lab = random.choice([b'master secret', b'key expansion', b'client finished', b'extended master secret'])
    out = B(n); L.tls12_prf(sec, len(sec), lab, seed, 64, out, n)
    bad += out.raw != prf(sec, lab, seed, n)
check('TLS 1.2 PRF (P_SHA256) matches RFC 5246', bad == 0, bad)

print('%d of %d crypto checks passed' % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
