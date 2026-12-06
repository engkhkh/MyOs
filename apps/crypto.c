/* crypto.c - hashes, ciphers, key exchange and signature checks for TLS 1.3.
 *
 * Written from the standards: SHA-2 (FIPS 180-4), HMAC/HKDF (RFC 2104/5869),
 * ChaCha20-Poly1305 (RFC 8439), AES-128-GCM (FIPS 197, SP 800-38D),
 * X25519 (RFC 7748, after TweetNaCl), RSA PKCS#1 v1.5 and PSS (RFC 8017),
 * ECDSA on P-256 / P-384 (FIPS 186-4).
 *
 * Signature checks only use public data, so they are written to be simple, not
 * constant-time. The secret parts (X25519, the ciphers, MAC checks) are constant-time.
 * No 64-bit division is used (MyOS programs have no libgcc). */
#include "crypto.h"

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

static void mcpy(void *d, const void *s, int n) { u8 *a = d; const u8 *b = s; while (n-- > 0) *a++ = *b++; }
static void mset(void *d, int v, int n) { u8 *a = d; while (n-- > 0) *a++ = (u8)v; }
void wipe(void *p, int n) { volatile u8 *a = p; while (n-- > 0) *a++ = 0; }
int ct_equal(const void *a, const void *b, int n) {
    const u8 *x = a, *y = b; u8 d = 0;
    for (int i = 0; i < n; i++) d |= x[i] ^ y[i];
    return d == 0;
}
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static void put_be32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static u32 le32(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static void put_le32(u8 *p, u32 v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

/* =========================== SHA-256 =========================== */
static const u32 K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };

static void sha256_block(struct sha256 *c, const u8 *p) {
    u32 w[64], a, b, cc, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = be32(p + i * 4);
    for (int i = 16; i < 64; i++) {
        u32 s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 64; i++) {
        u32 t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        u32 t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}
void sha256_init(struct sha256 *c) {
    static const u32 iv[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    for (int i = 0; i < 8; i++) c->h[i] = iv[i];
    c->n = 0; c->total_lo = c->total_hi = 0;
}
void sha256_update(struct sha256 *c, const void *data, int len) {
    const u8 *p = data;
    u32 old = c->total_lo; c->total_lo += (u32)len; if (c->total_lo < old) c->total_hi++;
    while (len > 0) {
        if (c->n == 0 && len >= 64) { sha256_block(c, p); p += 64; len -= 64; continue; }
        int k = 64 - c->n; if (k > len) k = len;
        mcpy(c->buf + c->n, p, k); c->n += k; p += k; len -= k;
        if (c->n == 64) { sha256_block(c, c->buf); c->n = 0; }
    }
}
void sha256_final(struct sha256 *c, u8 out[32]) {
    u32 hi = c->total_hi << 3 | c->total_lo >> 29, lo = c->total_lo << 3;
    u8 pad = 0x80; sha256_update(c, &pad, 1);
    pad = 0; while (c->n != 56) sha256_update(c, &pad, 1);
    u8 len[8]; put_be32(len, hi); put_be32(len + 4, lo);
    sha256_update(c, len, 8);
    for (int i = 0; i < 8; i++) put_be32(out + i * 4, c->h[i]);
}
void sha256(const void *data, int len, u8 out[32]) { struct sha256 c; sha256_init(&c); sha256_update(&c, data, len); sha256_final(&c, out); }

/* =========================== SHA-512 / SHA-384 =========================== */
static const u64 K512[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,0xd807aa98a3030242ULL,0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL,0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL,0x142929670a0e6e70ULL,0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL,0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL,0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL,0x1b710b35131c471bULL,0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL,0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL };
#define ROR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))
static u64 be64(const u8 *p) { return (u64)be32(p) << 32 | be32(p + 4); }
static void sha512_block(struct sha512 *c, const u8 *p) {
    u64 w[80], v[8];
    for (int i = 0; i < 16; i++) w[i] = be64(p + i * 8);
    for (int i = 16; i < 80; i++) {
        u64 s0 = ROR64(w[i - 15], 1) ^ ROR64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        u64 s1 = ROR64(w[i - 2], 19) ^ ROR64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    for (int i = 0; i < 8; i++) v[i] = c->h[i];
    for (int i = 0; i < 80; i++) {
        u64 t1 = v[7] + (ROR64(v[4], 14) ^ ROR64(v[4], 18) ^ ROR64(v[4], 41)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K512[i] + w[i];
        u64 t2 = (ROR64(v[0], 28) ^ ROR64(v[0], 34) ^ ROR64(v[0], 39)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1; v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) c->h[i] += v[i];
}
void sha512_init(struct sha512 *c) {
    static const u64 iv[8] = { 0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,
                               0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL };
    for (int i = 0; i < 8; i++) c->h[i] = iv[i];
    c->n = 0; c->total = 0; c->out_len = 64;
}
void sha384_init(struct sha512 *c) {
    static const u64 iv[8] = { 0xcbbb9d5dc1059ed8ULL,0x629a292a367cd507ULL,0x9159015a3070dd17ULL,0x152fecd8f70e5939ULL,
                               0x67332667ffc00b31ULL,0x8eb44a8768581511ULL,0xdb0c2e0d64f98fa7ULL,0x47b5481dbefa4fa4ULL };
    for (int i = 0; i < 8; i++) c->h[i] = iv[i];
    c->n = 0; c->total = 0; c->out_len = 48;
}
void sha512_update(struct sha512 *c, const void *data, int len) {
    const u8 *p = data;
    c->total += (u64)(u32)len;
    while (len > 0) {
        int k = 128 - c->n; if (k > len) k = len;
        mcpy(c->buf + c->n, p, k); c->n += k; p += k; len -= k;
        if (c->n == 128) { sha512_block(c, c->buf); c->n = 0; }
    }
}
void sha512_final(struct sha512 *c, u8 *out) {
    u64 bits = c->total << 3;
    u8 pad = 0x80; sha512_update(c, &pad, 1);
    pad = 0; while (c->n != 112) sha512_update(c, &pad, 1);
    u8 len[16]; mset(len, 0, 8); put_be32(len + 8, (u32)(bits >> 32)); put_be32(len + 12, (u32)bits);
    sha512_update(c, len, 16);
    u8 full[64];
    for (int i = 0; i < 8; i++) { put_be32(full + i * 8, (u32)(c->h[i] >> 32)); put_be32(full + i * 8 + 4, (u32)c->h[i]); }
    mcpy(out, full, c->out_len);
}
void sha384(const void *data, int len, u8 out[48]) { struct sha512 c; sha384_init(&c); sha512_update(&c, data, len); sha512_final(&c, out); }
void sha512(const void *data, int len, u8 out[64]) { struct sha512 c; sha512_init(&c); sha512_update(&c, data, len); sha512_final(&c, out); }
int hash_any(int id, const void *data, int len, u8 *out) {
    if (id == 1) { sha256(data, len, out); return 32; }
    if (id == 2) { sha384(data, len, out); return 48; }
    if (id == 3) { sha512(data, len, out); return 64; }
    return 0;
}

/* =========================== HMAC / HKDF =========================== */
void hmac_sha256(const u8 *key, int klen, const void *data, int len, u8 out[32]) {
    u8 k[64], pad[64], ih[32];
    mset(k, 0, 64);
    if (klen > 64) sha256(key, klen, k); else mcpy(k, key, klen);
    struct sha256 c;
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    sha256_init(&c); sha256_update(&c, pad, 64); sha256_update(&c, data, len); sha256_final(&c, ih);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    sha256_init(&c); sha256_update(&c, pad, 64); sha256_update(&c, ih, 32); sha256_final(&c, out);
    wipe(k, 64); wipe(pad, 64);
}
void hkdf_extract(const u8 *salt, int slen, const u8 *ikm, int ilen, u8 prk[32]) {
    u8 zero[32]; mset(zero, 0, 32);
    if (!salt || !slen) { salt = zero; slen = 32; }
    hmac_sha256(salt, slen, ikm, ilen, prk);
}
void hkdf_expand(const u8 prk[32], const u8 *info, int ilen, u8 *out, int olen) {
    u8 t[32 + 256 + 1], prev[32]; int plen = 0, done = 0;
    for (u8 ctr = 1; done < olen; ctr++) {
        int n = 0;
        mcpy(t, prev, plen); n = plen;
        mcpy(t + n, info, ilen); n += ilen;
        t[n++] = ctr;
        hmac_sha256(prk, 32, t, n, prev); plen = 32;
        int k = olen - done < 32 ? olen - done : 32;
        mcpy(out + done, prev, k); done += k;
    }
    wipe(prev, 32); wipe(t, sizeof t);
}
void hkdf_expand_label(const u8 secret[32], const char *label, const u8 *ctx, int clen, u8 *out, int olen) {
    u8 info[2 + 1 + 6 + 64 + 1 + 64]; int n = 0, ll = 0;
    while (label[ll]) ll++;
    info[n++] = (u8)(olen >> 8); info[n++] = (u8)olen;
    info[n++] = (u8)(6 + ll);
    mcpy(info + n, "tls13 ", 6); n += 6;
    mcpy(info + n, label, ll); n += ll;
    info[n++] = (u8)clen;
    mcpy(info + n, ctx, clen); n += clen;
    hkdf_expand(secret, info, n, out, olen);
}

/* =========================== ChaCha20-Poly1305 =========================== */
#define QR(a, b, c, d) a += b; d ^= a; d = ROL(d, 16); c += d; b ^= c; b = ROL(b, 12); \
                       a += b; d ^= a; d = ROL(d, 8);  c += d; b ^= c; b = ROL(b, 7);
void chacha20_block(const u8 key[32], u32 counter, const u8 nonce[12], u8 out[64]) {
    u32 s[16], x[16];
    s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
    for (int i = 0; i < 8; i++) s[4 + i] = le32(key + i * 4);
    s[12] = counter;
    for (int i = 0; i < 3; i++) s[13 + i] = le32(nonce + i * 4);
    for (int i = 0; i < 16; i++) x[i] = s[i];
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]) QR(x[1], x[5], x[9], x[13]) QR(x[2], x[6], x[10], x[14]) QR(x[3], x[7], x[11], x[15])
        QR(x[0], x[5], x[10], x[15]) QR(x[1], x[6], x[11], x[12]) QR(x[2], x[7], x[8], x[13]) QR(x[3], x[4], x[9], x[14])
    }
    for (int i = 0; i < 16; i++) put_le32(out + i * 4, x[i] + s[i]);
    wipe(x, sizeof x); wipe(s, sizeof s);
}
static void chacha20_xor(const u8 key[32], u32 counter, const u8 nonce[12], u8 *data, int len) {
    u8 ks[64];
    for (int off = 0; off < len; off += 64, counter++) {
        chacha20_block(key, counter, nonce, ks);
        int k = len - off < 64 ? len - off : 64;
        for (int i = 0; i < k; i++) data[off + i] ^= ks[i];
    }
    wipe(ks, 64);
}
struct poly { u32 r[5], h[5], pad[4]; };
static void poly_init(struct poly *p, const u8 key[32]) {
    p->r[0] = le32(key) & 0x3ffffff;          p->r[1] = (le32(key + 3) >> 2) & 0x3ffff03;
    p->r[2] = (le32(key + 6) >> 4) & 0x3ffc0ff; p->r[3] = (le32(key + 9) >> 6) & 0x3f03fff;
    p->r[4] = (le32(key + 12) >> 8) & 0x00fffff;
    for (int i = 0; i < 5; i++) p->h[i] = 0;
    for (int i = 0; i < 4; i++) p->pad[i] = le32(key + 16 + i * 4);
}
static void poly_blocks(struct poly *p, const u8 *m, int len) {   /* len a multiple of 16 */
    u32 r0 = p->r[0], r1 = p->r[1], r2 = p->r[2], r3 = p->r[3], r4 = p->r[4];
    u32 s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    u32 h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4];
    for (; len >= 16; m += 16, len -= 16) {
        h0 += le32(m) & 0x3ffffff; h1 += (le32(m + 3) >> 2) & 0x3ffffff; h2 += (le32(m + 6) >> 4) & 0x3ffffff;
        h3 += (le32(m + 9) >> 6) & 0x3ffffff; h4 += (le32(m + 12) >> 8) | (1 << 24);
        u64 d0 = (u64)h0 * r0 + (u64)h1 * s4 + (u64)h2 * s3 + (u64)h3 * s2 + (u64)h4 * s1;
        u64 d1 = (u64)h0 * r1 + (u64)h1 * r0 + (u64)h2 * s4 + (u64)h3 * s3 + (u64)h4 * s2;
        u64 d2 = (u64)h0 * r2 + (u64)h1 * r1 + (u64)h2 * r0 + (u64)h3 * s4 + (u64)h4 * s3;
        u64 d3 = (u64)h0 * r3 + (u64)h1 * r2 + (u64)h2 * r1 + (u64)h3 * r0 + (u64)h4 * s4;
        u64 d4 = (u64)h0 * r4 + (u64)h1 * r3 + (u64)h2 * r2 + (u64)h3 * r1 + (u64)h4 * r0;
        u32 c;
        c = (u32)(d0 >> 26); h0 = (u32)d0 & 0x3ffffff; d1 += c;
        c = (u32)(d1 >> 26); h1 = (u32)d1 & 0x3ffffff; d2 += c;
        c = (u32)(d2 >> 26); h2 = (u32)d2 & 0x3ffffff; d3 += c;
        c = (u32)(d3 >> 26); h3 = (u32)d3 & 0x3ffffff; d4 += c;
        c = (u32)(d4 >> 26); h4 = (u32)d4 & 0x3ffffff; h0 += c * 5;
        c = h0 >> 26; h0 &= 0x3ffffff; h1 += c;
    }
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2; p->h[3] = h3; p->h[4] = h4;
}
static void poly_padded(struct poly *p, const u8 *m, int len) {   /* the data, then zeros to a 16-byte edge */
    int full = len & ~15;
    poly_blocks(p, m, full);
    if (len > full) { u8 b[16]; mset(b, 0, 16); mcpy(b, m + full, len - full); poly_blocks(p, b, 16); }
}
static void poly_finish(struct poly *p, u8 tag[16]) {
    u32 h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4], c;
    c = h1 >> 26; h1 &= 0x3ffffff; h2 += c; c = h2 >> 26; h2 &= 0x3ffffff; h3 += c;
    c = h3 >> 26; h3 &= 0x3ffffff; h4 += c; c = h4 >> 26; h4 &= 0x3ffffff; h0 += c * 5;
    c = h0 >> 26; h0 &= 0x3ffffff; h1 += c;
    u32 g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffff;
    u32 g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffff;
    u32 g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffff;
    u32 g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffff;
    u32 g4 = h4 + c - (1 << 26);
    u32 mask = (g4 >> 31) - 1;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1; h2 = (h2 & mask) | g2; h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;
    h0 = h0 | (h1 << 26); h1 = (h1 >> 6) | (h2 << 20); h2 = (h2 >> 12) | (h3 << 14); h3 = (h3 >> 18) | (h4 << 8);
    u64 f;
    f = (u64)h0 + p->pad[0];             put_le32(tag, (u32)f);
    f = (u64)h1 + p->pad[1] + (f >> 32); put_le32(tag + 4, (u32)f);
    f = (u64)h2 + p->pad[2] + (f >> 32); put_le32(tag + 8, (u32)f);
    f = (u64)h3 + p->pad[3] + (f >> 32); put_le32(tag + 12, (u32)f);
    wipe(p, sizeof *p);
}
static void cc_tag(const u8 key[32], const u8 nonce[12], const u8 *aad, int alen, const u8 *ct, int len, u8 tag[16]) {
    u8 pk[64]; struct poly p;
    chacha20_block(key, 0, nonce, pk);
    poly_init(&p, pk);
    poly_padded(&p, aad, alen);
    poly_padded(&p, ct, len);
    u8 lens[16]; mset(lens, 0, 16); put_le32(lens, (u32)alen); put_le32(lens + 8, (u32)len);
    poly_blocks(&p, lens, 16);
    poly_finish(&p, tag);
    wipe(pk, 64);
}
void chacha20_poly1305_seal(const u8 key[32], const u8 nonce[12], const u8 *aad, int alen, u8 *data, int len, u8 tag[16]) {
    chacha20_xor(key, 1, nonce, data, len);
    cc_tag(key, nonce, aad, alen, data, len, tag);
}
int chacha20_poly1305_open(const u8 key[32], const u8 nonce[12], const u8 *aad, int alen, u8 *data, int len, const u8 tag[16]) {
    u8 t[16];
    cc_tag(key, nonce, aad, alen, data, len, t);
    if (!ct_equal(t, tag, 16)) return 0;
    chacha20_xor(key, 1, nonce, data, len);
    return 1;
}

/* =========================== AES-128-GCM =========================== */
static const u8 SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16 };
static u8 xt(u8 x) { return (u8)((x << 1) ^ ((x >> 7) * 0x1b)); }
void aes128_init(struct aes128 *a, const u8 key[16]) {
    mcpy(a->rk, key, 16);
    u8 rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        u8 t[4]; mcpy(t, a->rk + i - 4, 4);
        if (i % 16 == 0) {
            u8 x = t[0]; t[0] = SBOX[t[1]] ^ rcon; t[1] = SBOX[t[2]]; t[2] = SBOX[t[3]]; t[3] = SBOX[x];
            rcon = xt(rcon);
        }
        for (int j = 0; j < 4; j++) a->rk[i + j] = a->rk[i - 16 + j] ^ t[j];
    }
}
void aes128_encrypt(const struct aes128 *a, const u8 in[16], u8 out[16]) {
    u8 s[16], t[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ a->rk[i];
    for (int r = 1; r <= 10; r++) {
        for (int i = 0; i < 16; i++) t[i] = SBOX[s[(i + 4 * (i & 3)) & 15]];   /* SubBytes + ShiftRows */
        if (r < 10)
            for (int c = 0; c < 4; c++) {                                       /* MixColumns */
                u8 *q = t + 4 * c, a0 = q[0], a1 = q[1], a2 = q[2], a3 = q[3], all = a0 ^ a1 ^ a2 ^ a3;
                q[0] ^= all ^ xt(a0 ^ a1); q[1] ^= all ^ xt(a1 ^ a2); q[2] ^= all ^ xt(a2 ^ a3); q[3] ^= all ^ xt(a3 ^ a0);
            }
        for (int i = 0; i < 16; i++) s[i] = t[i] ^ a->rk[16 * r + i];
    }
    mcpy(out, s, 16);
}
static void gf_mul(u8 x[16], const u8 h[16]) {          /* x = x * h in GCM's field */
    u32 z[4] = { 0, 0, 0, 0 }, v[4];
    for (int i = 0; i < 4; i++) v[i] = be32(h + 4 * i);
    for (int i = 0; i < 128; i++) {
        u32 bit = (x[i >> 3] >> (7 - (i & 7))) & 1, m = 0 - bit;
        z[0] ^= v[0] & m; z[1] ^= v[1] & m; z[2] ^= v[2] & m; z[3] ^= v[3] & m;
        u32 lsb = v[3] & 1;
        v[3] = (v[3] >> 1) | (v[2] << 31); v[2] = (v[2] >> 1) | (v[1] << 31); v[1] = (v[1] >> 1) | (v[0] << 31); v[0] >>= 1;
        v[0] ^= 0xe1000000 & (0 - lsb);
    }
    for (int i = 0; i < 4; i++) put_be32(x + 4 * i, z[i]);
}
static void ghash_padded(u8 y[16], const u8 h[16], const u8 *d, int len) {
    for (int off = 0; off < len; off += 16) {
        int k = len - off < 16 ? len - off : 16;
        for (int i = 0; i < k; i++) y[i] ^= d[off + i];
        gf_mul(y, h);
    }
}
static void gcm_core(const u8 key[16], const u8 nonce[12], const u8 *aad, int alen, u8 *data, int len, u8 tag[16], int encrypt) {
    struct aes128 a; u8 h[16], j[16], ks[16], y[16];
    aes128_init(&a, key);
    mset(h, 0, 16); aes128_encrypt(&a, h, h);
    mcpy(j, nonce, 12); put_be32(j + 12, 1);
    mset(y, 0, 16);
    ghash_padded(y, h, aad, alen);
    if (!encrypt) ghash_padded(y, h, data, len);
    u32 ctr = 2;
    for (int off = 0; off < len; off += 16, ctr++) {
        u8 cb[16]; mcpy(cb, nonce, 12); put_be32(cb + 12, ctr);
        aes128_encrypt(&a, cb, ks);
        int k = len - off < 16 ? len - off : 16;
        for (int i = 0; i < k; i++) data[off + i] ^= ks[i];
    }
    if (encrypt) ghash_padded(y, h, data, len);
    u8 lens[16]; mset(lens, 0, 16);
    put_be32(lens + 4, (u32)alen << 3); put_be32(lens, (u32)alen >> 29);
    put_be32(lens + 12, (u32)len << 3); put_be32(lens + 8, (u32)len >> 29);
    for (int i = 0; i < 16; i++) y[i] ^= lens[i];
    gf_mul(y, h);
    aes128_encrypt(&a, j, ks);
    for (int i = 0; i < 16; i++) tag[i] = y[i] ^ ks[i];
    wipe(&a, sizeof a); wipe(ks, 16); wipe(h, 16);
}
void aes128_gcm_seal(const u8 key[16], const u8 nonce[12], const u8 *aad, int alen, u8 *data, int len, u8 tag[16]) {
    gcm_core(key, nonce, aad, alen, data, len, tag, 1);
}
int aes128_gcm_open(const u8 key[16], const u8 nonce[12], const u8 *aad, int alen, u8 *data, int len, const u8 tag[16]) {
    /* check the tag before decrypting: work out the tag on the ciphertext first */
    struct aes128 a; u8 h[16], j[16], ks[16], y[16];
    aes128_init(&a, key);
    mset(h, 0, 16); aes128_encrypt(&a, h, h);
    mset(y, 0, 16);
    ghash_padded(y, h, aad, alen);
    ghash_padded(y, h, data, len);
    u8 lens[16]; mset(lens, 0, 16);
    put_be32(lens + 4, (u32)alen << 3); put_be32(lens, (u32)alen >> 29);
    put_be32(lens + 12, (u32)len << 3); put_be32(lens + 8, (u32)len >> 29);
    for (int i = 0; i < 16; i++) y[i] ^= lens[i];
    gf_mul(y, h);
    mcpy(j, nonce, 12); put_be32(j + 12, 1);
    aes128_encrypt(&a, j, ks);
    for (int i = 0; i < 16; i++) y[i] ^= ks[i];
    wipe(&a, sizeof a);
    if (!ct_equal(y, tag, 16)) return 0;
    u8 dummy[16];
    gcm_core(key, nonce, 0, 0, data, len, dummy, 1);       /* CTR mode is its own inverse */
    return 1;
}

/* =========================== X25519 (after TweetNaCl) =========================== */
typedef int64_t gf[16];
static const gf gf121665 = { 0xDB41, 1 };
static void car25519(gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (int64_t)1 << 16;
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= (int64_t)((uint64_t)c << 16);
    }
}
static void sel25519(gf p, gf q, int b) {
    int64_t c = ~((int64_t)b - 1);
    for (int i = 0; i < 16; i++) { int64_t t = c & (p[i] ^ q[i]); p[i] ^= t; q[i] ^= t; }
}
static void pack25519(u8 *o, const gf n) {
    gf m, t;
    for (int i = 0; i < 16; i++) t[i] = n[i];
    car25519(t); car25519(t); car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) { m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1); m[i - 1] &= 0xffff; }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) { o[2 * i] = (u8)(t[i] & 0xff); o[2 * i + 1] = (u8)(t[i] >> 8); }
}
static void unpack25519(gf o, const u8 *n) {
    for (int i = 0; i < 16; i++) o[i] = n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}
