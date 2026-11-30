#include "ckpt.h"
#include "blk.h"
#include "boot.h"
#include "chan.h"
#include "console.h"
#include "disk.h"
#include "event.h"
#include "heap.h"
#include "hlist.h"
#include "bank.h"
#include "initrd.h"
#include "kprintf.h"
#include "kstring.h"
#include "revoke.h"
#include "task.h"
#include "nic.h"
#include "gfx.h"
#include "mouse.h"
#include "term.h"
#include "input.h"
#include "timer.h"
#include "trace.h"

/* ===== Kopf einer Sicherung (Sektor 0 ihres Bereichs) ====================== */

#define MAGIC        "VOIDWELT"
#define VERSION      8          // bei jeder Änderung am Format hochzählen: alte Sicherungen gelten dann nicht
/* Zusätzlich: ändert sich eine Zahl, die roh in der Sicherung steht (Objekttypen, Wartegründe, Plätze),
   gilt die Sicherung ebenfalls nicht — auch wenn jemand vergisst, VERSION hochzuzählen. */
#define FINGERPRINT  ((uint32_t)KOBJ_TYPE_COUNT << 24 | (uint32_t)BLOCK_CKPT << 16 | CAP_SLOTS << 8 | CAP_VIA)
#define FLAG_EMPTY   1          // die Welt war zu Ende: frisch starten
#define END_MARK     0x454E4445u    // "EDNE" am Ende des Inhalts
#define MAX_OBJECTS  1024
#define MAX_BYTES    (16u << 20) // höchstens 16 MiB pro Sicherung (Etappe 17: Programme wachsen)

struct header {
    char     magic[8];
    uint32_t version;
    uint32_t fingerprint;
    uint32_t flags;
    uint64_t generation;        // zählt jede Sicherung hoch — die höchste gültige gilt
    uint64_t bytes;             // Länge des Inhalts (ab Sektor 1 des Bereichs)
    uint64_t sum;               // FNV-1a über den Inhalt
    uint64_t world_us;          // Uhr der Welt beim Sichern
    uint64_t disk_sectors;      // so groß war die Platte (andere Größe = andere Aufteilung: ungültig)
    uint64_t hsum;              // FNV-1a über alle Felder davor
};

static struct ckpt_stats st;
static struct blk_dev *dev;
static uint64_t cap_bytes;              // so viel Inhalt passt in einen Bereich
static uint64_t next_generation = 1;
static int      good_area = -1;         // hier liegt die letzte gute Sicherung (geladen oder geschrieben)
static bool     requested;
static int      world_first;
static uint64_t last_take_us;

static struct kobj checkpoint_obj = { .type = KOBJ_CHECKPOINT, .refs = 1, .name = "Sicherung" };

struct kobj *kobj_checkpoint(void) {
    return &checkpoint_obj;
}

const struct ckpt_stats *ckpt_stats(void) {
    return &st;
}

uint64_t ckpt_capacity(void) {
    return st.enabled ? cap_bytes : 0;
}

bool ckpt_available(void) {
    return st.enabled;
}

static uint64_t fnv(const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

static uint64_t parse_u64(const char *s) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (uint64_t)(*s++ - '0');
    }
    return v;
}

void ckpt_layout(void) {
    memset(&st, 0, sizeof st);
    st.interval_s = 30;
    char opt[16];
    if (boot_cmdline_get("ckpt", opt, sizeof opt)) {
        st.interval_s = parse_u64(opt);
        if (st.interval_s > 86400) {
            st.interval_s = 86400;      // höchstens einmal am Tag (und kein Überlauf beim Umrechnen in µs)
        }
    }
    dev = blk_get(0);
    if (dev == NULL || blk_readonly(dev) || blk_sectors(dev) < 4096) {
        // keine, schreibgeschützte oder zu kleine Platte (< 2 MiB): ganz für Programme, keine Sicherungen
        if (dev != NULL) {
            st.user_sectors = blk_sectors(dev);
            disk_set_user(0, st.user_sectors);
        }
        TRACE(TC_DEV, "Sicherungen: aus (keine, schreibgeschützte oder zu kleine Platte)");
        return;
    }
    uint64_t s = blk_sectors(dev), q = (s / 4) & ~7ull;
    st.enabled = true;
    st.user_first = 0;
    st.user_sectors = s - 2 * q;
    st.area[0] = (struct ckpt_area_info){ .first = s - 2 * q, .sectors = q };
    st.area[1] = (struct ckpt_area_info){ .first = s - q, .sectors = q };
    cap_bytes = (q - 1) * BLK_SECTOR < MAX_BYTES ? (q - 1) * BLK_SECTOR : MAX_BYTES;
    disk_set_user(0, st.user_sectors);
    TRACE(TC_DEV, "Platte aufgeteilt: %lu Sektoren für Programme, 2 x %lu für Sicherungen", st.user_sectors, q);
}

