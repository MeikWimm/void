#include "gfx.h"
#include "bank.h"
#include "ckpt.h"
#include "console.h"
#include "event.h"
#include "font.h"
#include "heap.h"
#include "kprintf.h"
#include "kstring.h"
#include "task.h"
#include "term.h"
#include "trace.h"

/* Leinwände und der Bildschirm (gfx.h). */

struct canvas {
    struct kobj        obj;
    uint32_t           w, h;
    uint32_t           key;             // durchsichtige Farbe beim Zeigen (GFX_NONE_KEY: keine)
    uint32_t          *px;              // w · h Pixel, 0xRRGGBB
    struct bank_charge ch;
    int32_t            dx0, dy0, dx1, dy1;     // Etappe 20b: geändert (vom Kernel, z. B. ein Terminal); leer: dx1 <= dx0
};

static uint32_t ndirty;                 // so viele Leinwände haben ein geändertes Rechteck
static uint64_t marks, marks_seen;      // gemeldet wird, was NEU geändert ist (nicht, was noch liegt)

static bool canvas_ready(void) {
    return marks != marks_seen;
}

static void canvas_posted(void) {
    marks_seen = marks;
}

/* "Eine Leinwand hat sich geändert" (z. B. ein Terminal hat geschrieben) als Nachricht (event.h). Nur bei
   neuen Änderungen: läge eine geänderte Leinwand, die niemand abfragt, weckte sie sonst den Desktop ohne Ende */
struct ev_source canvas_source = { .type = KOBJ_CANVAS, .what = "Leinwand geändert", .ready = canvas_ready,
                                   .posted = canvas_posted };

static struct {
    struct kobj        obj;
    bool               present;
    volatile uint32_t *fb;
    size_t             stride;
    uint32_t           w, h;
    uint8_t            rs, gs, bs;
    bool               plain;           // Framebuffer ist 0x00RRGGBB: Pixel ohne Umrechnung kopieren
    uint32_t          *back;            // Rückpuffer (im Format des Framebuffers), angelegt beim ersten take
    int32_t            cx0, cy0, cx1, cy1;     // Clip-Rechteck [x0, x1) × [y0, y1)
    bool               redraw;          // nach dem Laden einmal "neu zeichnen" melden
} scr = { .obj = { .type = KOBJ_SCREEN, .refs = 1, .name = "Bildschirm" } };

static struct gfx_stats st;

static bool redraw_ready(void) {
    return scr.redraw;
}

static void redraw_posted(void) {
    scr.redraw = false;
}

/* Die Bindung "neu zeichnen" (event.h) */
struct ev_source screen_source = { .type = KOBJ_SCREEN, .what = "Bildschirm: neu zeichnen", .ready = redraw_ready,
                                   .posted = redraw_posted };

void gfx_init(void) {
    size_t stride, w, h;
    if (!console_framebuffer(&scr.fb, &stride, &w, &h, &scr.rs, &scr.gs, &scr.bs)) {
        return;
    }
    scr.stride = stride;
    scr.w = (uint32_t)w;
    scr.h = (uint32_t)h;
    scr.plain = scr.rs == 16 && scr.gs == 8 && scr.bs == 0;
    scr.present = true;
    scr.cx1 = (int32_t)scr.w;
    scr.cy1 = (int32_t)scr.h;
    st.width = scr.w;
    st.height = scr.h;
}

struct kobj *kobj_screen(void) {
    return scr.present ? &scr.obj : NULL;
}

struct kobj *gfx_screen_object(void) {
    return &scr.obj;
}

int gfx_owner(void) {
    return st.owner;
}

const struct gfx_stats *gfx_stats(void) {
    return &st;
}

static inline uint32_t to_fb(uint32_t rgb) {
    if (scr.plain) {
        return rgb & 0xFFFFFF;
    }
    return ((rgb >> 16) & 0xFF) << scr.rs | ((rgb >> 8) & 0xFF) << scr.gs | (rgb & 0xFF) << scr.bs;
}

/* Rechteck (x, y, w, h) — Zahlen aus dem Programm, also beliebig — mit [x0,x1)×[y0,y1) schneiden.
   false: nichts bleibt übrig. */
