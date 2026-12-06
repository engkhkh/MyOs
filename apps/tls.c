/* tls.c - a TLS client (1.3: RFC 8446; 1.2: RFC 5246) - what makes https:// private and genuine.
 *
 *  1. ClientHello: our half of an X25519 key exchange, the ciphers we know.
 *  2. ServerHello: the server's half -> a shared secret only the two ends know.
 *     From here on everything is encrypted (AES-128-GCM or ChaCha20-Poly1305).
 *  3. Certificate: who the server is; checked up to a root MyOS trusts (x509.c).
 *  4. CertificateVerify: the server signs everything so far with that certificate's
 *     key - so it really holds the key, and nobody changed the conversation.
 *  5. Finished (both ways): a MAC over the whole handshake.
 * Then requests and pages travel as encrypted records.
 *
 * Older servers that only speak TLS 1.2 get the 1.2 handshake instead: the same X25519
 * (or P-256) key exchange, signed by the server in ServerKeyExchange, keys from the
 * 1.2 PRF with the "extended master secret" fix, and AES-GCM or ChaCha20 records.
 * A server that speaks 1.3 can't be pushed down to 1.2: its hello would carry a
 * "DOWNGRD" mark (RFC 8446 4.1.3), which MyOS checks. */
#include "tls.h"
#include "crypto.h"
#ifdef TLS_DEBUG
#include <stdio.h>
#endif

typedef uint8_t u8;
typedef uint32_t u32;

int ecdsa_der_verify(int curve, const u8 *pub, int plen, const u8 *hash, int hlen, const u8 *sig, int slen);

