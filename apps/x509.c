/* x509.c - reading certificates (DER / PEM) and checking a server's certificate chain:
 * signatures up to a trusted root, dates, the CA flag and the host name. RFC 5280. */
#include "tls.h"
#include "crypto.h"

typedef uint8_t u8;

static int slen_(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int meq(const void *a, const void *b, int n) { const u8 *x = a, *y = b; for (int i = 0; i < n; i++) if (x[i] != y[i]) return 0; return 1; }
static char lc(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static void scpy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static void scat(char *d, const char *s, int max) { int n = slen_(d); scpy(d + n, s, max - n); }

/* ---- DER: one tag-length-value at a time ---- */
struct der { const u8 *p; int len, pos; };
static int der_next(struct der *d, int *tag, const u8 **val, int *vlen) {
    if (d->pos + 2 > d->len) return 0;
    int t = d->p[d->pos++], l = d->p[d->pos++];
    if (l & 0x80) {
        int k = l & 0x7f; l = 0;
        if (k < 1 || k > 3 || d->pos + k > d->len) return 0;
        while (k--) l = l << 8 | d->p[d->pos++];
    }
    if (l < 0 || l > d->len - d->pos) return 0;
    *tag = t; *val = d->p + d->pos; *vlen = l;
    d->pos += l;
    return 1;
}
static struct der der_in(const u8 *p, int len) { struct der d = { p, len, 0 }; return d; }
/* the next element must have this tag */
static int der_want(struct der *d, int want, const u8 **val, int *vlen) {
    int tag; return der_next(d, &tag, val, vlen) && tag == want;
}

static const u8 OID_RSA[] = { 0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x01 };
static const u8 OID_RSA256[] = { 0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x0B };
static const u8 OID_RSA384[] = { 0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x0C };
static const u8 OID_RSA512[] = { 0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x0D };
static const u8 OID_EC256S[] = { 0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x02 };
static const u8 OID_EC384S[] = { 0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x03 };
static const u8 OID_EC512S[] = { 0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x04 };
static const u8 OID_ECKEY[] = { 0x2A,0x86,0x48,0xCE,0x3D,0x02,0x01 };
static const u8 OID_P256[] = { 0x2A,0x86,0x48,0xCE,0x3D,0x03,0x01,0x07 };
static const u8 OID_P384[] = { 0x2B,0x81,0x04,0x00,0x22 };
static const u8 OID_SAN[] = { 0x55,0x1D,0x11 };
static const u8 OID_BASIC[] = { 0x55,0x1D,0x13 };
static const u8 OID_CN[] = { 0x55,0x04,0x03 };
static const u8 OID_ORG[] = { 0x55,0x04,0x0A };
#define IS(oid, v, n) ((n) == (int)sizeof(oid) && meq(oid, v, n))

static int sig_alg_of(const u8 *seq, int len) {
    struct der d = der_in(seq, len); const u8 *o; int ol;
    if (!der_want(&d, 0x06, &o, &ol)) return SIG_NONE;
    if (IS(OID_RSA256, o, ol)) return SIG_RSA_SHA256;
    if (IS(OID_RSA384, o, ol)) return SIG_RSA_SHA384;
    if (IS(OID_RSA512, o, ol)) return SIG_RSA_SHA512;
    if (IS(OID_EC256S, o, ol)) return SIG_EC_SHA256;
    if (IS(OID_EC384S, o, ol)) return SIG_EC_SHA384;
    if (IS(OID_EC512S, o, ol)) return SIG_EC_SHA512;
    return SIG_NONE;
}
static int two(const u8 *p) { return (p[0] - '0') * 10 + (p[1] - '0'); }
static int read_time(int tag, const u8 *v, int l, int *date, int *time) {
    int y;
    if (tag == 0x17 && l >= 13) { y = two(v); y += y < 50 ? 2000 : 1900; v += 2; }      /* UTCTime YYMMDDHHMMSSZ */
    else if (tag == 0x18 && l >= 15) { y = two(v) * 100 + two(v + 2); v += 4; }       /* GeneralizedTime */
    else return 0;
    *date = y * 10000 + two(v) * 100 + two(v + 2);
    *time = two(v + 4) * 10000 + two(v + 6) * 100 + two(v + 8);
    return 1;
}
static void name_attr(const u8 *name, int len, const u8 *oid, int olen, char *out, int max) {
    struct der d = der_in(name, len); int tag; const u8 *set; int sl;
    out[0] = 0;
    while (der_next(&d, &tag, &set, &sl)) {                  /* SET { SEQ { OID, value } } */
        struct der s = der_in(set, sl); const u8 *seq; int ql;
        while (der_want(&s, 0x30, &seq, &ql)) {
            struct der a = der_in(seq, ql); const u8 *o, *v; int ol, vl, vt;
            if (!der_want(&a, 0x06, &o, &ol) || !der_next(&a, &vt, &v, &vl)) continue;
            if (ol == olen && meq(o, oid, ol)) {
                int k = 0; for (; k < vl && k < max - 1; k++) out[k] = (char)v[k]; out[k] = 0;
            }
        }
    }
}

int x509_parse(const u8 *der, int len, struct x509 *c) {
    struct der top = der_in(der, len), cert, tbs; const u8 *v, *tbsv; int l, tbsl, tag;
    for (int i = 0; i < (int)sizeof *c; i++) ((u8 *)c)[i] = 0;
    if (!der_want(&top, 0x30, &v, &l)) return -1;
    cert = der_in(v, l);
    int tstart = cert.pos;
    if (!der_want(&cert, 0x30, &tbsv, &tbsl)) return -1;
    c->tbs = v + tstart; c->tbs_len = cert.pos - tstart;      /* with its own header: that is what was signed */
    if (!der_want(&cert, 0x30, &v, &l)) return -1;
    c->sig_alg = sig_alg_of(v, l);
    if (!der_want(&cert, 0x03, &v, &l) || l < 1) return -1;
    c->sig = v + 1; c->sig_len = l - 1;                       /* skip the "unused bits" byte */

    tbs = der_in(tbsv, tbsl);
    if (!der_next(&tbs, &tag, &v, &l)) return -1;
    if (tag == 0xA0 && !der_next(&tbs, &tag, &v, &l)) return -1;   /* [0] version, then the serial number */
    if (!der_want(&tbs, 0x30, &v, &l)) return -1;            /* signature algorithm (again) */
    if (!der_want(&tbs, 0x30, &c->issuer, &c->issuer_len)) return -1;
    if (!der_want(&tbs, 0x30, &v, &l)) return -1;            /* validity */
    { struct der t = der_in(v, l); const u8 *tv; int tl, tt;
      if (!der_next(&t, &tt, &tv, &tl) || !read_time(tt, tv, tl, &c->from_date, &c->from_time)) return -1;
      if (!der_next(&t, &tt, &tv, &tl) || !read_time(tt, tv, tl, &c->to_date, &c->to_time)) return -1; }
    if (!der_want(&tbs, 0x30, &c->subject, &c->subject_len)) return -1;
    if (!der_want(&tbs, 0x30, &v, &l)) return -1;            /* subjectPublicKeyInfo */
    { struct der k = der_in(v, l); const u8 *alg, *o, *bits; int al, ol, bl;
      if (!der_want(&k, 0x30, &alg, &al) || !der_want(&k, 0x03, &bits, &bl) || bl < 2) return -1;
      struct der a = der_in(alg, al);
      if (!der_want(&a, 0x06, &o, &ol)) return -1;
      if (IS(OID_RSA, o, ol)) {
          struct der r = der_in(bits + 1, bl - 1), rk; const u8 *sq; int sl;
          if (der_want(&r, 0x30, &sq, &sl)) {
              rk = der_in(sq, sl);
              if (der_want(&rk, 0x02, &c->n, &c->n_len) && der_want(&rk, 0x02, &c->e, &c->e_len)) c->key_type = KEY_RSA;
          }
      } else if (IS(OID_ECKEY, o, ol)) {
          const u8 *cv; int cl;
          if (der_want(&a, 0x06, &cv, &cl)) {
              if (IS(OID_P256, cv, cl)) c->key_type = KEY_EC256;
              if (IS(OID_P384, cv, cl)) c->key_type = KEY_EC384;
              c->ec = bits + 1; c->ec_len = bl - 1;
          }
      } }
    while (der_next(&tbs, &tag, &v, &l)) {                    /* [1] [2] unique ids, [3] extensions */
        if (tag != 0xA3) continue;
        struct der x = der_in(v, l); const u8 *seq; int sl;
        if (!der_want(&x, 0x30, &seq, &sl)) break;
        struct der list = der_in(seq, sl); const u8 *ext; int el;
        while (der_want(&list, 0x30, &ext, &el)) {
            struct der e = der_in(ext, el); const u8 *o, *val; int ol, vl, t2;
            if (!der_want(&e, 0x06, &o, &ol) || !der_next(&e, &t2, &val, &vl)) continue;
            if (t2 == 0x01 && !der_next(&e, &t2, &val, &vl)) continue;    /* "critical" flag */
            if (t2 != 0x04) continue;
            struct der inner = der_in(val, vl); const u8 *iv; int il;
            if (IS(OID_SAN, o, ol) && der_want(&inner, 0x30, &iv, &il)) { c->san = iv; c->san_len = il; }
            if (IS(OID_BASIC, o, ol) && der_want(&inner, 0x30, &iv, &il)) {
                struct der b = der_in(iv, il); const u8 *bv; int bvl, bt;
                if (der_next(&b, &bt, &bv, &bvl) && bt == 0x01 && bvl == 1 && bv[0]) c->is_ca = 1;
            }
        }
    }
    name_attr(c->subject, c->subject_len, OID_CN, sizeof OID_CN, c->cn, sizeof c->cn);
    name_attr(c->issuer, c->issuer_len, OID_ORG, sizeof OID_ORG, c->org, sizeof c->org);
    if (!c->org[0]) name_attr(c->issuer, c->issuer_len, OID_CN, sizeof OID_CN, c->org, sizeof c->org);
    return 0;
}

/* an ECDSA signature: SEQUENCE { INTEGER r, INTEGER s } */
int ecdsa_der_verify(int curve, const u8 *pub, int plen, const u8 *hash, int hlen, const u8 *sig, int slen) {
    struct der d = der_in(sig, slen), s; const u8 *q, *r, *ss; int ql, rl, sl;
    if (!der_want(&d, 0x30, &q, &ql)) return 0;
    s = der_in(q, ql);
    if (!der_want(&s, 0x02, &r, &rl) || !der_want(&s, 0x02, &ss, &sl)) return 0;
    return ecdsa_verify(curve, pub, plen, hash, hlen, r, rl, ss, sl);
}
int x509_signed_by(const struct x509 *c, const struct x509 *by) {
    u8 h[64]; int hid;
    switch (c->sig_alg) {
    case SIG_RSA_SHA256: case SIG_EC_SHA256: hid = 1; break;
    case SIG_RSA_SHA384: case SIG_EC_SHA384: hid = 2; break;
    case SIG_RSA_SHA512: case SIG_EC_SHA512: hid = 3; break;
    default: return 0;
    }
    int hl = hash_any(hid, c->tbs, c->tbs_len, h);
    if (c->sig_alg <= SIG_RSA_SHA512)
        return by->key_type == KEY_RSA && rsa_pkcs1_verify(by->n, by->n_len, by->e, by->e_len, c->sig, c->sig_len, hid, h);
    if (by->key_type == KEY_EC256) return ecdsa_der_verify(256, by->ec, by->ec_len, h, hl, c->sig, c->sig_len);
    if (by->key_type == KEY_EC384) return ecdsa_der_verify(384, by->ec, by->ec_len, h, hl, c->sig, c->sig_len);
    return 0;
}

/* "*.example.com" matches "www.example.com" (one label), not "example.com" or "a.b.example.com" */
static int host_match(const u8 *pat, int pl, const char *host) {
    int hl = slen_(host);
    if (pl >= 2 && pat[0] == '*' && pat[1] == '.') {
        int dot = 0; while (dot < hl && host[dot] != '.') dot++;
        if (dot == 0 || dot == hl) return 0;
        host += dot; hl -= dot; pat++; pl--;
    }
    if (pl != hl) return 0;
    for (int i = 0; i < pl; i++) if (lc((char)pat[i]) != lc(host[i])) return 0;
    return 1;
}
static int parse_ip(const char *h, u8 ip[4]) {
    int part = 0, v = -1;
    for (;; h++) {
        if (*h >= '0' && *h <= '9') { v = (v < 0 ? 0 : v * 10) + (*h - '0'); if (v > 255) return 0; }
        else if ((*h == '.' || !*h) && v >= 0 && part < 4) { ip[part++] = (u8)v; v = -1; if (!*h) break; }
        else return 0;
    }
    return part == 4;
}
int x509_name_ok(const struct x509 *c, const char *host) {
    u8 ip[4]; int is_ip = parse_ip(host, ip);
    struct der d = der_in(c->san, c->san_len); int tag; const u8 *v; int l;
    while (der_next(&d, &tag, &v, &l)) {
        if (tag == 0x82 && !is_ip && host_match(v, l, host)) return 1;       /* dNSName */
        if (tag == 0x87 && is_ip && l == 4 && meq(v, ip, 4)) return 1;       /* iPAddress */
    }
    return 0;
}

/* ---- PEM bundles ---- */
static int b64v(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
int x509_load_pem(struct x509_store *s, char *pem, int len) {
    static const char BEGIN[] = "-----BEGIN CERTIFICATE-----", END[] = "-----END CERTIFICATE-----";
    int bl = sizeof BEGIN - 1, el = sizeof END - 1;
    s->n = 0;
    for (int i = 0; i + bl <= len && s->n < MAX_ROOTS; ) {
        if (!meq(pem + i, BEGIN, bl)) { i++; continue; }
        int j = i + bl, out = i, acc = 0, bits = 0;     /* decode in place: the output is shorter than the text */
        while (j + el <= len && !meq(pem + j, END, el)) {
            int v = b64v(pem[j++]);
            if (v < 0) continue;
            acc = (acc << 6) | v; bits += 6;
            if (bits >= 8) { bits -= 8; pem[out++] = (char)((acc >> bits) & 0xff); }
        }
        if (j + el > len) break;
        if (x509_parse((const u8 *)pem + i, out - i, &s->c[s->n]) == 0) s->n++;
        i = j + el;
    }
    return s->n;
}

static void date_text(int d, char *out) {                      /* 20261128 -> 2026-11-28 */
    char t[11]; int k = 0;
    for (int div = 10000000; div; div /= 10) { t[k++] = (char)('0' + d / div % 10); if (k == 4 || k == 7) t[k++] = '-'; }
    t[10] = 0; scpy(out, t, 11);
}
static int same_name(const u8 *a, int al, const u8 *b, int bl) { return al == bl && meq(a, b, al); }
static int in_time(const struct x509 *c, int date, int time) {
    if (date < c->from_date || (date == c->from_date && time < c->from_time)) return -1;
    if (date > c->to_date || (date == c->to_date && time > c->to_time)) return 1;
    return 0;
}
int x509_verify_chain(const struct x509 *chain, int n, const struct x509_store *roots, const char *host,
                      int date, int time, char *err, int errmax) {
    char d[12];
    err[0] = 0;
    if (n < 1) { scpy(err, "The site sent no certificate.", errmax); return -1; }
    const struct x509 *cur = &chain[0];
    if (!x509_name_ok(cur, host)) {
        scpy(err, "The site's certificate is for a different name", errmax);
        if (cur->cn[0]) { scat(err, " (", errmax); scat(err, cur->cn, errmax); scat(err, ")", errmax); }
        scat(err, ", not ", errmax); scat(err, host, errmax); scat(err, ". Someone may be pretending to be this site.", errmax);
        return -1;
    }
    for (int depth = 0; depth < 8; depth++) {
        int t = in_time(cur, date, time);
        if (t) {
            if (t > 0) { date_text(cur->to_date, d); scpy(err, depth ? "A certificate in the site's chain expired on " : "The site's certificate expired on ", errmax); }
            else { date_text(cur->from_date, d); scpy(err, depth ? "A certificate in the site's chain is only valid from " : "The site's certificate is only valid from ", errmax); }
            scat(err, d, errmax); scat(err, ". (Is the clock right?)", errmax);
            return -1;
        }
        if (depth && !cur->is_ca) { scpy(err, "A certificate in the chain is not allowed to sign other certificates.", errmax); return -1; }
        if (cur->key_type == KEY_NONE && depth == 0) { scpy(err, "The site's certificate uses a kind of key MyOS can't check yet.", errmax); return -1; }
        /* signed by a trusted root? */
        int saw_root = 0;
        for (int r = 0; r < roots->n; r++) {
            const struct x509 *root = &roots->c[r];
            if (!same_name(cur->issuer, cur->issuer_len, root->subject, root->subject_len)) continue;
            saw_root = 1;
            if (x509_signed_by(cur, root)) return 0;
        }
        /* a root sent by the server itself, which we trust too */
        for (int r = 0; r < roots->n; r++)
            if (same_name(cur->subject, cur->subject_len, roots->c[r].subject, roots->c[r].subject_len) &&
                cur->n_len == roots->c[r].n_len && cur->ec_len == roots->c[r].ec_len &&
                ((cur->n && meq(cur->n, roots->c[r].n, cur->n_len)) || (cur->ec && meq(cur->ec, roots->c[r].ec, cur->ec_len))))
                return 0;
        /* else: the next certificate up, from what the server sent */
        const struct x509 *up = 0;
        for (int i = 1; i < n; i++)
            if (&chain[i] != cur && same_name(cur->issuer, cur->issuer_len, chain[i].subject, chain[i].subject_len)) { up = &chain[i]; break; }
        if (!up) {
            scpy(err, saw_root ? "A signature in the site's certificate chain is wrong."
                               : "The site's certificate was not issued by an authority MyOS trusts", errmax);
            if (!saw_root && cur->org[0]) { scat(err, " (issuer: ", errmax); scat(err, cur->org, errmax); scat(err, ")", errmax); }
            if (!saw_root) scat(err, ".", errmax);
            return -1;
        }
        if (!x509_signed_by(cur, up)) {
            scpy(err, cur->sig_alg == SIG_NONE ? "The certificate chain uses a signature kind MyOS can't check yet."
                                               : "A signature in the site's certificate chain is wrong.", errmax);
            return -1;
        }
        cur = up;
    }
    scpy(err, "The site's certificate chain is too long.", errmax);
    return -1;
}