static bool clip(int64_t x, int64_t y, int64_t w, int64_t h, int64_t x0, int64_t y0, int64_t x1, int64_t y1,
                 int32_t *ox0, int32_t *oy0, int32_t *ox1, int32_t *oy1) {
    if (w <= 0 || h <= 0 || w > (1 << 20) || h > (1 << 20) || x > (1 << 20) || y > (1 << 20) ||
        x < -(1 << 20) || y < -(1 << 20)) {
        return false;                   // (auch: so große Zahlen, dass x + w überliefe)
    }
    int64_t a = x > x0 ? x : x0, b = y > y0 ? y : y0;
    int64_t c = x + w < x1 ? x + w : x1, d = y + h < y1 ? y + h : y1;
    if (a >= c || b >= d) {
        return false;
    }
    *ox0 = (int32_t)a;
    *oy0 = (int32_t)b;
    *ox1 = (int32_t)c;
    *oy1 = (int32_t)d;
    return true;
}

/* ===== Text in der Kernel-Schrift (8 × 16) — für Leinwand und Bildschirm ======== */

/* Ziel: eine Pixelfläche mit Zeilenlänge stride, gültig [0,w)×[0,h), zusätzlich nur in [c0..c1).
   Farben schon im Zielformat; bg_on false: durchsichtig. Rückgabe: Breite in Pixeln. */
static int64_t put_text(uint32_t *dst, size_t stride, int32_t cx0, int32_t cy0, int32_t cx1, int32_t cy1,
                        int64_t x, int64_t y, const uint8_t *s, uint64_t len, uint32_t fg, uint32_t bg, bool bg_on) {
    if (x < -(1 << 20) || x > (1 << 20) || y < -(1 << 20) || y > (1 << 20)) {
        return 0;                   // weit draußen (und kein Überlauf beim Weiterrücken)
    }
    int64_t pen = x;
    for (uint64_t i = 0; i < len;) {
        // UTF-8 (nur bis U+00FF in der Schrift; alles andere wird '?')
        uint32_t cp = s[i++];
        if (cp >= 0x80) {
            int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
            cp = more == 1 ? cp & 0x1F : more == 2 ? cp & 0x0F : cp & 0x07;
            for (; more > 0 && i < len && (s[i] & 0xC0) == 0x80; more--) {
                cp = cp << 6 | (s[i++] & 0x3F);
            }
            if (more > 0) {
                cp = '?';
            }
        }
        if (cp < FONT_FIRST || cp > FONT_LAST) {
            cp = '?';
        }
        if (pen + FONT_WIDTH > cx0 && pen < cx1 && y + FONT_HEIGHT > cy0 && y < cy1) {
            const uint8_t *g = font_glyphs[cp - FONT_FIRST];
            for (int r = 0; r < FONT_HEIGHT; r++) {
                int64_t py = y + r;
                if (py < cy0 || py >= cy1) {
                    continue;
                }
                uint32_t *line = dst + (size_t)py * stride;
                for (int c = 0; c < FONT_WIDTH; c++) {
                    int64_t px = pen + c;
                    if (px < cx0 || px >= cx1) {
                        continue;
                    }
                    if (g[r] & (0x80 >> c)) {
                        line[px] = fg;
                    } else if (bg_on) {
                        line[px] = bg;
                    }
                }
            }
        }
        pen += FONT_WIDTH;
        if (pen > (1 << 20)) {
            break;
        }
    }
    return pen - x;
}

/* ===== Leinwand ============================================================== */

static void canvas_release(struct kobj *o) {
    struct canvas *c = o->data;
    if (c->dx1 > c->dx0) {
        ndirty--;
    }
    bank_uncharge(&c->ch);
    kfree(c->px);
    kfree(c);
    st.alive--;
}

/* Die Pixel erst, wenn klar ist, wer sie bezahlt (gfx_new rechnet vorher ab) */
static bool canvas_pixels(struct canvas *c) {
    c->px = kzalloc((size_t)c->w * c->h * sizeof(uint32_t));
    return c->px != NULL;
}

static struct canvas *canvas_create(uint32_t w, uint32_t h) {
    struct canvas *c = kzalloc(sizeof *c);
    if (c == NULL) {
        return NULL;
    }
    c->w = w;
    c->h = h;
    c->key = GFX_NONE_KEY;
    c->obj = (struct kobj){ .type = KOBJ_CANVAS, .refs = 0, .name = "Leinwand", .release = canvas_release, .data = c };
    st.canvases++;
    st.alive++;
    return c;
}