static void fA(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void fZ(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }
static void fM(gf o, const gf a, const gf b) {
    int64_t t[31];
    for (int i = 0; i < 31; i++) t[i] = 0;
    for (int i = 0; i < 16; i++) for (int j = 0; j < 16; j++) t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    car25519(o); car25519(o);
}
static void fS(gf o, const gf a) { fM(o, a, a); }
static void inv25519(gf o, const gf in) {
    gf c;
    for (int a = 0; a < 16; a++) c[a] = in[a];
    for (int a = 253; a >= 0; a--) { fS(c, c); if (a != 2 && a != 4) fM(c, c, in); }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}
void x25519(u8 q[32], const u8 n[32], const u8 p[32]) {
    u8 z[32]; int64_t x[80]; gf a, b, c, d, e, f;
    for (int i = 0; i < 31; i++) z[i] = n[i];
    z[31] = (n[31] & 127) | 64; z[0] &= 248;
    unpack25519(x, p);
    for (int i = 0; i < 16; i++) { b[i] = x[i]; d[i] = a[i] = c[i] = 0; }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r); sel25519(c, d, r);
        fA(e, a, c); fZ(a, a, c); fA(c, b, d); fZ(b, b, d); fS(d, e); fS(f, a); fM(a, c, a); fM(c, b, e);
        fA(e, a, c); fZ(a, a, c); fS(b, a); fZ(c, d, f); fM(a, c, gf121665); fA(a, a, d); fM(c, c, a);
        fM(a, d, f); fM(d, b, x); fS(b, e);
        sel25519(a, b, r); sel25519(c, d, r);
    }
    for (int i = 0; i < 16; i++) { x[i + 16] = a[i]; x[i + 32] = c[i]; x[i + 48] = b[i]; x[i + 64] = d[i]; }
    inv25519(x + 32, x + 32);
    fM(x + 16, x + 16, x + 32);
    pack25519(q, x + 16);
    wipe(z, 32); wipe(x, sizeof x); wipe(a, sizeof a); wipe(b, sizeof b); wipe(c, sizeof c); wipe(d, sizeof d);
}
void x25519_base(u8 out[32], const u8 scalar[32]) {
    u8 nine[32]; mset(nine, 0, 32); nine[0] = 9;
    x25519(out, scalar, nine);
}

