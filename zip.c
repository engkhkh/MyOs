/* zip.c - ZIP files: "Compress to ZIP file" and "Extract all" in File Explorer,
 * and the Terminal's zip / unzip.
 *
 * A ZIP file is a row of files, each with a small header, then a table of contents
 * at the end (the "central directory"). Each file is stored as it is or squeezed with
 * DEFLATE - the same compression as PNG pictures and .gz files. MyOS squeezes with
 * LZ77 (repeats found through a hash of every 3 bytes, up to 32 KB back) and the
 * fixed Huffman codes of RFC 1951; unpacking uses the inflate in image.c, so MyOS
 * opens ZIP files made by Windows, macOS or 7-Zip too.
 *
 * Names are kept as UTF-8 (flag bit 11), so Arabic file names survive. Unpacking
 * refuses names that would land outside the target folder ("../", "C:", "/x").
 * Every file's CRC-32 is checked. */
#ifdef ZIP_HOST                                   /* tests/zip_test.py builds the squeezer on the PC */
#include <stdint.h>
#include <stdlib.h>
#define kmalloc malloc
#define kfree free
int zip_deflate(const uint8_t *in, uint32_t len, uint8_t *out, uint32_t cap);
uint32_t zip_crc32(const uint8_t *p, uint32_t n);
#else
#include "kernel.h"
#include "image.h"
#endif

