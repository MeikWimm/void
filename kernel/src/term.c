#include "term.h"
#include "bank.h"
#include "ckpt.h"
#include "console.h"
#include "event.h"
#include "font.h"
#include "gfx.h"
#include "heap.h"
#include "kprintf.h"
#include "kstring.h"
#include "task.h"
#include "trace.h"
#include "input.h"

/* Terminals (term.h). */

#define TERM_IN     256                 // Zeichen in der Eingabe
#define MAX_COLS    256
#define MAX_ROWS    128
#define DEFAULT_FG  7
#define BG_DEFAULT  0xFF

struct cell {
    uint32_t cp;
    uint8_t  fg, bg;                    // Palette 0..15; bg 0xFF = Standard-Hintergrund
};

struct term {
    struct kobj        obj;             // Typ KOBJ_CONSOLE, data = diese Struktur
    struct kobj       *canvas;          // hält einen Verweis (NULL: noch keine — beim Laden)
    uint32_t           cols, rows, col, row;
    uint8_t            fg, bg;
    bool               bright;
    // UTF-8 und ANSI wie in console.c
    uint32_t           cp;
    int                left;
    uint32_t           umin;
    int                state;           // 0 normal, 1 nach ESC, 2 in ESC[
    int                params[4];
    int                np;
    struct cell       *cells;           // rows × cols
    int32_t            in[TERM_IN];
    uint32_t           ihead, itail;
    bool               cursor;          // ist der Cursor gerade gezeichnet?
    uint32_t           top;             // Zeilen als Ring: Gitterzeile r steht in Ring-Zeile (top + r) % rows
    bool               stale;           // gerollt: die Leinwand wird am Ende dieser Ausgabe einmal ganz neu gemalt
    bool               to_console;      // war Haupt-Terminal, die Shell ist zurück in die Text-Konsole:
                                        // was Jobs noch hineinschreiben, geht dorthin (sonst sähe es niemand)
    struct bank_charge ch;
};

static struct kobj   *main_term;        // Haupt-Terminal (serielle Ein-/Ausgabe, Strg+C)
static struct kobj   *log_term;         // Protokoll (Kernel-Meldungen)
static struct term_stats st;

#define T(o) ((struct term *)(o)->data)

bool term_is(const struct kobj *o) {
    return o != NULL && o->type == KOBJ_CONSOLE && o->data != NULL;
}

const struct term_stats *term_stats(void) {
    st.main = main_term != NULL;
    st.log = log_term != NULL;
    return &st;
}

struct bank_charge *term_charge(struct kobj *o) {
    return &T(o)->ch;
}

/* ===== Zeichnen ============================================================== */

static uint32_t rgb_fg(const struct cell *c) {
    return console_palette(c->fg);
}

static uint32_t rgb_bg(const struct cell *c) {
    return c->bg == BG_DEFAULT ? console_default_bg() : console_palette(c->bg);
}

/* Zelle (col, row) des sichtbaren Gitters */
static struct cell *cell(struct term *t, uint32_t col, uint32_t row) {
    return &t->cells[((t->top + row) % t->rows) * t->cols + col];
}

static void draw_cell(struct term *t, uint32_t col, uint32_t row) {
    if (t->canvas == NULL || t->stale) {
        return;                 // (gerollt: gleich wird ohnehin alles neu gemalt)
    }
    const struct cell *c = cell(t, col, row);
    uint32_t cp = c->cp < FONT_FIRST ? ' ' : c->cp > FONT_LAST ? console_fallback(c->cp) : c->cp;
    canvas_glyph(t->canvas, (int32_t)(col * FONT_WIDTH), (int32_t)(row * FONT_HEIGHT), cp, rgb_fg(c), rgb_bg(c));
    canvas_mark(t->canvas, (int32_t)(col * FONT_WIDTH), (int32_t)(row * FONT_HEIGHT), FONT_WIDTH, FONT_HEIGHT);
}