/* =========================== big numbers (Montgomery) =========================== */
#define BN_MAX 130                     /* 32-bit words: up to 4160-bit RSA keys */
struct mont { u32 m[BN_MAX]; u32 r2[BN_MAX]; int n; u32 minv; };

static void bn_from_bytes(u32 *r, int n, const u8 *b, int blen) {   /* big-endian bytes -> n words */
    for (int i = 0; i < n; i++) r[i] = 0;
    for (int i = 0; i < blen; i++) {
        int bit = blen - 1 - i;                       /* byte position from the right */
        if (bit / 4 < n) r[bit / 4] |= (u32)b[i] << (8 * (bit & 3));
    }
}
static void bn_to_bytes(u8 *b, int blen, const u32 *r, int n) {
    for (int i = 0; i < blen; i++) { int bit = blen - 1 - i; b[i] = bit / 4 < n ? (u8)(r[bit / 4] >> (8 * (bit & 3))) : 0; }
}
static int bn_cmp(const u32 *a, const u32 *b, int n) {
    for (int i = n - 1; i >= 0; i--) if (a[i] != b[i]) return a[i] > b[i] ? 1 : -1;
    return 0;
}
static u32 bn_sub(u32 *r, const u32 *a, const u32 *b, int n) {     /* r = a - b, returns the borrow */
    u32 br = 0;
    for (int i = 0; i < n; i++) { u64 d = (u64)a[i] - b[i] - br; r[i] = (u32)d; br = (u32)(d >> 32) & 1; }
    return br;
}
static u32 bn_add(u32 *r, const u32 *a, const u32 *b, int n) {
    u32 c = 0;
    for (int i = 0; i < n; i++) { u64 s = (u64)a[i] + b[i] + c; r[i] = (u32)s; c = (u32)(s >> 32); }
    return c;
}
static int bn_is_zero(const u32 *a, int n) { u32 x = 0; for (int i = 0; i < n; i++) x |= a[i]; return x == 0; }
static int mont_setup(struct mont *M, const u8 *mod, int mlen) {
    while (mlen > 0 && !*mod) { mod++; mlen--; }
    int n = (mlen + 3) / 4;
    if (n < 1 || n > BN_MAX || !(mod[mlen - 1] & 1)) return 0;   /* must be odd */
    M->n = n;
    bn_from_bytes(M->m, n, mod, mlen);
    u32 x = M->m[0];                                   /* Newton: x = m^-1 mod 2^32 */
    for (int i = 0; i < 5; i++) x *= 2 - M->m[0] * x;
    M->minv = 0 - x;
    /* R^2 mod m, by doubling 1 a total of 64n times */
    u32 *r = M->r2;
    for (int i = 0; i < n; i++) r[i] = 0;
    r[0] = 1;
    for (int k = 0; k < 64 * n; k++) {
        u32 top = r[n - 1] >> 31;
        for (int i = n - 1; i > 0; i--) r[i] = (r[i] << 1) | (r[i - 1] >> 31);
        r[0] <<= 1;
        if (top || bn_cmp(r, M->m, n) >= 0) bn_sub(r, r, M->m, n);
    }
    return 1;
}
static void mont_mul(u32 *res, const u32 *a, const u32 *b, const struct mont *M) {
    int n = M->n;
    u32 t[BN_MAX + 2];
    for (int i = 0; i < n + 2; i++) t[i] = 0;
    for (int i = 0; i < n; i++) {
        u64 c = 0;
        for (int j = 0; j < n; j++) { c = (u64)t[j] + (u64)a[j] * b[i] + (c >> 32); t[j] = (u32)c; }
        c = (u64)t[n] + (c >> 32); t[n] = (u32)c; t[n + 1] = (u32)(c >> 32);
        u32 m = t[0] * M->minv;
        c = (u64)t[0] + (u64)m * M->m[0];
        for (int j = 1; j < n; j++) { c = (u64)t[j] + (u64)m * M->m[j] + (c >> 32); t[j - 1] = (u32)c; }
        c = (u64)t[n] + (c >> 32); t[n - 1] = (u32)c;
        t[n] = t[n + 1] + (u32)(c >> 32);
    }
    if (t[n] || bn_cmp(t, M->m, n) >= 0) bn_sub(t, t, M->m, n);
    for (int i = 0; i < n; i++) res[i] = t[i];
}
static void to_mont(u32 *r, const u32 *a, const struct mont *M) { mont_mul(r, a, M->r2, M); }
static void from_mont(u32 *r, const u32 *a, const struct mont *M) {
    u32 one[BN_MAX]; for (int i = 0; i < M->n; i++) one[i] = 0; one[0] = 1;
    mont_mul(r, a, one, M);
}
/* r = a^e mod m; a in normal form (< m), e big-endian bytes. r in normal form. */
static void mont_pow(u32 *r, const u32 *a, const u8 *e, int elen, const struct mont *M) {
    u32 am[BN_MAX], x[BN_MAX], one[BN_MAX];
    int n = M->n;
    for (int i = 0; i < n; i++) one[i] = 0;
    one[0] = 1;
    to_mont(am, a, M);
    to_mont(x, one, M);
    for (int i = 0; i < elen; i++)
        for (int b = 7; b >= 0; b--) {
            mont_mul(x, x, x, M);
            if ((e[i] >> b) & 1) mont_mul(x, x, am, M);
        }
    from_mont(r, x, M);
}

