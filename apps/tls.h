/* tls.h - certificates (X.509) and a TLS 1.3 client: what https:// needs.
 * Plain C without library calls (builds on a PC too, for tests/tls_test.py). */
#ifndef TLS_H
#define TLS_H
#include <stdint.h>

/* ---------------- certificates ---------------- */
enum { SIG_NONE, SIG_RSA_SHA256, SIG_RSA_SHA384, SIG_RSA_SHA512, SIG_EC_SHA256, SIG_EC_SHA384, SIG_EC_SHA512 };
enum { KEY_NONE, KEY_RSA, KEY_EC256, KEY_EC384 };
struct x509 {
    const uint8_t *der; int der_len;              /* the whole certificate (its fingerprint = SHA-256 of this) */
    const uint8_t *tbs; int tbs_len;              /* the signed part */
    const uint8_t *serial; int serial_len;        /* serial number (INTEGER contents) */
    const uint8_t *subject_tlv, *issuer_tlv; int subject_tlv_len, issuer_tlv_len;   /* names with their headers (OCSP hashes them) */
    const uint8_t *spk; int spk_len;              /* the public key bits (OCSP hashes them) */
    int ocsp_signing;                             /* extended key usage allows signing OCSP answers */
    int sig_alg; const uint8_t *sig; int sig_len;
    const uint8_t *issuer; int issuer_len;        /* raw DER names, compared byte for byte */
    const uint8_t *subject; int subject_len;
    int from_date, from_time, to_date, to_time;   /* YYYYMMDD, HHMMSS (UTC) */
    int key_type;
    const uint8_t *n, *e; int n_len, e_len;       /* RSA */
    const uint8_t *ec; int ec_len;                /* EC: 04 || X || Y */
    int is_ca;
    const uint8_t *san; int san_len;              /* subjectAltName list */
    char cn[64], org[64];                         /* for showing to the user */
};
int x509_parse(const uint8_t *der, int len, struct x509 *c);   /* 0 = ok */
int x509_signed_by(const struct x509 *c, const struct x509 *issuer);   /* 1 = the signature checks out */
int x509_name_ok(const struct x509 *c, const char *host);       /* 1 = the certificate is for this host */

#define MAX_ROOTS 200
struct x509_store { int n; struct x509 c[MAX_ROOTS]; };
/* Read a PEM bundle ("-----BEGIN CERTIFICATE-----" blocks). Decodes in place, so pem must
   stay in memory while the store is used. Returns the number of certificates read. */
int x509_load_pem(struct x509_store *s, char *pem, int len);

/* Revoked certificates, by SHA-256 fingerprint (C:\System\revoked.txt: one hex fingerprint a line).
   Set x509_revoked before checking chains; 0 = no list. */
#define MAX_REVOKED 256
struct x509_revoked_list { int n; uint8_t fp[MAX_REVOKED][32]; };
extern const struct x509_revoked_list *x509_revoked;
int x509_load_revoked(struct x509_revoked_list *l, const char *text, int len);
/* After a successful x509_verify_chain: the certificate that signed the leaf. */
extern const struct x509 *x509_leaf_issuer;
/* OCSP (RFC 6960): is this signed answer about leaf genuine and current, and what does it say? */
enum { OCSP_GOOD, OCSP_REVOKED, OCSP_UNUSABLE };
int x509_ocsp_check(const uint8_t *resp, int len, const struct x509 *leaf, const struct x509 *issuer,
                    int date, int time, char *why, int whymax);

/* Check a server's chain (leaf first) for host at the given time. 0 = trusted; else err says why. */
int x509_verify_chain(const struct x509 *chain, int n, const struct x509_store *roots, const char *host,
                      int date, int time, char *err, int errmax);

/* ---------------- TLS client: 1.3, and 1.2 for older servers ---------------- */
struct tls_io {
    void *ctx;
    int  (*send)(void *ctx, const void *data, int len);        /* bytes taken (all, in practice) */
    int  (*recv)(void *ctx, void *buf, int max);               /* >0 bytes, 0 nothing yet, -1 closed */
    int  (*wait)(void *ctx);                                   /* pause a moment; -1 = give up (timeout / Esc) */
    void (*random)(void *ctx, uint8_t *out, int len);          /* unpredictable bytes */
};
#define TLS_REC_MAX (16384 + 256 + 5)
#define TLS_HS_MAX  40000
struct tls {
    struct tls_io io;
    int version;                                  /* 0x0304 = TLS 1.3, 0x0303 = TLS 1.2 */
    int suite;                                    /* 1.3: 0x1301 / 0x1303; 1.2: 0xC02B / 0xC02F / 0xCCA9 / 0xCCA8 */
    int aes;                                      /* 1 = AES-128-GCM, 0 = ChaCha20-Poly1305 */
    int key_len, ready, closed;
    int c_enc, s_enc;                             /* TLS 1.2: our / the server's records are encrypted now */
    uint8_t c_secret[32], s_secret[32];
    uint8_t ckey[32], civ[12], skey[32], siv[12];
    uint32_t cseq, sseq;
    uint8_t rec[TLS_REC_MAX]; int rec_len;        /* bytes received, not yet a full record */
    uint8_t plain[TLS_REC_MAX]; int plain_pos, plain_len;   /* decrypted application data */
    uint8_t hs[TLS_HS_MAX]; int hs_len;           /* handshake messages being put together */
    char err[200];                                /* why it failed, in plain words */
    char info[200];                               /* e.g. "TLS 1.3, AES-128-GCM, X25519" */
    char issued_to[64], issued_by[64];
    int ocsp;                                     /* 1 = a signed, current OCSP answer said "good"; -1 = an answer we could not use */
    int cert_to_date;
};
/* Handshake with host. date/time: now in UTC (YYYYMMDD, HHMMSS). roots: trusted authorities.
   Returns 0 when the connection is secure and ready; -1 with t->err set otherwise. */
int tls_connect(struct tls *t, const struct tls_io *io, const char *host, const struct x509_store *roots, int date, int time);
int tls_send(struct tls *t, const void *data, int len);         /* len, or -1 */
int tls_recv(struct tls *t, void *buf, int max);               /* >0 bytes, 0 nothing yet, -1 finished / error */
void tls_close(struct tls *t);                                 /* sends close_notify */
#endif