static void mcpy(void *d, const void *s, int n) { u8 *a = d; const u8 *b = s; while (n-- > 0) *a++ = *b++; }
static int slen_(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void scpy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static void scat(char *d, const char *s, int max) { int n = slen_(d); scpy(d + n, s, max - n); }
static int fail(struct tls *t, const char *why) { if (!t->err[0]) scpy(t->err, why, sizeof t->err); t->closed = 1; return -1; }
static int get16(const u8 *p) { return p[0] << 8 | p[1]; }
static int get24(const u8 *p) { return p[0] << 16 | p[1] << 8 | p[2]; }

static struct sha256 transcript;
static void th_add(const u8 *msg, int len) { sha256_update(&transcript, msg, len); }
static void th_now(u8 out[32]) { struct sha256 c = transcript; sha256_final(&c, out); }

/* ---------------- records ---------------- */
static void derive_keys(struct tls *t, const u8 secret[32], int server) {
    u8 *key = server ? t->skey : t->ckey, *iv = server ? t->siv : t->civ;
    hkdf_expand_label(secret, "key", 0, 0, key, t->key_len);
    hkdf_expand_label(secret, "iv", 0, 0, iv, 12);
    if (server) t->sseq = 0; else t->cseq = 0;
}
static void nonce_for(const u8 iv[12], u32 seq, u8 out[12]) {
    mcpy(out, iv, 12);
    out[8] ^= (u8)(seq >> 24); out[9] ^= (u8)(seq >> 16); out[10] ^= (u8)(seq >> 8); out[11] ^= (u8)seq;
}
static int send_all(struct tls *t, const u8 *d, int n) {
    while (n > 0) {
        int k = t->io.send(t->io.ctx, d, n);
        if (k <= 0) { if (k < 0 || t->io.wait(t->io.ctx) < 0) return -1; continue; }
        d += k; n -= k;
    }
    return 0;
}
static u8 out_rec[TLS_REC_MAX];
static void seq_aad(u8 aad[13], u32 seq, int type, int len) {      /* TLS 1.2: record number, type, version, length */
    for (int i = 0; i < 4; i++) aad[i] = 0;
    aad[4] = (u8)(seq >> 24); aad[5] = (u8)(seq >> 16); aad[6] = (u8)(seq >> 8); aad[7] = (u8)seq;
    aad[8] = (u8)type; aad[9] = 3; aad[10] = 3; aad[11] = (u8)(len >> 8); aad[12] = (u8)len;
}
static int send_record(struct tls *t, int type, const u8 *data, int len, int encrypted) {
    u8 *r = out_rec;
    if (!encrypted) {
        r[0] = (u8)type; r[1] = 3; r[2] = type == 22 && !t->version ? 1 : 3; r[3] = (u8)(len >> 8); r[4] = (u8)len;
        mcpy(r + 5, data, len);
        return send_all(t, r, 5 + len);
    }
    if (t->version == 0x0303) {                       /* TLS 1.2 record */
        u8 aad[13], nonce[12]; u32 seq = t->cseq++;
        int ex = t->aes ? 8 : 0, clen = ex + len + 16;
        r[0] = (u8)type; r[1] = 3; r[2] = 3; r[3] = (u8)(clen >> 8); r[4] = (u8)clen;
        seq_aad(aad, seq, type, len);
        if (t->aes) { mcpy(nonce, t->civ, 4); mcpy(nonce + 4, aad, 8); mcpy(r + 5, aad, 8); }   /* salt + explicit record number */
        else nonce_for(t->civ, seq, nonce);
        mcpy(r + 5 + ex, data, len);
        if (t->aes) aes128_gcm_seal(t->ckey, nonce, aad, 13, r + 5 + ex, len, r + 5 + ex + len);
        else chacha20_poly1305_seal(t->ckey, nonce, aad, 13, r + 5, len, r + 5 + len);
        return send_all(t, r, 5 + clen);
    }
    int clen = len + 1 + 16;
    r[0] = 23; r[1] = 3; r[2] = 3; r[3] = (u8)(clen >> 8); r[4] = (u8)clen;
    mcpy(r + 5, data, len); r[5 + len] = (u8)type;
    u8 nonce[12]; nonce_for(t->civ, t->cseq++, nonce);
    if (t->aes) aes128_gcm_seal(t->ckey, nonce, r, 5, r + 5, len + 1, r + 5 + len + 1);
    else chacha20_poly1305_seal(t->ckey, nonce, r, 5, r + 5, len + 1, r + 5 + len + 1);
    return send_all(t, r, 5 + clen);
}
/* Pull bytes until a whole record is in t->rec. 1 = a record, 0 = not yet, -1 = closed. */
static int have_record(struct tls *t, int block) {
    for (;;) {
        if (t->rec_len >= 5) {
            int need = 5 + get16(t->rec + 3);
            if (need > TLS_REC_MAX) return fail(t, "The server sent a record that is too big.");
            if (t->rec_len >= need) return 1;
        }
        int k = t->io.recv(t->io.ctx, t->rec + t->rec_len, TLS_REC_MAX - t->rec_len);
        if (k < 0) return -1;
        if (k > 0) { t->rec_len += k; continue; }
        if (!block) return 0;
        if (t->io.wait(t->io.ctx) < 0) return fail(t, "The server stopped answering.");
    }
}
static void drop_record(struct tls *t) {
    int n = 5 + get16(t->rec + 3);
    for (int i = n; i < t->rec_len; i++) t->rec[i - n] = t->rec[i];
    t->rec_len -= n;
}
static const char *alert_text(int d) {
    switch (d) {
    case 40: return "the handshake failed - the server and MyOS have no cipher or key exchange in common";
    case 42: case 43: case 44: case 45: case 46: return "the server did not accept something about the connection";
    case 70: return "the server does not accept the TLS versions MyOS speaks (1.2 and 1.3)";
    case 71: return "the server wants stronger security";
    case 80: return "the server had an internal error";
    case 112: return "the server does not know this site name (SNI)";
    default: return "the server ended the connection";
    }
}
/* Decrypt the record in t->rec in place. Returns its inner type, data in *p / *n; -1 on error. */
static int open_record(struct tls *t, u8 **p, int *n) {
    u8 *r = t->rec; int len = get16(r + 3);
    if (t->version == 0x0303) {                                  /* TLS 1.2 */
        if (!t->s_enc) { *p = r + 5; *n = len; return r[0]; }
        int ex = t->aes ? 8 : 0;
        if (len < ex + 16) return fail(t, "The server sent a broken record.");
        u8 aad[13], nonce[12]; u32 seq = t->sseq++;
        int plen = len - ex - 16;
        seq_aad(aad, seq, r[0], plen);
        u8 *c = r + 5 + ex;
        int ok;
        if (t->aes) { mcpy(nonce, t->siv, 4); mcpy(nonce + 4, r + 5, 8); ok = aes128_gcm_open(t->skey, nonce, aad, 13, c, plen, c + plen); }
        else { nonce_for(t->siv, seq, nonce); ok = chacha20_poly1305_open(t->skey, nonce, aad, 13, c, plen, c + plen); }
        if (!ok) return fail(t, "A record from the server failed its integrity check - it was changed on the way.");
        *p = c; *n = plen;
        return r[0];
    }
    if (r[0] != 23) { *p = r + 5; *n = len; return r[0]; }      /* not encrypted (alerts, change_cipher_spec) */
    if (len < 17) return fail(t, "The server sent a broken record.");
    u8 nonce[12]; nonce_for(t->siv, t->sseq++, nonce);
    int ok = t->aes ? aes128_gcm_open(t->skey, nonce, r, 5, r + 5, len - 16, r + 5 + len - 16)
                                : chacha20_poly1305_open(t->skey, nonce, r, 5, r + 5, len - 16, r + 5 + len - 16);
    if (!ok) return fail(t, "A record from the server failed its integrity check - it was changed on the way.");
    int m = len - 16;
    while (m > 0 && r[5 + m - 1] == 0) m--;                  /* padding */
    if (m < 1) return fail(t, "The server sent an empty record.");
    *p = r + 5; *n = m - 1;
    return r[5 + m - 1];
}

/* ---------------- the handshake ---------------- */
static int cv_check(const struct x509 *leaf, int scheme, const u8 *sig, int slen) {
    u8 content[64 + 34 + 32], th[32], h[64];
    for (int i = 0; i < 64; i++) content[i] = 0x20;
    mcpy(content + 64, "TLS 1.3, server CertificateVerify", 33);
    content[97] = 0;
    th_now(th); mcpy(content + 98, th, 32);
    int hid = 0, kind = 0;
    switch (scheme) {
    case 0x0403: hid = 1; kind = 256; break;
    case 0x0503: hid = 2; kind = 384; break;
    case 0x0804: hid = 1; kind = 1; break;
    case 0x0805: hid = 2; kind = 1; break;
    case 0x0806: hid = 3; kind = 1; break;
    default: return 0;
    }
    int hl = hash_any(hid, content, 130, h);
#ifdef TLS_DEBUG
    fprintf(stderr, "cv scheme %04x key %d nlen %d elen %d slen %d\n", scheme, leaf->key_type, leaf->n_len, leaf->e_len, slen);
#endif
    if (kind == 1) return leaf->key_type == KEY_RSA && rsa_pss_verify(leaf->n, leaf->n_len, leaf->e, leaf->e_len, sig, slen, hid, h);
    if (kind == 256 && leaf->key_type == KEY_EC256) return ecdsa_der_verify(256, leaf->ec, leaf->ec_len, h, hl, sig, slen);
    if (kind == 384 && leaf->key_type == KEY_EC384) return ecdsa_der_verify(384, leaf->ec, leaf->ec_len, h, hl, sig, slen);
    return 0;
}
static struct x509 chain[8];
static const u8 HRR[32] = { 0xCF,0x21,0xAD,0x74,0xE5,0x9A,0x61,0x11,0xBE,0x1D,0x8C,0x02,0x1E,0x65,0xB8,0x91,
                            0xC2,0xA2,0x11,0x16,0x7A,0xBB,0x8C,0x5E,0x07,0x9E,0x09,0xE2,0xC8,0xA8,0x33,0x9C };

/* signatures in TLS 1.2's ServerKeyExchange (and the hash of what was signed) */
static int sig_check12(const struct x509 *leaf, int scheme, const u8 *data, int dlen, const u8 *sig, int slen) {
    int hid = 0, kind = 0;                                    /* kind: 1 PKCS#1, 2 PSS, 3 ECDSA */
    switch (scheme) {
    case 0x0401: hid = 1; kind = 1; break;
    case 0x0501: hid = 2; kind = 1; break;
    case 0x0601: hid = 3; kind = 1; break;
    case 0x0804: hid = 1; kind = 2; break;
    case 0x0805: hid = 2; kind = 2; break;
    case 0x0806: hid = 3; kind = 2; break;
    case 0x0403: hid = 1; kind = 3; break;
    case 0x0503: hid = 2; kind = 3; break;
    case 0x0603: hid = 3; kind = 3; break;
    default: return 0;
    }
    u8 h[64];
    int hl = hash_any(hid, data, dlen, h);
    if (kind == 1) return leaf->key_type == KEY_RSA && rsa_pkcs1_verify(leaf->n, leaf->n_len, leaf->e, leaf->e_len, sig, slen, hid, h);
    if (kind == 2) return leaf->key_type == KEY_RSA && rsa_pss_verify(leaf->n, leaf->n_len, leaf->e, leaf->e_len, sig, slen, hid, h);
    if (leaf->key_type == KEY_EC256) return ecdsa_der_verify(256, leaf->ec, leaf->ec_len, h, hl, sig, slen);
    if (leaf->key_type == KEY_EC384) return ecdsa_der_verify(384, leaf->ec, leaf->ec_len, h, hl, sig, slen);
    return 0;
}

static int nchain;
static u8 cl_random[32], sv_random[32], sid[32];
static u8 x_priv[32], x_pub[32], p_priv[32], p_pub[65];

static int alert_fail(struct tls *t, const u8 *p, int len) {
    char m[200];
    scpy(m, "The server refused the secure connection: ", 200);
    scat(m, alert_text(len >= 2 ? p[1] : 0), 200); scat(m, ".", 200);
    return fail(t, m);
}
/* The next whole handshake message (reading and decrypting records as needed).
   Returns its type; *m / *ml = body. Call hs_used() when done with it. */
static int next_hs(struct tls *t, u8 **m, int *ml) {
    for (;;) {
        if (t->hs_len >= 4 && t->hs_len >= 4 + get24(t->hs + 1)) { *m = t->hs + 4; *ml = get24(t->hs + 1); return t->hs[0]; }
        int r = have_record(t, 1);
        if (r <= 0) return fail(t, "The server closed the connection during the handshake.");
        u8 *p; int len;
        int type = open_record(t, &p, &len);
        if (type < 0) return -1;
        if (type == 21) { alert_fail(t, p, len); drop_record(t); return -1; }
        if (type == 22) {
            if (t->hs_len + len > TLS_HS_MAX) return fail(t, "The server's certificates are too big.");
            mcpy(t->hs + t->hs_len, p, len); t->hs_len += len;
        } else if (type == 20 && t->version == 0x0303) {      /* TLS 1.2 change_cipher_spec: encrypted from here */
            if (!t->c_enc) return fail(t, "The server switched to encryption too early.");
            t->s_enc = 1; t->sseq = 0;
        }
        drop_record(t);                                       /* (1.3 change_cipher_spec: ignored) */
    }
}
static void hs_used(struct tls *t, int to_transcript) {
    int used = 4 + get24(t->hs + 1);
    if (to_transcript) th_add(t->hs, used);
    for (int i = used; i < t->hs_len; i++) t->hs[i - used] = t->hs[i];
    t->hs_len -= used;
}
static int put_ext(u8 *b, int type, int len) { b[0] = (u8)(type >> 8); b[1] = (u8)type; b[2] = (u8)(len >> 8); b[3] = (u8)len; return 4; }
/* ClientHello offering TLS 1.3 and 1.2; key share for one group (X25519, or P-256 after a retry) */
static int build_ch(u8 *ch, const char *host, int group, const u8 *cookie, int clen) {
    int n = 0, hlen = slen_(host);
    ch[n++] = 1; n += 3;
    ch[n++] = 3; ch[n++] = 3;
    mcpy(ch + n, cl_random, 32); n += 32;
    ch[n++] = 32; mcpy(ch + n, sid, 32); n += 32;
    static const u8 suites[] = { 0x00,0x0e, 0x13,0x01, 0x13,0x03,                 /* TLS 1.3 */
                                 0xc0,0x2b, 0xc0,0x2f, 0xcc,0xa9, 0xcc,0xa8,     /* TLS 1.2: ECDHE + AES-GCM / ChaCha20 */
                                 0x00,0xff };                                    /* "secure renegotiation" */
    mcpy(ch + n, suites, sizeof suites); n += sizeof suites;
    ch[n++] = 1; ch[n++] = 0;
    int ext = n; n += 2;
    n += put_ext(ch + n, 0, hlen + 5);                                           /* server_name */
    ch[n++] = (u8)((hlen + 3) >> 8); ch[n++] = (u8)(hlen + 3); ch[n++] = 0;
    ch[n++] = (u8)(hlen >> 8); ch[n++] = (u8)hlen; mcpy(ch + n, host, hlen); n += hlen;
    static const u8 fixed[] = {
        0x00,0x0a, 0x00,0x08, 0x00,0x06, 0x00,0x1d, 0x00,0x17, 0x00,0x18,   /* supported_groups: x25519, P-256, P-384 */
                                                                        /* (P-384 listed so TLS 1.2 servers may use P-384
                                                                           certificates; as a key exchange it isn't offered) */
        0x00,0x0b, 0x00,0x02, 0x01, 0x00,                               /* ec_point_formats: uncompressed (1.2) */
        0x00,0x0d, 0x00,0x14, 0x00,0x12, 0x04,0x03, 0x05,0x03, 0x06,0x03, 0x08,0x04, 0x08,0x05, 0x08,0x06,
                   0x04,0x01, 0x05,0x01, 0x06,0x01,                     /* signature_algorithms */
        0x00,0x2b, 0x00,0x05, 0x04, 0x03,0x04, 0x03,0x03,               /* supported_versions: 1.3, 1.2 */
        0x00,0x17, 0x00,0x00,                                           /* extended_master_secret (1.2) */
        0x00,0x05, 0x00,0x05, 0x01, 0x00,0x00, 0x00,0x00,               /* status_request: staple an OCSP answer, please */
        0xff,0x01, 0x00,0x01, 0x00,                                     /* renegotiation_info (1.2) */
        0x00,0x10, 0x00,0x0b, 0x00,0x09, 0x08,'h','t','t','p','/','1','.','1' };   /* ALPN */
    mcpy(ch + n, fixed, sizeof fixed); n += sizeof fixed;
    if (cookie) { n += put_ext(ch + n, 44, clen + 2); ch[n++] = (u8)(clen >> 8); ch[n++] = (u8)clen; mcpy(ch + n, cookie, clen); n += clen; }
    int kl = group == 0x1d ? 32 : 65;
    n += put_ext(ch + n, 51, kl + 6);                                            /* key_share */
    ch[n++] = 0; ch[n++] = (u8)(kl + 4); ch[n++] = 0; ch[n++] = (u8)group; ch[n++] = 0; ch[n++] = (u8)kl;
    mcpy(ch + n, group == 0x1d ? x_pub : p_pub, kl); n += kl;
    ch[ext] = (u8)((n - ext - 2) >> 8); ch[ext + 1] = (u8)(n - ext - 2);
    ch[1] = 0; ch[2] = (u8)((n - 4) >> 8); ch[3] = (u8)(n - 4);
    return n;
}
static int new_p256_key(struct tls *t) {
    for (int tries = 0; tries < 8; tries++) {
        t->io.random(t->io.ctx, p_priv, 32);
        if (p256_public(p_pub, p_priv)) return 1;
    }
    return 0;
}
/* an OCSP answer the server stapled: "revoked" stops the connection; an answer we can't use is ignored
   (like browsers: no answer at all is the most common case) */
static int ocsp_staple(struct tls *t, const u8 *der, int len, int date, int time) {
    char why[80];
    int r = x509_ocsp_check(der, len, &chain[0], x509_leaf_issuer, date, time, why, sizeof why);
    if (r == OCSP_REVOKED) {
        char m[200];
        scpy(m, "The site's certificate was revoked by the authority that issued it (", 200);
        scat(m, why, 200); scat(m, "). Someone may be using a stolen or mistaken certificate.", 200);
        return fail(t, m);
    }
    t->ocsp = r == OCSP_GOOD ? 1 : -1;
    return 0;
}
/* the server's certificate list: TLS 1.3 has extensions after each certificate, 1.2 doesn't */
static int read_certs(struct tls *t, u8 *m, int ml, const char *host, const struct x509_store *roots, int date, int time) {
    static u8 certs[TLS_HS_MAX];                     /* kept: the parsed certificates point into it */
    mcpy(certs, m, ml); m = certs;
    u8 *q = m, *qe = m + ml;
    if (t->version == 0x0304) { if (ml < 1) return fail(t, "The server's certificate message was broken."); q += 1 + q[0]; }
    if (q + 3 > qe) return fail(t, "The server's certificate message was broken.");
    int listl = get24(q); q += 3;
    if (q + listl > qe) return fail(t, "The server's certificate message was broken.");
    qe = q + listl;
    nchain = 0;
    const u8 *staple = 0; int staple_len = 0;
    while (q + 3 <= qe && nchain < 8) {
        int dl = get24(q); q += 3;
        if (q + dl > qe) break;
        if (x509_parse(q, dl, &chain[nchain]) != 0) return fail(t, "The server's certificate could not be read.");
        nchain++;
        q += dl;
        if (t->version == 0x0304) {                          /* per-certificate extensions: the leaf's may hold an OCSP answer */
            if (q + 2 > qe) break;
            int el = get16(q); const u8 *e = q + 2, *ee = q + 2 + el;
            if (ee > qe) break;
            while (nchain == 1 && e + 4 <= ee) {
                int et = get16(e), elen = get16(e + 2);
                if (et == 5 && elen >= 4 && e[4] == 1 && 4 + 4 + get24(e + 5) <= 4 + elen) { staple = e + 8; staple_len = get24(e + 5); }
                e += 4 + elen;
            }
            q = (u8 *)ee;
        }
    }
    if (x509_verify_chain(chain, nchain, roots, host, date, time, t->err, sizeof t->err) != 0) { t->closed = 1; return -1; }
    if (staple && ocsp_staple(t, staple, staple_len, date, time) != 0) return -1;
    scpy(t->issued_to, chain[0].cn[0] ? chain[0].cn : host, sizeof t->issued_to);
    scpy(t->issued_by, chain[0].org, sizeof t->issued_by);
    t->cert_to_date = chain[0].to_date;
    return 0;
}
static void set_info(struct tls *t, int group) {
    scpy(t->info, t->version == 0x0304 ? "TLS 1.3, " : "TLS 1.2, ", sizeof t->info);
    scat(t->info, t->aes ? "AES-128-GCM" : "ChaCha20-Poly1305", sizeof t->info);
    scat(t->info, group == 0x1d ? ", X25519" : ", P-256", sizeof t->info);
    if (t->ocsp == 1) scat(t->info, ", not revoked (OCSP)", sizeof t->info);
}

/* ---------- the rest of a TLS 1.3 handshake, after ServerHello ---------- */
static int finish13(struct tls *t, int group, const u8 *spub, int splen, const char *host,
                    const struct x509_store *roots, int date, int time) {
    u8 shared[32], zero[32], secret[32], derived[32], hs_secret[32], th[32], empty[32];
    for (int i = 0; i < 32; i++) zero[i] = 0;
    if (group == 0x1d) {
        if (splen != 32) return fail(t, "The server sent a bad key.");
        x25519(shared, x_priv, spub);
        if (ct_equal(shared, zero, 32)) return fail(t, "The server sent a bad key.");
    } else if (!p256_ecdh(shared, p_priv, spub, splen)) return fail(t, "The server sent a bad key.");
    wipe(x_priv, 32); wipe(p_priv, 32);
    t->key_len = t->aes ? 16 : 32;
    sha256("", 0, empty);
    hkdf_extract(0, 0, zero, 32, secret);                       /* early secret */
    hkdf_expand_label(secret, "derived", empty, 32, derived, 32);
    hkdf_extract(derived, 32, shared, 32, hs_secret);
    wipe(shared, 32);
    th_now(th);
    hkdf_expand_label(hs_secret, "c hs traffic", th, 32, t->c_secret, 32);
    hkdf_expand_label(hs_secret, "s hs traffic", th, 32, t->s_secret, 32);
    derive_keys(t, t->c_secret, 0);
    derive_keys(t, t->s_secret, 1);
    int got_cert = 0, got_cv = 0;
    for (;;) {
        u8 *m; int ml;
        int mt = next_hs(t, &m, &ml);
        if (mt < 0) return -1;
        if (mt == 8) { /* EncryptedExtensions: nothing we need */ }
        else if (mt == 13) return fail(t, "The site asks for a client certificate, which MyOS doesn't have.");
        else if (mt == 11) {
            if (read_certs(t, m, ml, host, roots, date, time) != 0) return -1;
            got_cert = 1;
        } else if (mt == 15) {                                   /* CertificateVerify: signs the transcript so far */
            if (!got_cert || ml < 4) return fail(t, "The server did not prove who it is.");
            int scheme = get16(m), sl = get16(m + 2);
            if (4 + sl > ml || !cv_check(&chain[0], scheme, m + 4, sl))
                return fail(t, "The server's proof of its certificate (CertificateVerify) is wrong. Someone may be pretending to be this site.");
            got_cv = 1;
        } else if (mt == 20) {                                   /* server Finished */
            if (!got_cv) return fail(t, "The server finished without proving who it is.");
            u8 fk[32], want[32];
            hkdf_expand_label(t->s_secret, "finished", 0, 0, fk, 32);
            th_now(th);
            hmac_sha256(fk, 32, th, 32, want);
            if (ml != 32 || !ct_equal(want, m, 32)) return fail(t, "The handshake was changed on the way (Finished does not match).");
            hs_used(t, 1);
            th_now(th);                                          /* ClientHello .. server Finished */
            u8 master[32], c_ap[32], s_ap[32];
            hkdf_expand_label(hs_secret, "derived", empty, 32, derived, 32);
            hkdf_extract(derived, 32, zero, 32, master);
            hkdf_expand_label(master, "c ap traffic", th, 32, c_ap, 32);
            hkdf_expand_label(master, "s ap traffic", th, 32, s_ap, 32);
            u8 fin[36];
            hkdf_expand_label(t->c_secret, "finished", 0, 0, fk, 32);
            fin[0] = 20; fin[1] = 0; fin[2] = 0; fin[3] = 32;
            hmac_sha256(fk, 32, th, 32, fin + 4);
            u8 ccs = 1;
            if (send_record(t, 20, &ccs, 1, 0) < 0 || send_record(t, 22, fin, 36, 1) < 0) return fail(t, "Could not send to the server.");
            mcpy(t->c_secret, c_ap, 32); mcpy(t->s_secret, s_ap, 32);
            derive_keys(t, c_ap, 0); derive_keys(t, s_ap, 1);
            wipe(master, 32); wipe(hs_secret, 32); wipe(fk, 32);
            t->hs_len = 0;
            t->ready = 1;
            set_info(t, group);
            return 0;
        } else return fail(t, "The server sent an unexpected handshake message.");
        hs_used(t, 1);
    }
}

/* ---------- the rest of a TLS 1.2 handshake, after ServerHello ---------- */
static int finish12(struct tls *t, int ems, const char *host, const struct x509_store *roots, int date, int time) {
    static const u8 DOWN[7] = { 'D','O','W','N','G','R','D' };
    if (ct_equal(sv_random + 24, DOWN, 7))
        return fail(t, "Someone tried to push this connection down to an older TLS version. MyOS stopped.");
    switch (t->suite) {
    case 0xC02B: case 0xC02F: t->aes = 1; t->key_len = 16; break;
    case 0xCCA9: case 0xCCA8: t->aes = 0; t->key_len = 32; break;
    default: return fail(t, "The server chose a cipher MyOS does not have.");
    }
    int got_cert = 0, group = 0;
    u8 shared[32], kx[1 + 65]; int kxlen = 0;
    for (;;) {
        u8 *m; int ml;
        int mt = next_hs(t, &m, &ml);
        if (mt < 0) return -1;
        if (mt == 11) {
            if (read_certs(t, m, ml, host, roots, date, time) != 0) return -1;
            got_cert = 1;
        } else if (mt == 22) {                                   /* CertificateStatus: the stapled OCSP answer */
            if (got_cert && ml >= 4 && m[0] == 1 && 4 + get24(m + 1) <= ml && ocsp_staple(t, m + 4, get24(m + 1), date, time) != 0) return -1;
        }
        else if (mt == 12) {                                     /* ServerKeyExchange: the server's half, signed */
            if (!got_cert || ml < 4 || m[0] != 3) return fail(t, "The server's key exchange was broken.");
            group = get16(m + 1);
            int pl = m[3];
            if (4 + pl + 4 > ml) return fail(t, "The server's key exchange was broken.");
            const u8 *point = m + 4;
            int scheme = get16(m + 4 + pl), sl = get16(m + 6 + pl);
            if (8 + pl + sl > ml) return fail(t, "The server's key exchange was broken.");
            u8 signed_data[64 + 4 + 65];
            mcpy(signed_data, cl_random, 32); mcpy(signed_data + 32, sv_random, 32);
            if (pl > 65) return fail(t, "The server's key exchange was broken.");
            mcpy(signed_data + 64, m, 4 + pl);
            if (!sig_check12(&chain[0], scheme, signed_data, 64 + 4 + pl, m + 8 + pl, sl))
                return fail(t, "The server's signature on its key is wrong. Someone may be pretending to be this site.");
            if (group == 0x1d) {
                u8 zero[32]; for (int i = 0; i < 32; i++) zero[i] = 0;
                if (pl != 32) return fail(t, "The server sent a bad key.");
                x25519(shared, x_priv, point);
                if (ct_equal(shared, zero, 32)) return fail(t, "The server sent a bad key.");
                kx[0] = 32; mcpy(kx + 1, x_pub, 32); kxlen = 33;
            } else if (group == 0x17) {
                if (!new_p256_key(t) || !p256_ecdh(shared, p_priv, point, pl)) return fail(t, "The server sent a bad key.");
                kx[0] = 65; mcpy(kx + 1, p_pub, 65); kxlen = 66;
            } else return fail(t, "The server wants a key exchange MyOS doesn't have (only X25519 and P-256).");
            wipe(x_priv, 32); wipe(p_priv, 32);
        } else if (mt == 13) return fail(t, "The site asks for a client certificate, which MyOS doesn't have.");
        else if (mt == 14) { hs_used(t, 1); break; }             /* ServerHelloDone */
        else return fail(t, "The server sent an unexpected handshake message.");
        hs_used(t, 1);
    }
    if (!kxlen) return fail(t, "The server did not send a key exchange (MyOS needs ECDHE).");
    /* ClientKeyExchange: our half */
    u8 cke[4 + 66];
    cke[0] = 16; cke[1] = 0; cke[2] = 0; cke[3] = (u8)kxlen;
    mcpy(cke + 4, kx, kxlen);
    th_add(cke, 4 + kxlen);
    if (send_record(t, 22, cke, 4 + kxlen, 0) < 0) return fail(t, "Could not send to the server.");
    /* keys */
    u8 master[48], seed[64], kb[2 * 32 + 2 * 12], th[32];
    if (ems) { th_now(th); tls12_prf(shared, 32, "extended master secret", th, 32, master, 48); }
    else { mcpy(seed, cl_random, 32); mcpy(seed + 32, sv_random, 32); tls12_prf(shared, 32, "master secret", seed, 64, master, 48); }
    wipe(shared, 32);
    mcpy(seed, sv_random, 32); mcpy(seed + 32, cl_random, 32);
    int ivl = t->aes ? 4 : 12, kl = t->key_len;
    tls12_prf(master, 48, "key expansion", seed, 64, kb, 2 * kl + 2 * ivl);
    mcpy(t->ckey, kb, kl); mcpy(t->skey, kb + kl, kl);
    mcpy(t->civ, kb + 2 * kl, ivl); mcpy(t->siv, kb + 2 * kl + ivl, ivl);
    wipe(kb, sizeof kb);
    /* ChangeCipherSpec + our Finished (the first encrypted record) */
    u8 ccs = 1, fin[16];
    if (send_record(t, 20, &ccs, 1, 0) < 0) return fail(t, "Could not send to the server.");
    t->c_enc = 1; t->cseq = 0;
    th_now(th);
    fin[0] = 20; fin[1] = 0; fin[2] = 0; fin[3] = 12;
    tls12_prf(master, 48, "client finished", th, 32, fin + 4, 12);
    th_add(fin, 16);
    if (send_record(t, 22, fin, 16, 1) < 0) return fail(t, "Could not send to the server.");
    /* the server's ChangeCipherSpec (next_hs switches on decryption) and Finished */
    for (;;) {
        u8 *m; int ml;
        int mt = next_hs(t, &m, &ml);
        if (mt < 0) return -1;
        if (mt == 4) { hs_used(t, 1); continue; }               /* NewSessionTicket: not used */
        if (mt != 20 || !t->s_enc) return fail(t, "The server sent an unexpected handshake message.");
        u8 want[12];
        th_now(th);
        tls12_prf(master, 48, "server finished", th, 32, want, 12);
        if (ml != 12 || !ct_equal(want, m, 12)) return fail(t, "The handshake was changed on the way (Finished does not match).");
        hs_used(t, 0);
        break;
    }
    wipe(master, 48);
    t->hs_len = 0;
    t->ready = 1;
    set_info(t, group);
    if (!ems) scat(t->info, " (no extended master secret)", sizeof t->info);
    return 0;
}

int tls_connect(struct tls *t, const struct tls_io *io, const char *host, const struct x509_store *roots, int date, int time) {
    t->io = *io;
    t->version = 0; t->suite = 0; t->aes = 0; t->c_enc = t->s_enc = 0;
    t->ready = t->closed = 0; t->rec_len = t->plain_pos = t->plain_len = t->hs_len = 0;
    t->cseq = t->sseq = 0;
    t->err[0] = t->info[0] = t->issued_to[0] = t->issued_by[0] = 0;
    t->ocsp = 0;
    sha256_init(&transcript);
    int hlen = slen_(host);
    if (hlen < 1 || hlen > 200) return fail(t, "Bad site name.");

    /* 1. ClientHello, with an X25519 key */
    static u8 ch[1024];
    t->io.random(t->io.ctx, cl_random, 32);
    t->io.random(t->io.ctx, sid, 32);
    t->io.random(t->io.ctx, x_priv, 32);
    x25519_base(x_pub, x_priv);
    int n = build_ch(ch, host, 0x1d, 0, 0);
    th_add(ch, n);
    if (send_record(t, 22, ch, n, 0) < 0) return fail(t, "Could not send to the server.");

    /* 2. ServerHello (or HelloRetryRequest: "send me a P-256 key instead") */
    for (int retry = 0; ; retry++) {
        u8 *m; int ml;
        int mt = next_hs(t, &m, &ml);
        if (mt < 0) return -1;
        if (mt != 2 || ml < 2 + 32 + 1 + 32 + 3) return fail(t, "The server's reply was not a TLS ServerHello.");
        u8 *s = m, *end = m + ml;
        int legacy = get16(s);
        mcpy(sv_random, s + 2, 32);
        int is_hrr = ct_equal(sv_random, HRR, 32);
        s += 2 + 32;
        int sidl = *s++;
        if (sidl > 32 || s + sidl + 3 > end) return fail(t, "The server's hello was broken.");
        int sid_match = sidl == 32 && ct_equal(s, sid, 32);
        s += sidl;
        t->suite = get16(s); s += 3;
        int version = 0, group = 0, ems = 0, cookie_len = 0, splen = 0;
        u8 *spub = 0, *cookie = 0;
        if (s + 2 <= end) {
            int elen = get16(s); s += 2;
            if (s + elen > end) return fail(t, "The server's hello was broken.");
            for (u8 *e = s; e + 4 <= s + elen; ) {
                int et = get16(e), el = get16(e + 2); e += 4;
                if (e + el > s + elen) break;
                if (et == 43 && el == 2) version = get16(e);
                if (et == 51 && is_hrr && el == 2) group = get16(e);
                if (et == 51 && !is_hrr && el >= 4) { group = get16(e); splen = get16(e + 2); spub = e + 4; if (4 + splen > el) spub = 0; }
                if (et == 44 && el >= 2) { cookie_len = get16(e); cookie = e + 2; if (2 + cookie_len > el) cookie = 0; }
                if (et == 23) ems = 1;
                e += el;
            }
        }
        if (version == 0x0304) {
            t->version = 0x0304;
            if (!sid_match) return fail(t, "The server's hello did not match ours.");
            if (t->suite != 0x1301 && t->suite != 0x1303) return fail(t, "The server chose a cipher MyOS does not have.");
            t->aes = t->suite == 0x1301;
            if (is_hrr) {
                if (retry || group != 0x17) return fail(t, "The server wants a key exchange MyOS doesn't have (only X25519 and P-256).");
                /* the transcript restarts with a hash of the first ClientHello (RFC 8446 4.4.1) */
                u8 h1[32], mh[36];
                th_now(h1);
                mh[0] = 254; mh[1] = 0; mh[2] = 0; mh[3] = 32; mcpy(mh + 4, h1, 32);
                sha256_init(&transcript);
                th_add(mh, 36);
                hs_used(t, 1);                                   /* the HelloRetryRequest */
                if (!new_p256_key(t)) return fail(t, "Could not make a key.");
                static u8 ck[256];
                if (cookie_len > 256) cookie_len = 256;
                if (cookie) mcpy(ck, cookie, cookie_len);
                t->version = 0;                                  /* (the next record is still plain) */
                n = build_ch(ch, host, 0x17, cookie ? ck : 0, cookie_len);
                th_add(ch, n);
                if (send_record(t, 22, ch, n, 0) < 0) return fail(t, "Could not send to the server.");
                continue;
            }
            if (!spub || (group != 0x1d && group != 0x17) || (group == 0x17 && !retry))
                return fail(t, "The server did not send its key.");
            u8 key[65];                                          /* (copied: hs_used moves the buffer) */
            if (splen > 65) return fail(t, "The server sent a bad key.");
            mcpy(key, spub, splen);
            hs_used(t, 1);
            return finish13(t, group, key, splen, host, roots, date, time);
        }
        if (is_hrr) return fail(t, "The server's hello was broken.");
        if (version || legacy != 0x0303) return fail(t, "The server only speaks TLS 1.1 or older, which is no longer safe. MyOS needs TLS 1.2 or 1.3.");
        t->version = 0x0303;
        hs_used(t, 1);
        return finish12(t, ems, host, roots, date, time);
    }
}

int tls_send(struct tls *t, const void *data, int len) {
    if (!t->ready || t->closed) return -1;
    const u8 *d = data; int left = len;
    while (left > 0) {
        int k = left > 16000 ? 16000 : left;
        if (send_record(t, 23, d, k, 1) < 0) { t->closed = 1; return -1; }
        d += k; left -= k;
    }
    return len;
}
static void key_update(struct tls *t, int server) {
    u8 *sec = server ? t->s_secret : t->c_secret, next[32];
    hkdf_expand_label(sec, "traffic upd", 0, 0, next, 32);
    mcpy(sec, next, 32);
    derive_keys(t, sec, server);
}
int tls_recv(struct tls *t, void *buf, int max) {
    for (;;) {
        if (t->plain_pos < t->plain_len) {
            int k = t->plain_len - t->plain_pos; if (k > max) k = max;
            mcpy(buf, t->plain + t->plain_pos, k); t->plain_pos += k;
            return k;
        }
        if (t->closed || !t->ready) return -1;
        int r = have_record(t, 0);
        if (r == 0) return 0;
        if (r < 0) { t->closed = 1; return -1; }
        u8 *p; int len;
        int type = open_record(t, &p, &len);
        if (type < 0) return -1;
        if (type == 23) { mcpy(t->plain, p, len); t->plain_pos = 0; t->plain_len = len; }
        else if (type == 21) {                                   /* close_notify or an error: the end */
            if (len >= 2 && p[1] != 0) fail(t, "The server ended the connection with an error.");
            t->closed = 1;
        } else if (type == 22 && t->version == 0x0304) {        /* after the handshake: tickets, key updates */
            for (int i = 0; i + 4 <= len; ) {
                int mt = p[i], ml = get24(p + i + 1);
                if (mt == 24 && ml == 1) {
                    int ask = p[i + 4];
                    key_update(t, 1);
                    if (ask) { u8 ku[5] = { 24, 0, 0, 1, 0 }; send_record(t, 22, ku, 5, 1); key_update(t, 0); }
                }
                i += 4 + ml;
            }
        }
        drop_record(t);
    }
}
void tls_close(struct tls *t) {
    if (t->ready && !t->closed) { u8 a[2] = { 1, 0 }; send_record(t, 21, a, 2, 1); }
    t->closed = 1; t->ready = 0;
    wipe(t->ckey, 32); wipe(t->skey, 32); wipe(t->c_secret, 32); wipe(t->s_secret, 32);
}