/* =========================== RSA =========================== */
static struct mont rsa_m;                                   /* big: kept off the stack */
static int rsa_public(const u8 *n, int nlen, const u8 *e, int elen, const u8 *sig, int slen, u8 *em, int *emlen) {
    while (nlen > 0 && !*n) { n++; nlen--; }
    while (slen > 0 && !*sig) { sig++; slen--; }
    if (nlen < 128 || nlen > 4 * BN_MAX || slen > nlen || elen < 1 || elen > 8) return 0;   /* >= 1024-bit keys */
    if (!mont_setup(&rsa_m, n, nlen)) return 0;
    static u32 s[BN_MAX], m[BN_MAX];
    bn_from_bytes(s, rsa_m.n, sig, slen);
    if (bn_cmp(s, rsa_m.m, rsa_m.n) >= 0) return 0;
    mont_pow(m, s, e, elen, &rsa_m);
    bn_to_bytes(em, nlen, m, rsa_m.n);
    *emlen = nlen;
    return 1;
}
static const u8 DI256[] = { 0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20 };
static const u8 DI384[] = { 0x30,0x41,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02,0x05,0x00,0x04,0x30 };
static const u8 DI512[] = { 0x30,0x51,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03,0x05,0x00,0x04,0x40 };
int rsa_pkcs1_verify(const u8 *n, int nlen, const u8 *e, int elen, const u8 *sig, int slen, int hash_id, const u8 *hash) {
    static u8 em[4 * BN_MAX];
    int k;
    if (!rsa_public(n, nlen, e, elen, sig, slen, em, &k)) return 0;
    const u8 *di = hash_id == 1 ? DI256 : hash_id == 2 ? DI384 : hash_id == 3 ? DI512 : 0;
    int hl = hash_id == 1 ? 32 : hash_id == 2 ? 48 : 64;
    if (!di) return 0;
    int tlen = 19 + hl;
    if (k < tlen + 11) return 0;
    /* 00 01 FF..FF 00 DigestInfo hash */
    if (em[0] != 0 || em[1] != 1) return 0;
    for (int i = 2; i < k - tlen - 1; i++) if (em[i] != 0xff) return 0;
    if (em[k - tlen - 1] != 0) return 0;
    if (!ct_equal(em + k - tlen, di, 19)) return 0;
    return ct_equal(em + k - hl, hash, hl);
}
int rsa_pss_verify(const u8 *n, int nlen, const u8 *e, int elen, const u8 *sig, int slen, int hash_id, const u8 *hash) {
    static u8 em[4 * BN_MAX], db[4 * BN_MAX];
    int k;
    if (!rsa_public(n, nlen, e, elen, sig, slen, em, &k)) return 0;
    int hl = hash_id == 1 ? 32 : hash_id == 2 ? 48 : hash_id == 3 ? 64 : 0;
    if (!hl) return 0;
    /* modBits = bits of n; emBits = modBits - 1; emLen = ceil(emBits / 8) */
    while (nlen > 0 && !*n) { n++; nlen--; }
    int top = n[0], bits = 0; while (top) { bits++; top >>= 1; }
    int modbits = (nlen - 1) * 8 + bits, embits = modbits - 1, emlen = (embits + 7) / 8;
    const u8 *EM = em + (k - emlen);                    /* when embits is a multiple of 8, em starts with a 00 */
    if (k - emlen == 1 && em[0] != 0) return 0;
    if (emlen < 2 * hl + 2 || EM[emlen - 1] != 0xbc) return 0;
    int dblen = emlen - hl - 1;
    const u8 *H = EM + dblen;
    int zbits = 8 * emlen - embits;
    if (EM[0] & (0xff << (8 - zbits))) return 0;
    /* dbMask = MGF1(H, dblen) */
    u8 blk[64 + 4], d[64];
    for (int off = 0, ctr = 0; off < dblen; off += hl, ctr++) {
        mcpy(blk, H, hl); put_be32(blk + hl, (u32)ctr);
        hash_any(hash_id, blk, hl + 4, d);
        for (int i = 0; i < hl && off + i < dblen; i++) db[off + i] = EM[off + i] ^ d[i];
    }
    db[0] &= 0xff >> zbits;
    int ps = dblen - hl - 1;                             /* salt length = hash length */
    for (int i = 0; i < ps; i++) if (db[i]) return 0;
    if (db[ps] != 1) return 0;
    u8 mp[8 + 64 + 64];
    mset(mp, 0, 8); mcpy(mp + 8, hash, hl); mcpy(mp + 8 + hl, db + dblen - hl, hl);
    hash_any(hash_id, mp, 8 + 2 * hl, d);
    return ct_equal(d, H, hl);
}