struct bank_charge *canvas_charge(struct kobj *o) {
    return &((struct canvas *)o->data)->ch;
}

static uint64_t canvas_bytes(uint32_t w, uint32_t h) {
    return sizeof(struct canvas) + (uint64_t)w * h * sizeof(uint32_t);
}

cap_handle gfx_new(struct vm_task *t, uint64_t w, uint64_t h, const char **err) {
    if (w == 0 || h == 0 || w > GFX_MAX_SIDE || h > GFX_MAX_SIDE || w * h > GFX_MAX_PIXELS) {
        *err = "gfx.new: eine Leinwand hat 1..2048 × 1..2048 Pixel, höchstens 2 Mio. Pixel";
        return CAP_HANDLE_NONE;
    }
    // Woran der Aufrufer nichts kann (Bank voll, kein Speicher), ist kein Abbruch: leeres Handle
    *err = NULL;
    struct kobj *bank = bank_of(t);
    uint64_t bytes = canvas_bytes((uint32_t)w, (uint32_t)h);
    struct canvas *c = canvas_create((uint32_t)w, (uint32_t)h);
    if (c == NULL) {
        ksnprintf(t->last_err, sizeof t->last_err, "gfx.new: kein Speicher");
        return CAP_HANDLE_NONE;
    }
    // Erst abrechnen, dann die (vielleicht MiB großen) Pixel anlegen
    if (!bank_charge(&c->ch, bank, bytes, &c->obj, NULL, NULL)) {
        ksnprintf(t->last_err, sizeof t->last_err, "gfx.new: %s", bank_full_reason(bank, bytes));
        kobj_get(&c->obj);
        kobj_put(&c->obj);
        return CAP_HANDLE_NONE;
    }
    if (!canvas_pixels(c)) {
        ksnprintf(t->last_err, sizeof t->last_err, "gfx.new: kein Speicher");
        kobj_get(&c->obj);
        kobj_put(&c->obj);
        return CAP_HANDLE_NONE;
    }
    cap_handle out = cap_install(&t->caps, &c->obj, CAP_R_ALL);
    if (out == CAP_HANDLE_NONE) {
        kobj_get(&c->obj);
        kobj_put(&c->obj);
        ksnprintf(t->last_err, sizeof t->last_err, "gfx.new: Handle-Tabelle ist voll");
        return CAP_HANDLE_NONE;
    }
    t->last_err[0] = '\0';
    return out;
}

