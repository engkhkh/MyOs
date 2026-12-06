/* crypto.h - the cryptography under MyOS's https (TLS 1.3), written from scratch.
 * Plain C with no library calls, so the same file also builds on a PC for testing
 * against a known-good implementation (tests/crypto_test.py). */
#ifndef CRYPTO_H
#define CRYPTO_H
#include <stdint.h>

/* ---- hashes ---- */
struct sha256 { uint32_t h[8]; uint8_t buf[64]; uint32_t n, total_lo, total_hi; };
void sha256_init(struct sha256 *c);
void sha256_update(struct sha256 *c, const void *data, int len);
void sha256_final(struct sha256 *c, uint8_t out[32]);
void sha256(const void *data, int len, uint8_t out[32]);

struct sha512 { uint64_t h[8]; uint8_t buf[128]; uint32_t n; uint64_t total; int out_len; };
void sha512_init(struct sha512 *c);
void sha384_init(struct sha512 *c);
void sha512_update(struct sha512 *c, const void *data, int len);
void sha512_final(struct sha512 *c, uint8_t *out);      /* 64 bytes, or 48 for SHA-384 */
void sha384(const void *data, int len, uint8_t out[48]);
void sha512(const void *data, int len, uint8_t out[64]);

struct sha1 { uint32_t h[5]; uint8_t buf[64]; uint32_t n, total; };
void sha1_init(struct sha1 *c);
void sha1_update(struct sha1 *c, const void *data, int len);
void sha1_final(struct sha1 *c, uint8_t out[20]);
void sha1(const void *data, int len, uint8_t out[20]);   /* OCSP certificate IDs; password ZIPs */
void hmac_sha1(const uint8_t *key, int klen, const void *data, int len, uint8_t out[20]);
void pbkdf2_sha1(const uint8_t *pw, int pwlen, const uint8_t *salt, int slen, int iters, uint8_t *out, int outlen);
/* hash by id: 1 = SHA-256, 2 = SHA-384, 3 = SHA-512. Returns the length or 0. */
int  hash_any(int id, const void *data, int len, uint8_t *out);

void hmac_sha256(const uint8_t *key, int klen, const void *data, int len, uint8_t out[32]);
void hkdf_extract(const uint8_t *salt, int slen, const uint8_t *ikm, int ilen, uint8_t prk[32]);
void hkdf_expand(const uint8_t prk[32], const uint8_t *info, int ilen, uint8_t *out, int olen);
/* TLS 1.3's HKDF-Expand-Label (RFC 8446 7.1) */
void hkdf_expand_label(const uint8_t secret[32], const char *label, const uint8_t *ctx, int clen, uint8_t *out, int olen);

/* ---- ciphers (AEAD: encrypt in place, 16-byte tag) ---- */
void chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]);
void chacha20_poly1305_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, int alen,
                            uint8_t *data, int len, uint8_t tag[16]);
int  chacha20_poly1305_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, int alen,
                            uint8_t *data, int len, const uint8_t tag[16]);   /* 1 = genuine */

struct aes { uint8_t rk[240]; int nr; };    /* any key size (password ZIPs: 256 bits) */
void aes_init(struct aes *a, const uint8_t *key, int klen);
void aes_encrypt(const struct aes *a, const uint8_t in[16], uint8_t out[16]);
struct aes128 { uint8_t rk[176]; };
void aes128_init(struct aes128 *a, const uint8_t key[16]);
void aes128_encrypt(const struct aes128 *a, const uint8_t in[16], uint8_t out[16]);
void aes128_gcm_seal(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                     uint8_t *data, int len, uint8_t tag[16]);
int  aes128_gcm_open(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                     uint8_t *data, int len, const uint8_t tag[16]);

/* ---- key exchange ---- */
void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
void x25519_base(uint8_t out[32], const uint8_t scalar[32]);

/* P-256 ECDH (for servers without X25519). pub = 04 || X || Y. 1 = ok */
int  p256_scalar_ok(const uint8_t k[32]);
int  p256_public(uint8_t pub[65], const uint8_t priv[32]);
int  p256_ecdh(uint8_t shared[32], const uint8_t priv[32], const uint8_t *peer, int plen);
/* TLS 1.2's PRF with SHA-256 (RFC 5246 5); seed up to 64 bytes, label up to 32 */
void tls12_prf(const uint8_t *secret, int slen, const char *label, const uint8_t *seed, int seedlen, uint8_t *out, int olen);

/* ---- signatures (verify only). hash_id as in hash_any. 1 = valid ---- */
int rsa_pkcs1_verify(const uint8_t *n, int nlen, const uint8_t *e, int elen,
                     const uint8_t *sig, int slen, int hash_id, const uint8_t *hash);
int rsa_pss_verify(const uint8_t *n, int nlen, const uint8_t *e, int elen,
                   const uint8_t *sig, int slen, int hash_id, const uint8_t *hash);
/* curve: 256 or 384. pub = 04 || X || Y. r, s: big-endian integers */
int ecdsa_verify(int curve, const uint8_t *pub, int plen, const uint8_t *hash, int hlen,
                 const uint8_t *r, int rlen, const uint8_t *s, int slen);

/* ---- small helpers ---- */
int  ct_equal(const void *a, const void *b, int n);     /* 1 if equal, in constant time */
void wipe(void *p, int n);
#endif