static bool read_header(int a, struct header *h) {
    static uint8_t sec[BLK_SECTOR];
    if (!blk_rw_sync(dev, false, st.area[a].first, 1, sec)) {
        return false;
    }
    memcpy(h, sec, sizeof *h);
    return memcmp(h->magic, MAGIC, 8) == 0 && h->version == VERSION && h->fingerprint == FINGERPRINT &&
           h->hsum == fnv(h, offsetof(struct header, hsum)) && h->bytes <= cap_bytes &&
           h->disk_sectors == blk_sectors(dev) && h->generation < (1ull << 48);    // (Nummern laufen so nie über)
}

void ckpt_scan(void) {
    if (!st.enabled) {
        return;
    }
    for (int a = 0; a < 2; a++) {
        struct header h;
        struct ckpt_area_info *ai = &st.area[a];
        ai->valid = read_header(a, &h);
        if (ai->valid) {
            ai->empty = h.flags & FLAG_EMPTY;
            ai->generation = h.generation;
            ai->bytes = h.bytes;
            ai->world_us = h.world_us;
            if (h.generation >= next_generation) {
                next_generation = h.generation + 1;
                good_area = a;          // die neueste: die nächste Sicherung kommt in den anderen Bereich
            }
        }
    }
}

/* ===== Schreiben ============================================================= */

struct ckpt_w {
    uint8_t     *buf;
    size_t       n, cap;
    bool         bad;
    const char  *why;
    struct kobj *objs[MAX_OBJECTS];
    uint32_t     nobjs;
};

static void wfail(struct ckpt_w *w, const char *why) {
    if (!w->bad) {
        w->bad = true;
        w->why = why;
    }
}

void ckpt_wbytes(struct ckpt_w *w, const void *p, size_t n) {
    if (w->bad || n > w->cap - w->n) {
        wfail(w, "die Welt ist zu groß für den Sicherungsbereich");
        return;
    }
    memcpy(w->buf + w->n, p, n);
    w->n += n;
}
void ckpt_w8(struct ckpt_w *w, uint8_t v)   { ckpt_wbytes(w, &v, 1); }
void ckpt_w32(struct ckpt_w *w, uint32_t v) { ckpt_wbytes(w, &v, 4); }
void ckpt_w64(struct ckpt_w *w, uint64_t v) { ckpt_wbytes(w, &v, 8); }
void ckpt_wstr(struct ckpt_w *w, const char *s) {
    uint32_t n = (uint32_t)strlen(s);
    ckpt_w32(w, n);
    ckpt_wbytes(w, s, n);
}

static int64_t obj_index(const struct ckpt_w *w, const struct kobj *o) {
    for (uint32_t i = 0; i < w->nobjs; i++) {
        if (w->objs[i] == o) {
            return i;
        }
    }
    return -1;
}

void ckpt_collect(struct ckpt_w *w, struct kobj *o) {
    if (o == NULL || obj_index(w, o) >= 0) {
        return;
    }
    if (w->nobjs == MAX_OBJECTS) {
        wfail(w, "zu viele Objekte");
        return;
    }
    w->objs[w->nobjs++] = o;
}

void ckpt_collect_ref(struct ckpt_w *w, const struct cap_ref *r) {
    ckpt_collect(w, r->obj);
    for (uint8_t i = 0; i < r->nvia; i++) {
        ckpt_collect(w, r->via[i]);
    }
}

void ckpt_collect_entry(struct ckpt_w *w, const struct cap_entry *e) {
    ckpt_collect(w, e->obj);
    for (uint8_t i = 0; i < e->nvia; i++) {
        ckpt_collect(w, e->via[i]);
    }
}

void ckpt_wobj(struct ckpt_w *w, const struct kobj *o) {
    if (o == NULL) {
        ckpt_w32(w, 0);
        return;
    }
    int64_t i = obj_index(w, o);
    if (i < 0) {
        wfail(w, "Objekt wurde nicht gesammelt (Fehler im Kernel)");
    }
    ckpt_w32(w, (uint32_t)(i + 1));
}

static void wvia(struct ckpt_w *w, uint32_t rights, uint8_t nvia, struct kobj *const *via) {
    ckpt_w32(w, rights);
    ckpt_w8(w, nvia);
    for (uint8_t i = 0; i < nvia; i++) {
        ckpt_wobj(w, via[i]);
    }
}

void ckpt_wref(struct ckpt_w *w, const struct cap_ref *r) {
    ckpt_wobj(w, r->obj);
    wvia(w, r->rights, r->nvia, r->via);
    ckpt_w64(w, r->badge);          // Etappe 18
}

void ckpt_wentry(struct ckpt_w *w, const struct cap_entry *e) {
    ckpt_wobj(w, e->obj);
    wvia(w, e->rights, e->nvia, e->via);
    ckpt_w64(w, e->badge);          // Etappe 18
    ckpt_w8(w, e->revoked);
    ckpt_w64(w, e->gen);
}

