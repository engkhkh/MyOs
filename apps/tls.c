/* tls.c - a TLS 1.3 client (RFC 8446): what makes https:// private and genuine.
 *
 *  1. ClientHello: our half of an X25519 key exchange, the ciphers we know.
 *  2. ServerHello: the server's half -> a shared secret only the two ends know.
 *     From here on everything is encrypted (AES-128-GCM or ChaCha20-Poly1305).
 *  3. Certificate: who the server is; checked up to a root MyOS trusts (x509.c).
 *  4. CertificateVerify: the server signs everything so far with that certificate's
 *     key - so it really holds the key, and nobody changed the conversation.
 *  5. Finished (both ways): a MAC over the whole handshake.
 * Then requests and pages travel as encrypted records. */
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
static int send_record(struct tls *t, int type, const u8 *data, int len, int encrypted) {
    u8 *r = out_rec;
    if (!encrypted) {
        r[0] = (u8)type; r[1] = 3; r[2] = type == 22 ? 1 : 3; r[3] = (u8)(len >> 8); r[4] = (u8)len;
        mcpy(r + 5, data, len);
        return send_all(t, r, 5 + len);
    }
    int clen = len + 1 + 16;
    r[0] = 23; r[1] = 3; r[2] = 3; r[3] = (u8)(clen >> 8); r[4] = (u8)clen;
    mcpy(r + 5, data, len); r[5 + len] = (u8)type;
    u8 nonce[12]; nonce_for(t->civ, t->cseq++, nonce);
    if (t->suite == 0x1301) aes128_gcm_seal(t->ckey, nonce, r, 5, r + 5, len + 1, r + 5 + len + 1);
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
    case 70: return "the server does not accept TLS 1.3";
    case 71: return "the server wants stronger security";
    case 80: return "the server had an internal error";
    case 112: return "the server does not know this site name (SNI)";
    default: return "the server ended the connection";
    }
}
/* Decrypt the record in t->rec in place. Returns its inner type, data in *p / *n; -1 on error. */
static int open_record(struct tls *t, u8 **p, int *n) {
    u8 *r = t->rec; int len = get16(r + 3);
    if (r[0] != 23) { *p = r + 5; *n = len; return r[0]; }      /* not encrypted (alerts, change_cipher_spec) */
    if (len < 17) return fail(t, "The server sent a broken record.");
    u8 nonce[12]; nonce_for(t->siv, t->sseq++, nonce);
    int ok = t->suite == 0x1301 ? aes128_gcm_open(t->skey, nonce, r, 5, r + 5, len - 16, r + 5 + len - 16)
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

int tls_connect(struct tls *t, const struct tls_io *io, const char *host, const struct x509_store *roots, int date, int time) {
    t->io = *io;
    t->suite = 0; t->ready = t->closed = 0; t->rec_len = t->plain_pos = t->plain_len = t->hs_len = 0;
    t->err[0] = t->info[0] = t->issued_to[0] = t->issued_by[0] = 0;
    sha256_init(&transcript);
    int hlen = slen_(host);
    if (hlen < 1 || hlen > 200) return fail(t, "Bad site name.");

    /* 1. ClientHello */
    u8 priv[32], pub[32], sid[32], ch[512]; int n = 0;
    t->io.random(t->io.ctx, priv, 32);
    t->io.random(t->io.ctx, sid, 32);
    x25519_base(pub, priv);
    ch[n++] = 1; n += 3;                                  /* type, length (filled in below) */
    ch[n++] = 3; ch[n++] = 3;                             /* legacy version 1.2 */
    t->io.random(t->io.ctx, ch + n, 32); n += 32;         /* random */
    ch[n++] = 32; mcpy(ch + n, sid, 32); n += 32;         /* session id (for old middleboxes) */
    ch[n++] = 0; ch[n++] = 4; ch[n++] = 0x13; ch[n++] = 0x01; ch[n++] = 0x13; ch[n++] = 0x03;
    ch[n++] = 1; ch[n++] = 0;                             /* no compression */
    int ext = n; n += 2;
    /* server_name */
    ch[n++] = 0; ch[n++] = 0; ch[n++] = (u8)((hlen + 5) >> 8); ch[n++] = (u8)(hlen + 5);
    ch[n++] = (u8)((hlen + 3) >> 8); ch[n++] = (u8)(hlen + 3); ch[n++] = 0;
    ch[n++] = (u8)(hlen >> 8); ch[n++] = (u8)hlen; mcpy(ch + n, host, hlen); n += hlen;
    static const u8 fixed[] = {
        0x00,0x0a, 0x00,0x04, 0x00,0x02, 0x00,0x1d,                 /* supported_groups: x25519 */
        0x00,0x0d, 0x00,0x12, 0x00,0x10, 0x04,0x03, 0x05,0x03, 0x08,0x04, 0x08,0x05, 0x08,0x06,
                   0x04,0x01, 0x05,0x01, 0x06,0x01,                 /* signature_algorithms */
        0x00,0x2b, 0x00,0x03, 0x02, 0x03,0x04,                      /* supported_versions: TLS 1.3 */
        0x00,0x10, 0x00,0x0b, 0x00,0x09, 0x08,'h','t','t','p','/','1','.','1',   /* ALPN */
        0x00,0x33, 0x00,0x26, 0x00,0x24, 0x00,0x1d, 0x00,0x20 };    /* key_share: x25519, 32 bytes follow */
    mcpy(ch + n, fixed, sizeof fixed); n += sizeof fixed;
    mcpy(ch + n, pub, 32); n += 32;
    ch[ext] = (u8)((n - ext - 2) >> 8); ch[ext + 1] = (u8)(n - ext - 2);
    ch[1] = 0; ch[2] = (u8)((n - 4) >> 8); ch[3] = (u8)(n - 4);
    th_add(ch, n);
    if (send_record(t, 22, ch, n, 0) < 0) return fail(t, "Could not send to the server.");

    /* 2. ServerHello */
    u8 *p; int len, type;
    for (;;) {
        int r = have_record(t, 1);
        if (r <= 0) return fail(t, "The server closed the connection during the handshake (it may not support TLS 1.3).");
        type = open_record(t, &p, &len);
        if (type == 21) { char m[160]; scpy(m, "The server refused the secure connection: ", 160); scat(m, alert_text(len >= 2 ? p[1] : 0), 160); scat(m, ".", 160); drop_record(t); return fail(t, m); }
        if (type == 22) break;
        drop_record(t);
    }
    if (len < 4 || p[0] != 2) return fail(t, "The server's reply was not a TLS ServerHello.");
    int shl = get24(p + 1) + 4;
    if (shl > len || shl < 4 + 2 + 32 + 1) return fail(t, "The server's hello was broken.");
    u8 *s = p + 4, *end = p + shl;
    if (ct_equal(s + 2, HRR, 32)) return fail(t, "The server asked for a different key exchange (MyOS only offers X25519).");
    s += 2 + 32;
    int sidl = *s++;
    if (sidl != 32 || s + 32 > end || !ct_equal(s, sid, 32)) return fail(t, "The server's hello did not match ours.");
    s += 32;
    if (s + 5 > end) return fail(t, "The server's hello was broken.");
    t->suite = get16(s); s += 3;
    if (t->suite != 0x1301 && t->suite != 0x1303) return fail(t, "The server chose a cipher MyOS does not have.");
    t->key_len = t->suite == 0x1301 ? 16 : 32;
    int elen = get16(s); s += 2;
    if (s + elen > end) return fail(t, "The server's hello was broken.");
    u8 *spub = 0; int version = 0;
    for (u8 *e = s; e + 4 <= s + elen; ) {
        int et = get16(e), el = get16(e + 2); e += 4;
        if (e + el > s + elen) break;
        if (et == 43 && el == 2) version = get16(e);
        if (et == 51 && el == 36 && get16(e) == 0x1d && get16(e + 2) == 32) spub = e + 4;
        e += el;
    }
    if (version != 0x0304) return fail(t, "The server only speaks an older TLS (1.2 or before). MyOS uses TLS 1.3.");
    if (!spub) return fail(t, "The server did not send its key.");
    th_add(p, shl);
    u8 shared[32], zero[32], secret[32], derived[32], hs_secret[32], th[32], empty[32];
    x25519(shared, priv, spub);
    for (int i = 0; i < 32; i++) zero[i] = 0;
    if (ct_equal(shared, zero, 32)) return fail(t, "The server sent a bad key.");
    wipe(priv, 32);
    drop_record(t);

    /* the key schedule */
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

    /* 3..5: the server's encrypted messages */
    int nchain = 0, got_cv = 0;
    for (;;) {
        /* one whole handshake message in t->hs? */
        while (t->hs_len >= 4 && t->hs_len >= 4 + get24(t->hs + 1)) {
            int mt = t->hs[0], ml = get24(t->hs + 1);
            u8 *m = t->hs + 4;
            if (mt == 8) { /* EncryptedExtensions: nothing we need */ }
            else if (mt == 13) return fail(t, "The site asks for a client certificate, which MyOS doesn't have.");
            else if (mt == 11) {                                 /* Certificate */
                if (ml < 4) return fail(t, "The server's certificate message was broken.");
                static u8 certs[TLS_HS_MAX];                     /* kept: the parsed certificates point into it */
                mcpy(certs, m, ml); m = certs;
                int cl = m[0]; u8 *q = m + 1 + cl, *qe = m + ml;
                int listl = get24(q); q += 3;
                if (q + listl > qe) return fail(t, "The server's certificate message was broken.");
                qe = q + listl;
                while (q + 3 <= qe && nchain < 8) {
                    int dl = get24(q); q += 3;
                    if (q + dl + 2 > qe) break;
                    if (x509_parse(q, dl, &chain[nchain]) != 0) return fail(t, "The server's certificate could not be read.");
                    nchain++;
                    q += dl; q += 2 + get16(q);              /* per-certificate extensions */
                }
                if (x509_verify_chain(chain, nchain, roots, host, date, time, t->err, sizeof t->err) != 0) { t->closed = 1; return -1; }
                scpy(t->issued_to, chain[0].cn[0] ? chain[0].cn : host, sizeof t->issued_to);
                scpy(t->issued_by, chain[0].org, sizeof t->issued_by);
                t->cert_to_date = chain[0].to_date;
            } else if (mt == 15) {                               /* CertificateVerify (signs the transcript so far) */
                if (!nchain || ml < 4) return fail(t, "The server did not prove who it is.");
                int scheme = get16(m), sl = get16(m + 2);
                if (4 + sl > ml || !cv_check(&chain[0], scheme, m + 4, sl))
                    return fail(t, "The server's proof of its certificate (CertificateVerify) is wrong. Someone may be pretending to be this site.");
                got_cv = 1;
            } else if (mt == 20) {                               /* server Finished */
                if (!got_cv) return fail(t, "The server finished without proving who it is.");
                u8 fk[32], want[32];
                hkdf_expand_label(t->s_secret, "finished", 0, 0, fk, 32);
                th_now(th);
                hmac_sha256(fk, 32, th, 32, want);
                if (ml != 32 || !ct_equal(want, m, 32)) return fail(t, "The handshake was changed on the way (Finished does not match).");
                th_add(t->hs, 4 + ml);
                th_now(th);                                      /* ClientHello .. server Finished */
                u8 master[32], c_ap[32], s_ap[32];
                hkdf_expand_label(hs_secret, "derived", empty, 32, derived, 32);
                hkdf_extract(derived, 32, zero, 32, master);
                hkdf_expand_label(master, "c ap traffic", th, 32, c_ap, 32);
                hkdf_expand_label(master, "s ap traffic", th, 32, s_ap, 32);
                /* our Finished */
                u8 fin[36];
                hkdf_expand_label(t->c_secret, "finished", 0, 0, fk, 32);
                th_now(th);
                fin[0] = 20; fin[1] = 0; fin[2] = 0; fin[3] = 32;
                hmac_sha256(fk, 32, th, 32, fin + 4);
                u8 ccs = 1;
                if (send_record(t, 20, &ccs, 1, 0) < 0 || send_record(t, 22, fin, 36, 1) < 0) return fail(t, "Could not send to the server.");
                mcpy(t->c_secret, c_ap, 32); mcpy(t->s_secret, s_ap, 32);
                derive_keys(t, c_ap, 0); derive_keys(t, s_ap, 1);
                wipe(master, 32); wipe(hs_secret, 32); wipe(fk, 32);
                t->hs_len = 0;
                t->ready = 1;
                scpy(t->info, "TLS 1.3, ", sizeof t->info);
                scat(t->info, t->suite == 0x1301 ? "AES-128-GCM" : "ChaCha20-Poly1305", sizeof t->info);
                scat(t->info, ", X25519", sizeof t->info);
                return 0;
            } else return fail(t, "The server sent an unexpected handshake message.");
            th_add(t->hs, 4 + ml);
            int used = 4 + ml;
            for (int i = used; i < t->hs_len; i++) t->hs[i - used] = t->hs[i];
            t->hs_len -= used;
        }
        int r = have_record(t, 1);
        if (r <= 0) return fail(t, "The server closed the connection during the handshake.");
        type = open_record(t, &p, &len);
        if (type < 0) return -1;
        if (type == 21) { char m[160]; scpy(m, "The server refused the secure connection: ", 160); scat(m, alert_text(len >= 2 ? p[1] : 0), 160); scat(m, ".", 160); drop_record(t); return fail(t, m); }
        if (type == 22) {
            if (t->hs_len + len > TLS_HS_MAX) return fail(t, "The server's certificates are too big.");
            mcpy(t->hs + t->hs_len, p, len); t->hs_len += len;
        }
        drop_record(t);                                          /* change_cipher_spec and others: ignored */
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
        } else if (type == 22) {                                 /* after the handshake: tickets, key updates */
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