static void cursor(struct term *t, bool on) {
    if (t->canvas == NULL || t->cursor == on) {
        return;
    }
    t->cursor = on;
    uint32_t col = t->col < t->cols ? t->col : t->cols - 1;
    draw_cell(t, col, t->row);
    if (on) {               // ein Strich unter der Zelle
        canvas_fill_rect(t->canvas, (int32_t)(col * FONT_WIDTH), (int32_t)(t->row * FONT_HEIGHT + FONT_HEIGHT - 2),
                         FONT_WIDTH, 2, console_palette(DEFAULT_FG));
    }
}

static void redraw_all(struct term *t) {
    t->stale = false;
    if (t->canvas == NULL) {
        return;
    }
    uint32_t w, h;
    canvas_size(t->canvas, &w, &h);
    canvas_fill_rect(t->canvas, 0, 0, (int32_t)w, (int32_t)h, console_default_bg());
    for (uint32_t r = 0; r < t->rows; r++) {
        for (uint32_t c = 0; c < t->cols; c++) {
            draw_cell(t, c, r);
        }
    }
    canvas_mark(t->canvas, 0, 0, (int32_t)w, (int32_t)h);
    t->cursor = false;
    cursor(t, true);
}

static void clear_row(struct term *t, uint32_t row) {
    for (uint32_t c = 0; c < t->cols; c++) {
        *cell(t, c, row) = (struct cell){ ' ', DEFAULT_FG, BG_DEFAULT };
    }
}

static void newline(struct term *t) {
    t->col = 0;
    if (t->row + 1 < t->rows) {
        t->row++;
        return;
    }
    // Rollen: im Gitter nur den Ring weiterdrehen; die Leinwand wird am Ende der Ausgabe EINMAL neu gemalt
    // (Review-Fund: 4096 Zeilenumbrüche in einem write verschoben sonst 4096-mal die ganze Leinwand)
    t->top = (t->top + 1) % t->rows;
    clear_row(t, t->rows - 1);
    st.scrolls++;
    t->stale = true;
}

static void put_cp(struct term *t, uint32_t cp) {
    if (cp == '\n') {
        newline(t);
        return;
    }
    if (cp == '\r') {
        t->col = 0;
        return;
    }
    if (cp == '\b') {
        if (t->col > 0) {
            t->col--;
        }
        return;
    }
    if (cp == '\t') {
        do {
            put_cp(t, ' ');
        } while (t->col % 8 != 0 && t->col < t->cols);
        return;
    }
    if (t->col >= t->cols) {
        newline(t);             // automatisch umbrechen
    }
    uint8_t fg = t->fg;
    if (t->bright && fg < 8) {
        fg += 8;
    }
    *cell(t, t->col, t->row) = (struct cell){ cp, fg, t->bg };
    draw_cell(t, t->col, t->row);
    t->col++;
}

static void csi(struct term *t, char cmd) {
    if (cmd == 'm') {
        if (t->np == 0) {
            t->params[t->np++] = 0;
        }
        for (int i = 0; i < t->np; i++) {
            int p = t->params[i];
            if (p == 0)                   { t->fg = DEFAULT_FG; t->bg = BG_DEFAULT; t->bright = false; }
            else if (p == 1)              { t->bright = true; }
            else if (p >= 30 && p <= 37)  { t->fg = (uint8_t)(p - 30); }
            else if (p >= 90 && p <= 97)  { t->fg = (uint8_t)(p - 90 + 8); }
            else if (p >= 40 && p <= 47)  { t->bg = (uint8_t)(p - 40); }
            else if (p >= 100 && p <= 107){ t->bg = (uint8_t)(p - 100 + 8); }
            else if (p == 39)             { t->fg = DEFAULT_FG; }
            else if (p == 49)             { t->bg = BG_DEFAULT; }
        }
    } else if (cmd == 'J' && t->np > 0 && t->params[0] == 2) {
        for (uint32_t r = 0; r < t->rows; r++) {
            clear_row(t, r);
        }
        t->cursor = false;
        redraw_all(t);
    } else if (cmd == 'H') {
        cursor(t, false);       // (Review-Fund: sonst blieb der Strich an der alten Stelle stehen)
        t->col = t->row = 0;
    }
}