const char *canvas_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out) {
    struct canvas *c = e->obj->data;
    int32_t x0, y0, x1, y1;
    if (op <= 1 && n == 0) {
        *out = op == 0 ? c->w : c->h;
        return NULL;
    }
    if (op == 2 && n == 5) {                    // fill(x, y, b, h, farbe)
        st.fills++;
        *out = 0;
        if (clip((int64_t)a[0], (int64_t)a[1], (int64_t)a[2], (int64_t)a[3], 0, 0, c->w, c->h, &x0, &y0, &x1, &y1)) {
            uint32_t px = (uint32_t)a[4] & 0xFFFFFF;
            for (int32_t y = y0; y < y1; y++) {
                uint32_t *line = c->px + (size_t)y * c->w;
                for (int32_t x = x0; x < x1; x++) {
                    line[x] = px;
                }
            }
            t->charge += (uint64_t)(x1 - x0) * (y1 - y0) / 64;     // große Flächen kosten Zeit wie Ausgabe
        }
        return NULL;
    }
    if (op == 3 && n == 5) {                    // blit(x, y, b, h, adr): je Pixel 8 Bytes im Programmspeicher
        int64_t w = (int64_t)a[2], h = (int64_t)a[3];
        if (w <= 0 || h <= 0 || w > GFX_MAX_SIDE || h > GFX_MAX_SIDE) {
            *out = 0;
            return NULL;
        }
        if (!vm_mem_range(t, a[4], (uint64_t)w * (uint64_t)h * 8)) {
            return "blit: Pixel liegen außerhalb des Programmspeichers";
        }
        st.blits++;
        *out = 0;
        if (clip((int64_t)a[0], (int64_t)a[1], w, h, 0, 0, c->w, c->h, &x0, &y0, &x1, &y1)) {
            const uint8_t *src = t->mem + a[4];
            for (int32_t y = y0; y < y1; y++) {
                const uint8_t *row = src + ((uint64_t)(y - (int64_t)a[1]) * (uint64_t)w + (uint64_t)(x0 - (int64_t)a[0])) * 8;
                uint32_t *line = c->px + (size_t)y * c->w;
                for (int32_t x = x0; x < x1; x++, row += 8) {
                    line[x] = (uint32_t)(row[0] | row[1] << 8 | row[2] << 16);
                }
            }
            t->charge += (uint64_t)(x1 - x0) * (y1 - y0) / 16;
        }
        return NULL;
    }
    if (op == 4 && n == 6) {                    // text(x, y, adr, len, vg, hg)
        if (!vm_mem_range(t, a[2], a[3])) {
            return "text: Text liegt außerhalb des Programmspeichers";
        }
        st.texts++;
        uint64_t len = a[3] < 4096 ? a[3] : 4096;
        *out = (uint64_t)put_text(c->px, c->w, 0, 0, (int32_t)c->w, (int32_t)c->h, (int64_t)a[0], (int64_t)a[1],
                                  t->mem + a[2], len, (uint32_t)a[4] & 0xFFFFFF, (uint32_t)a[5] & 0xFFFFFF,
                                  (int64_t)a[5] >= 0);
        t->charge += len;
        return NULL;
    }
    if (op == 6 && n == 1) {                    // Etappe 20b: dirty(adr) -> x, y, b, h (je 8 Bytes) des Geänderten
        if (!vm_mem_range(t, a[0], 32)) {
            return "dirty: Ziel liegt außerhalb des Programmspeichers";
        }
        *out = 0;
        if (c->dx1 > c->dx0) {
            int64_t v[4] = { c->dx0, c->dy0, c->dx1 - c->dx0, c->dy1 - c->dy0 };
            memcpy(t->mem + a[0], v, sizeof v);
            c->dx0 = c->dx1 = c->dy0 = c->dy1 = 0;
            ndirty--;
            *out = 32;
        }
        return NULL;
    }
    if (op == 5 && n == 1) {                    // key(farbe)
        c->key = (int64_t)a[0] < 0 ? GFX_NONE_KEY : (uint32_t)a[0] & 0xFFFFFF;
        *out = 0;
        return NULL;
    }
    return "Leinwand kennt diese Operation nicht";
}

const char *canvas_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                         cap_handle *out) {
    (void)a;
    if (op == 0 && n == 0) {                    // Etappe 20b: terminal() — ein Terminal über dieser Leinwand
        const char *err;
        term_create(t, e, &err, out);
        return err;                             // (Bank voll: leeres Handle, last_error)
    }
    return "Leinwand kennt diese Operation nicht";
}

/* ===== Für das Terminal (term.c) ============================================ */

bool canvas_size(const struct kobj *o, uint32_t *w, uint32_t *h) {
    if (o == NULL || o->type != KOBJ_CANVAS) {
        return false;
    }
    const struct canvas *c = o->data;
    *w = c->w;
    *h = c->h;
    return true;
}

void canvas_mark(struct kobj *o, int32_t x, int32_t y, int32_t w, int32_t h) {
    struct canvas *c = o->data;
    int32_t x0, y0, x1, y1;
    if (!clip(x, y, w, h, 0, 0, c->w, c->h, &x0, &y0, &x1, &y1)) {
        return;
    }
    marks++;
    if (c->dx1 <= c->dx0) {
        c->dx0 = x0; c->dy0 = y0; c->dx1 = x1; c->dy1 = y1;
        ndirty++;
        return;
    }
    if (x0 < c->dx0) c->dx0 = x0;
    if (y0 < c->dy0) c->dy0 = y0;
    if (x1 > c->dx1) c->dx1 = x1;
    if (y1 > c->dy1) c->dy1 = y1;
}

void canvas_fill_rect(struct kobj *o, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rgb) {
    struct canvas *c = o->data;
    int32_t x0, y0, x1, y1;
    if (!clip(x, y, w, h, 0, 0, c->w, c->h, &x0, &y0, &x1, &y1)) {
        return;
    }
    for (int32_t yy = y0; yy < y1; yy++) {
        uint32_t *line = c->px + (size_t)yy * c->w;
        for (int32_t xx = x0; xx < x1; xx++) {
            line[xx] = rgb;
        }
    }
}