/* Programm: Name (ohne .vbc) und Prüfsumme des Bytecodes — ändert er sich, gilt die Sicherung nicht */
static bool program_ident(const struct kobj *o, char *name, size_t max, uint64_t *hash) {
    ksnprintf(name, max, "%s", o->name);
    const struct initrd_file *f = initrd_find(name);
    size_t len = strlen(name);
    if (len > 4 && strcmp(name + len - 4, ".vbc") == 0) {
        name[len - 4] = '\0';
    }
    *hash = f != NULL ? fnv(f->data, f->size) : 0;
    return f != NULL;
}

static void write_object(struct ckpt_w *w, const struct kobj *o) {
    ckpt_w8(w, (uint8_t)o->type);
    switch (o->type) {
    case KOBJ_PROGRAM: {
        char name[64];
        uint64_t hash;
        if (!program_ident(o, name, sizeof name, &hash)) {
            wfail(w, "ein Programm ist nicht mehr im Archiv");
        }
        ckpt_wstr(w, name);
        ckpt_w64(w, hash);
        break;
    }
    case KOBJ_TASK:
        ckpt_w32(w, (uint32_t)task_ckpt_slot(o));
        break;
    case KOBJ_CHANNEL: {
        uint32_t idx;
        bool rx;
        if (!chan_ckpt_ident(o, &idx, &rx)) {
            wfail(w, "Kanal nicht gefunden (Fehler im Kernel)");
        }
        ckpt_w32(w, idx);
        ckpt_w8(w, rx);
        break;
    }
    case KOBJ_REVOKER:
        ckpt_w32(w, revoker_id(o));
        ckpt_w8(w, revoker_is_revoked(o));
        break;
    case KOBJ_BANK:
        bank_ckpt_write(w, o);
        break;
    case KOBJ_HLIST: {
        uint32_t idx, n;
        hlist_ckpt_ident(o, &idx, &n);
        ckpt_w32(w, idx);
        ckpt_w32(w, n);         // Inhalt erst hinter der Objekttabelle: er verweist auf andere Objekte
        break;
    }
    case KOBJ_CONSOLE:
        ckpt_w8(w, term_is(o));
        if (term_is(o)) {
            uint32_t tc, tr;
            term_ckpt_info(o, &tc, &tr);
            ckpt_w32(w, tc);
            ckpt_w32(w, tr);
        }
        break;
    case KOBJ_CANVAS: {
        uint32_t cw, chh, key;
        canvas_ckpt_info(o, &cw, &chh, &key);
        ckpt_w32(w, cw);
        ckpt_w32(w, chh);
        ckpt_w32(w, key);
        break;
    }
    case KOBJ_DISK: {
        uint8_t kind;
        uint32_t d;
        uint64_t first, count;
        disk_ckpt_info(o, &kind, &d, &first, &count);
        ckpt_w8(w, kind);
        ckpt_w32(w, d);
        ckpt_w64(w, first);
        ckpt_w64(w, count);
        break;
    }
    default:
        break;          // Konsole, Uhr, Katalog, Unterbrechung, Taskliste, Sicherung, Netzkarte: gibt es nur einmal
    }
}

static bool write_sync(uint64_t sector, const uint8_t *p, size_t bytes) {
    uint64_t n = (bytes + BLK_SECTOR - 1) / BLK_SECTOR;
    static uint8_t tail[BLK_SECTOR];
    uint64_t whole = bytes / BLK_SECTOR;
    if (whole > 0 && !blk_rw_sync(dev, true, sector, (uint32_t)whole, (void *)p)) {
        return false;
    }
    if (n > whole) {                    // letzter, angefangener Sektor: mit Nullen auffüllen
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + whole * BLK_SECTOR, bytes - whole * BLK_SECTOR);
        if (!blk_rw_sync(dev, true, sector + whole, 1, tail)) {
            return false;
        }
    }
    return true;
}

static bool write_header(int a, uint32_t flags, uint64_t gen, uint64_t bytes, uint64_t sum, uint64_t world) {
    static uint8_t sec[BLK_SECTOR];
    struct header h = { .version = VERSION, .fingerprint = FINGERPRINT, .flags = flags, .generation = gen, .bytes = bytes, .sum = sum,
                        .world_us = world, .disk_sectors = blk_sectors(dev) };
    memcpy(h.magic, MAGIC, 8);
    h.hsum = fnv(&h, offsetof(struct header, hsum));
    memset(sec, 0, sizeof sec);
    memcpy(sec, &h, sizeof h);
    return blk_rw_sync(dev, true, st.area[a].first, 1, sec) && blk_flush_sync(dev);
}