static void put_byte(struct term *t, uint8_t b) {
    if (t->state == 1) {
        t->state = b == '[' ? 2 : 0;
        t->np = 0;
        return;
    }
    if (t->state == 2) {
        if (b >= '0' && b <= '9') {
            if (t->np == 0) {
                t->params[t->np++] = 0;
            }
            if (t->params[t->np - 1] < 10000) {
                t->params[t->np - 1] = t->params[t->np - 1] * 10 + (b - '0');
            }
        } else if (b == ';') {
            if (t->np < 4) {
                t->params[t->np++] = 0;
            }
        } else {
            if (b >= 0x40 && b <= 0x7E) {
                csi(t, (char)b);
            }
            t->state = 0;
        }
        return;
    }
    if (b == 0x1B) {
        t->state = 1;
        return;
    }
    // UTF-8 zu Zeichen
    if (t->left > 0) {
        if ((b & 0xC0) == 0x80) {
            t->cp = t->cp << 6 | (b & 0x3F);
            if (--t->left == 0) {
                put_cp(t, t->cp >= t->umin && t->cp <= 0x10FFFF ? t->cp : '?');
            }
            return;
        }
        t->left = 0;
        put_cp(t, '?');
    }
    if (b < 0x80) {
        put_cp(t, b);
    } else if ((b & 0xE0) == 0xC0) {
        t->cp = b & 0x1F; t->left = 1; t->umin = 0x80;
    } else if ((b & 0xF0) == 0xE0) {
        t->cp = b & 0x0F; t->left = 2; t->umin = 0x800;
    } else if ((b & 0xF8) == 0xF0) {
        t->cp = b & 0x07; t->left = 3; t->umin = 0x10000;
    } else {
        put_cp(t, '?');
    }
}

void term_write(struct kobj *o, const char *s, size_t n) {
    struct term *t = T(o);
    cursor(t, false);
    for (size_t i = 0; i < n; i++) {
        put_byte(t, (uint8_t)s[i]);
    }
    if (t->stale) {
        redraw_all(t);          // gerollt: einmal alles (zeichnet auch den Cursor)
    } else {
        cursor(t, true);
    }
    st.written += n;
}

/* ===== Eingabe =============================================================== */

bool term_available(const struct kobj *o) {
    const struct term *t = T(o);
    return t->ihead != t->itail;
}

bool term_push(struct kobj *o, int32_t c) {
    struct term *t = T(o);
    if (c == 3 && o == main_term && event_interrupt()) {
        return true;            // Strg+C im Haupt-Terminal: die Nachricht an die Shell (wie bei der Text-Konsole)
    }
    if (t->ihead - t->itail >= TERM_IN) {
        return false;
    }
    t->in[t->ihead++ % TERM_IN] = c;
    st.pushed++;
    task_changed();
    return true;
}

/* ===== Anlegen, Operationen ================================================== */

static void term_release(struct kobj *o) {
    struct term *t = T(o);
    bank_uncharge(&t->ch);
    if (t->canvas != NULL) {
        kobj_put(t->canvas);
    }
    kfree(t->cells);
    kfree(t);
    st.alive--;
}

static struct term *term_alloc(uint32_t cols, uint32_t rows) {
    struct term *t = kzalloc(sizeof *t);
    if (t == NULL) {
        return NULL;
    }
    t->cells = kmalloc((size_t)cols * rows * sizeof(struct cell));
    if (t->cells == NULL) {
        kfree(t);
        return NULL;
    }
    t->cols = cols;
    t->rows = rows;
    t->fg = DEFAULT_FG;
    t->bg = BG_DEFAULT;
    for (uint32_t r = 0; r < rows; r++) {
        clear_row(t, r);
    }
    t->obj = (struct kobj){ .type = KOBJ_CONSOLE, .refs = 0, .name = "Terminal", .release = term_release, .data = t };
    st.created++;
    st.alive++;
    return t;
}