/* =========================== ECDSA (P-256, P-384) =========================== */
static const u8 P256_P[] = { 0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff };
static const u8 P256_N[] = { 0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51 };
static const u8 P256_B[] = { 0x5a,0xc6,0x35,0xd8,0xaa,0x3a,0x93,0xe7,0xb3,0xeb,0xbd,0x55,0x76,0x98,0x86,0xbc,0x65,0x1d,0x06,0xb0,0xcc,0x53,0xb0,0xf6,0x3b,0xce,0x3c,0x3e,0x27,0xd2,0x60,0x4b };
static const u8 P256_GX[] = { 0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,0xf8,0xbc,0xe6,0xe5,0x63,0xa4,0x40,0xf2,0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96 };
static const u8 P256_GY[] = { 0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,0x8e,0xe7,0xeb,0x4a,0x7c,0x0f,0x9e,0x16,0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5 };
static const u8 P384_P[] = { 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xfe,0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff };
static const u8 P384_N[] = { 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xc7,0x63,0x4d,0x81,0xf4,0x37,0x2d,0xdf,0x58,0x1a,0x0d,0xb2,0x48,0xb0,0xa7,0x7a,0xec,0xec,0x19,0x6a,0xcc,0xc5,0x29,0x73 };
static const u8 P384_B[] = { 0xb3,0x31,0x2f,0xa7,0xe2,0x3e,0xe7,0xe4,0x98,0x8e,0x05,0x6b,0xe3,0xf8,0x2d,0x19,0x18,0x1d,0x9c,0x6e,0xfe,0x81,0x41,0x12,0x03,0x14,0x08,0x8f,0x50,0x13,0x87,0x5a,0xc6,0x56,0x39,0x8d,0x8a,0x2e,0xd1,0x9d,0x2a,0x85,0xc8,0xed,0xd3,0xec,0x2a,0xef };
static const u8 P384_GX[] = { 0xaa,0x87,0xca,0x22,0xbe,0x8b,0x05,0x37,0x8e,0xb1,0xc7,0x1e,0xf3,0x20,0xad,0x74,0x6e,0x1d,0x3b,0x62,0x8b,0xa7,0x9b,0x98,0x59,0xf7,0x41,0xe0,0x82,0x54,0x2a,0x38,0x55,0x02,0xf2,0x5d,0xbf,0x55,0x29,0x6c,0x3a,0x54,0x5e,0x38,0x72,0x76,0x0a,0xb7 };
static const u8 P384_GY[] = { 0x36,0x17,0xde,0x4a,0x96,0x26,0x2c,0x6f,0x5d,0x9e,0x98,0xbf,0x92,0x92,0xdc,0x29,0xf8,0xf4,0x1d,0xbd,0x28,0x9a,0x14,0x7c,0xe9,0xda,0x31,0x13,0xb5,0xf0,0xb8,0xc0,0x0a,0x60,0xb1,0xce,0x1d,0x7e,0x81,0x9d,0x7a,0x43,0x1d,0x7c,0x90,0xea,0x0e,0x5f };