void canvas_glyph(struct kobj *o, int32_t x, int32_t y, uint32_t cp, uint32_t fg, uint32_t bg) {
    struct canvas *c = o->data;
    uint8_t s[4];
    size_t n = 0;
    if (cp < 0x80) {
        s[n++] = (uint8_t)cp;
    } else {
        s[n++] = (uint8_t)(0xC0 | (cp >> 6));       // (die Schrift kennt ohnehin nur bis U+00FF)
        s[n++] = (uint8_t)(0x80 | (cp & 0x3F));
    }
    (void)put_text(c->px, c->w, 0, 0, (int32_t)c->w, (int32_t)c->h, x, y, s, n, fg, bg, true);
}

/* ===== Bildschirm ============================================================ */

static int caller_id(const struct vm_task *t) {
    return t->owner ? ((struct task *)t->owner)->id : 0;
}

static bool owner_alive(void) {
    return st.owner != 0;           // gfx_task_ended setzt ihn zurück, wenn der Task endet
}

void gfx_task_ended(int id) {
    if (id != 0 && st.owner == id) {
        st.owner = 0;
        term_set_log(NULL);         // Etappe 20b: das Protokoll-Fenster gehörte dem Desktop
        term_orphan_main();         // ... und das Shell-Fenster zeigt niemand mehr: Ausgabe an die Konsole
        console_suspend(false);     // der Desktop ist weg: die Konsole zeigt wieder ihren Text
        TRACE(TC_DEV, "Bildschirm: Task %lu ist zu Ende — die Konsole zeichnet wieder", (uint64_t)id);
    }
}