static uint64_t term_bytes(uint32_t cols, uint32_t rows) {
    return sizeof(struct term) + (uint64_t)cols * rows * sizeof(struct cell);
}

struct kobj *term_create(struct vm_task *vt, struct cap_entry *canvas, const char **err, cap_handle *out) {
    uint32_t w, h;
    *out = CAP_HANDLE_NONE;
    *err = NULL;
    if (!canvas_size(canvas->obj, &w, &h) || w < FONT_WIDTH || h < FONT_HEIGHT) {
        ksnprintf(vt->last_err, sizeof vt->last_err, "terminal: die Leinwand ist kleiner als ein Zeichen (8 × 16)");
        return NULL;            // leeres Handle (Test-Fund: kein Abbruch)
    }
    if (canvas->nvia > 0) {
        // Das Terminal hält die Leinwand selbst, am Widerruf vorbei — auf einer geliehenen malte es nach dem
        // Widerruf weiter (Test-Fund). Also nur auf einer eigenen.
        ksnprintf(vt->last_err, sizeof vt->last_err, "terminal: nur auf einer eigenen Leinwand (nicht auf einer geliehenen)");
        return NULL;
    }
    uint32_t cols = w / FONT_WIDTH, rows = h / FONT_HEIGHT;
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    struct term *t = term_alloc(cols, rows);
    if (t == NULL) {
        ksnprintf(vt->last_err, sizeof vt->last_err, "terminal: kein Speicher");
        return NULL;
    }
    struct kobj *bank = bank_of(vt);
    if (!bank_charge(&t->ch, bank, term_bytes(cols, rows), &t->obj, NULL, NULL)) {
        ksnprintf(vt->last_err, sizeof vt->last_err, "terminal: %s", bank_full_reason(bank, term_bytes(cols, rows)));
        kobj_get(&t->obj);
        kobj_put(&t->obj);
        return NULL;
    }
    t->canvas = canvas->obj;
    kobj_get(t->canvas);
    *out = cap_install(&vt->caps, &t->obj, CAP_R_ALL);
    if (*out == CAP_HANDLE_NONE) {
        ksnprintf(vt->last_err, sizeof vt->last_err, "terminal: Handle-Tabelle ist voll");
        kobj_get(&t->obj);
        kobj_put(&t->obj);
        return NULL;
    }
    redraw_all(t);
    vt->last_err[0] = '\0';
    return &t->obj;
}

const char *term_call(struct vm_task *vt, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out) {
    struct term *t = T(e->obj);
    (void)a;
    if (op == 1 && n == 0) {                    // getc()
        if (t->ihead == t->itail) {
            vt->block = BLOCK_KEY;
            vt->block_obj = e->obj;             // (task.c: wartet auf DIESES Terminal, nicht die Tastatur)
            return VM_WOULD_BLOCK;
        }
        vt->block = BLOCK_NONE;
        *out = (uint64_t)t->in[t->itail++ % TERM_IN];
        return NULL;
    }
    if (op == 2 && n == 1) {                    // push(zeichen)
        // Tippen darf nur, wer die Tastatur hat (der Desktop) — sonst könnte jeder Job, der das Terminal
        // zum Schreiben hat, der Shell Befehle unterschieben (Review-Fund)
        int id = vt->owner ? ((struct task *)vt->owner)->id : 0;
        if (id == 0 || kbd_owner() != id) {
            *out = (uint64_t)-1;
            return NULL;
        }
        int64_t c = (int64_t)a[0];
        *out = c > 0 && c <= 0x10FFFF && term_push(e->obj, (int32_t)c) ? 0 : (uint64_t)-1;
        return NULL;
    }
    if (op == 3 && n == 0) {                    // redraw()
        redraw_all(t);
        *out = 0;
        return NULL;
    }
    return "Terminal kennt diese Operation nicht";
}