#define EW 12                                   /* words in an EC number (enough for P-384) */
struct pt { u32 x[EW], y[EW], z[EW]; };          /* Jacobian, in Montgomery form; z = 0 is the point at infinity */
static struct mont FP, FN;
static int ew;                                   /* words for the current curve */
static void fadd(u32 *r, const u32 *a, const u32 *b) {
    u32 c = bn_add(r, a, b, ew);
    if (c || bn_cmp(r, FP.m, ew) >= 0) bn_sub(r, r, FP.m, ew);
}
static void fsub(u32 *r, const u32 *a, const u32 *b) {
    if (bn_sub(r, a, b, ew)) bn_add(r, r, FP.m, ew);
}
static void fmul(u32 *r, const u32 *a, const u32 *b) { mont_mul(r, a, b, &FP); }
static void pt_double(struct pt *r, const struct pt *p) {
    if (bn_is_zero(p->z, ew) || bn_is_zero(p->y, ew)) { *r = *p; for (int i = 0; i < ew; i++) r->z[i] = 0; return; }
    u32 delta[EW], gamma[EW], beta[EW], alpha[EW], t1[EW], t2[EW], x3[EW], y3[EW], z3[EW];
    fmul(delta, p->z, p->z);
    fmul(gamma, p->y, p->y);
    fmul(beta, p->x, gamma);
    fsub(t1, p->x, delta); fadd(t2, p->x, delta); fmul(alpha, t1, t2);
    fadd(t1, alpha, alpha); fadd(alpha, t1, alpha);               /* alpha = 3 (x - delta)(x + delta) */
    fmul(x3, alpha, alpha);
    fadd(t1, beta, beta); fadd(t1, t1, t1); fadd(t2, t1, t1);      /* t1 = 4 beta, t2 = 8 beta */
    fsub(x3, x3, t2);
    fadd(z3, p->y, p->z); fmul(z3, z3, z3); fsub(z3, z3, gamma); fsub(z3, z3, delta);
    fsub(t1, t1, x3); fmul(y3, alpha, t1);
    fmul(t2, gamma, gamma); fadd(t2, t2, t2); fadd(t2, t2, t2); fadd(t2, t2, t2);   /* 8 gamma^2 */
    fsub(y3, y3, t2);
    for (int i = 0; i < ew; i++) { r->x[i] = x3[i]; r->y[i] = y3[i]; r->z[i] = z3[i]; }
}
static void pt_add(struct pt *r, const struct pt *p, const struct pt *q) {
    if (bn_is_zero(p->z, ew)) { *r = *q; return; }
    if (bn_is_zero(q->z, ew)) { *r = *p; return; }
    u32 z1z1[EW], z2z2[EW], u1[EW], u2[EW], s1[EW], s2[EW], h[EW], rr[EW], h2[EW], h3[EW], u1h2[EW], x3[EW], y3[EW], z3[EW], t[EW];
    fmul(z1z1, p->z, p->z); fmul(z2z2, q->z, q->z);
    fmul(u1, p->x, z2z2); fmul(u2, q->x, z1z1);
    fmul(s1, p->y, q->z); fmul(s1, s1, z2z2);
    fmul(s2, q->y, p->z); fmul(s2, s2, z1z1);
    fsub(h, u2, u1); fsub(rr, s2, s1);
    if (bn_is_zero(h, ew)) {
        if (bn_is_zero(rr, ew)) { pt_double(r, p); return; }
        for (int i = 0; i < ew; i++) r->z[i] = 0;
        return;
    }
    fmul(h2, h, h); fmul(h3, h, h2); fmul(u1h2, u1, h2);
    fmul(x3, rr, rr); fsub(x3, x3, h3); fsub(x3, x3, u1h2); fsub(x3, x3, u1h2);
    fsub(t, u1h2, x3); fmul(y3, rr, t); fmul(t, s1, h3); fsub(y3, y3, t);
    fmul(z3, p->z, q->z); fmul(z3, z3, h);
    for (int i = 0; i < ew; i++) { r->x[i] = x3[i]; r->y[i] = y3[i]; r->z[i] = z3[i]; }
}
static int bit_at(const u32 *k, int i) { return (k[i >> 5] >> (i & 31)) & 1; }
int ecdsa_verify(int curve, const u8 *pub, int plen, const u8 *hash, int hlen, const u8 *r, int rlen, const u8 *s, int slen) {
    const u8 *P, *N, *B, *GX, *GY; int bytes;
    if (curve == 256) { P = P256_P; N = P256_N; B = P256_B; GX = P256_GX; GY = P256_GY; bytes = 32; }
    else if (curve == 384) { P = P384_P; N = P384_N; B = P384_B; GX = P384_GX; GY = P384_GY; bytes = 48; }
    else return 0;
    if (plen != 1 + 2 * bytes || pub[0] != 4) return 0;
    while (rlen > 0 && !*r) { r++; rlen--; }
    while (slen > 0 && !*s) { s++; slen--; }
    if (rlen < 1 || slen < 1 || rlen > bytes || slen > bytes) return 0;
    if (!mont_setup(&FP, P, bytes) || !mont_setup(&FN, N, bytes)) return 0;
    ew = FP.n;
    u32 rv[EW], sv[EW], e[EW], w[EW], u1[EW], u2[EW], t[EW];
    bn_from_bytes(rv, ew, r, rlen); bn_from_bytes(sv, ew, s, slen);
    if (bn_cmp(rv, FN.m, ew) >= 0 || bn_cmp(sv, FN.m, ew) >= 0) return 0;
    /* e = the leftmost bits of the hash, reduced mod n */
    bn_from_bytes(e, ew, hash, hlen > bytes ? bytes : hlen);
    if (bn_cmp(e, FN.m, ew) >= 0) bn_sub(e, e, FN.m, ew);
    /* w = s^-1 mod n (n is prime: s^(n-2)) */
    u8 nm2[48]; mcpy(nm2, N, bytes);
    for (int i = bytes - 1; i >= 0; i--) { if (nm2[i] >= 2) { nm2[i] -= 2; break; } nm2[i] -= 2; }   /* n is odd: no deep borrow */
    mont_pow(w, sv, nm2, bytes, &FN);
    /* u1 = e w, u2 = r w (mod n) */
    to_mont(t, e, &FN); mont_mul(u1, t, w, &FN);    /* (e R)(w) R^-1 = e w */
    to_mont(t, rv, &FN); mont_mul(u2, t, w, &FN);
    /* the public key point, checked to be on the curve: y^2 = x^3 - 3x + b */
    struct pt G, Q, GQ, acc;
    u32 tmp[EW], one[EW], bb[EW];
    for (int i = 0; i < ew; i++) one[i] = 0;
    one[0] = 1;
    bn_from_bytes(tmp, ew, GX, bytes); to_mont(G.x, tmp, &FP);
    bn_from_bytes(tmp, ew, GY, bytes); to_mont(G.y, tmp, &FP);
    to_mont(G.z, one, &FP);
    bn_from_bytes(tmp, ew, pub + 1, bytes); if (bn_cmp(tmp, FP.m, ew) >= 0) return 0; to_mont(Q.x, tmp, &FP);
    bn_from_bytes(tmp, ew, pub + 1 + bytes, bytes); if (bn_cmp(tmp, FP.m, ew) >= 0) return 0; to_mont(Q.y, tmp, &FP);
    to_mont(Q.z, one, &FP);
    bn_from_bytes(tmp, ew, B, bytes); to_mont(bb, tmp, &FP);
    u32 lhs[EW], rhs[EW];
    fmul(lhs, Q.y, Q.y);
    fmul(rhs, Q.x, Q.x); fmul(rhs, rhs, Q.x);
    fsub(rhs, rhs, Q.x); fsub(rhs, rhs, Q.x); fsub(rhs, rhs, Q.x); fadd(rhs, rhs, bb);
    if (bn_cmp(lhs, rhs, ew) != 0) return 0;
    /* u1 G + u2 Q, both at once (Shamir's trick) */
    pt_add(&GQ, &G, &Q);
    for (int i = 0; i < ew; i++) acc.x[i] = acc.y[i] = acc.z[i] = 0;
    for (int i = 32 * ew - 1; i >= 0; i--) {
        pt_double(&acc, &acc);
        int a = bit_at(u1, i), b = bit_at(u2, i);
        if (a && b) pt_add(&acc, &acc, &GQ);
        else if (a) pt_add(&acc, &acc, &G);
        else if (b) pt_add(&acc, &acc, &Q);
    }
    if (bn_is_zero(acc.z, ew)) return 0;
    /* x = X / Z^2 */
    u32 zi[EW], z2[EW], x[EW];
    u8 pm2[48]; mcpy(pm2, P, bytes);
    for (int i = bytes - 1; i >= 0; i--) { if (pm2[i] >= 2) { pm2[i] -= 2; break; } pm2[i] -= 2; }
    from_mont(tmp, acc.z, &FP);
    mont_pow(zi, tmp, pm2, bytes, &FP);                  /* normal form */
    to_mont(zi, zi, &FP);
    fmul(z2, zi, zi);
    fmul(x, acc.x, z2);
    from_mont(x, x, &FP);
    if (bn_cmp(x, FN.m, ew) >= 0) bn_sub(x, x, FN.m, ew);
    return bn_cmp(x, rv, ew) == 0;
}