const char *screen_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out) {
    (void)e;
    int32_t x0, y0, x1, y1;
    if (!scr.present) {
        *out = (uint64_t)-1;        // ein Bildschirm aus einer Sicherung, den es hier nicht gibt
        return NULL;
    }
    if (op <= 1 && n == 0) {
        *out = op == 0 ? scr.w : scr.h;
        return NULL;
    }
    if (op == 2 && n == 0) {                    // take()
        int id = caller_id(t);
        if (owner_alive() && st.owner != id) {
            *out = (uint64_t)-1;
            return NULL;
        }
        if (scr.back == NULL) {
            scr.back = kzalloc((size_t)scr.w * scr.h * sizeof(uint32_t));
            if (scr.back == NULL) {
                *out = (uint64_t)-1;
                return NULL;
            }
        }
        if (id == 0 || !console_suspend(true)) {
            *out = (uint64_t)-1;    // ohne Scheduler (Boot-Programm) oder ohne Schattenbild: nicht übernehmen
            return NULL;
        }
        st.owner = id;
        st.takes++;
        scr.cx0 = scr.cy0 = 0;              // ein neuer Besitzer erbt kein Clip-Rechteck (Review-Fund)
        scr.cx1 = (int32_t)scr.w;
        scr.cy1 = (int32_t)scr.h;
        TRACE(TC_DEV, "Bildschirm: Task %lu übernimmt — die Text-Konsole hält an", (uint64_t)id);
        *out = 0;
        return NULL;
    }
    if (op == 3 && n == 0) {                    // release()
        *out = (uint64_t)-1;
        if (st.owner != 0 && st.owner == caller_id(t)) {
            gfx_task_ended(st.owner);
            *out = 0;
        }
        return NULL;
    }
    if (op >= 4 && op <= 6 && (st.owner == 0 || st.owner != caller_id(t))) {
        *out = (uint64_t)-1;        // zeichnen darf nur, wer den Bildschirm übernommen hat (Review-Fund)
        return NULL;
    }
    if (op == 4 && n == 4) {                    // clip(x, y, b, h)
        *out = 0;
        if (!clip((int64_t)a[0], (int64_t)a[1], (int64_t)a[2], (int64_t)a[3], 0, 0, scr.w, scr.h,
                  &scr.cx0, &scr.cy0, &scr.cx1, &scr.cy1)) {
            scr.cx0 = scr.cy0 = scr.cx1 = scr.cy1 = 0;      // leer: nichts wird gezeichnet
        }
        return NULL;
    }
    if (scr.back == NULL && op >= 5 && op <= 7) {
        *out = (uint64_t)-1;        // noch nie übernommen: es gibt keinen Rückpuffer
        return NULL;
    }
    if (op == 5 && n == 5) {                    // fill(x, y, b, h, farbe)
        st.fills++;
        *out = 0;
        if (clip((int64_t)a[0], (int64_t)a[1], (int64_t)a[2], (int64_t)a[3], scr.cx0, scr.cy0, scr.cx1, scr.cy1,
                 &x0, &y0, &x1, &y1)) {
            uint32_t px = to_fb((uint32_t)a[4]);
            for (int32_t y = y0; y < y1; y++) {
                uint32_t *line = scr.back + (size_t)y * scr.w;
                for (int32_t x = x0; x < x1; x++) {
                    line[x] = px;
                }
            }
            t->charge += (uint64_t)(x1 - x0) * (y1 - y0) / 64;
        }
        return NULL;
    }
    if (op == 6 && n == 6) {                    // text(x, y, adr, len, vg, hg)
        if (!vm_mem_range(t, a[2], a[3])) {
            return "text: Text liegt außerhalb des Programmspeichers";
        }
        st.texts++;
        uint64_t len = a[3] < 4096 ? a[3] : 4096;
        *out = (uint64_t)put_text(scr.back, scr.w, scr.cx0, scr.cy0, scr.cx1, scr.cy1, (int64_t)a[0], (int64_t)a[1],
                                  t->mem + a[2], len, to_fb((uint32_t)a[4]), to_fb((uint32_t)a[5]), (int64_t)a[5] >= 0);
        t->charge += len;
        return NULL;
    }
    if (op == 8 && n == 1) {                    // Etappe 20b: log(platz) — Kernel-Meldungen in dieses Terminal
        if (st.owner == 0 || st.owner != caller_id(t)) {
            *out = (uint64_t)-1;
            return NULL;
        }
        if ((int64_t)a[0] < 0) {
            term_set_log(NULL);
            *out = 0;
            return NULL;
        }
        struct cap_entry *te;
        const char *err = a[0] < CAP_SLOTS ? cap_lookup(&t->caps, cap_from_slot(&t->caps, (uint32_t)a[0]), 0, &te)
                                           : "log: diesen Platz gibt es nicht";
        if (err != NULL) {
            return err;
        }
        if (!term_is(te->obj)) {
            return "log: das ist kein Terminal";
        }
        kobj_get(te->obj);
        term_set_log(te->obj);
        *out = 0;
        return NULL;
    }
    if (op == 7 && n == 4) {                    // show(x, y, b, h)
        if (st.owner == 0 || st.owner != caller_id(t)) {
            *out = (uint64_t)-1;    // wer den Bildschirm nicht übernommen hat, malt nicht über die Konsole
            return NULL;
        }
        *out = 0;
        if (clip((int64_t)a[0], (int64_t)a[1], (int64_t)a[2], (int64_t)a[3], 0, 0, scr.w, scr.h, &x0, &y0, &x1, &y1)) {
            for (int32_t y = y0; y < y1; y++) {
                const uint32_t *src = scr.back + (size_t)y * scr.w;
                volatile uint32_t *dst = scr.fb + (size_t)y * scr.stride;
                for (int32_t x = x0; x < x1; x++) {
                    dst[x] = src[x];        // nur schreiben: Framebuffer-Speicher liest sich sehr langsam
                }
            }
            st.shows++;
            st.pixels_shown += (uint64_t)(x1 - x0) * (y1 - y0);
            t->charge += (uint64_t)(x1 - x0) * (y1 - y0) / 64;
        }
        return NULL;
    }
    return "Bildschirm kennt diese Operation nicht";
}