/* ===== Haupt- und Protokoll-Terminal ========================================= */

bool term_to_console(const struct kobj *o) {
    return T(o)->to_console;
}

void term_set_main(struct kobj *o) {
    struct kobj *old = main_term;
    main_term = o;
    if (o != NULL) {
        T(o)->to_console = false;
    }
    if (old != NULL && old != o) {
        T(old)->to_console = true;
    }
    if (old != NULL) {
        kobj_put(old);
    }
    TRACE(TC_VM, "Konsole: Haupt-Terminal gesetzt (%lu) — serielle Ein- und Ausgabe gehen dorthin", (uint64_t)(o != NULL));
}

struct kobj *term_main(void) {
    return main_term;
}

void term_set_log(struct kobj *o) {
    struct kobj *old = log_term;
    log_term = o;
    if (old != NULL) {
        kobj_put(old);
    }
}

void term_log_putc(char c) {
    if (log_term == NULL) {
        return;
    }
    struct term *t = T(log_term);
    cursor(t, false);
    put_byte(t, (uint8_t)c);
    if (t->stale && c == '\n') {
        redraw_all(t);
        cursor(t, false);       // (das Protokoll braucht keinen Cursor)
    }
}

/* Etappe 20b (Review-Fund): der Desktop ist weg (sein Task endete) — was die Shell in ihr Terminal
   schreibt, sähe niemand. Bis sie ein neues bekommt, geht es an die Text-Konsole. */
void term_orphan_main(void) {
    if (main_term != NULL) {
        T(main_term)->to_console = true;
    }
}

struct kobj *term_canvas(const struct kobj *o) {
    return T(o)->canvas;
}

/* ===== Sichern und laden ===================================================== */

void term_ckpt_info(const struct kobj *o, uint32_t *cols, uint32_t *rows) {
    *cols = T(o)->cols;
    *rows = T(o)->rows;
}

struct kobj *term_ckpt_make(uint32_t cols, uint32_t rows) {
    if (cols == 0 || rows == 0 || cols > MAX_COLS || rows > MAX_ROWS) {
        return NULL;
    }
    struct term *t = term_alloc(cols, rows);
    return t != NULL ? &t->obj : NULL;
}

void term_ckpt_collect(struct ckpt_w *w) {
    if (main_term != NULL) {
        ckpt_collect(w, main_term);
    }
    if (log_term != NULL) {
        ckpt_collect(w, log_term);
    }
}

/* Für jedes Terminal der Objekttabelle: seine Leinwand, Cursor, Farben, Gitter, Eingabe */
void term_ckpt_save(struct ckpt_w *w, struct kobj *const *objs, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (!term_is(objs[i])) {
            continue;
        }
        const struct term *t = T(objs[i]);
        ckpt_w32(w, i + 1);
        ckpt_wobj(w, t->canvas);
        ckpt_w32(w, t->col);
        ckpt_w32(w, t->row);
        ckpt_w8(w, t->fg);
        ckpt_w8(w, t->bg);
        ckpt_w8(w, t->bright);
        ckpt_w8(w, t->to_console);
        for (uint32_t k = 0; k < t->cols * t->rows; k++) {
            const struct cell *c = cell((struct term *)t, k % t->cols, k / t->cols);   // in sichtbarer Reihenfolge
            ckpt_w32(w, c->cp);
            ckpt_w8(w, c->fg);
            ckpt_w8(w, c->bg);
        }
        uint32_t m = t->ihead - t->itail;
        ckpt_w32(w, m);
        for (uint32_t k = 0; k < m; k++) {
            ckpt_w32(w, (uint32_t)t->in[(t->itail + k) % TERM_IN]);
        }
    }
    ckpt_w32(w, 0);
    ckpt_wobj(w, main_term);
    ckpt_wobj(w, log_term);
}