/* Wohin die nächste Sicherung kommt: nie in den Bereich mit der letzten guten — auch nicht, wenn die
   neueste beschädigt war und die ältere geladen wurde (sonst stünde nach einem Absturz beim Schreiben
   keine gute mehr auf der Platte). Gibt es noch keine gute: nach der Nummer abwechselnd. */
static int target_area(uint64_t gen) {
    return good_area >= 0 ? 1 - good_area : (int)(gen % 2);
}

static struct ckpt_w *wbuf;

/* Die Welt anhalten (wir sind zwischen zwei Scheiben des Schedulers) und aufschreiben */
static bool take(void) {
    uint64_t t0 = timer_now_us();
    if (wbuf == NULL) {
        wbuf = kzalloc(sizeof *wbuf);
        if (wbuf != NULL) {
            wbuf->buf = kmalloc(cap_bytes);
            if (wbuf->buf == NULL) {
                kfree(wbuf);
                wbuf = NULL;
            }
        }
        if (wbuf == NULL) {
            st.failed++;
            return false;
        }
    }
    struct ckpt_w *w = wbuf;
    w->n = 0;
    w->cap = cap_bytes;
    w->bad = false;
    w->why = NULL;
    w->nobjs = 0;

    // 1. Sammeln: welche Objekte gibt es in der Welt?
    task_ckpt_collect(w);
    chan_ckpt_collect(w);
    event_ckpt_collect(w);
    hlist_ckpt_collect(w);      // Etappe 16: alle Handle-Listen samt Inhalt
    bank_ckpt_collect(w);       // Etappe 17: alle Speicherbänke
    term_ckpt_collect(w);       // Etappe 20b: Haupt- und Protokoll-Terminal
    // ... und die Leinwand jedes Terminals: sie hängt oft nur an ihm (Review-Fund — sonst scheiterte jede
    // Sicherung). Die Tabelle wächst dabei; Leinwände verweisen auf nichts weiter.
    for (uint32_t i = 0; i < w->nobjs; i++) {
        if (term_is(w->objs[i]) && term_canvas(w->objs[i]) != NULL) {
            ckpt_collect(w, term_canvas(w->objs[i]));
        }
    }

    // 2. Aufschreiben
    uint64_t world = timer_now_us();
    ckpt_w64(w, world);
    ckpt_w32(w, (uint32_t)world_first);
    ckpt_w32(w, (uint32_t)task_ckpt_next_id());
    ckpt_w32(w, revoker_next_id());
    ckpt_w32(w, chan_ckpt_count());
    ckpt_w32(w, hlist_ckpt_count());
    ckpt_w32(w, w->nobjs);
    for (uint32_t i = 0; i < w->nobjs; i++) {
        write_object(w, w->objs[i]);
    }
    chan_ckpt_save(w);
    hlist_ckpt_save(w);
    bank_ckpt_save(w, w->objs, w->nobjs);   // Etappe 17: wer bezahlt für wen
    term_ckpt_save(w, w->objs, w->nobjs);   // Etappe 20b: Gitter, Leinwand und Eingabe jedes Terminals
    uint32_t ntasks = task_ckpt_save(w);
    event_ckpt_save(w);
    gfx_ckpt_save(w);           // Etappe 20: wem der Bildschirm gehört
    kbd_ckpt_save(w);           // Etappe 20b: ... und die Tastatur
    ckpt_w32(w, END_MARK);
    if (w->bad) {
        kprintf(ANSI_YELLOW "[Sicherung gescheitert: %s]" ANSI_RESET "\n", w->why);
        st.failed++;
        return false;
    }

    // 3. In den älteren Bereich: erst der Inhalt, dann der Kopf — beides mit flush dahinter
    uint64_t gen = next_generation;
    int a = target_area(gen);
    uint64_t sum = fnv(w->buf, w->n);
    if (!write_sync(st.area[a].first + 1, w->buf, w->n) || !blk_flush_sync(dev) ||
        !write_header(a, 0, gen, w->n, sum, world)) {
        kprintf(ANSI_YELLOW "[Sicherung gescheitert: Schreibfehler auf der Platte]" ANSI_RESET "\n");
        st.failed++;
        return false;
    }
    next_generation = gen + 1;
    good_area = a;
    st.area[a] = (struct ckpt_area_info){ .first = st.area[a].first, .sectors = st.area[a].sectors,
                                          .valid = true, .generation = gen, .bytes = w->n, .world_us = world };
    st.taken++;
    st.last_generation = gen;
    st.last_bytes = w->n;
    st.last_us = timer_now_us() - t0;
    st.last_tasks = ntasks;
    st.last_objects = w->nobjs;
    st.last_channels = chan_ckpt_count();
    TRACE(TC_DEV, "Sicherung %lu: %lu Byte, %lu Tasks, %lu µs", gen, w->n, (uint64_t)ntasks, st.last_us);
    return true;
}

void ckpt_world_begin(int first) {
    world_first = first;
    st.active = st.enabled;
    last_take_us = timer_now_us();
    requested = false;
}