const char *gfx_draw(struct vm_task *t, cap_handle sh, cap_handle ch, const uint64_t *a) {
    struct cap_entry *se, *ce;
    const char *err = cap_lookup(&t->caps, sh, CAP_R_WRITE, &se);
    if (err != NULL) {
        return err;
    }
    if (se->obj->type != KOBJ_SCREEN) {
        return "gfx.draw: das erste Handle ist kein Bildschirm";
    }
    err = cap_lookup(&t->caps, ch, CAP_R_READ, &ce);
    if (err == CAP_ERR_REVOKED) {
        // Wie try_send: wer Leinwände von Fremden zeigt, darf nicht abbrechen, weil einer seine Kopie
        // gerade widerruft (oder sein Job endet) — sonst nähme er allen den Desktop (Review-Fund)
        return NULL;
    }
    if (err != NULL) {
        return err;
    }
    if (ce->obj->type != KOBJ_CANVAS) {
        return "gfx.draw: das zweite Handle ist keine Leinwand";
    }
    if (!scr.present || scr.back == NULL || st.owner == 0 || st.owner != caller_id(t)) {
        return NULL;                // nicht übernommen (oder von einem anderen): nichts zu tun
    }
    const struct canvas *c = ce->obj->data;
    // a: x, y, sx, sy, b, h — erst den Ausschnitt der Leinwand, dann das Ziel abschneiden
    int64_t x = (int64_t)a[0], y = (int64_t)a[1], sx = (int64_t)a[2], sy = (int64_t)a[3];
    if (x < -(1 << 20) || x > (1 << 20) || y < -(1 << 20) || y > (1 << 20) || sx < -(1 << 20) || sx > (1 << 20) ||
        sy < -(1 << 20) || sy > (1 << 20)) {
        return NULL;                // weit draußen: nichts zu sehen (und kein Überlauf beim Rechnen)
    }
    int32_t s0, t0, s1, t1, x0, y0, x1, y1;
    if (!clip(sx, sy, (int64_t)a[4], (int64_t)a[5], 0, 0, c->w, c->h, &s0, &t0, &s1, &t1)) {
        return NULL;
    }
    x += s0 - sx;               // was links/oben vom Ausschnitt wegfiel, verschiebt das Ziel
    y += t0 - sy;
    if (!clip(x, y, s1 - s0, t1 - t0, scr.cx0, scr.cy0, scr.cx1, scr.cy1, &x0, &y0, &x1, &y1)) {
        return NULL;
    }
    st.draws++;
    for (int32_t yy = y0; yy < y1; yy++) {
        const uint32_t *src = c->px + (size_t)(t0 + (yy - y)) * c->w + (s0 + (x0 - x));
        uint32_t *dst = scr.back + (size_t)yy * scr.w;
        for (int32_t xx = x0; xx < x1; xx++, src++) {
            if (*src != c->key) {
                dst[xx] = to_fb(*src);
            }
        }
    }
    t->charge += (uint64_t)(x1 - x0) * (y1 - y0) / 64;
    return NULL;
}

/* ===== Sichern und laden ===================================================== */

void canvas_ckpt_info(const struct kobj *o, uint32_t *w, uint32_t *h, uint32_t *key) {
    const struct canvas *c = o->data;
    *w = c->w;
    *h = c->h;
    *key = c->key;
}

struct kobj *canvas_ckpt_make(uint32_t w, uint32_t h, uint32_t key) {
    if (w == 0 || h == 0 || w > GFX_MAX_SIDE || h > GFX_MAX_SIDE || (uint64_t)w * h > GFX_MAX_PIXELS ||
        (key != GFX_NONE_KEY && key > 0xFFFFFF)) {
        return NULL;
    }
    struct canvas *c = canvas_create(w, h);     // leer: Pixel werden nicht gesichert
    if (c == NULL) {
        return NULL;
    }
    if (!canvas_pixels(c)) {
        kfree(c);
        st.alive--;
        return NULL;
    }
    c->key = key;
    return &c->obj;
}

void gfx_ckpt_save(struct ckpt_w *w) {
    ckpt_w32(w, (uint32_t)st.owner);
}

static int pending_owner;

void gfx_ckpt_load(struct ckpt_r *r) {
    pending_owner = (int)ckpt_r32(r);
    if (pending_owner < 0) {
        ckpt_fail(r, "Besitzer des Bildschirms unsinnig");
    }
}

void gfx_ckpt_end(bool ok) {
    if (!ok || pending_owner == 0) {
        return;
    }
    // Der Desktop lebt weiter — aber Rückpuffer und Leinwände sind leer: er soll alles neu zeichnen
    if (scr.present && scr.back == NULL) {
        scr.back = kzalloc((size_t)scr.w * scr.h * sizeof(uint32_t));
    }
    if (!task_live(pending_owner)) {
        pending_owner = 0;          // gibt es nicht (mehr): die Konsole bleibt dran (Review-Fund)
        return;
    }
    if (scr.present && scr.back != NULL && console_suspend(true)) {
        st.owner = pending_owner;
        scr.redraw = true;
        TRACE(TC_DEV, "Bildschirm: gehört nach dem Laden wieder Task %lu — er soll neu zeichnen", (uint64_t)st.owner);
    }
    pending_owner = 0;
}