/* =========================== ECDH on P-256 (key exchange) =========================== */
/* Used when a server doesn't offer X25519. The scalar walk is a Montgomery ladder with
   masked swaps, so it does the same steps whatever the secret bits are. */
static void pt_cswap(struct pt *a, struct pt *b, u32 bit) {
    u32 m = 0 - bit;
    for (int i = 0; i < EW; i++) {
        u32 t = m & (a->x[i] ^ b->x[i]); a->x[i] ^= t; b->x[i] ^= t;
        t = m & (a->y[i] ^ b->y[i]); a->y[i] ^= t; b->y[i] ^= t;
        t = m & (a->z[i] ^ b->z[i]); a->z[i] ^= t; b->z[i] ^= t;
    }
}
/* out = k * (px, py) on P-256, affine; 0 if the point is not on the curve or the result is infinity */
static int p256_mul(u8 out[65], const u8 k[32], const u8 *pt65) {
    if (pt65[0] != 4) return 0;
    if (!mont_setup(&FP, P256_P, 32) || !mont_setup(&FN, P256_N, 32)) return 0;
    ew = FP.n;
    u32 tmp[EW], one[EW], bb[EW], lhs[EW], rhs[EW];
    struct pt P, R0, R1;
    for (int i = 0; i < EW; i++) one[i] = 0;
    one[0] = 1;
    bn_from_bytes(tmp, ew, pt65 + 1, 32); if (bn_cmp(tmp, FP.m, ew) >= 0) return 0; to_mont(P.x, tmp, &FP);
    bn_from_bytes(tmp, ew, pt65 + 33, 32); if (bn_cmp(tmp, FP.m, ew) >= 0) return 0; to_mont(P.y, tmp, &FP);
    to_mont(P.z, one, &FP);
    bn_from_bytes(tmp, ew, P256_B, 32); to_mont(bb, tmp, &FP);
    fmul(lhs, P.y, P.y);
    fmul(rhs, P.x, P.x); fmul(rhs, rhs, P.x);
    fsub(rhs, rhs, P.x); fsub(rhs, rhs, P.x); fsub(rhs, rhs, P.x); fadd(rhs, rhs, bb);
    if (bn_cmp(lhs, rhs, ew) != 0) return 0;               /* not on the curve: refuse (invalid-curve attacks) */
    for (int i = 0; i < EW; i++) R0.x[i] = R0.y[i] = R0.z[i] = 0;
    R1 = P;
    u32 kw[EW]; bn_from_bytes(kw, ew, k, 32);
    for (int i = 255; i >= 0; i--) {
        u32 b = bit_at(kw, i);
        pt_cswap(&R0, &R1, b);
        pt_add(&R1, &R0, &R1);
        pt_double(&R0, &R0);
        pt_cswap(&R0, &R1, b);
    }
    wipe(kw, sizeof kw);
    if (bn_is_zero(R0.z, ew)) return 0;
    u32 zi[EW], z2[EW], z3[EW], x[EW], y[EW];
    u8 pm2[32]; mcpy(pm2, P256_P, 32); pm2[31] -= 2;
    from_mont(tmp, R0.z, &FP);
    mont_pow(zi, tmp, pm2, 32, &FP);
    to_mont(zi, zi, &FP);
    fmul(z2, zi, zi); fmul(z3, z2, zi);
    fmul(x, R0.x, z2); fmul(y, R0.y, z3);
    from_mont(x, x, &FP); from_mont(y, y, &FP);
    out[0] = 4; bn_to_bytes(out + 1, 32, x, ew); bn_to_bytes(out + 33, 32, y, ew);
    wipe(&R0, sizeof R0); wipe(&R1, sizeof R1);
    return 1;
}
static const u8 P256_G65[65] = { 4,
    0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,0xf8,0xbc,0xe6,0xe5,0x63,0xa4,0x40,0xf2,0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96,
    0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,0x8e,0xe7,0xeb,0x4a,0x7c,0x0f,0x9e,0x16,0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5 };
int p256_scalar_ok(const u8 k[32]) {          /* 1 <= k < n */
    int zero = 1, less = 0, decided = 0;
    for (int i = 0; i < 32; i++) {
        if (k[i]) zero = 0;
        if (!decided && k[i] != P256_N[i]) { less = k[i] < P256_N[i]; decided = 1; }
    }
    return !zero && less;
}
int p256_public(u8 pub[65], const u8 priv[32]) { return p256_scalar_ok(priv) && p256_mul(pub, priv, P256_G65); }
int p256_ecdh(u8 shared[32], const u8 priv[32], const u8 *peer, int plen) {
    u8 r[65];
    if (plen != 65 || !p256_scalar_ok(priv) || !p256_mul(r, priv, peer)) return 0;
    mcpy(shared, r + 1, 32);
    wipe(r, 65);
    return 1;
}

