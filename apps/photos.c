/* photos.c - Photos: every picture on the PC in one place.
 *
 * The collection: C:\Pictures and the folders inside it (Screenshots...), shown as a
 * grid of thumbnails. Thumbnails are made in the background, a few at a time, so the
 * window stays responsive (big JPEGs are read in their fast 1/8-size mode).
 * Filter by folder or Favourites, or type to search by name.
 *
 * Click a photo to view it: Left / Right for the previous / next one, + and - to zoom
 * (drag to look around), 0 fits, 1 is 100%, R turns it (for viewing - the file is not
 * changed), L likes it (Favourites are kept in C:\System\photos.ini), I shows details,
 * W sets it as the wallpaper, Space starts a slideshow, Esc goes back.
 *
 *     photos                 the collection
 *     photos /Pictures/x.jpg  open one photo straight away */
#include "ui.h"
#include "../image.h"

#define MAXP 300                     /* photos in the collection */
#define MAXF 16                      /* folders */
#define HEAD 56                      /* title + search */
#define CHIPS 40                     /* folder filters */
#define TW 160                       /* thumbnail box */
#define TH 112
#define TILE_W 176
#define TILE_H 150
#define MAX_THUMBS 160               /* thumbnails kept in memory (each up to 70 KB) */
#define BAR 44                       /* photo view: toolbar */
#define FOOT 30                      /* photo view: bottom line */
#define INFO_W 260
#define BG 0x16191F
#define PANEL 0x232833
#define PANEL_HI 0x2E3542
#define LINE 0x343B48
#define TEXT 0xE5E7EB
#define MUTED 0x9CA3AF
#define ACCENT 0x60A5FA
#define PINK 0xF472B6

struct photo {
    char path[200], name[64];
    int folder; unsigned size; int fav;
    uint32_t *thumb; int tw, th, failed;
    uint32_t used;                    /* when it was last on screen (to free old thumbnails) */
};
static struct photo ph[MAXP];
static int nph;
static char fname[MAXF][64];
static int nf, fcount[MAXF];
static int view[MAXP], nview;         /* the photos shown, after filter and search */
static int filter;                    /* 0 All, 1 Favourites, 2 + k folder k */
static char query[40], last_query[40];
static int scroll, sel, sb_drag, sb_grab;
static int mode;                      /* 0 = the grid, 1 = one photo */
static int cur;                       /* the open photo: a position in view[] */
static struct image img;
static const char *err;
static uint32_t *disp; static int dw, dh, dx, dy, dirty = 1;
static int zoom;                      /* 0 = fit, else percent */
static int cx, cy;                    /* zoomed: the picture point in the middle of the view */
static int drag, drag_mx, drag_my, drag_cx, drag_cy;
static int info, slideshow; static uint32_t slide_at;
static char note[80]; static uint32_t note_until;
static int nthumbs;
static uint32_t frame;