static struct kobj *pending_main, *pending_log;
static struct kobj *loaded[64];          // Terminals der geladenen Welt: nach dem Laden neu malen
static uint32_t nloaded;


void term_ckpt_load(struct ckpt_r *r, struct kobj *const *objs, uint32_t n) {
    for (;;) {
        uint32_t idx = ckpt_r32(r);
        if (idx == 0 || ckpt_failed(r)) {
            break;
        }
        if (idx > n || !term_is(objs[idx - 1])) {
            ckpt_fail(r, "Terminal-Abschnitt passt nicht zur Objekttabelle");
            return;
        }
        struct term *t = T(objs[idx - 1]);
        struct kobj *c = ckpt_robj(r);
        uint32_t cw, ch;
        if (t->canvas != NULL || !canvas_size(c, &cw, &ch) || cw / FONT_WIDTH < t->cols || ch / FONT_HEIGHT < t->rows) {
            ckpt_fail(r, "Terminal ohne passende Leinwand");
            return;
        }
        t->canvas = c;
        kobj_get(c);
        t->col = ckpt_r32(r);
        t->row = ckpt_r32(r);
        t->fg = ckpt_r8(r);
        t->bg = ckpt_r8(r);
        t->bright = ckpt_r8(r) != 0;
        t->to_console = ckpt_r8(r) != 0;
        if (t->col > t->cols || t->row >= t->rows || t->fg > 15 || (t->bg > 15 && t->bg != BG_DEFAULT)) {
            ckpt_fail(r, "Terminal-Zustand unsinnig");
            return;
        }
        for (uint32_t k = 0; k < t->cols * t->rows; k++) {
            t->cells[k].cp = ckpt_r32(r);
            t->cells[k].fg = ckpt_r8(r);
            t->cells[k].bg = ckpt_r8(r);
            if (t->cells[k].fg > 15 || (t->cells[k].bg > 15 && t->cells[k].bg != BG_DEFAULT)) {
                ckpt_fail(r, "Terminal-Zelle unsinnig");
                return;
            }
        }
        t->top = 0;
        if (nloaded < 64) {
            kobj_get(&t->obj);
            loaded[nloaded++] = &t->obj;
        }
        uint32_t m = ckpt_r32(r);
        if (m > TERM_IN) {
            ckpt_fail(r, "Terminal-Eingabe zu lang");
            return;
        }
        for (uint32_t k = 0; k < m; k++) {
            t->in[t->ihead++ % TERM_IN] = (int32_t)ckpt_r32(r);
        }
    }
    pending_main = ckpt_robj(r);
    pending_log = ckpt_robj(r);
    if ((pending_main != NULL && !term_is(pending_main)) || (pending_log != NULL && !term_is(pending_log))) {
        ckpt_fail(r, "Haupt- oder Protokoll-Terminal ist kein Terminal");
    }
    for (uint32_t i = 0; i < n && !ckpt_failed(r); i++) {
        if (term_is(objs[i]) && T(objs[i])->canvas == NULL) {
            ckpt_fail(r, "Terminal ohne Leinwand");
        }
    }
}

void term_ckpt_end(bool ok) {
    for (uint32_t i = 0; i < nloaded; i++) {
        if (ok) {
            redraw_all(T(loaded[i]));   // der Kernel selbst — die Leinwand ist leer (Pixel werden nicht gesichert)
        }
        kobj_put(loaded[i]);
    }
    nloaded = 0;
    if (ok) {
        if (pending_main != NULL) {
            kobj_get(pending_main);
        }
        if (pending_log != NULL) {
            kobj_get(pending_log);
        }
        term_set_main(pending_main);
        term_set_log(pending_log);
    }
    pending_main = pending_log = NULL;
}