void ckpt_world_end(void) {
    if (!st.active) {
        return;
    }
    st.active = false;
    task_ckpt_done(-1);         // wer noch auf eine Sicherung wartet: gibt es nicht mehr
    uint64_t gen = next_generation++;
    int a = target_area(gen);
    if (write_header(a, FLAG_EMPTY, gen, 0, fnv("", 0), timer_now_us())) {
        st.area[a].valid = true;
        st.area[a].empty = true;
        st.area[a].generation = gen;
        st.area[a].bytes = 0;
        st.area[a].world_us = timer_now_us();
        good_area = a;
        TRACE(TC_DEV, "Welt zu Ende: Sicherung %lu als leer vermerkt", gen);
    }
}

void ckpt_tick(void) {
    if (!st.active) {
        return;
    }
    uint64_t now = timer_now_us();
    if (!requested && (st.interval_s == 0 || now - last_take_us < st.interval_s * 1000000)) {
        return;
    }
    bool ok = take();
    requested = false;
    last_take_us = timer_now_us();
    task_ckpt_done(ok ? 1 : -1);
}

/* ===== Lesen ================================================================= */

struct ckpt_r {
    const uint8_t *buf;
    size_t         n, pos;
    bool           bad;
    const char    *why;
    struct kobj  **objs;
    uint32_t       nobjs;
};

void ckpt_fail(struct ckpt_r *r, const char *why) {
    if (!r->bad) {
        r->bad = true;
        r->why = why;
    }
}

bool ckpt_failed(const struct ckpt_r *r) {
    return r->bad;
}

void ckpt_rbytes(struct ckpt_r *r, void *p, size_t n) {
    if (r->bad || n > r->n - r->pos) {
        ckpt_fail(r, "Inhalt endet zu früh");
        memset(p, 0, n);
        return;
    }
    memcpy(p, r->buf + r->pos, n);
    r->pos += n;
}
uint8_t  ckpt_r8(struct ckpt_r *r)  { uint8_t v;  ckpt_rbytes(r, &v, 1); return v; }
uint32_t ckpt_r32(struct ckpt_r *r) { uint32_t v; ckpt_rbytes(r, &v, 4); return v; }
uint64_t ckpt_r64(struct ckpt_r *r) { uint64_t v; ckpt_rbytes(r, &v, 8); return v; }

void ckpt_rstr(struct ckpt_r *r, char *buf, size_t max) {
    uint32_t n = ckpt_r32(r);
    if (n >= max) {
        ckpt_fail(r, "Text zu lang");
        buf[0] = '\0';
        return;
    }
    ckpt_rbytes(r, buf, n);
    buf[r->bad ? 0 : n] = '\0';
}

struct kobj *ckpt_robj(struct ckpt_r *r) {
    uint32_t id = ckpt_r32(r);
    if (id == 0) {
        return NULL;
    }
    if (id > r->nobjs || r->objs[id - 1] == NULL) {
        ckpt_fail(r, "Verweis auf ein unbekanntes Objekt");
        return NULL;
    }
    return r->objs[id - 1];
}

static uint8_t rvia(struct ckpt_r *r, uint32_t *rights, struct kobj **via) {
    *rights = ckpt_r32(r);
    if (*rights & ~CAP_R_ALL) {
        ckpt_fail(r, "unbekannte Rechte-Bits");      // Fund aus dem Test: sonst stünden sie im Handle
    }
    uint8_t nvia = ckpt_r8(r);
    if (nvia > CAP_VIA) {
        ckpt_fail(r, "zu viele Widerrufer");
        nvia = 0;
    }
    for (uint8_t i = 0; i < nvia; i++) {
        via[i] = ckpt_robj(r);
        if (via[i] == NULL || via[i]->type != KOBJ_REVOKER) {
            ckpt_fail(r, "Widerrufer erwartet");
            return 0;
        }
    }
    return nvia;
}

void ckpt_rref(struct ckpt_r *r, struct cap_ref *out) {
    memset(out, 0, sizeof *out);
    struct kobj *o = ckpt_robj(r);
    struct kobj *via[CAP_VIA];
    uint32_t rights;
    uint8_t nvia = rvia(r, &rights, via);
    uint64_t badge = ckpt_r64(r);
    if (r->bad || o == NULL) {
        return;
    }
    if (badge != 0 && !chan_is_tx(o)) {
        ckpt_fail(r, "Marke an einem Handle, das kein Sendeende ist");
        return;
    }
    out->obj = o;
    out->rights = rights;
    out->nvia = nvia;
    out->badge = badge;
    kobj_get(o);
    for (uint8_t i = 0; i < nvia; i++) {
        out->via[i] = via[i];
        kobj_get(via[i]);
    }
}