/* =========================== TLS 1.2's PRF (P_SHA256) =========================== */
void tls12_prf(const u8 *secret, int slen, const char *label, const u8 *seed, int seedlen, u8 *out, int olen) {
    u8 ls[96], a[32], buf[32 + 96], h[32];
    int ll = 0; while (label[ll]) ll++;
    mcpy(ls, label, ll); mcpy(ls + ll, seed, seedlen);
    int n = ll + seedlen;
    hmac_sha256(secret, slen, ls, n, a);                    /* A(1) */
    for (int done = 0; done < olen; ) {
        mcpy(buf, a, 32); mcpy(buf + 32, ls, n);
        hmac_sha256(secret, slen, buf, 32 + n, h);
        int k = olen - done < 32 ? olen - done : 32;
        mcpy(out + done, h, k); done += k;
        hmac_sha256(secret, slen, a, 32, a);                 /* A(i+1) */
    }
    wipe(h, 32); wipe(a, 32); wipe(buf, sizeof buf);
}


/* =========================== SHA-1 (OCSP certificate IDs, and password ZIPs' PBKDF2) =========================== */
static void sha1_block(u32 h[5], const u8 *blk) {
    u32 w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 16; i++) w[i] = be32(blk + 4 * i);
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        u32 f, kk;
        if (i < 20) { f = (b & c) | (~b & d); kk = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; kk = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); kk = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; kk = 0xCA62C1D6; }
        u32 t = ROL(a, 5) + f + e + kk + w[i];
        e = d; d = c; c = ROL(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}
void sha1_init(struct sha1 *c) {
    c->h[0] = 0x67452301; c->h[1] = 0xEFCDAB89; c->h[2] = 0x98BADCFE; c->h[3] = 0x10325476; c->h[4] = 0xC3D2E1F0;
    c->n = 0; c->total = 0;
}
void sha1_update(struct sha1 *c, const void *data, int len) {
    const u8 *p = data;
    c->total += (u32)len;
    while (len > 0) {
        if (c->n == 0 && len >= 64) { sha1_block(c->h, p); p += 64; len -= 64; continue; }
        int k = 64 - (int)c->n; if (k > len) k = len;
        mcpy(c->buf + c->n, p, k); c->n += (u32)k; p += k; len -= k;
        if (c->n == 64) { sha1_block(c->h, c->buf); c->n = 0; }
    }
}
void sha1_final(struct sha1 *c, u8 out[20]) {
    u32 total = c->total;
    u8 pad = 0x80, zero = 0, lenb[8];
    sha1_update(c, &pad, 1);
    while (c->n != 56) sha1_update(c, &zero, 1);
    put_be32(lenb, total >> 29); put_be32(lenb + 4, total << 3);
    sha1_update(c, lenb, 8);
    for (int i = 0; i < 5; i++) put_be32(out + 4 * i, c->h[i]);
}
void sha1(const void *data, int len, u8 out[20]) { struct sha1 c; sha1_init(&c); sha1_update(&c, data, len); sha1_final(&c, out); }

/* HMAC-SHA1, split so PBKDF2 can reuse the keyed start (2 blocks per round instead of 4) */
static void hmac_sha1_start(const u8 *key, int klen, struct sha1 *in, struct sha1 *out) {
    u8 k[64], pad[64];
    mset(k, 0, 64);
    if (klen > 64) sha1(key, klen, k); else mcpy(k, key, klen);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    sha1_init(in); sha1_update(in, pad, 64);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    sha1_init(out); sha1_update(out, pad, 64);
    wipe(k, 64); wipe(pad, 64);
}
static void hmac_sha1_end(const struct sha1 *in0, const struct sha1 *out0, const void *data, int len, u8 mac[20]) {
    struct sha1 in = *in0, out = *out0; u8 ih[20];
    sha1_update(&in, data, len); sha1_final(&in, ih);
    sha1_update(&out, ih, 20); sha1_final(&out, mac);
}
void hmac_sha1(const u8 *key, int klen, const void *data, int len, u8 out[20]) {
    struct sha1 in, o; hmac_sha1_start(key, klen, &in, &o); hmac_sha1_end(&in, &o, data, len, out);
}
/* PBKDF2 with HMAC-SHA1 (RFC 8018): WinZip AES turns a password into keys with it. */
void pbkdf2_sha1(const u8 *pw, int pwlen, const u8 *salt, int slen, int iters, u8 *out, int outlen) {
    struct sha1 in, o;
    hmac_sha1_start(pw, pwlen, &in, &o);
    u8 blk[68], u[20], t[20];
    for (int b = 1, done = 0; done < outlen; b++) {
        int sl = slen > 64 ? 64 : slen;
        mcpy(blk, salt, sl); put_be32(blk + sl, (u32)b);
        hmac_sha1_end(&in, &o, blk, sl + 4, u); mcpy(t, u, 20);
        for (int i = 1; i < iters; i++) { hmac_sha1_end(&in, &o, u, 20, u); for (int j = 0; j < 20; j++) t[j] ^= u[j]; }
        int k = outlen - done < 20 ? outlen - done : 20;
        mcpy(out + done, t, k); done += k;
    }
    wipe(&in, sizeof in); wipe(&o, sizeof o); wipe(u, 20); wipe(t, 20);
}

/* =========================== AES with 128-, 192- or 256-bit keys (password ZIPs use 256) =========================== */
void aes_init(struct aes *a, const u8 *key, int klen) {
    int nk = klen / 4; a->nr = nk + 6;
    int total = 16 * (a->nr + 1);
    mcpy(a->rk, key, klen);
    u8 rcon = 1;
    for (int i = klen; i < total; i += 4) {
        u8 t[4]; mcpy(t, a->rk + i - 4, 4);
        if ((i / 4) % nk == 0) {
            u8 x = t[0]; t[0] = SBOX[t[1]] ^ rcon; t[1] = SBOX[t[2]]; t[2] = SBOX[t[3]]; t[3] = SBOX[x];
            rcon = xt(rcon);
        } else if (nk > 6 && (i / 4) % nk == 4)
            for (int j = 0; j < 4; j++) t[j] = SBOX[t[j]];
        for (int j = 0; j < 4; j++) a->rk[i + j] = a->rk[i - klen + j] ^ t[j];
    }
}
void aes_encrypt(const struct aes *a, const u8 in[16], u8 out[16]) {
    u8 s[16], t[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ a->rk[i];
    for (int r = 1; r <= a->nr; r++) {
        for (int i = 0; i < 16; i++) t[i] = SBOX[s[(i + 4 * (i & 3)) & 15]];
        if (r < a->nr)
            for (int c = 0; c < 4; c++) {
                u8 *q = t + 4 * c, a0 = q[0], a1 = q[1], a2 = q[2], a3 = q[3], all = a0 ^ a1 ^ a2 ^ a3;
                q[0] ^= all ^ xt(a0 ^ a1); q[1] ^= all ^ xt(a1 ^ a2); q[2] ^= all ^ xt(a2 ^ a3); q[3] ^= all ^ xt(a3 ^ a0);
            }
        for (int i = 0; i < 16; i++) s[i] = t[i] ^ a->rk[16 * r + i];
    }
    mcpy(out, s, 16);
}