/* ---------------- CRC-32 (the one ZIP and PNG use) ---------------- */
static uint32_t crc_tab[256];
uint32_t zip_crc32(const uint8_t *p, uint32_t n) {
    if (!crc_tab[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_tab[i] = c;
        }
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = crc_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---------------- DEFLATE: LZ77 + the fixed Huffman codes ---------------- */
struct bw { uint8_t *out; uint32_t cap, pos, buf; int cnt, over; };
static void put(struct bw *w, uint32_t v, int n) {             /* bits go out lowest first */
    w->buf |= v << w->cnt; w->cnt += n;
    while (w->cnt >= 8) {
        if (w->pos < w->cap) w->out[w->pos++] = (uint8_t)w->buf; else w->over = 1;
        w->buf >>= 8; w->cnt -= 8;
    }
}
static void put_code(struct bw *w, uint32_t code, int n) {    /* Huffman codes go out highest bit first */
    uint32_t r = 0;
    for (int i = 0; i < n; i++) r |= ((code >> i) & 1) << (n - 1 - i);
    put(w, r, n);
}
static void put_sym(struct bw *w, int s) {                      /* literal / length symbol, fixed table */
    if (s < 144) put_code(w, 0x30 + s, 8);
    else if (s < 256) put_code(w, 0x190 + s - 144, 9);
    else if (s < 280) put_code(w, s - 256, 7);
    else put_code(w, 0xC0 + s - 280, 8);
}
static const uint16_t LB[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t LE[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t DB[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t DE[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
static void put_match(struct bw *w, int len, int dist) {
    int i = 28; while (LB[i] > len) i--;
    put_sym(w, 257 + i);
    if (LE[i]) put(w, len - LB[i], LE[i]);
    int j = 29; while (DB[j] > dist) j--;
    put_code(w, j, 5);
    if (DE[j]) put(w, dist - DB[j], DE[j]);
}
#define WIN 32768
#define HBITS 15
static uint32_t hash3(const uint8_t *p) { return ((uint32_t)p[0] << 10 ^ (uint32_t)p[1] << 5 ^ p[2]) & ((1 << HBITS) - 1); }
/* Squeeze in into out (raw DEFLATE, one block). Returns the size, or -1 if it would not fit in cap. */
int zip_deflate(const uint8_t *in, uint32_t len, uint8_t *out, uint32_t cap) {
    int32_t *head = kmalloc(sizeof(int32_t) << HBITS), *prev = kmalloc(sizeof(int32_t) * WIN);
    if (!head || !prev) { if (head) kfree(head); if (prev) kfree(prev); return -1; }
    for (int i = 0; i < 1 << HBITS; i++) head[i] = -1;
    struct bw w = { out, cap, 0, 0, 0, 0 };
    put(&w, 1, 1); put(&w, 1, 2);                               /* the last block, fixed codes */
    uint32_t i = 0;
    while (i < len && !w.over) {
        int best = 0, bdist = 0;
        if (i + 3 <= len) {
            uint32_t h = hash3(in + i);
            int32_t c = head[h];
            int max = len - i > 258 ? 258 : (int)(len - i), tries = 48;
            while (c >= 0 && i - (uint32_t)c <= WIN && tries--) {
                if (in[c + best] == in[i + best]) {             /* quick test first */
                    int k = 0; while (k < max && in[c + k] == in[i + k]) k++;
                    if (k > best) { best = k; bdist = i - c; if (k == max) break; }
                }
                c = prev[c % WIN];
            }
        }
        int step = best >= 3 ? best : 1;
        if (best >= 3) put_match(&w, best, bdist); else put_sym(&w, in[i]);
        for (int k = 0; k < step; k++, i++)                     /* remember every position passed */
            if (i + 3 <= len) { uint32_t h = hash3(in + i); prev[i % WIN] = head[h]; head[h] = (int32_t)i; }
    }
    put_sym(&w, 256);                                           /* end of block */
    if (w.cnt) put(&w, 0, 8 - w.cnt);
    kfree(head); kfree(prev);
    return w.over ? -1 : (int)w.pos;
}

#ifndef ZIP_HOST
/* ---------------- making a ZIP file ---------------- */
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }
static uint32_t g16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | g16(p + 2) << 16; }
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void scpy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static void scat(char *d, const char *s, int max) { int n = slen(d); scpy(d + n, s, max - n); }
static void utoa_(uint32_t v, char *b) { char t[12]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); for (int i = 0; i < n; i++) b[i] = t[n - 1 - i]; b[n] = 0; }

#define ZMAX 600                                     /* files and folders in one ZIP */
struct zent { char name[FS_PATH_MAX]; char path[FS_PATH_MAX]; int dir; uint32_t size, crc, csize, off; int method; };
static struct zent *ents;
static int nents;
static void walk(const char *path, const char *name, int depth) {
    if (nents >= ZMAX) return;
    uint32_t size = 0;
    int k = fs_stat(path, &size);
    if (k <= 0) return;
    struct zent *e = &ents[nents++];
    scpy(e->path, path, FS_PATH_MAX); scpy(e->name, name, FS_PATH_MAX);
    e->dir = k == 2; e->size = e->dir ? 0 : size;
    if (!e->dir || depth > 8) return;
    scat(e->name, "/", FS_PATH_MAX);
    static struct fs_entry list[9][128];             /* one listing per level */
    int n = fs_list(path, list[depth], 128);
    for (int i = 0; i < n; i++) {
        char cp[FS_PATH_MAX], cn[FS_PATH_MAX];
        path_resolve(path, list[depth][i].name, cp);
        scpy(cn, e->name, FS_PATH_MAX); scat(cn, list[depth][i].name, FS_PATH_MAX);
        walk(cp, cn, depth + 1);
    }
}
static void dos_time(uint16_t *t, uint16_t *d) {
    int h, m, s, dd, mo, y;
    rtc_time(&h, &m, &s); rtc_date(&dd, &mo, &y);
    *t = (uint16_t)(h << 11 | m << 5 | s / 2); *d = (uint16_t)((y - 1980) << 9 | mo << 5 | dd);
}
/* Pack paths[] (files or folders, names inside the ZIP = their last part) into zip_path.
   Returns 0 and fills the summary, or -1 with err. */
int zip_create(const char *zip_path, const char *const *paths, int n, char *msg, int max) {
    msg[0] = 0;
    ents = kmalloc(sizeof(struct zent) * ZMAX);
    if (!ents) { scpy(msg, "Not enough memory.", max); return -1; }
    nents = 0;
    for (int i = 0; i < n; i++) {
        int last = 0; for (int k = 0; paths[i][k]; k++) if (paths[i][k] == '/') last = k + 1;
        if (!kstrcmp(paths[i], zip_path)) continue;          /* never the ZIP itself */
        walk(paths[i], paths[i] + last, 0);
    }
    uint32_t total = 0;
    for (int i = 0; i < nents; i++) total += ents[i].size;
    if (!nents) { kfree(ents); scpy(msg, "Nothing to compress.", max); return -1; }
    if (total > 96u * 1024 * 1024) { kfree(ents); scpy(msg, "Too big for MyOS's ZIP (96 MB at most).", max); return -1; }
    uint32_t cap = total + total / 16 + (uint32_t)nents * (2 * FS_PATH_MAX + 128) + 4096;
    uint8_t *z = kmalloc(cap);
    if (!z) { kfree(ents); scpy(msg, "Not enough memory.", max); return -1; }
    uint16_t t, d; dos_time(&t, &d);
    uint32_t pos = 0;
    for (int i = 0; i < nents; i++) {
        struct zent *e = &ents[i];
        int nl = slen(e->name);
        uint8_t *h = z + pos;
        e->off = pos; e->method = 0; e->crc = 0; e->csize = 0;
        pos += 30 + nl;
        if (!e->dir && e->size) {
            uint8_t *data = kmalloc(e->size);
            if (!data) { kfree(z); kfree(ents); scpy(msg, "Not enough memory.", max); return -1; }
            int got = fs_read(e->path, data, e->size);
            if (got != (int)e->size) { kfree(data); kfree(z); kfree(ents); scpy(msg, "Could not read ", max); scat(msg, e->name, max); return -1; }
            e->crc = zip_crc32(data, e->size);
            int c = zip_deflate(data, e->size, z + pos, e->size > 64 ? e->size - 1 : 0);
            if (c > 0) { e->method = 8; e->csize = (uint32_t)c; }
            else { for (uint32_t k = 0; k < e->size; k++) z[pos + k] = data[k]; e->csize = e->size; }   /* stored */
            kfree(data);
            pos += e->csize;
        }
        p32(h, 0x04034b50); p16(h + 4, 20); p16(h + 6, 0x0800); p16(h + 8, e->method);
        p16(h + 10, t); p16(h + 12, d); p32(h + 14, e->crc); p32(h + 18, e->csize); p32(h + 22, e->size);
        p16(h + 26, nl); p16(h + 28, 0);
        for (int k = 0; k < nl; k++) h[30 + k] = (uint8_t)e->name[k];
    }
    uint32_t cd = pos;
    for (int i = 0; i < nents; i++) {                       /* the table of contents */
        struct zent *e = &ents[i];
        int nl = slen(e->name);
        uint8_t *h = z + pos;
        p32(h, 0x02014b50); p16(h + 4, 20); p16(h + 6, 20); p16(h + 8, 0x0800); p16(h + 10, e->method);
        p16(h + 12, t); p16(h + 14, d); p32(h + 16, e->crc); p32(h + 20, e->csize); p32(h + 24, e->size);
        p16(h + 28, nl); p16(h + 30, 0); p16(h + 32, 0); p16(h + 34, 0); p16(h + 36, 0);
        p32(h + 38, e->dir ? 0x10 : 0x20); p32(h + 42, e->off);
        for (int k = 0; k < nl; k++) h[46 + k] = (uint8_t)e->name[k];
        pos += 46 + nl;
    }
    uint8_t *h = z + pos;
    p32(h, 0x06054b50); p16(h + 4, 0); p16(h + 6, 0); p16(h + 8, nents); p16(h + 10, nents);
    p32(h + 12, pos - cd); p32(h + 16, cd); p16(h + 20, 0);
    pos += 22;
    int ok = fs_write(zip_path, z, pos);
    int files = 0; for (int i = 0; i < nents; i++) files += !ents[i].dir;
    kfree(z); kfree(ents);
    if (!ok) { scpy(msg, "Could not write the ZIP file (is the disk full?).", max); return -1; }
    char b[16];
    scpy(msg, "", max);
    utoa_(files, b); scat(msg, b, max); scat(msg, files == 1 ? " file, " : " files, ", max);
    utoa_((total + 1023) / 1024, b); scat(msg, b, max); scat(msg, " KB -> ", max);
    utoa_((pos + 1023) / 1024, b); scat(msg, b, max); scat(msg, " KB", max);
    return 0;
}

/* ---------------- unpacking ---------------- */
static int safe_name(char *nm) {                     /* no way out of the target folder */
    for (int i = 0; nm[i]; i++) if (nm[i] == '\\') nm[i] = '/';
    if (nm[0] == '/' || !nm[0]) return 0;
    for (int i = 0; nm[i]; i++) if (nm[i] == ':') return 0;
    for (int i = 0; nm[i]; ) {                          /* every part: not "", ".", ".." */
        int e = i; while (nm[e] && nm[e] != '/') e++;
        int l = e - i;
        if (l == 2 && nm[i] == '.' && nm[i + 1] == '.') return 0;
        if (!nm[e]) break;
        i = e + 1;
    }
    return 1;
}
static void make_parents(const char *dest, const char *name) {
    char sub[FS_PATH_MAX], full[FS_PATH_MAX];
    for (int i = 0; name[i]; i++)
        if (name[i] == '/') {
            int k = i < FS_PATH_MAX - 1 ? i : FS_PATH_MAX - 1;
            for (int j = 0; j < k; j++) sub[j] = name[j];
            sub[k] = 0;
            path_resolve(dest, sub, full);
            if (fs_stat(full, 0) != 2) fs_mkdir(full);
        }
}
static void *zalloc(uint32_t n) { return kmalloc(n); }
static void zfree(void *p) { kfree(p); }
/* Unpack zip_path into the folder dest (made if needed). 0 = ok; msg says what happened. */
int zip_extract(const char *zip_path, const char *dest, char *msg, int max) {
    uint32_t size = 0;
    msg[0] = 0;
    if (fs_stat(zip_path, &size) != 1 || size < 22) { scpy(msg, "This is not a ZIP file.", max); return -1; }
    if (size > 128u * 1024 * 1024) { scpy(msg, "Too big for MyOS's ZIP (128 MB at most).", max); return -1; }
    uint8_t *z = kmalloc(size);
    if (!z) { scpy(msg, "Not enough memory.", max); return -1; }
    if (fs_read(zip_path, z, size) != (int)size) { kfree(z); scpy(msg, "Could not read the ZIP file.", max); return -1; }
    int eocd = -1;                                     /* the end record: within the last 64 KB */
    for (int i = (int)size - 22; i >= 0 && i >= (int)size - 22 - 65535; i--) if (g32(z + i) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) { kfree(z); scpy(msg, "This is not a ZIP file (or it is damaged).", max); return -1; }
    uint32_t count = g16(z + eocd + 10), cd = g32(z + eocd + 16);
    if (fs_stat(dest, 0) != 2 && !fs_mkdir(dest)) { kfree(z); scpy(msg, "Could not make the folder.", max); return -1; }
    int files = 0, skipped = 0, bad = 0;
    uint32_t p = cd;
    for (uint32_t i = 0; i < count; i++) {
        if (p + 46 > size || g32(z + p) != 0x02014b50) { bad++; break; }
        uint32_t flags = g16(z + p + 8), method = g16(z + p + 10), crc = g32(z + p + 16), csize = g32(z + p + 20), usize = g32(z + p + 24);
        uint32_t nl = g16(z + p + 28), xl = g16(z + p + 30), cl = g16(z + p + 32), off = g32(z + p + 42);
        char nm[FS_PATH_MAX];
        if (nl >= FS_PATH_MAX || p + 46 + nl > size) { bad++; break; }
        for (uint32_t k = 0; k < nl; k++) nm[k] = (char)z[p + 46 + k];
        nm[nl] = 0;
        p += 46 + nl + xl + cl;
        if (!safe_name(nm) || (flags & 1)) { skipped++; continue; }   /* unsafe name, or encrypted */
        char full[FS_PATH_MAX];
        int isdir = nm[nl - 1] == '/';
        if (isdir) nm[nl - 1] = 0;
        make_parents(dest, nm);
        path_resolve(dest, nm, full);
        if (isdir) { if (fs_stat(full, 0) != 2) fs_mkdir(full); continue; }
        if (off + 30 > size || g32(z + off) != 0x04034b50) { bad++; continue; }
        uint32_t data = off + 30 + g16(z + off + 26) + g16(z + off + 28);
        if (data + csize > size || usize > 64u * 1024 * 1024) { bad++; continue; }
        uint8_t *u = kmalloc(usize ? usize : 1);
        if (!u) { bad++; continue; }
        uint32_t got = 0; int ok = 0;
        if (method == 0 && csize == usize) { for (uint32_t k = 0; k < usize; k++) u[k] = z[data + k]; got = usize; ok = 1; }
        else if (method == 8) ok = inflate_raw(z + data, csize, u, usize, &got, zalloc, zfree) == 0;
        else { skipped++; kfree(u); continue; }                     /* a compression MyOS doesn't know */
        if (!ok || got != usize || zip_crc32(u, usize) != crc) { bad++; kfree(u); continue; }
        if (fs_write(full, u, usize)) files++; else bad++;
        kfree(u);
    }
    kfree(z);
    char b[16];
    utoa_(files, b); scpy(msg, b, max); scat(msg, files == 1 ? " file" : " files", max);
    if (skipped) { scat(msg, ", ", max); utoa_(skipped, b); scat(msg, b, max); scat(msg, " skipped (unsafe name or unknown kind)", max); }
    if (bad) { scat(msg, ", ", max); utoa_(bad, b); scat(msg, b, max); scat(msg, " damaged", max); }
    return bad && !files ? -1 : 0;
}
#endif