void ckpt_rentry(struct ckpt_r *r, struct cap_entry *out) {
    memset(out, 0, sizeof *out);
    struct kobj *o = ckpt_robj(r);
    struct kobj *via[CAP_VIA];
    uint32_t rights;
    uint8_t nvia = rvia(r, &rights, via);
    uint64_t badge = ckpt_r64(r);
    bool revoked = ckpt_r8(r);
    uint64_t gen = ckpt_r64(r);
    if (r->bad) {
        return;
    }
    out->gen = gen;
    out->revoked = revoked && o == NULL;
    if (o == NULL) {
        return;             // frei oder Grabstein
    }
    if (badge != 0 && !chan_is_tx(o)) {
        ckpt_fail(r, "Marke an einem Handle, das kein Sendeende ist");
        return;
    }
    out->obj = o;
    out->rights = rights;
    out->nvia = nvia;
    out->badge = badge;
    kobj_get(o);
    for (uint8_t i = 0; i < nvia; i++) {
        out->via[i] = via[i];
        kobj_get(via[i]);
    }
}

/* Objekttabelle lesen. apply = false: nur prüfen, ob alle Programme noch dieselben sind. */
static void read_objects(struct ckpt_r *r, uint32_t n, bool apply) {
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        uint8_t type = ckpt_r8(r);
        struct kobj *o = NULL;
        switch (type) {
        case KOBJ_CONSOLE: {                                // Etappe 20b: die Text-Konsole oder ein Terminal
            uint8_t is_term = ckpt_r8(r);
            if (!is_term) {
                o = kobj_console();
                break;
            }
            uint32_t tc = ckpt_r32(r), tr = ckpt_r32(r);
            if (apply) {
                o = term_ckpt_make(tc, tr);
            }
            break;
        }
        case KOBJ_CLOCK:      o = kobj_clock(); break;
        case KOBJ_CATALOG:    o = kobj_catalog(); break;
        case KOBJ_INTERRUPT:  o = kobj_interrupt(); break;
        case KOBJ_TASKLIST:   o = kobj_tasklist(); break;
        case KOBJ_CHECKPOINT: o = kobj_checkpoint(); break;
        case KOBJ_NIC:        o = nic_object(); break;     // Etappe 19: auch ohne Karte (sendet dann nichts)
        case KOBJ_SCREEN:     o = gfx_screen_object(); break;  // Etappe 20: auch ohne Bildschirm
        case KOBJ_POINTER:    o = mouse_object(); break;
        case KOBJ_KEYBOARD:   o = kobj_keyboard(); break;  // Etappe 20b
        case KOBJ_CANVAS: {                                 // Etappe 20: leer — Pixel werden nicht gesichert
            uint32_t cw = ckpt_r32(r), chh = ckpt_r32(r), key = ckpt_r32(r);
            if (apply) {
                o = canvas_ckpt_make(cw, chh, key);
            }
            break;
        }
        case KOBJ_PROGRAM: {
            char name[64], err[128];
            ckpt_rstr(r, name, sizeof name);
            uint64_t hash = ckpt_r64(r);
            char file[72];
            ksnprintf(file, sizeof file, "%s.vbc", name);
            const struct initrd_file *f = initrd_find(file);
            if (f == NULL || fnv(f->data, f->size) != hash) {
                static char why[96];
                ksnprintf(why, sizeof why, "Programm %s fehlt oder hat sich geändert", name);
                ckpt_fail(r, why);
                break;
            }
            if (apply) {
                o = program_open(name, err, sizeof err);
                if (o == NULL) {
                    ckpt_fail(r, "Programm lässt sich nicht mehr öffnen");
                }
            }
            break;
        }
        case KOBJ_TASK: {
            uint32_t slot = ckpt_r32(r);
            if (apply) {
                o = task_ckpt_obj(r, slot);
            }
            break;
        }
        case KOBJ_CHANNEL: {
            uint32_t idx = ckpt_r32(r);
            bool rx = ckpt_r8(r);
            if (apply) {
                o = chan_ckpt_obj(r, idx, rx);
            }
            break;
        }
        case KOBJ_REVOKER: {
            uint32_t id = ckpt_r32(r);
            bool revoked = ckpt_r8(r);
            if (apply) {
                o = revoker_ckpt_make(id, revoked);
            }
            break;
        }
        case KOBJ_BANK:
            o = bank_ckpt_read(r, apply);
            break;
        case KOBJ_HLIST: {
            uint32_t idx = ckpt_r32(r), n = ckpt_r32(r);
            if (apply) {
                o = hlist_ckpt_obj(r, idx, n);
            }
            break;
        }
        case KOBJ_DISK: {
            uint8_t kind = ckpt_r8(r);
            uint32_t d = ckpt_r32(r);
            uint64_t first = ckpt_r64(r), count = ckpt_r64(r);
            if (apply) {
                o = disk_ckpt_make(kind, d, first, count);
            }
            break;
        }
        default:
            ckpt_fail(r, "unbekannter Objekttyp");
            break;
        }
        if (apply) {
            if (o == NULL) {
                ckpt_fail(r, "Objekt lässt sich nicht anlegen");
            }
            r->objs[i] = o;
        }
    }
}