static void *ualloc(uint32_t n) { return malloc(n); }
static void ufree(void *p) { free(p); }
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void scpy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static void scat(char *d, const char *s, int max) { int n = slen(d); scpy(d + n, s, max - n); }
static char lc(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int contains_ci(const char *h, const char *n) {
    if (!*n) return 1;
    for (; *h; h++) { int i = 0; while (n[i] && lc(h[i]) == lc(n[i])) i++; if (!n[i]) return 1; }
    return 0;
}
static int cmp_ci(const char *a, const char *b) {
    while (*a && lc(*a) == lc(*b)) { a++; b++; }
    return (unsigned char)lc(*a) - (unsigned char)lc(*b);
}
static void say(const char *s) { scpy(note, s, sizeof note); note_until = ticks() + 2500; }
static uint32_t over(uint32_t p, uint32_t bg) {
    uint32_t a = p >> 24;
    if (a == 255) return p & 0xFFFFFF;
    if (a == 0) return bg;
    uint32_t o = 0;
    for (int s = 0; s < 24; s += 8) o |= ((((p >> s) & 255) * a + ((bg >> s) & 255) * (255 - a)) / 255) << s;
    return o;
}
static void size_text(unsigned n, char *out) {
    char b[16];
    if (n < 1024) { scpy(out, utoa(n, b), 24); scat(out, " bytes", 24); }
    else if (n < 1024 * 1024) { scpy(out, utoa((n + 512) / 1024, b), 24); scat(out, " KB", 24); }
    else { unsigned t = n * 10 / (1024 * 1024); scpy(out, utoa(t / 10, b), 24); scat(out, ".", 24); scat(out, utoa(t % 10, b), 24); scat(out, " MB", 24); }
}
/* copy pixels to the frame, clipped to the box (bx, by, bw, bh) */
static void pblit(const uint32_t *px, int w, int h, int x, int y, int bx, int by, int bw, int bh) {
    for (int r = 0; r < h; r++) {
        int yy = y + r;
        if (yy < by || yy >= by + bh || yy < 0 || yy >= ui.h) continue;
        int x0 = x < bx ? bx : x, x1 = x + w > bx + bw ? bx + bw : x + w;
        if (x1 > ui.w) x1 = ui.w;
        if (x0 < 0) x0 = 0;
        uint32_t *d = ui.px + yy * ui.w;
        const uint32_t *s = px + r * w - x;
        for (int xx = x0; xx < x1; xx++) d[xx] = s[xx];
    }
}
static void heart(int x, int y, uint32_t c) {               /* a 9 x 8 heart */
    static const char *rows[] = { ".XX...XX.", "XXXX.XXXX", "XXXXXXXXX", "XXXXXXXXX", ".XXXXXXX.", "..XXXXX..", "...XXX...", "....X...." };
    for (int r = 0; r < 8; r++) for (int k = 0; k < 9; k++) if (rows[r][k] == 'X') ui_fill(x + k, y + r, 1, 1, c);
}

/* ---------------- the collection ---------------- */
static void scan(const char *dir, const char *label, int depth) {
    static struct dirent ents[4][128];
    int n = listdir(dir, ents[depth], 128), fi = -1;
    for (int i = 0; i < n && nph < MAXP; i++) {
        struct dirent *e = &ents[depth][i];
        if (e->is_dir || !image_is_picture_name(e->name) || !e->size) continue;
        if (fi < 0) { if (nf >= MAXF) return; fi = nf++; scpy(fname[fi], label, 64); }
        struct photo *p = &ph[nph++];
        scpy(p->path, dir, 200); if (slen(dir) > 1) scat(p->path, "/", 200); scat(p->path, e->name, 200);
        scpy(p->name, e->name, 64);
        p->folder = fi; p->size = e->size;
        fcount[fi]++;
    }
    if (depth >= 3) return;
    for (int i = 0; i < n; i++) {
        struct dirent *e = &ents[depth][i];
        if (!e->is_dir || e->name[0] == '.') continue;
        char sub[200]; scpy(sub, dir, 200); scat(sub, "/", 200); scat(sub, e->name, 200);
        scan(sub, e->name, depth + 1);
    }
}
static void sort_photos(void) {                              /* by folder, then name */
    static struct photo t;
    for (int i = 1; i < nph; i++)
        for (int j = i; j > 0; j--) {
            struct photo *a = &ph[j - 1], *b = &ph[j];
            if (a->folder < b->folder || (a->folder == b->folder && cmp_ci(a->name, b->name) <= 0)) break;
            t = *a; *a = *b; *b = t;
        }
}
#define FAV_FILE "/System/photos.ini"
static void load_favs(void) {
    static char buf[16384];
    int n = readfile(FAV_FILE, buf, sizeof buf - 1);
    if (n <= 0) return;
    buf[n] = 0;
    for (char *l = buf; *l; ) {
        char *e = l; while (*e && *e != '\n' && *e != '\r') e++;
        char c = *e; *e = 0;
        if (l[0] == 'f' && l[1] == 'a' && l[2] == 'v' && l[3] == '=')
            for (int i = 0; i < nph; i++) if (!cmp_ci(ph[i].path, l + 4)) ph[i].fav = 1;
        *e = c; l = *e ? e + 1 : e;
        while (*l == '\n' || *l == '\r') l++;
    }
}
static void save_favs(void) {
    static char buf[16384]; int k = 0;
    scpy(buf, "# Photos: favourites\r\n", sizeof buf); k = slen(buf);
    for (int i = 0; i < nph && k < (int)sizeof buf - 220; i++)
        if (ph[i].fav) { scat(buf, "fav=", sizeof buf); scat(buf, ph[i].path, sizeof buf); scat(buf, "\r\n", sizeof buf); k = slen(buf); }
    makedir("/System");
    writefile(FAV_FILE, buf, k);
}
static int nfavs(void) { int n = 0; for (int i = 0; i < nph; i++) n += ph[i].fav; return n; }
static void build_view(void) {
    int keep = nview && sel < nview ? view[sel] : -1;
    nview = 0;
    for (int i = 0; i < nph; i++) {
        if (filter == 1 && !ph[i].fav) continue;
        if (filter >= 2 && ph[i].folder != filter - 2) continue;
        if (!contains_ci(ph[i].name, query)) continue;
        view[nview++] = i;
    }
    sel = 0;
    for (int k = 0; k < nview; k++) if (view[k] == keep) sel = k;
}

/* ---------------- thumbnails (made in the background) ---------------- */
static void free_thumb(struct photo *p) { if (p->thumb) { free(p->thumb); p->thumb = 0; nthumbs--; } }
static void make_thumb(struct photo *p) {
    uint8_t *f = malloc(p->size + 1);
    struct image t = { 0, 0, 0, 0, 0 };
    if (!f || readfile(p->path, f, p->size) != (int)p->size || image_thumbnail(f, p->size, &t, TW, TH, ualloc, ufree)) {
        p->failed = 1;
        if (f) free(f);
        return;
    }
    free(f);
    for (int i = 0; i < t.w * t.h; i++) t.px[i] = over(t.px[i], PANEL);   /* see-through parts on the tile colour */
    p->thumb = t.px; p->tw = t.w; p->th = t.h;
    nthumbs++;
    if (nthumbs > MAX_THUMBS) {                                /* forget the one not seen for longest */
        struct photo *old = 0;
        for (int i = 0; i < nph; i++) if (ph[i].thumb && &ph[i] != p && (!old || ph[i].used < old->used)) old = &ph[i];
        if (old) free_thumb(old);
    }
}

/* ---------------- the grid ---------------- */
static int grid_top(void) { return HEAD + CHIPS; }
static int cols(void) { int c = (ui.w - 24) / TILE_W; return c < 1 ? 1 : c; }
static int content_h(void) { return (nview + cols() - 1) / cols() * TILE_H + 16; }
static void clamp_scroll(void) {
    int maxs = content_h() - (ui.h - grid_top());
    if (scroll > maxs) scroll = maxs;
    if (scroll < 0) scroll = 0;
}
static void show_sel(void) {
    int top = 8 + sel / cols() * TILE_H, gh = ui.h - grid_top();
    if (top < scroll) scroll = top - 8;
    if (top + TILE_H > scroll + gh) scroll = top + TILE_H - gh + 8;
    clamp_scroll();
}
static void open_photo(int k);
static int chip(int id, int *x, const char *label, int n, int on) {
    char t[90], b[12]; scpy(t, label, 70); scat(t, "  ", 90); scat(t, utoa(n, b), 90);
    int w = ui_text_w(t) + 24, y = HEAD + 6;
    if (*x + w > ui.w - 8) return 0;
    int hot = ui_hit(*x, y, w, 28);
    ui_rfill(*x, y, w, 28, 14, on ? ACCENT : hot ? PANEL_HI : PANEL);
    ui_text(*x + 12, y + 6, t, on ? 0x0B1220 : TEXT);
    int click = ui_clicked(*x, y, w, 28);
    (void)id;
    *x += w + 8;
    return click;
}
/* draws the grid; returns 1 if a thumbnail still needs making */
static int draw_grid(void) {
    int top = grid_top(), gh = ui.h - top;
    ui_fill(0, 0, ui.w, ui.h, BG);
    /* header: title, count, search, slideshow */
    ui_text_big(20, 12, "Photos", TEXT, 2);
    char cnt[40], b[12];
    scpy(cnt, utoa(nview, b), 40); scat(cnt, nview == 1 ? " photo" : " photos", 40);
    ui_text(132, 22, cnt, MUTED);
    int sw = ui.w > 700 ? 240 : 160;
    if (ui_button(2, ui.w - sw - 128, 14, 110, 28, "Slideshow") && nview) { open_photo(0); slideshow = 1; slide_at = ticks() + 3000; return 0; }
    ui_textbox(1, ui.w - sw - 12, 14, sw, query, sizeof query);
    if (!query[0] && ui.focus != 1) ui_text(ui.w - sw - 4, 19, "Search", 0x9CA3AF);
    if (cmp_ci(query, last_query)) { scpy(last_query, query, sizeof last_query); build_view(); scroll = 0; }
    /* filters */
    int x = 20;
    if (chip(10, &x, "All", nph, filter == 0)) { filter = 0; build_view(); scroll = 0; }
    if (chip(11, &x, "Favourites", nfavs(), filter == 1)) { filter = 1; build_view(); scroll = 0; }
    for (int f = 0; f < nf; f++) if (chip(20 + f, &x, fname[f], fcount[f], filter == 2 + f)) { filter = 2 + f; build_view(); scroll = 0; }
    ui_fill(0, top - 1, ui.w, 1, LINE);
    if (!nview) {
        ui_text_center(0, top + gh / 2 - 20, ui.w, nph ? (filter == 1 && !query[0] ? "No favourites yet" : "No photos match") : "No photos yet", TEXT, 1);
        ui_text_center(0, top + gh / 2 + 4, ui.w, nph ? (filter == 1 && !query[0] ? "Open a photo and press L (or the heart) to like it." : "Try another name or filter.")
                                                      : "Pictures you save in C:\\Pictures show up here.", MUTED, 0);
        return 0;
    }
    clamp_scroll();
    int c = cols(), x0 = (ui.w - 12 - c * TILE_W) / 2 + 4, need = 0;
    ui_clip(0, top, ui.w - 12, gh);
    for (int k = 0; k < nview; k++) {
        int tx = x0 + k % c * TILE_W, ty = top + 8 + k / c * TILE_H - scroll;
        if (ty + TILE_H < top || ty > ui.h) continue;
        struct photo *p = &ph[view[k]];
        p->used = frame;
        int hot = ui_hit(tx, ty, TILE_W - 8, TILE_H - 8) && ui.my >= top;
        ui_rfill(tx, ty, TILE_W - 8, TILE_H - 8, 8, hot ? PANEL_HI : PANEL);
        if (k == sel) ui_rframe(tx - 2, ty - 2, TILE_W - 4, TILE_H - 4, 9, ACCENT);
        if (p->thumb) pblit(p->thumb, p->tw, p->th, tx + 4 + (TW - p->tw) / 2, ty + 4 + (TH - p->th) / 2, 0, top, ui.w - 12, gh);
        else if (p->failed) ui_text_center(tx, ty + TH / 2, TILE_W - 8, "Can't read", MUTED, 0);
        else { ui_text_center(tx, ty + TH / 2, TILE_W - 8, "...", MUTED, 0); need = 1; }
        char nm[24]; scpy(nm, p->name, 19); if (slen(p->name) > 18) { nm[16] = '.'; nm[17] = '.'; nm[18] = 0; }
        ui_text_center(tx, ty + TH + 12, TILE_W - 8, nm, TEXT, 0);
        if (p->fav) heart(tx + TILE_W - 26, ty + 10, PINK);
        if (ui.pressed && hot && ui.my < ui.h && !sb_drag) { sel = k; open_photo(k); ui_noclip(); return 0; }
    }
    ui_noclip();
    /* scroll bar */
    int ch = content_h();
    if (ch > gh) {
        int bh = gh * gh / ch; if (bh < 30) bh = 30;
        int by = top + (gh - bh) * scroll / (ch - gh);
        ui_fill(ui.w - 10, top, 10, gh, 0x1E232C);
        ui_rfill(ui.w - 9, by, 8, bh, 4, sb_drag ? MUTED : 0x4B5563);
        if (ui.pressed && ui_hit(ui.w - 12, top, 12, gh)) { sb_drag = 1; sb_grab = ui.my - by; if (sb_grab < 0 || sb_grab > bh) sb_grab = bh / 2; }
        if (sb_drag && ui.down) { scroll = (ui.my - sb_grab - top) * (ch - gh) / (gh - bh); clamp_scroll(); ui_redraw(); }
    }
    if (!ui.down) sb_drag = 0;
    return need;
}
static int make_one_thumb(void) {                            /* the first visible photo without a thumbnail */
    int top = grid_top(), c = cols();
    for (int k = 0; k < nview; k++) {
        int ty = top + 8 + k / c * TILE_H - scroll;
        if (ty + TILE_H < top || ty > ui.h) continue;
        struct photo *p = &ph[view[k]];
        if (!p->thumb && !p->failed) { make_thumb(p); return 1; }
    }
    return 0;
}
static void grid_keys(void) {
    int k = ui.key, c = cols(), gh = ui.h - grid_top();
    if (!k || ui.focus == 1) {
        if (k == KEY_ESC && ui.focus == 1) { ui.focus = 0; ui.key = 0; }
        if (k == '\n' && ui.focus == 1 && nview) { ui.focus = 0; open_photo(sel); }
        if ((k == KEY_DOWN) && ui.focus == 1) ui.focus = 0;
        return;
    }
    if (k == KEY_RIGHT && sel + 1 < nview) sel++;
    else if (k == KEY_LEFT && sel > 0) sel--;
    else if (k == KEY_DOWN) sel = sel + c < nview ? sel + c : nview - 1;
    else if (k == KEY_UP) sel = sel - c >= 0 ? sel - c : 0;
    else if (k == KEY_PGDN) { scroll += gh - TILE_H; sel += (gh / TILE_H) * c; if (sel >= nview) sel = nview - 1; }
    else if (k == KEY_PGUP) { scroll -= gh - TILE_H; sel -= (gh / TILE_H) * c; if (sel < 0) sel = 0; }
    else if (k == KEY_HOME) sel = 0;
    else if (k == KEY_END) sel = nview ? nview - 1 : 0;
    else if (k == '\n' && nview) { open_photo(sel); return; }
    else if (k == KEY_ESC) { if (query[0]) { query[0] = 0; } else exit(0); return; }
    else if (k == KEY_CTRL('f') || k == '/') { ui.focus = 1; ui.key = 0; return; }
    else if (k >= 32 && k < 127) {                               /* typing searches */
        ui.focus = 1; ui.key = 0;
        int n = slen(query); if (n < (int)sizeof query - 1) { query[n] = (char)k; query[n + 1] = 0; }
        ui.key = KEY_END; return;                                 /* (the search box puts its caret at the end) */
    }
    else return;
    if (sel < 0) sel = 0;
    show_sel();
}

/* ---------------- one photo ---------------- */
static int area_x(void) { return 0; }
static int area_y(void) { return slideshow ? 0 : BAR; }
static int area_w(void) { return ui.w - (info && !slideshow ? INFO_W : 0); }
static int area_h(void) { return ui.h - (slideshow ? 0 : BAR + FOOT); }
static int fit_pct(void) {                                   /* the zoom at which the whole photo fits (at most 100) */
    if (!img.px) return 100;
    int a = area_w() * 100 / img.w, b = area_h() * 100 / img.h, p = a < b ? a : b;
    return p > 100 ? 100 : p < 1 ? 1 : p;
}
static int pct_now(void) { return zoom ? zoom : fit_pct(); }
static void load_photo(void) {
    struct photo *p = &ph[view[cur]];
    if (img.px) { free(img.px); img.px = 0; }
    err = 0; zoom = 0; dirty = 1;
    settitle(p->name);
    ui_fill(0, area_y(), area_w(), area_h(), BG);
    ui_text_center(0, area_y() + area_h() / 2 - 8, area_w(), "Opening...", MUTED, 0);
    ui_present();
    uint8_t *f = malloc(p->size + 1);
    if (!f) err = "Not enough memory.";
    else if (readfile(p->path, f, p->size) != (int)p->size) err = "Could not read the file.";
    else err = image_decode(f, p->size, &img, ualloc, ufree);
    if (f) free(f);
    if (img.px) { cx = img.w / 2; cy = img.h / 2; }
}
static void open_photo(int k) {
    if (k < 0 || k >= nview) return;
    mode = 1; cur = k; info = info && 1;
    load_photo();
}
static void step(int d) {
    if (nview < 2) return;
    cur = (cur + d + nview) % nview;
    load_photo();
}
static void rotate(void) {                                   /* 90 degrees clockwise (only on screen) */
    if (!img.px) return;
    uint32_t *r = malloc(img.w * img.h * 4);
    if (!r) { say("Not enough memory to turn it"); return; }
    for (int y = 0; y < img.h; y++) for (int x = 0; x < img.w; x++) r[x * img.h + (img.h - 1 - y)] = img.px[y * img.w + x];
    free(img.px); img.px = r;
    int t = img.w; img.w = img.h; img.h = t;
    t = cx; cx = img.w - 1 - cy; cy = t;
    dirty = 1;
    say("Turned (the file is not changed)");
}
static void set_zoom(int z) {
    int f = fit_pct();
    if (z <= f) z = 0;
    if (z > 800) z = 800;
    if (z != zoom) { zoom = z; dirty = 1; }
}
static void make_disp(void) {                                /* what is on screen, already scaled */
    dirty = 0;
    if (disp) { free(disp); disp = 0; }
    if (!img.px) return;
    int aw = area_w(), ah = area_h(), p = pct_now();
    int sw = img.w * p / 100, sh = img.h * p / 100;
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    int bx, by, bw, bh;
    if (sw <= aw && sh <= ah) { bx = 0; by = 0; bw = img.w; bh = img.h; dw = sw; dh = sh; }
    else {                                                   /* zoomed in: the part around (cx, cy) */
        dw = sw < aw ? sw : aw; dh = sh < ah ? sh : ah;
        bw = dw * 100 / p; bh = dh * 100 / p;
        if (bw > img.w) bw = img.w;
        if (bh > img.h) bh = img.h;
        if (bw < 1) bw = 1;
        if (bh < 1) bh = 1;
        if (cx < bw / 2) cx = bw / 2;
        if (cy < bh / 2) cy = bh / 2;
        if (cx > img.w - bw / 2) cx = img.w - bw / 2;
        if (cy > img.h - bh / 2) cy = img.h - bh / 2;
        bx = cx - bw / 2; by = cy - bh / 2;
    }
    disp = malloc(dw * dh * 4);
    if (!disp) { err = "Not enough memory."; return; }
    image_resample(&img, bx, by, bw, bh, disp, dw, dh);
    for (int y = 0; y < dh; y++) for (int x = 0; x < dw; x++) {
        uint32_t c = ((x >> 3) + (y >> 3)) & 1 ? 0x3A3F4B : 0x2C313C;   /* see-through parts: a dark checkerboard */
        disp[y * dw + x] = img.has_alpha ? over(disp[y * dw + x], c) : disp[y * dw + x] & 0xFFFFFF;
    }
    dx = area_x() + (aw - dw) / 2; dy = area_y() + (ah - dh) / 2;
}
static int round_btn(int x, int y, const char *s) {
    int hot = ui_hit(x, y, 40, 40);
    ui_rfill(x, y, 40, 40, 20, hot ? 0x3B4250 : 0x262B35);
    ui_textb(x + 16, y + 12, s, TEXT);
    return ui_clicked(x, y, 40, 40);
}
static int tool(int id, int *x, const char *label, int on) {
    int w = ui_text_w(label) + 20;
    int hot = ui_hit(*x, 8, w, 28);
    ui_rfill(*x, 8, w, 28, 6, on ? 0x1E3A5F : hot ? PANEL_HI : PANEL);
    ui_text(*x + 10, 14, label, on ? ACCENT : TEXT);
    int c = ui_clicked(*x, 8, w, 28);
    (void)id;
    *x += w + 6;
    return c;
}
static void draw_info(void) {
    struct photo *p = &ph[view[cur]];
    int x = ui.w - INFO_W, y = BAR, h = ui.h - BAR - FOOT;
    ui_fill(x, y, INFO_W, h, 0x1C2029);
    ui_fill(x, y, 1, h, LINE);
    ui_textb(x + 16, y + 16, "Details", TEXT);
    const char *lbl[] = { "Name", "Folder", "Kind", "Size", "File size", "Favourite" };
    char v[6][80], b[16];
    scpy(v[0], p->name, 80);
    scpy(v[1], p->path, 80); { int s = -1; for (int i = 0; v[1][i]; i++) if (v[1][i] == '/') s = i; if (s >= 0) v[1][s ? s : 1] = 0; }
    scpy(v[2], img.px ? img.format : "-", 80);
    if (img.px) { scpy(v[3], utoa(img.w, b), 80); scat(v[3], " x ", 80); scat(v[3], utoa(img.h, b), 80); scat(v[3], " pixels", 80); } else scpy(v[3], "-", 80);
    size_text(p->size, v[4]);
    scpy(v[5], p->fav ? "Yes" : "No", 80);
    for (int i = 0; i < 6; i++) {
        ui_text(x + 16, y + 48 + i * 46, lbl[i], MUTED);
        char line[30]; scpy(line, v[i], 29);
        ui_text(x + 16, y + 66 + i * 46, line, TEXT);
    }
    if (img.px && img.has_alpha) ui_text(x + 16, y + 48 + 6 * 46, "Has see-through parts", MUTED);
}
static void toggle_fav(void) {
    struct photo *p = &ph[view[cur]];
    p->fav = !p->fav;
    save_favs();
    say(p->fav ? "Added to Favourites" : "Removed from Favourites");
}
static void back_to_grid(void) {
    mode = 0; slideshow = 0; drag = 0;
    sel = cur;
    if (disp) { free(disp); disp = 0; }
    if (img.px) { free(img.px); img.px = 0; }
    settitle("Photos");
    if (filter == 1) build_view();                            /* an un-liked photo leaves Favourites */
    if (sel >= nview) sel = nview ? nview - 1 : 0;
    show_sel();
}
static void draw_photo(void) {
    struct photo *p = &ph[view[cur]];
    if (dirty) make_disp();
    ui_fill(0, 0, ui.w, ui.h, BG);
    if (err) {
        ui_text_center(0, area_y() + area_h() / 2 - 18, area_w(), "Can't show this photo", TEXT, 1);
        ui_text_center(0, area_y() + area_h() / 2 + 4, area_w(), err, MUTED, 0);
    } else if (disp) pblit(disp, dw, dh, dx, dy, 0, area_y(), area_w(), area_h());
    if (slideshow) {
        if ((int)(ticks() - slide_at) >= 0) { step(1); slide_at = ticks() + 3000; ui_redraw(); }
        return;
    }
    /* previous / next on the sides */
    if (nview > 1) {
        if (round_btn(12, area_y() + area_h() / 2 - 20, "<")) { step(-1); return; }
        if (round_btn(area_w() - 52, area_y() + area_h() / 2 - 20, ">")) { step(1); return; }
    }
    /* toolbar */
    ui_fill(0, 0, ui.w, BAR, 0x1C2029);
    ui_fill(0, BAR - 1, ui.w, 1, LINE);
    int x = 8;
    if (tool(1, &x, "< All photos", 0)) { back_to_grid(); return; }
    x += 8;
    if (tool(2, &x, "-", 0)) set_zoom(pct_now() * 4 / 5);
    if (tool(3, &x, zoom ? "Fit" : "100%", 0)) { if (zoom) set_zoom(0); else set_zoom(100); }
    if (tool(4, &x, "+", 0)) set_zoom(pct_now() * 5 / 4 + 1);
    if (tool(5, &x, "Turn", 0)) rotate();
    if (tool(6, &x, p->fav ? "  Liked" : "  Like", p->fav)) toggle_fav();
    heart(x - (p->fav ? 71 : 63), 18, p->fav ? PINK : MUTED);
    if (tool(7, &x, "Details", info)) { info = !info; dirty = 1; }
    if (tool(8, &x, "Slideshow", 0)) { slideshow = 1; slide_at = ticks() + 3000; dirty = 1; }
    if (x + 150 < ui.w && tool(9, &x, "Set as wallpaper", 0)) say(set_wallpaper(p->path) == 0 ? "Wallpaper set" : "Could not use it as wallpaper");
    if (info) draw_info();
    /* bottom line */
    int fy = ui.h - FOOT;
    ui_fill(0, fy, ui.w, FOOT, 0x1C2029);
    ui_fill(0, fy, ui.w, 1, LINE);
    char s[160], b[12];
    scpy(s, p->name, 160);
    if (img.px) { scat(s, "    ", 160); scat(s, utoa(img.w, b), 160); scat(s, " x ", 160); scat(s, utoa(img.h, b), 160);
                  scat(s, "    ", 160); scat(s, utoa(pct_now(), b), 160); scat(s, "%", 160); }
    scat(s, "    ", 160); scat(s, utoa(cur + 1, b), 160); scat(s, " of ", 160); scat(s, utoa(nview, b), 160);
    ui_text(12, fy + 7, s, MUTED);
    if ((int)(note_until - ticks()) > 0) ui_textb(ui.w - 12 - ui_text_w(note), fy + 7, note, 0x86EFAC);
}
static void photo_input(void) {
    int k = ui.key;
    if (slideshow) {                                          /* any key or click ends the slideshow */
        if (k || ui.pressed) { slideshow = 0; dirty = 1; if (k == KEY_ESC || k == ' ') ui.key = 0; ui.pressed = 0; }
        if (k == KEY_LEFT) step(-1);
        if (k == KEY_RIGHT) step(1);
        return;
    }
    if (k == KEY_ESC || k == '\b') { back_to_grid(); return; }
    if (k == KEY_LEFT) step(-1);
    else if (k == KEY_RIGHT) step(1);
    else if (k == KEY_HOME) { cur = 0; load_photo(); }
    else if (k == KEY_END) { cur = nview - 1; load_photo(); }
    else if (k == '+' || k == '=') set_zoom(pct_now() * 5 / 4 + 1);
    else if (k == '-') set_zoom(pct_now() * 4 / 5);
    else if (k == '0') set_zoom(0);
    else if (k == '1') set_zoom(100);
    else if (k == 'r' || k == 'R') rotate();
    else if (k == 'l' || k == 'L') toggle_fav();
    else if (k == 'i' || k == 'I') { info = !info; dirty = 1; }
    else if (k == 'w' || k == 'W') say(set_wallpaper(ph[view[cur]].path) == 0 ? "Wallpaper set" : "Could not use it as wallpaper");
    else if (k == ' ') { slideshow = 1; slide_at = ticks() + 3000; dirty = 1; }
    /* zoomed in: drag to look around; double-click switches fit / 100% */
    if (ui.pressed && ui.my >= BAR && ui.my < ui.h - FOOT && ui.mx < area_w()) {
        if (ui.dbl) set_zoom(zoom ? 0 : 100);
        else if (zoom) { drag = 1; drag_mx = ui.mx; drag_my = ui.my; drag_cx = cx; drag_cy = cy; }
    }
    if (drag && ui.down && ui.moved) {
        int p = pct_now();
        cx = drag_cx - (ui.mx - drag_mx) * 100 / p; cy = drag_cy - (ui.my - drag_my) * 100 / p;
        dirty = 1;
    }
    if (!ui.down) drag = 0;
}

int main(void) {
    char arg[256];
    int has_arg = getarg(arg, sizeof arg) > 0;
    ui_init("Photos", 912, 600);
    ui_no_theme();                                            /* Photos is always dark, like a light table */
    ui_resizable(560, 380);
    scan("/Pictures", "Pictures", 0);
    sort_photos();
    load_favs();
    build_view();
    if (has_arg) {                                           /* open this photo (add it if it is elsewhere) */
        int found = -1;
        for (int i = 0; i < nph; i++) if (!cmp_ci(ph[i].path, arg)) found = i;
        if (found < 0 && nph < MAXP && image_is_picture_name(arg)) {
            struct photo *p = &ph[nph];
            scpy(p->path, arg, 200);
            int s = -1; for (int i = 0; arg[i]; i++) if (arg[i] == '/') s = i;
            scpy(p->name, arg + s + 1, 64);
            p->folder = -1;
            static struct dirent d[128];                  /* its size, from its folder's listing */
            char dir[200]; scpy(dir, arg, 200); dir[s > 0 ? s : 1] = 0;
            int n = -1, m = listdir(dir, d, 128);
            for (int i = 0; i < m; i++) if (!cmp_ci(d[i].name, p->name)) n = (int)d[i].size;
            if (n > 0) { p->size = n; found = nph++; filter = 0; build_view(); view[nview++] = found; }
        }
        for (int k = 0; k < nview; k++) if (view[k] == found) { sel = k; open_photo(k); }
    }
    for (;;) {
        frame++;
        int more = 0;
        if (ui.resized) dirty = 1;
        if (mode == 0) {
            grid_keys();
            if (mode == 0) more = draw_grid();
        } else {
            photo_input();
            if (mode == 1) draw_photo();
        }
        if (mode == 1 && dirty) { draw_photo(); }
        ui_present();
        if (mode == 0 && more) { make_one_thumb(); ui_wait(1); continue; }
        int wait = -1;
        if ((int)(note_until - ticks()) > 0) wait = 400;
        if (mode == 1 && slideshow) { int left = (int)(slide_at - ticks()); wait = left < 1 ? 1 : left; }
        ui_wait(wait);
    }
}