static bool load(const uint8_t *buf, size_t n, int *first) {
    struct ckpt_r rd = { .buf = buf, .n = n }, *r = &rd;
    uint64_t world = ckpt_r64(r);
    *first = (int)ckpt_r32(r);
    uint32_t next_task = ckpt_r32(r), next_revoker = ckpt_r32(r);
    uint32_t nchans = ckpt_r32(r);
    uint32_t nlists = ckpt_r32(r);
    uint32_t nobjs = ckpt_r32(r);
    if (nobjs > MAX_OBJECTS || nchans > MAX_OBJECTS || nlists > MAX_OBJECTS) {
        ckpt_fail(r, "unsinnige Anzahl Objekte");
    }
    // Probedurchlauf: sind alle Programme noch dieselben? Erst danach wird etwas angelegt.
    size_t objs_at = r->pos;
    read_objects(r, nobjs, false);
    if (r->bad) {
        st.restore_error = r->why;
        return false;
    }
    if (!task_ckpt_begin()) {
        st.restore_error = "es laufen noch Tasks";
        return false;
    }
    // Die Uhr der Welt läuft dort weiter, wo sie stand (nie rückwärts)
    uint64_t now = timer_now_us();
    if (world > now) {
        timer_world_skip(world - now);
    }
    rd.pos = objs_at;
    rd.objs = kzalloc(sizeof(struct kobj *) * (nobjs ? nobjs : 1));
    rd.nobjs = nobjs;
    if (rd.objs == NULL) {
        st.restore_error = "kein Speicher";
        return false;
    }
    chan_ckpt_begin(r, nchans);
    hlist_ckpt_begin(r, nlists);
    read_objects(r, nobjs, true);
    chan_ckpt_load(r);
    hlist_ckpt_load(r);
    bank_ckpt_load(r, rd.objs, nobjs);
    term_ckpt_load(r, rd.objs, nobjs);
    st.restored_tasks = task_ckpt_load(r);
    bank_ckpt_check(r, rd.objs, nobjs);     // Etappe 17: Baum der Bänke und Abrechnungen stimmig?
    if (!r->bad) {
        bank_ckpt_recount();
    }
    event_ckpt_load(r);
    gfx_ckpt_load(r);
    kbd_ckpt_load(r);
    if (!r->bad && ckpt_r32(r) != END_MARK) {
        ckpt_fail(r, "Ende-Marke fehlt");
    }
    if (!r->bad) {
        task_ckpt_set_next_id((int)next_task);
        revoker_set_next_id(next_revoker);
        event_ckpt_end(true);
        gfx_ckpt_end(true);     // Etappe 20: der Desktop bekommt "neu zeichnen"
        kbd_ckpt_end(true);
        term_ckpt_end(true);
        chan_ckpt_end(true);
        hlist_ckpt_end(true);
        kfree(rd.objs);
        task_changed();         // der Verklemmungs-Suche sagen: hier ist eine neue Welt
        return true;
    }
    // Gescheitert: alles, was schon angelegt ist, wieder abbauen — in dieser Reihenfolge:
    // Kanäle können sich nicht mehr selbst freigeben (das tun wir gleich), Bindungen und wartende
    // Nachrichten lassen ihre Verweise los, dann die Tasks, dann die Kanäle, dann übrige Objekte.
    st.restore_error = r->why;
    // Solange abgebaut wird, halten wir selbst einen Verweis: sonst verschwände ein Objekt mitten im
    // Abbau, und die Schleife unten läse freigegebenen Speicher
    for (uint32_t i = 0; i < nobjs; i++) {
        struct kobj *o = rd.objs[i];
        if (o != NULL && o->type != KOBJ_TASK && o->type != KOBJ_CHANNEL) {
            kobj_get(o);
        }
    }
    bank_ckpt_abort(rd.objs, nobjs);    // Etappe 17: Abrechnungen lösen, solange alle Objekte noch da sind
    event_ckpt_end(false);
    gfx_ckpt_end(false);
    kbd_ckpt_end(false);
    term_ckpt_end(false);
    chan_ckpt_disarm();
    hlist_ckpt_disarm();
    chan_ckpt_release_messages();
    hlist_ckpt_release();       // Listen lassen ihren Inhalt los, bevor die Tasks abgebaut werden
    task_ckpt_abort();
    for (uint32_t i = 0; i < nobjs; i++) {
        struct kobj *o = rd.objs[i];
        // Unseren Verweis wieder abgeben: was sonst niemand hält (Programm, Widerrufer, Ausschnitt), ist weg.
        // VOR chan_ckpt_end: danach sind die Kanal-Enden in rd.objs schon freigegeben.
        if (o != NULL && o->type != KOBJ_TASK && o->type != KOBJ_CHANNEL) {
            kobj_put(o);
        }
    }
    chan_ckpt_end(false);
    hlist_ckpt_end(false);
    kfree(rd.objs);
    return false;
}

bool ckpt_restore(int *first) {
    st.restore_error = NULL;
    if (!st.enabled) {
        return false;
    }
    char opt[8];
    if (boot_cmdline_get("fresh", opt, sizeof opt) && strcmp(opt, "0") != 0) {
        kprintf("  Sicherung    " ANSI_GRAY "nicht geladen (fresh=1)" ANSI_RESET "\n");
        return false;
    }
    // Die neueste gültige zuerst; ist ihr Inhalt kaputt, die andere
    int order[2] = { 0, 1 };
    if (st.area[1].generation > st.area[0].generation) {
        order[0] = 1;
        order[1] = 0;
    }
    for (int k = 0; k < 2; k++) {
        struct ckpt_area_info *ai = &st.area[order[k]];
        if (!ai->valid) {
            continue;
        }
        if (ai->empty) {
            kprintf("  Sicherung    Nr. %lu: die Welt war zu Ende — frischer Start\n", ai->generation);
            return false;
        }
        uint8_t *buf = kmalloc(ai->bytes ? ai->bytes : 1);
        if (buf == NULL) {
            st.restore_error = "kein Speicher";
            return false;
        }
        uint64_t sectors = (ai->bytes + BLK_SECTOR - 1) / BLK_SECTOR;
        bool ok = true;
        // In Stücken lesen (der letzte Sektor ist nur teilweise Inhalt)
        static uint8_t sec[BLK_SECTOR];
        for (uint64_t s = 0; s < sectors && ok; s++) {
            ok = blk_rw_sync(dev, false, ai->first + 1 + s, 1, sec);
            uint64_t part = ai->bytes - s * BLK_SECTOR < BLK_SECTOR ? ai->bytes - s * BLK_SECTOR : BLK_SECTOR;
            memcpy(buf + s * BLK_SECTOR, sec, part);
        }
        struct header h;
        if (ok && read_header(order[k], &h) && fnv(buf, ai->bytes) == h.sum) {
            int f = 0;
            if (load(buf, ai->bytes, &f)) {
                kfree(buf);
                *first = f;
                st.restored = true;
                good_area = order[k];
                st.restored_generation = ai->generation;
                st.last_generation = ai->generation;
                world_first = f;
                st.active = true;
                last_take_us = timer_now_us();
                TRACE(TC_DEV, "Welt aus Sicherung %lu geladen (%lu Byte)", ai->generation, ai->bytes);
                return true;
            }
            kprintf(ANSI_YELLOW "  Sicherung    Nr. %lu nicht ladbar: %s%s" ANSI_RESET "\n", ai->generation,
                    st.restore_error, k == 0 ? " — versuche die ältere" : "");
            kfree(buf);
            continue;           // die ältere passt vielleicht noch (z. B. zu den Programmen von damals)
        }
        kfree(buf);
        kprintf(ANSI_YELLOW "  Sicherung    Nr. %lu ist beschädigt (Prüfsumme) — versuche die ältere" ANSI_RESET "\n",
                ai->generation);
        st.restore_error = "Prüfsumme falsch";
    }
    return false;
}

/* ===== Das Objekt "Sicherung" für Programme ================================== */

const char *ckpt_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out) {
    (void)e;
    (void)a;
    if (op == 0 && n == 0) {                // checkpoint(): 1 gesichert, 2 wiederhergestellt, -1 ging nicht
        if (t->block == BLOCK_CKPT) {
            if (t->ckpt_result == 0) {
                return VM_WOULD_BLOCK;
            }
            *out = (uint64_t)(int64_t)t->ckpt_result;
            t->ckpt_result = 0;
            t->block = BLOCK_NONE;
            return NULL;
        }
        if (!st.active || t->owner == NULL) {
            *out = (uint64_t)-1;
            return NULL;
        }
        // Nicht hier mitten in der Anweisung sichern: der Scheduler tut es zwischen zwei Scheiben.
        // Der Task wartet so lange — und genau so steht er in der Sicherung. Lädt man sie später,
        // wacht er dort auf und bekommt 2: "die Welt wurde wiederhergestellt".
        t->block = BLOCK_CKPT;
        t->ckpt_result = 0;
        requested = true;
        return VM_WOULD_BLOCK;
    }
    if (op == 1 && n == 0) {                // last(): Nummer der letzten Sicherung (0 = noch keine)
        *out = st.last_generation;
        return NULL;
    }
    return "Sicherung kennt diese Operation nicht";
}

bool ckpt_wakeable(const struct vm_task *t) {
    return t->ckpt_result != 0;
}
