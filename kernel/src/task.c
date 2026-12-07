#include "task.h"
#include "console.h"
#include "cpu.h"
#include "heap.h"
#include "hlist.h"
#include "initrd.h"
#include "input.h"
#include "kprintf.h"
#include "kstring.h"
#include "timer.h"
#include "trace.h"
#include "chan.h"
#include "event.h"
#include "disk.h"
#include "ckpt.h"

#define SLICE_BUDGET 200000     // höchstens so viele Anweisungen am Stück (zusätzlich zum Timer)

static struct task tasks[MAX_TASKS];
static int  stop_id;        // sched_run(id): der Start-Task — endet er, endet alles
static bool stop_done;
static uint64_t last_check; // Timer-Tick der letzten Verklemmungs-Suche
static uint64_t sched_gen;  // zählt jede Änderung (Task lief, endete, Ereignis); Suche nur nach Änderungen
static uint64_t clean_gen = UINT64_MAX;     // bei diesem Stand war zuletzt nichts verklemmt
static int next_id = 1;
static struct task_record history[TASK_HISTORY];
static size_t nhistory;
static uint64_t switches;

/* ===== Katalog: welche Programme gibt es? =================================== */

static struct kobj catalog_obj = { .type = KOBJ_CATALOG, .refs = 1, .name = "Katalog" };

struct kobj *kobj_catalog(void) {
    return &catalog_obj;
}

static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

/* n-tes ausführbares Programm (nur oberste Ebene, keine tests/) */
static const struct initrd_file *catalog_entry(uint64_t n) {
    uint64_t k = 0;
    for (size_t i = 0; i < initrd_count(); i++) {
        const struct initrd_file *f = initrd_get(i);
        if (ends_with(f->name, ".vbc") && strchr_count(f->name, '/') == 0) {
            if (k++ == n) {
                return f;
            }
        }
    }
    return NULL;
}

/* ===== Programm-Objekt: ein geprüftes Modul, aus dem Tasks entstehen ========= */

/* Etappe 17: das Objekt samt Abrechnung (wer es geöffnet hat, bezahlt das geprüfte Modul) */
struct program {
    struct kobj        obj;
    struct bank_charge ch;
    uint64_t           bytes;
    bool               built;       // Etappe 21: aus Bytes im Programmspeicher gebaut (nicht aus dem Archiv)
};

static void program_release(struct kobj *o) {
    struct program *p = (struct program *)o;
    bank_uncharge(&p->ch);
    vm_module_free(o->data);
    kfree(p);
}

struct bank_charge *program_charge(struct kobj *o) {
    return &((struct program *)o)->ch;
}

bool program_built(const struct kobj *o) {
    return ((const struct program *)o)->built;
}

/* Prüfen und als Programm-Objekt verpacken. why: Grund des Scheiterns (meist der Verifier) */
/* Was ein geprüftes Modul den Kernel kostet: die Kopie der Datei (1x), Sprungziele (4 Bytes pro
   Code-Byte), Funktions- und Typtabellen — grob 5x die Datei (Fund aus dem Review: 3x war zu wenig) */
static uint64_t program_cost(size_t len) {
    return sizeof(struct program) + 5 * (uint64_t)len + 4096;
}

static struct kobj *program_new(const char *name, const uint8_t *bytes, size_t len, bool built,
                                char *why, size_t whylen) {
    struct vm_module *m = vm_load(name, bytes, len, why, whylen);
    if (m == NULL) {
        return NULL;
    }
    struct program *p = kzalloc(sizeof *p);
    if (p == NULL) {
        vm_module_free(m);
        ksnprintf(why, whylen, "kein Speicher");
        return NULL;
    }
    p->bytes = program_cost(len);
    p->built = built;
    struct kobj *o = &p->obj;
    o->type = KOBJ_PROGRAM;
    o->name = m->name;
    o->data = m;
    o->release = program_release;
    return o;       // refs = 0: wer es behält, ruft kobj_get (Handle, Task)
}

struct kobj *program_open(const char *name, char *err, size_t errlen) {
    char file[64];
    ksnprintf(file, sizeof file, "%s.vbc", name);
    const struct initrd_file *f = initrd_find(file);
    if (f == NULL) {
        ksnprintf(err, errlen, "Programm %s gibt es nicht", name);
        return NULL;
    }
    char why[128];
    struct kobj *o = program_new(f->name, f->data, f->size, false, why, sizeof why);
    if (o == NULL) {
        ksnprintf(err, errlen, "%s.vbc: %s", name, why);  // meist der Verifier, selten Speichermangel
    }
    return o;
}

/* Etappe 21: Programmnamen, die nicht aus dem Archiv kommen, landen in ps, jobs und Fehlermeldungen
   auf der Konsole — nur sichtbares ASCII (keine Escape-Sequenzen, keine Leerzeichen), kein '/', und
   nicht auf ".vbc" (ps zeigte "shell.vbc" sonst als "shell" — Fund aus dem Review) */
const char *program_name_problem(const uint8_t *name, size_t len) {
    if (len == 0 || len > PROGRAM_NAME_MAX) {
        return "Programmname leer oder länger als 40 Bytes";
    }
    for (size_t i = 0; i < len; i++) {
        if (name[i] <= 0x20 || name[i] >= 0x7F || name[i] == '/') {
            return "Programmname: nur sichtbare ASCII-Zeichen, kein '/' und keine Leerzeichen";
        }
    }
    if (len >= 4 && memcmp(name + len - 4, ".vbc", 4) == 0) {
        return "Programmname: nicht auf .vbc (so heißen die Dateien im Archiv)";
    }
    return NULL;
}

static uint64_t built_ok, built_rejected;

void program_build_stats(uint64_t *ok, uint64_t *rejected) {
    *ok = built_ok;
    *rejected = built_rejected;
}

static struct kobj *build(const char *name, const uint8_t *bytes, size_t len, char *err, size_t errlen,
                          bool count) {
    if (len > PROGRAM_BYTES_MAX) {
        built_rejected += count;
        ksnprintf(err, errlen, "%s: %lu Bytes (erlaubt bis %u)", name, (uint64_t)len, PROGRAM_BYTES_MAX);
        return NULL;
    }
    char why[128];
    struct kobj *o = program_new(name, bytes, len, true, why, sizeof why);
    if (o == NULL) {
        ksnprintf(err, errlen, "%s: %s", name, why);
        if (count) {
            built_rejected++;
            TRACE(TC_VM, "Katalog.build: %lu Bytes abgelehnt — kein Programm-Objekt, das leere Handle", (uint64_t)len);
        }
        return NULL;
    }
    if (count) {
        built_ok++;
        TRACE(TC_VM, "Programm aus %lu Bytes im Programmspeicher gebaut — der Verifier hat es angenommen",
              (uint64_t)len);
    }
    return o;
}

struct kobj *program_build(const char *name, const uint8_t *bytes, size_t len, char *err, size_t errlen) {
    return build(name, bytes, len, err, errlen, true);
}

/* Beim Laden einer Sicherung: dasselbe, aber kein neues "gebaut" in Zählern und Trace (Fund aus dem Review) */
struct kobj *program_rebuild(const char *name, const uint8_t *bytes, size_t len, char *err, size_t errlen) {
    return build(name, bytes, len, err, errlen, false);
}

/* Bank des Aufrufers belasten und ein Handle (lesen, weitergeben) anlegen — wie beim Öffnen */
static const char *program_hand_out(struct vm_task *t, struct kobj *p, cap_handle *out);

/* ===== Tasks ================================================================ */

const char SPAWN_ERR_EMPTY[] = "task.spawn: das Programm-Handle ist leer (open gescheitert? is_none prüft das)";

/*
 * Etappe 11: Scheitert open oder spawn an etwas, das der Aufrufer nicht in der Hand hat
 * (Programm fehlt, Verifier lehnt ab, Tabelle voll, kein Speicher), bekommt er ein LEERES
 * Handle zurück, und der Grund steht für err.text bereit. Programmierfehler (falsches
 * Handle, fehlendes Recht) brechen den Aufrufer weiterhin ab.
 */
static const char *fail_soft(struct vm_task *t, cap_handle *out, const char *why) {
    ksnprintf(t->last_err, sizeof t->last_err, "%s", why);
    // Abgeschnitten? Dann kein halbes UTF-8-Zeichen am Ende stehen lassen
    size_t len = strlen(t->last_err);
    if (len == sizeof t->last_err - 1) {
        size_t start = len;
        while (start > 0 && ((uint8_t)t->last_err[start - 1] & 0xC0) == 0x80) {
            start--;
        }
        if (start > 0 && ((uint8_t)t->last_err[start - 1] & 0x80)) {
            uint8_t lead = (uint8_t)t->last_err[start - 1];
            size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
            if (len - (start - 1) < need) {
                t->last_err[start - 1] = '\0';
            }
        }
    }
    *out = CAP_HANDLE_NONE;
    // Nur die ersten paar: ein Programm, das in einer Schleife scheitert, soll den Trace nicht füllen
    static unsigned traced;
    if (traced++ < 8) {
        TRACE(TC_VM, "Task %lu: leeres Handle statt Abbruch (Grund für err.text bereit)",
              (uint64_t)(t->owner ? ((struct task *)t->owner)->id : 0));
    }
    return NULL;
}

static void record(struct task *t) {
    if (nhistory >= TASK_HISTORY) {
        // voll: den ältesten Eintrag vergessen, damit die letzten Tasks immer zu sehen sind
        memmove(&history[0], &history[1], sizeof history[0] * (TASK_HISTORY - 1));
        nhistory--;
    }
    struct task_record *r = &history[nhistory++];
    r->id = t->id;
    r->parent = t->parent;
    ksnprintf(r->name, sizeof r->name, "%s", t->name);
    r->state = t->state;
    r->exit_code = t->exit_code;
    ksnprintf(r->trap, sizeof r->trap, "%s", t->trap);
    r->slices = t->slices;
    r->preempted = t->preempted;
    r->blocked = t->blocked;
    r->executed = t->executed;
    r->us = t->ended_us - t->started_us;
}

/* Task-Objekt: wird freigegeben, wenn kein Handle und der Scheduler nicht mehr darauf zeigen */
static void task_obj_release(struct kobj *o) {
    struct task *t = o->data;
    t->state = TASK_FREE;
}

struct task *task_create(struct kobj *prog, int parent) {
    struct task *t = NULL;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].state == TASK_FREE) {
            t = &tasks[i];
            break;
        }
    }
    if (t == NULL) {
        return NULL;
    }
    struct vm_module *m = prog->data;
    struct vm_task *vm = vm_task_new(m);
    if (vm == NULL) {
        return NULL;
    }
    memset(t, 0, sizeof *t);
    t->state = TASK_READY;
    t->id = next_id++;
    t->parent = parent;
    // Vorfahren = die des Erzeugers + der Erzeuger selbst (so findet kill alle Nachkommen,
    // auch wenn Zwischenglieder schon fertig sind)
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *p = &tasks[i];
        if (p != t && p->state != TASK_FREE && p->id == parent) {
            int skip = p->nanc + 1 > TASK_ANCESTORS ? p->nanc + 1 - TASK_ANCESTORS : 0;
            for (int k = skip; k < p->nanc; k++) {
                t->anc[t->nanc++] = p->anc[k];
            }
            break;
        }
    }
    if (parent != 0) {
        t->anc[t->nanc++] = parent;
    }
    ksnprintf(t->name, sizeof t->name, "%s", m->name);
    t->vm = vm;
    vm->owner = t;
    t->prog = prog;
    kobj_get(prog);
    t->obj = (struct kobj){ .type = KOBJ_TASK, .refs = 1, .name = t->name, .release = task_obj_release, .data = t };
    t->started_us = timer_now_us();
    TRACE(TC_VM, "Task %lu gestartet (Erzeuger %lu)", (uint64_t)t->id, (uint64_t)parent);
    return t;
}

/* Task ist fertig: Speicher und Handles sofort freigeben, das Task-Objekt bleibt für wait() */
static void task_finish(struct task *t, enum task_state how) {
    t->state = how;
    t->ended_us = timer_now_us();
    if (t->vm != NULL) {
        t->executed = t->vm->executed;
        t->exit_code = t->vm->exit_code;
        if (how == TASK_TRAPPED && t->vm->trap) {
            ksnprintf(t->trap, sizeof t->trap, "%s", t->vm->trap);
        }
        vm_task_free(t->vm);        // schließt auch alle Handles des Tasks
        t->vm = NULL;
    }
    bank_uncharge(&t->ch);          // Etappe 17: sein Speicher geht an die Bank zurück
    if (t->prog != NULL) {
        kobj_put(t->prog);
        t->prog = NULL;
    }
    record(t);
    sched_gen++;
    if (t->id == stop_id) {
        stop_done = true;
    }
    TRACE(TC_VM, "Task %lu beendet (Zustand %lu, Exit-Code %ld)", (uint64_t)t->id, (uint64_t)how,
          (uint64_t)t->exit_code);
    if (t->watch.obj != NULL) {         // notify: Bescheid geben (der Verweis geht an die Nachricht)
        event_post_ref(&t->watch, t->watch_tag);
    }
    kobj_put(&t->obj);              // der Verweis des Schedulers; Handles anderer halten es am Leben
}

bool task_end_by_bank(struct task *t, uint32_t bank_id) {
    if (t->state != TASK_READY && t->state != TASK_BLOCKED) {
        return false;
    }
    ksnprintf(t->trap, sizeof t->trap, "Speicherbank %u zerstört", (unsigned)bank_id);
    task_finish(t, TASK_KILLED);
    return true;
}

const char *task_spawn_vm(struct vm_task *parent, cap_handle prog, const cap_handle *hs, uint8_t n,
                          cap_handle *out) {
    return task_spawn_in(parent, CAP_HANDLE_NONE, prog, hs, n, out);
}

const char *task_spawn_in(struct vm_task *parent, cap_handle bank_h, cap_handle prog, const cap_handle *hs,
                          uint8_t n, cap_handle *out) {
    // Etappe 17: in welcher Bank? Ohne Angabe in der eigenen (der des Erzeugers)
    struct kobj *bank = bank_of(parent);
    if (bank_h != CAP_HANDLE_NONE) {
        struct cap_entry *be;
        const char *berr = cap_lookup(&parent->caps, bank_h, CAP_R_WRITE, &be);
        if (berr != NULL) {
            return berr;
        }
        if (be->obj->type != KOBJ_BANK) {
            return "spawn_in: das erste Handle ist keine Speicherbank";
        }
        bank = be->obj;
    }
    if (prog == CAP_HANDLE_NONE) {
        return SPAWN_ERR_EMPTY;
    }
    struct cap_entry *pe;
    const char *err = cap_lookup(&parent->caps, prog, CAP_R_READ, &pe);
    if (err != NULL) {
        return err;
    }
    if (pe->obj->type != KOBJ_PROGRAM) {
        return "task.spawn: das erste Handle ist kein Programm";
    }
    // Erst alles prüfen, dann anlegen — ein halb aufgebauter Task soll nie entstehen
    struct cap_entry *es[8];
    for (uint8_t i = 0; i < n; i++) {
        if (hs[i] == CAP_HANDLE_NONE) {
            es[i] = NULL;       // Etappe 14: das leere Handle hält einen Platz frei (spawn(p, kon, uhr, none(), platte))
            continue;
        }
        err = cap_lookup(&parent->caps, hs[i], 0, &es[i]);
        if (err != NULL) {
            return err;         // leer oder geschlossen: dieselbe Meldung wie überall
        }
        if ((es[i]->rights & CAP_R_TRANSFER) == 0) {
            return i == 0 ? "task.spawn: Handle 1 darf nicht weitergegeben werden (Recht fehlt)"
                          : "task.spawn: ein Handle darf nicht weitergegeben werden (Recht fehlt)";
        }
    }
    // Erst prüfen, ob alles klappen kann — sonst entstünde ein Task, der gleich wieder stirbt
    if (cap_count(&parent->caps) >= CAP_SLOTS) {
        return fail_soft(parent, out, "Handle-Tabelle ist voll (kein Platz für das Task-Handle)");
    }
    int used = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        used += tasks[i].state != TASK_FREE;
    }
    if (used == MAX_TASKS) {
        char msg[64];
        ksnprintf(msg, sizeof msg, "alle Task-Plätze belegt (höchstens %d Tasks)", MAX_TASKS);
        return fail_soft(parent, out, msg);
    }
    uint64_t cost = bank_task_bytes(((struct vm_module *)pe->obj->data)->mem_size);
    struct bank_charge probe;
    if (!bank_charge(&probe, bank, cost, NULL, NULL, NULL)) {
        return fail_soft(parent, out, bank_full_reason(bank, cost));
    }
    bank_uncharge(&probe);          // passt: gleich richtig abrechnen, sobald es den Task gibt
    struct task *t = task_create(pe->obj, parent->owner ? ((struct task *)parent->owner)->id : 0);
    if (t == NULL) {
        return fail_soft(parent, out, "kein Speicher für einen neuen Task");
    }
    bank_charge(&t->ch, bank, cost, NULL, NULL, t);
    // Kein fork: der neue Task bekommt GENAU diese Handles, in Platz 0, 1, 2 ...
    for (uint8_t i = 0; i < n; i++) {
        if (es[i] != NULL) {
            cap_grant_copy(&t->vm->caps, i, es[i]);    // mit denselben Widerrufern
        }
    }
    *out = cap_install(&parent->caps, &t->obj, CAP_R_READ | CAP_R_WRITE | CAP_R_TRANSFER);
    if (*out == CAP_HANDLE_NONE) {
        ksnprintf(t->trap, sizeof t->trap, "Erzeuger hatte keinen Handle-Platz mehr");
        task_finish(t, TASK_KILLED);
        return fail_soft(parent, out, "Handle-Tabelle ist voll");
    }
    parent->last_err[0] = '\0';
    return NULL;
}

void task_changed(void) {
    sched_gen++;
}

bool task_waits_on(int id, const struct kobj *chan_end) {
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->id == id && t->state == TASK_BLOCKED && t->vm->block == BLOCK_RECV &&
            chan_same(t->vm->block_obj, chan_end)) {
            return true;
        }
    }
    return false;
}

void task_watch(struct kobj *task_obj, struct cap_ref *tx, uint64_t tag) {
    struct task *t = task_obj->data;
    if (t->state == TASK_DONE || t->state == TASK_TRAPPED || t->state == TASK_KILLED) {
        event_post_ref(tx, tag);        // schon zu Ende: sofort melden
        return;
    }
    struct cap_ref old = t->watch;      // pro Task eine Bindung: die neue ersetzt die alte
    t->watch = *tx;
    *tx = (struct cap_ref){ 0 };
    t->watch_tag = tag;
    cap_ref_release(&old);
}

uint32_t task_revoke_sweep(const struct cap_cut *w, struct cap_drops *d) {
    uint32_t n = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        n += cap_ref_cut(&t->watch, w, d);      // notify-Bindung auf das Ende dieses Tasks
        if (t->state != TASK_READY && t->state != TASK_BLOCKED) {
            continue;                           // beendet: die Tabelle ist schon leer
        }
        bool hit = false;
        for (uint32_t s = 0; s < CAP_SLOTS; s++) {
            if (cap_entry_cut(&t->vm->caps.e[s], w, d)) {
                hit = true;
                n++;
            }
        }
        if (hit && t->state == TASK_BLOCKED) {
            // Wartet er gerade über ein Handle, das es nicht mehr gibt? Aufwecken: die wartende
            // Anweisung läuft noch einmal und scheitert dann mit "widerrufen" — oder wartet weiter,
            // wenn es um ein anderes Handle ging. (block_obj darf nicht auf ein Objekt zeigen, das
            // gleich freigegeben wird.)
            t->state = TASK_READY;
        }
    }
    return n;
}

/* ===== Taskliste (Etappe 12.5) ================================================ */

/*
 * Es gibt keine globale Prozessliste, die jeder sehen kann — wer sie sehen will,
 * braucht ein Handle auf dieses Objekt (nur die erste Shell bekommt eins). Und
 * auch dann nur ANSEHEN: beenden kann man einen Task nur mit seinem eigenen Handle.
 */
static struct kobj tasklist_obj = { .type = KOBJ_TASKLIST, .refs = 1, .name = "Taskliste" };

struct kobj *kobj_tasklist(void) {
    return &tasklist_obj;
}

static void put64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

/*
 * Schnappschuss aller Tasks in den Speicher des Aufrufers, 64 Bytes pro Task:
 *    0  ID              8  ID des Erzeugers (0 = Kernel)
 *   16  Zustand: 1 bereit, 2 wartet, 3 fertig, 4 abgebrochen, 5 beendet (kill)
 *   24  worauf er wartet: 0 nichts, 1 Taste, 2 Zeit, 3 Task, 4 Senden, 5 Empfangen, 6 Platte, 7 Sicherung
 *   25  1 = das ist der Aufrufer selbst
 *   32  Laufzeit in µs     40  ausgeführte Anweisungen
 *   48  Name (16 Bytes, ohne ".vbc", mit Nullen aufgefüllt)
 * Ein einziger Aufruf: das Bild ist in sich stimmig, auch wenn Tasks kommen und gehen.
 */
static uint64_t tasklist_fill(struct vm_task *caller, uint8_t *out, uint64_t max) {
    uint64_t n = 0;
    uint64_t now = timer_now_us();
    for (int i = 0; i < MAX_TASKS && (n + 1) * TASKLIST_RECORD <= max; i++) {
        struct task *t = &tasks[i];
        if (t->state == TASK_FREE) {
            continue;
        }
        uint8_t *r = out + n * TASKLIST_RECORD;
        memset(r, 0, TASKLIST_RECORD);
        bool live = t->state == TASK_READY || t->state == TASK_BLOCKED;
        put64(r + 0, (uint64_t)t->id);
        put64(r + 8, (uint64_t)t->parent);
        put64(r + 16, t->state == TASK_READY ? 1 : t->state == TASK_BLOCKED ? 2 : t->state == TASK_DONE ? 3
                    : t->state == TASK_TRAPPED ? 4 : 5);
        r[24] = t->state == TASK_BLOCKED ? (uint8_t)t->vm->block : 0;   // BLOCK_KEY = 1 ... BLOCK_DISK = 6
        r[25] = t->vm != NULL && t->vm == caller;
        put64(r + 32, (live ? now : t->ended_us) - t->started_us);
        put64(r + 40, live ? t->vm->executed : t->executed);
        size_t len = strlen(t->name);
        if (len > 4 && strcmp(t->name + len - 4, ".vbc") == 0) {
            len -= 4;
        }
        memcpy(r + 48, t->name, len < 16 ? len : 16);
        n++;
    }
    return n;
}

static bool descends_from(const struct task *c, int id) {
    for (int k = 0; k < c->nanc; k++) {
        if (c->anc[k] == id) {
            return true;
        }
    }
    return false;
}

/*
 * kill beendet einen Task UND alles, was er (direkt oder indirekt) gestartet hat — auch wenn er
 * selbst schon fertig ist: dann nur seine Nachkommen. Sonst blieben Waisen, die niemand mehr
 * beenden kann (nur der Erzeuger hatte ihr Handle). Wer dabei einen eigenen Vorfahren trifft,
 * überlebt selbst samt seinen Nachkommen — er läuft ja gerade.
 */
static void kill_tree(struct task *k, const struct vm_task *self, int by) {
    const struct task *me = self != NULL ? self->owner : NULL;
    int root = k->id;
    // Liegt der Aufrufer selbst im Teilbaum (er beendet einen Vorfahren)? Dann bleiben er und seine Nachkommen
    bool me_inside = me != NULL && (me == k || descends_from(me, root));
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *c = &tasks[i];
        bool live = c->state == TASK_READY || c->state == TASK_BLOCKED;
        if (!live || c == me || (me_inside && descends_from(c, me->id))) {
            continue;
        }
        if (c == k || descends_from(c, root)) {
            ksnprintf(c->trap, sizeof c->trap, "beendet von Task %d", by);
            task_finish(c, TASK_KILLED);
        }
    }
}

/* ===== Operationen auf Katalog, Programm, Task ============================== */

const char *kobj_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out) {
    switch (e->obj->type) {
    case KOBJ_CATALOG:
        if (op == 1 && n == 0) {                    // count()
            uint64_t k = 0;
            while (catalog_entry(k) != NULL) k++;
            *out = k;
            return NULL;
        }
        if (op == 2 && n == 3) {                    // name(i, adr, max) -> Länge (ohne .vbc)
            const struct initrd_file *f = catalog_entry(a[0]);
            if (f == NULL) return "Katalog: so viele Programme gibt es nicht";
            if (!vm_mem_range(t, a[1], a[2])) return "Katalog: Ziel liegt außerhalb des Programmspeichers";
            uint64_t len = strlen(f->name) - 4;
            if (len > a[2]) len = a[2];
            memcpy(t->mem + a[1], f->name, len);
            *out = len;
            return NULL;
        }
        return "Katalog kennt diese Operation nicht";
    case KOBJ_TASK: {
        struct task *k = e->obj->data;
        bool done = k->state == TASK_DONE || k->state == TASK_TRAPPED || k->state == TASK_KILLED;
        if (op == 0 && n == 0) {                    // wait() -> Exit-Code (Abbruch: -1)
            if (k->vm == t) {
                return "wait: ein Task kann nicht auf sein eigenes Ende warten";
            }
            if (!done) {
                t->block = BLOCK_WAIT;
                t->block_obj = e->obj;
                return VM_WOULD_BLOCK;
            }
            t->block = BLOCK_NONE;
            *out = k->state == TASK_DONE ? (uint64_t)k->exit_code : (uint64_t)-1;
            return NULL;
        }
        if (op == 1 && n == 0) {                    // status(): 0 läuft, 1 fertig, 2 abgebrochen, 3 beendet
            *out = !done ? 0 : k->state == TASK_DONE ? 1 : k->state == TASK_TRAPPED ? 2 : 3;
            return NULL;
        }
        if (op == 2 && n == 0) {                    // kill()
            if (k->vm == t) {
                // Sich selbst beenden hieße, den eigenen Speicher freizugeben, während man noch läuft
                return "kill: ein Task kann sich nicht selbst beenden (dafür gibt es return)";
            }
            kill_tree(k, t, t->owner ? ((struct task *)t->owner)->id : 0);    // ist k fertig: nur die Nachkommen
            *out = 0;
            return NULL;
        }
        return "Task kennt diese Operation nicht";
    }
    case KOBJ_PROGRAM:
        return "Programm: nur zum Starten (task.spawn)";
    case KOBJ_TASKLIST:
        if (op == 0 && n == 2) {                    // task_list(adr, max) -> Anzahl Einträge
            if (!vm_mem_range(t, a[0], a[1])) return "task_list: Ziel liegt außerhalb des Programmspeichers";
            *out = tasklist_fill(t, t->mem + a[0], a[1]);
            return NULL;
        }
        return "Taskliste kennt diese Operation nicht";
    default:
        return chan_call(t, e, op, a, n, out);
    }
}

const char *kobj_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out) {
    if (e->obj->type == KOBJ_CATALOG && op == 1 && n == 4) {   // Etappe 21: build(name_adr, name_len, adr, len)
        if ((e->rights & CAP_R_READ) == 0) return "Katalog: Handle hat kein Leserecht";
        return task_program_make(t, a[0], a[1], a[2], a[3], out);
    }
    if (e->obj->type == KOBJ_CATALOG && op == 0 && n == 2) {   // open(name_adr, name_len) -> Programm
        if ((e->rights & CAP_R_READ) == 0) return "Katalog: Handle hat kein Leserecht";
        if (!vm_mem_range(t, a[0], a[1])) return "open: Name liegt außerhalb des Programmspeichers";
        // Ab hier hängt alles am Namen (oft eine Eingabe): leeres Handle statt Abbruch
        if (a[1] == 0 || a[1] > 40) return fail_soft(t, out, "Programmname leer oder länger als 40 Bytes");
        char name[48];
        memcpy(name, t->mem + a[0], a[1]);
        name[a[1]] = '\0';
        if (strlen(name) != a[1]) return fail_soft(t, out, "Programmname enthält ein Nullbyte");
        if (strchr_count(name, '/') != 0) return fail_soft(t, out, "Programme in Unterordnern sind nicht startbar");
        char err[96];
        struct kobj *p = program_open(name, err, sizeof err);
        if (p == NULL) {
            return fail_soft(t, out, err);
        }
        return program_hand_out(t, p, out);
    }
    return chan_callh(t, e, op, a, n, out);
}

static const char *program_hand_out(struct vm_task *t, struct kobj *p, cap_handle *out) {
    // Etappe 17: das geprüfte Modul bezahlt, wer es öffnet (oder baut)
    struct kobj *bank = bank_of(t);
    uint64_t bytes = ((struct program *)p)->bytes;
    if (!bank_charge(program_charge(p), bank, bytes, p, NULL, NULL)) {
        kobj_get(p);
        kobj_put(p);
        return fail_soft(t, out, bank_full_reason(bank, bytes));
    }
    *out = cap_install(&t->caps, p, CAP_R_READ | CAP_R_TRANSFER);
    if (*out == CAP_HANDLE_NONE) {
        kobj_get(p);
        kobj_put(p);        // niemand hat es genommen: gleich wieder freigeben
        return fail_soft(t, out, "Handle-Tabelle ist voll");
    }
    t->last_err[0] = '\0';
    return NULL;
}

/*
 * Etappe 21: Katalog.build — ein Programm aus Bytes im eigenen Programmspeicher bauen. Der Verifier
 * prüft sie wie bei open; ein gebautes Programm bekommt beim Start genau die Handles, die sein Erbauer
 * ihm gibt. Gebunden ist es an den KATALOG (Leserecht), wie open: wer keinen Katalog hat, kann keine
 * Programme bekommen und also keine Tasks starten — das galt vor Etappe 21 und gilt weiter (Fund aus
 * dem Review: ohne Recht hätte jeder Job die 16 Task-Plätze füllen können). Bezahlt wird aus der Bank
 * des Erbauers, und zwar VOR dem Prüfen (das braucht schon Kernel-Speicher).
 * Rückgabe: Grund für einen Abbruch (Bereich außerhalb des Speichers) oder NULL; scheitert es an
 * den Bytes (Name, Verifier, Speicher), gibt es das leere Handle und den Grund in err.text.
 */
const char *task_program_make(struct vm_task *t, uint64_t name_adr, uint64_t name_len, uint64_t adr, uint64_t len,
                              cap_handle *out) {
    if (!vm_mem_range(t, name_adr, name_len)) return "Katalog.build: Name liegt außerhalb des Programmspeichers";
    if (!vm_mem_range(t, adr, len)) return "Katalog.build: Bytes liegen außerhalb des Programmspeichers";
    const char *bad = program_name_problem(t->mem + name_adr, name_len);
    if (bad != NULL) {
        return fail_soft(t, out, bad);
    }
    if (len > PROGRAM_BYTES_MAX) {
        char why[64];
        ksnprintf(why, sizeof why, "%lu Bytes (erlaubt bis %u)", len, PROGRAM_BYTES_MAX);
        return fail_soft(t, out, why);
    }
    struct kobj *bank = bank_of(t);
    if (!bank_has_room(bank, program_cost(len))) {
        return fail_soft(t, out, bank_full_reason(bank, program_cost(len)));
    }
    char name[PROGRAM_NAME_MAX + 1];
    memcpy(name, t->mem + name_adr, name_len);
    name[name_len] = '\0';
    // Den Namen eines Katalog-Programms trägt ein gebautes nicht: in ps und jobs sähe es sonst aus wie
    // das eingebaute (Fund aus dem Test)
    char file[PROGRAM_NAME_MAX + 8];
    ksnprintf(file, sizeof file, "%s.vbc", name);
    if (initrd_find(file) != NULL) {
        return fail_soft(t, out, "so heißt schon ein Programm im Katalog");
    }
    char err[96];
    // vm_load kopiert die Bytes: was der Erbauer danach in seinem Speicher ändert, ändert das Programm nicht
    struct kobj *p = program_build(name, t->mem + adr, len, err, sizeof err);
    if (p == NULL) {
        return fail_soft(t, out, err);
    }
    return program_hand_out(t, p, out);
}

/* ===== Scheduler ============================================================ */

static bool wakeable(struct task *t) {
    switch (t->vm->block) {
    case BLOCK_KEY:  return input_available();
    case BLOCK_TIME: return timer_now_us() >= t->vm->block_until;
    case BLOCK_WAIT: {
        struct task *k = t->vm->block_obj->data;
        return k->state == TASK_DONE || k->state == TASK_TRAPPED || k->state == TASK_KILLED;
    }
    case BLOCK_DISK: return disk_wakeable(t->vm);     // Etappe 14: Auftrag fertig oder ein Platz frei
    case BLOCK_CKPT: return ckpt_wakeable(t->vm);     // Etappe 15: die Sicherung ist geschrieben
    default:         return chan_wakeable(t->vm);
    }
}

/* Warten alle blockierten Tasks nur auf andere Tasks oder Kanäle? Dann kann nichts sie wecken. */
/*
 * Verklemmung: Wer kann einen wartenden Task noch wecken? Eine kleine Lebendigkeits-Analyse:
 *
 *   lebendig  = bereit, wartet auf Taste oder Zeit, oder wartet auf einen Kanal mit Strg+C-Bindung
 *   dazu (bis sich nichts mehr ändert) jeder Wartende, dessen Gegenstück ein LEBENDIGER Task hat:
 *     recv  auf Kanal C   jemand hält ein Sendeende von C (auch in einer wartenden Nachricht,
 *                         deren Empfangsende er hält) oder das Empfangsende selbst (sender()
 *                         macht daraus ein Sendeende) — oder sein Ende ist per notify an C gebunden
 *     send  auf Kanal C   jemand hält das Empfangsende von C
 *     wait  auf Task K    K ist lebendig
 *     immer               (Etappe 13) er hält einen Widerrufer mit Schreibrecht, an dem ein Handle
 *                         des Wartenden hängt — oder ein Handle auf dessen Gegenstück: umlegen weckt
 *
 * Wer übrig bleibt, wartet für immer — egal, was die anderen tun. Ein Task, der nur schläft, hilft
 * dem nicht (er hält ja kein Sendeende). Handles sind das Einzige, womit man jemanden wecken kann:
 * deshalb lässt sich das so genau sagen.
 */
static bool external(struct task *t) {
    // Etappe 19: recv_for wacht spätestens nach seiner Frist auf; an die Netzkarte gebundene Kanäle
    // weckt ein Rahmen von draußen (event_external)
    return t->vm->block == BLOCK_RECV && (t->vm->block_until != 0 || event_external(t->vm->block_obj));
}

/* Hält w das Objekt o mit diesen Rechten — selbst oder in einer Nachricht, die w abholen kann? */
static bool caps_hold(const struct task *w, const struct kobj *o, uint32_t need) {
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        const struct cap_entry *e = &w->vm->caps.e[s];
        const struct kobj *x = e->obj;
        if (x == o && (e->rights & need) == need) {
            return true;
        }
        if (x != NULL && x->type == KOBJ_CHANNEL && x == chan_rx_of(x) && (e->rights & CAP_R_READ) &&
            chan_carries(x, o, need)) {
            return true;
        }
        // Etappe 16: aus einer Handle-Liste (Leserecht) kann er sich das Handle jederzeit holen. Geht es nur
        // darum, ob er es SCHLIESSEN kann (need == 0), reicht jedes Handle auf die Liste: hput(l, i, none())
        // oder das letzte drop(l) lässt den Platz los
        if (x != NULL && x->type == KOBJ_HLIST && ((e->rights & CAP_R_READ) || need == 0) &&
            hlist_carries(x, o, need)) {
            return true;
        }
    }
    return false;
}

static bool is_live_state(const struct task *t) {
    return t->state == TASK_READY || t->state == TASK_BLOCKED;
}

/* Etappe 13: kann w einen dieser Widerrufer umlegen (Schreibrecht)? */
static bool can_revoke(const struct task *w, struct kobj *const *via, uint8_t nvia) {
    for (uint8_t i = 0; i < nvia; i++) {
        if (caps_hold(w, via[i], CAP_R_WRITE)) {
            return true;
        }
    }
    return false;
}

static bool ref_revocable(const struct cap_ref *r, const void *w) {
    return can_revoke((const struct task *)w, (struct kobj *const *)r->via, r->nvia);
}

/* Kann w ein Handle auf o (das Gegenstück, auf das b wartet) irgendwo wegwiderrufen? Dann endet
   der Kanal vielleicht — ein Warten auf ihn ist nicht hoffnungslos. (Großzügig geschätzt.) */
static bool can_revoke_any(const struct task *w, const struct kobj *o) {
    if (hlist_any_ref(o, ref_revocable, w)) {
        return true;            // Etappe 16: auch ein Handle in einer Handle-Liste hält den Kanal offen
    }
    for (int k = 0; k < MAX_TASKS; k++) {
        const struct task *x = &tasks[k];
        if (!is_live_state(x)) {
            continue;
        }
        for (uint32_t s = 0; s < CAP_SLOTS; s++) {
            const struct cap_entry *e = &x->vm->caps.e[s];
            if (e->obj == o && can_revoke(w, (struct kobj *const *)e->via, e->nvia)) {
                return true;
            }
        }
    }
    return false;
}

/* Kann ein Task aus "helpers" den blockierten Task b wecken? (b selbst zählt nie mit) */
static bool can_wake(struct task *b, const bool *helpers) {
    struct kobj *o = b->vm->block_obj;
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *w = &tasks[i];
        if (!helpers[i] || w == b || !is_live_state(w)) {
            continue;
        }
        // Etappe 13: legt w einen Widerrufer um, an dem ein Handle von b hängt, wird b geweckt
        for (uint32_t s = 0; s < CAP_SLOTS; s++) {
            const struct cap_entry *e = &b->vm->caps.e[s];
            if (e->obj != NULL && can_revoke(w, (struct kobj *const *)e->via, e->nvia)) {
                return true;
            }
        }
        if ((b->vm->block == BLOCK_RECV && can_revoke_any(w, chan_tx_of(o))) ||
            (b->vm->block == BLOCK_SEND && can_revoke_any(w, chan_rx_of(o)))) {
            return true;
        }
        switch (b->vm->block) {
        case BLOCK_WAIT:
            if (o == &w->obj) return true;
            break;
        case BLOCK_RECV:
            // Wer irgendein Handle auf das Sendeende hat, kann es schließen — ist es das letzte, liefert recv
            // -1: auch das weckt (Etappe 16, Fund aus dem Review; vorher zählte nur, wer senden darf)
            if (caps_hold(w, chan_tx_of(o), 0)) return true;
            if (caps_hold(w, o, CAP_R_READ)) return true;   // wer das Empfangsende hält, kann mit sender() senden
            if (w->watch.obj != NULL && chan_same(w->watch.obj, o)) return true;
            break;
        case BLOCK_SEND:
            if (caps_hold(w, chan_rx_of(o), CAP_R_READ)) return true;
            break;
        default:
            return true;    // Taste, Zeit: von außen
        }
    }
    return false;
}

/* Rückgabe: true, wenn Tasks abgebrochen wurden */
static bool resolve_deadlock(void) {
    bool live[MAX_TASKS], dead[MAX_TASKS];
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        live[i] = t->state == TASK_READY ||
                  (t->state == TASK_BLOCKED && (t->vm->block == BLOCK_KEY || t->vm->block == BLOCK_TIME ||
                                                t->vm->block == BLOCK_DISK || t->vm->block == BLOCK_CKPT ||
                                                external(t)));    // Platte und Sicherung antworten immer
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].state == TASK_BLOCKED && !live[i] && can_wake(&tasks[i], live)) {
                live[i] = changed = true;
            }
        }
    }
    bool any = false;
    for (int i = 0; i < MAX_TASKS; i++) {
        dead[i] = tasks[i].state == TASK_BLOCKED && !live[i];
        any |= dead[i];
    }
    if (!any) {
        return false;
    }
    // Abbrechen, wer auch nicht aufwacht, wenn die anderen Verklemmten enden (deren Handles schließen
    // sich dann — recv liefert -1, wait kehrt zurück). Gibt es so keinen, den jüngsten: dann neu prüfen.
    bool victim[MAX_TASKS];
    int nv = 0, youngest = -1;
    for (int i = 0; i < MAX_TASKS; i++) {
        victim[i] = dead[i] && !can_wake(&tasks[i], dead);
        nv += victim[i];
        if (dead[i] && (youngest < 0 || tasks[i].id > tasks[youngest].id)) {
            youngest = i;
        }
    }
    if (nv == 0) {
        // Jeder wartet auf das Ende eines anderen Verklemmten: einen wählen, der selbst IM Kreis hängt
        // (wer nur am Kreis wartet, wacht auf, wenn der Kreis aufgelöst ist). dep[b][w]: w's Ende weckt b
        bool reach[MAX_TASKS][MAX_TASKS];
        for (int b2 = 0; b2 < MAX_TASKS; b2++) {
            for (int w2 = 0; w2 < MAX_TASKS; w2++) {
                bool one[MAX_TASKS] = { false };
                one[w2] = true;
                reach[b2][w2] = dead[b2] && dead[w2] && b2 != w2 && can_wake(&tasks[b2], one);
            }
        }
        for (int m = 0; m < MAX_TASKS; m++) {                   // Warshall: transitive Hülle
            for (int b2 = 0; b2 < MAX_TASKS; b2++) {
                for (int w2 = 0; w2 < MAX_TASKS; w2++) {
                    reach[b2][w2] = reach[b2][w2] || (reach[b2][m] && reach[m][w2]);
                }
            }
        }
        int pick = -1;
        for (int i = 0; i < MAX_TASKS; i++) {
            if (dead[i] && reach[i][i] && (pick < 0 || tasks[i].id > tasks[pick].id)) {
                pick = i;
            }
        }
        victim[pick >= 0 ? pick : youngest] = true;
    }
    for (int i = 0; i < MAX_TASKS; i++) {
        if (victim[i]) {
            struct task *b = &tasks[i];
            kprintf(ANSI_YELLOW "[Task %d %s abgebrochen: Verklemmung — niemand kann ihn mehr wecken]"
                    ANSI_RESET "\n", b->id, b->name);
            b->vm->trap = "Verklemmung: niemand kann ihn mehr wecken";
            task_finish(b, TASK_TRAPPED);
        }
    }
    return true;
}

/*
 * Wartekreis: A wartet (wait) auf B, B auf A. Das löst sich nie — egal, was sonst
 * passiert —, also gleich abbrechen, aber NUR die Tasks im Kreis. Wer bloß auf
 * einen von ihnen wartet (die Shell auf ihr Kind), wacht danach auf.
 * Rückgabe: true, wenn Tasks abgebrochen wurden.
 */
static bool break_wait_cycles(void) {
    bool in_cycle[MAX_TASKS] = { false };
    bool any = false;
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *cur = &tasks[i];
        for (int steps = 0; steps < MAX_TASKS && cur->state == TASK_BLOCKED &&
                            cur->vm->block == BLOCK_WAIT; steps++) {
            cur = cur->vm->block_obj->data;
            if (cur == &tasks[i]) {
                in_cycle[i] = any = true;
                break;
            }
        }
    }
    for (int i = 0; i < MAX_TASKS; i++) {
        if (in_cycle[i]) {
            struct task *b = &tasks[i];
            kprintf(ANSI_YELLOW "[Task %d %s abgebrochen: Verklemmung — Tasks warten im Kreis aufeinander (wait)]"
                    ANSI_RESET "\n", b->id, b->name);
            b->vm->trap = "Verklemmung: Tasks warten im Kreis aufeinander";
            task_finish(b, TASK_TRAPPED);
        }
    }
    return any;
}

void sched_run(int first) {
    stop_id = first;
    stop_done = false;
    int cur = -1;
    for (;;) {
        input_poll();       // auch wenn keiner liest: nur so sieht der Kernel Strg+C
        if (stop_id != 0 && stop_done) {
            // Der Start-Task (die Shell) ist zu Ende: alles, was noch läuft, gehört niemandem mehr
            int n = 0;
            for (int i = 0; i < MAX_TASKS; i++) {
                struct task *b = &tasks[i];
                if (b->state == TASK_READY || b->state == TASK_BLOCKED) {
                    ksnprintf(b->trap, sizeof b->trap, "Start-Task %d ist zu Ende", stop_id);
                    task_finish(b, TASK_KILLED);
                    n++;
                }
            }
            if (n > 0) {
                kprintf(ANSI_YELLOW "[%d Task(s) beendet: ihr Start-Task %d ist zu Ende]" ANSI_RESET "\n",
                        n, stop_id);
            }
            stop_id = 0;
            ckpt_world_end();       // Etappe 15: die Welt ist zu Ende — der nächste Start beginnt frisch
        }
        ckpt_tick();                // Etappe 15: Sicherung fällig (Zeit um oder erbeten)? Jetzt ist die Welt stimmig
        event_tick();               // Etappe 19: Rahmen angekommen (oder sonst ein Gerät)? Dem Zuhörer eine Nachricht
        bool any = false;
        // Blockierte prüfen: ist ihre Bedingung erfüllt?
        for (int i = 0; i < MAX_TASKS; i++) {
            struct task *t = &tasks[i];
            if (t->state == TASK_BLOCKED) {
                any = true;
                if (wakeable(t)) {
                    t->state = TASK_READY;
                }
            }
            if (t->state == TASK_READY) {
                any = true;
            }
        }
        if (!any) {
            return;     // alle fertig
        }
        // Nächsten bereiten Task reihum suchen
        struct task *t = NULL;
        for (int k = 1; k <= MAX_TASKS; k++) {
            int i = (cur + k) % MAX_TASKS;
            if (tasks[i].state == TASK_READY) {
                t = &tasks[i];
                cur = i;
                break;
            }
        }
        // Verklemmungen suchen: wenn niemand bereit ist — und sonst alle 100 ms, damit ein
        // rechnender Hintergrund-Job einen Wartekreis nicht für immer am Leben hält
        bool check = (t == NULL || timer_ticks() - last_check >= 10) && sched_gen != clean_gen;
        if (check) {
            last_check = timer_ticks();
            if (break_wait_cycles() || resolve_deadlock()) {
                continue;
            }
            clean_gen = sched_gen;      // nichts verklemmt — bis sich etwas ändert, nicht neu suchen
        }
        if (t == NULL) {
            // Alle warten: schlafen bis zum nächsten Interrupt (Timer, Taste) — ohne verlorenes Aufwachen.
            // Liegen Zeichen im Ring und wartet jemand auf eine Taste, gleich weiter statt zu schlafen
            // (liest niemand, bleiben die Zeichen im Ring, bis jemand liest — kein Grund wachzubleiben).
            bool key_wanted = false;
            for (int i = 0; i < MAX_TASKS; i++) {
                key_wanted |= tasks[i].state == TASK_BLOCKED && tasks[i].vm->block == BLOCK_KEY;
            }
            kprintf_flush();        // was Interrupt-Handler eingereiht haben, jetzt ausgeben
            __asm__ volatile ("cli");
            // Etappe 14: ist ein Platten-Auftrag fertig geworden, seit wir oben nachgesehen haben
            // (sein Interrupt kam schon), dann nicht schlafen — sonst wartete er bis zum nächsten Tick
            bool disk_ready = false;
            for (int i = 0; i < MAX_TASKS && !disk_ready; i++) {
                disk_ready = tasks[i].state == TASK_BLOCKED && tasks[i].vm->block == BLOCK_DISK &&
                             disk_wakeable(tasks[i].vm);
            }
            if (disk_ready || event_due()) {     // Etappe 19: ebenso ein Rahmen, der eben ankam
                __asm__ volatile ("sti");
            } else if (!key_wanted || !input_available()) {
                __asm__ volatile ("sti; hlt");
            } else {
                __asm__ volatile ("sti");
            }
            continue;
        }
        switches++;
        sched_gen++;
        t->slices++;
        vm_preempt = false;
        enum vm_status st = vm_run(t->vm, SLICE_BUDGET);
        switch (st) {
        case VM_RUNNING: t->preempted++; break;     // Zeit um: hinten anstellen
        case VM_BLOCKED: t->state = TASK_BLOCKED; t->blocked++; break;
        case VM_DONE:    task_finish(t, TASK_DONE); break;
        case VM_TRAP:
            kprintf(ANSI_YELLOW "[Task %d %s abgebrochen: %s]" ANSI_RESET "\n", t->id, t->name, t->vm->trap);
            task_finish(t, TASK_TRAPPED);
            break;
        }
    }
}

void task_init(void) {
    memset(tasks, 0, sizeof tasks);
}

size_t task_history_count(void) {
    return nhistory;
}

const struct task_record *task_history(size_t i) {
    return i < nhistory ? &history[i] : NULL;
}

uint64_t sched_switches(void) {
    return switches;
}

/* ===== Etappe 15: Tasks sichern und laden (ckpt.c) ========================== */

static bool claimed[MAX_TASKS];
static bool loaded[MAX_TASKS];          // Datensatz schon gelesen (zweimal derselbe Platz: kaputt)

int task_ckpt_slot(const struct kobj *o) {
    return (int)((struct task *)o->data - tasks);
}

int  task_ckpt_next_id(void)        { return next_id; }
void task_ckpt_set_next_id(int id)  { if (id > next_id) next_id = id; }

/* Hält der Task o selbst (in seiner Tabelle)? Nur solche Zeiger sind sicher gültig. */
static bool holds(const struct vm_task *v, const struct kobj *o) {
    for (uint32_t s = 0; o != NULL && s < CAP_SLOTS; s++) {
        if (v->caps.e[s].obj == o) {
            return true;
        }
    }
    return false;
}

void task_ckpt_collect(struct ckpt_w *w) {
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->state == TASK_FREE) {
            continue;
        }
        ckpt_collect(w, &t->obj);
        ckpt_collect_ref(w, &t->watch);
        if (t->vm != NULL) {
            ckpt_collect(w, t->prog);
            for (uint32_t s = 0; s < CAP_SLOTS; s++) {
                ckpt_collect_entry(w, &t->vm->caps.e[s]);
            }
        }
    }
}

uint32_t task_ckpt_save(struct ckpt_w *w) {
    uint32_t n = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        n += tasks[i].state != TASK_FREE;
    }
    ckpt_w32(w, n);
    uint64_t now = timer_now_us();
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->state == TASK_FREE) {
            continue;
        }
        ckpt_w32(w, (uint32_t)i);
        ckpt_w32(w, (uint32_t)t->id);
        ckpt_wstr(w, t->name);
        ckpt_w32(w, (uint32_t)t->parent);
        ckpt_w32(w, (uint32_t)t->nanc);
        for (int k = 0; k < t->nanc; k++) {
            ckpt_w32(w, (uint32_t)t->anc[k]);
        }
        ckpt_w8(w, (uint8_t)t->state);
        ckpt_w64(w, (uint64_t)t->exit_code);
        ckpt_wstr(w, t->trap);
        ckpt_w64(w, t->slices);
        ckpt_w64(w, t->preempted);
        ckpt_w64(w, t->blocked);
        ckpt_w64(w, t->executed);
        ckpt_w64(w, t->started_us);
        ckpt_w64(w, t->ended_us);
        ckpt_wref(w, &t->watch);
        ckpt_w64(w, t->watch_tag);
        struct vm_task *v = t->vm;
        ckpt_w8(w, v != NULL);
        if (v == NULL) {
            continue;
        }
        ckpt_wobj(w, t->prog);
        ckpt_w32(w, v->mem_size);       // Etappe 17: kann gewachsen sein
        ckpt_wbytes(w, v->mem, v->mem_size);
        ckpt_w32(w, v->sp);
        ckpt_wbytes(w, v->stack, (size_t)v->sp * 8);
        ckpt_w32(w, v->nframes);
        for (uint32_t k = 0; k < v->nframes; k++) {
            const struct vm_frame *f = &v->frames[k];
            ckpt_w32(w, f->func);
            ckpt_w32(w, f->pc);
            ckpt_w32(w, f->locals);
            ckpt_w32(w, f->ctl_base);
        }
        ckpt_w32(w, v->nctl);
        for (uint32_t k = 0; k < v->nctl; k++) {
            const struct vm_ctl *c = &v->ctl[k];
            ckpt_w8(w, c->kind);
            ckpt_w8(w, c->arity);
            ckpt_w32(w, c->height);
            ckpt_w32(w, c->target);
        }
        for (uint32_t s = 0; s < CAP_SLOTS; s++) {
            ckpt_wentry(w, &v->caps.e[s]);
        }
        ckpt_w8(w, (uint8_t)v->block);
        // Rest der Wartezeit: sleep — und seit Etappe 19 recv_for (block_until 0 = recv ohne Frist)
        bool timed = v->block == BLOCK_TIME || (v->block == BLOCK_RECV && v->block_until != 0);
        ckpt_w8(w, timed);
        ckpt_w64(w, timed && v->block_until > now ? v->block_until - now : 0);
        ckpt_wobj(w, holds(v, v->block_obj) ? v->block_obj : NULL);
        ckpt_w8(w, v->inbox_n);
        for (int k = 0; k < 4; k++) {
            ckpt_w64(w, v->inbox[k]);
        }
        ckpt_wobj(w, holds(v, v->inbox_from) ? v->inbox_from : NULL);
        ckpt_w64(w, v->inbox_badge);
        ckpt_w64(w, v->charge);
        ckpt_w8(w, v->u8n);
        ckpt_wbytes(w, v->u8, 4);
        ckpt_w8(w, (uint8_t)v->status);
        ckpt_w64(w, (uint64_t)v->exit_code);
        ckpt_wstr(w, v->last_err);
        ckpt_w64(w, v->executed);
        ckpt_w32(w, v->disk_dev != NULL ? disk_dev_index(v->disk_dev) : UINT32_MAX);
    }
    return n;
}

void task_ckpt_done(int result) {
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if ((t->state == TASK_READY || t->state == TASK_BLOCKED) && t->vm->block == BLOCK_CKPT &&
            t->vm->ckpt_result == 0) {
            t->vm->ckpt_result = (int8_t)result;
            sched_gen++;
        }
    }
}

bool task_ckpt_begin(void) {
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].state != TASK_FREE) {
            return false;
        }
        claimed[i] = false;
        loaded[i] = false;
    }
    return true;
}

static struct task *claim(struct ckpt_r *r, uint32_t slot) {
    if (slot >= MAX_TASKS) {
        ckpt_fail(r, "Task-Platz außerhalb");
        return NULL;
    }
    struct task *t = &tasks[slot];
    if (!claimed[slot]) {
        memset(t, 0, sizeof *t);
        t->obj = (struct kobj){ .type = KOBJ_TASK, .refs = 0, .name = t->name, .release = task_obj_release,
                                .data = t };
        t->state = TASK_DONE;           // vorläufig: nicht frei
        claimed[slot] = true;
    }
    return t;
}

struct kobj *task_ckpt_obj(struct ckpt_r *r, uint32_t slot) {
    struct task *t = claim(r, slot);
    return t != NULL ? &t->obj : NULL;
}

static void load_vm(struct ckpt_r *r, struct task *t) {
    struct kobj *prog = ckpt_robj(r);
    if (prog == NULL || prog->type != KOBJ_PROGRAM) {
        ckpt_fail(r, "Task ohne Programm");
        return;
    }
    struct vm_module *m = prog->data;
    struct vm_task *v = vm_task_new(m);
    if (v == NULL) {
        ckpt_fail(r, "kein Speicher für einen Task");
        return;
    }
    t->vm = v;
    v->owner = t;
    t->prog = prog;
    kobj_get(prog);
    uint32_t size = ckpt_r32(r);
    if (size < m->mem_size || size > VM_GROW_MAX || (size - m->mem_size) % BANK_PAGE != 0) {
        ckpt_fail(r, "Programmspeicher hat eine unmögliche Größe");
        return;
    }
    if (size != m->mem_size) {          // Etappe 17: er war gewachsen
        uint8_t *mem = kzalloc(size);
        if (mem == NULL) {
            ckpt_fail(r, "kein Speicher für einen gewachsenen Task");
            return;
        }
        kfree(v->mem);
        v->mem = mem;
        v->mem_size = size;
        v->mem_cap = size;
    }
    ckpt_rbytes(r, v->mem, size);
    v->sp = ckpt_r32(r);
    if (v->sp > VM_STACK_SLOTS) {
        ckpt_fail(r, "Stapel zu hoch");
        return;
    }
    ckpt_rbytes(r, v->stack, (size_t)v->sp * 8);
    v->nframes = ckpt_r32(r);
    if (v->nframes == 0 || v->nframes > VM_MAX_FRAMES) {
        ckpt_fail(r, "unsinnige Aufruftiefe");
        return;
    }
    for (uint32_t k = 0; k < v->nframes; k++) {
        struct vm_frame *f = &v->frames[k];
        uint32_t func = ckpt_r32(r);
        f->pc = ckpt_r32(r);
        f->locals = ckpt_r32(r);
        f->ctl_base = ckpt_r32(r);
        if (func >= m->nfuncs || f->pc >= m->funcs[func].code_len || f->locals > v->sp) {
            ckpt_fail(r, "Aufrufrahmen passt nicht zum Programm");
            return;
        }
        f->func = (uint16_t)func;
        // Der Interpreter verlässt sich auf die Grenzen, die der Verifier für jede Funktion ausgerechnet
        // hat — ein Rahmen muss also mit Locals und größtem Stapel in den Wertestapel passen
        const struct vm_func *fn = &m->funcs[func];
        uint64_t base = (uint64_t)f->locals + fn->nparams + fn->nlocals;
        if (base + fn->max_stack > VM_STACK_SLOTS ||
            (k > 0 && (f->locals < v->frames[k - 1].locals + m->funcs[v->frames[k - 1].func].nparams +
                                   m->funcs[v->frames[k - 1].func].nlocals ||
                       f->ctl_base < v->frames[k - 1].ctl_base))) {
            ckpt_fail(r, "Aufrufrahmen überlappen oder sind zu groß");
            return;
        }
        if (k + 1 == v->nframes && (v->sp < base || v->sp > base + fn->max_stack)) {
            ckpt_fail(r, "Stapelhöhe passt nicht zur obersten Funktion");
            return;
        }
    }
    v->nctl = ckpt_r32(r);
    if (v->nctl > VM_MAX_CTL) {
        ckpt_fail(r, "zu viele offene Blöcke");
        return;
    }
    for (uint32_t k = 0; k < v->nctl; k++) {
        struct vm_ctl *c = &v->ctl[k];
        c->kind = ckpt_r8(r);
        c->arity = ckpt_r8(r);
        c->height = ckpt_r32(r);
        c->target = ckpt_r32(r);
    }
    for (uint32_t k = 0; k < v->nframes; k++) {
        if (v->frames[k].ctl_base > v->nctl) {
            ckpt_fail(r, "Aufrufrahmen passt nicht zu den Blöcken");
            return;
        }
    }
    // Jeder offene Block gehört zum letzten Rahmen, der vor ihm beginnt: Art, Höhe, Sprungziel prüfen
    for (uint32_t k = 0, fi = 0; k < v->nctl; k++) {
        while (fi + 1 < v->nframes && v->frames[fi + 1].ctl_base <= k) {
            fi++;
        }
        const struct vm_ctl *c = &v->ctl[k];
        if (c->kind < 0x60 || c->kind > 0x62 || c->arity > 1 || c->height > v->sp ||    // block, loop, if
            c->target > m->funcs[v->frames[fi].func].code_len) {
            ckpt_fail(r, "offener Block passt nicht zum Programm");
            return;
        }
    }
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        ckpt_rentry(r, &v->caps.e[s]);
    }
    uint8_t block = ckpt_r8(r);
    bool timed = ckpt_r8(r) != 0;
    uint64_t rest = ckpt_r64(r);
    v->block_obj = ckpt_robj(r);
    v->inbox_n = ckpt_r8(r);
    for (int k = 0; k < 4; k++) {
        v->inbox[k] = ckpt_r64(r);
    }
    v->inbox_from = ckpt_robj(r);
    v->inbox_badge = ckpt_r64(r);
    v->charge = ckpt_r64(r);
    v->u8n = ckpt_r8(r);
    ckpt_rbytes(r, v->u8, 4);
    uint8_t status = ckpt_r8(r);
    v->exit_code = (int64_t)ckpt_r64(r);
    ckpt_rstr(r, v->last_err, sizeof v->last_err);
    v->executed = ckpt_r64(r);
    uint32_t disk = ckpt_r32(r);
    if (block > BLOCK_CKPT || v->inbox_n > 4 || v->u8n > 4 || (status != VM_RUNNING && status != VM_BLOCKED)) {
        ckpt_fail(r, "unsinniger Zustand eines Tasks");
        return;
    }
    v->block = (enum vm_block_reason)block;
    v->status = (enum vm_status)status;
    v->block_until = timed ? timer_now_us() + rest : 0;    // (recv_for mit Rest 0: wacht gleich auf)
    v->disk_slot = -1;                  // ein Platten-Auftrag von damals: einfach noch einmal abschicken
    v->disk_dev = disk != UINT32_MAX ? disk_dev_by_index(disk) : NULL;
    if (v->block == BLOCK_DISK && v->disk_dev == NULL) {
        ckpt_fail(r, "Task wartet auf eine Platte, die es nicht mehr gibt");
        return;
    }
    if (v->block == BLOCK_CKPT) {
        v->ckpt_result = 2;             // "die Welt wurde wiederhergestellt"
    }
    // Worauf er wartet, muss zum Wartegrund passen (wakeable() verlässt sich darauf)
    const struct kobj *bo = v->block_obj;
    if (bo != NULL && ((v->block == BLOCK_WAIT && bo->type != KOBJ_TASK) ||
                       (v->block == BLOCK_SEND && (bo->type != KOBJ_CHANNEL || !chan_is_tx(bo))) ||
                       (v->block == BLOCK_RECV && (bo->type != KOBJ_CHANNEL || chan_is_tx(bo))))) {
        ckpt_fail(r, "Wartezustand passt nicht zum Objekt");
        return;
    }
    bool needs_obj = v->block == BLOCK_WAIT || v->block == BLOCK_SEND || v->block == BLOCK_RECV;
    if (needs_obj && v->block_obj == NULL && t->state == TASK_BLOCKED) {
        t->state = TASK_READY;          // worauf er wartete, hält er nicht mehr: einfach noch einmal versuchen
    }
}

uint32_t task_ckpt_load(struct ckpt_r *r) {
    uint32_t n = ckpt_r32(r);
    if (n > MAX_TASKS) {
        ckpt_fail(r, "zu viele Tasks");
        return 0;
    }
    for (uint32_t k = 0; k < n && !ckpt_failed(r); k++) {
        uint32_t slot = ckpt_r32(r);
        struct task *t = claim(r, slot);
        if (t == NULL) {
            return 0;
        }
        if (loaded[slot]) {
            ckpt_fail(r, "derselbe Task zweimal");
            return 0;
        }
        loaded[slot] = true;
        t->id = (int)ckpt_r32(r);
        ckpt_rstr(r, t->name, sizeof t->name);
        t->parent = (int)ckpt_r32(r);
        uint32_t nanc = ckpt_r32(r);
        if (nanc > TASK_ANCESTORS) {
            ckpt_fail(r, "zu viele Vorfahren");
            return 0;
        }
        t->nanc = (int)nanc;
        for (uint32_t i = 0; i < nanc; i++) {
            t->anc[i] = (int)ckpt_r32(r);
        }
        uint8_t state = ckpt_r8(r);
        t->exit_code = (int64_t)ckpt_r64(r);
        ckpt_rstr(r, t->trap, sizeof t->trap);
        t->slices = ckpt_r64(r);
        t->preempted = ckpt_r64(r);
        t->blocked = ckpt_r64(r);
        t->executed = ckpt_r64(r);
        t->started_us = ckpt_r64(r);
        t->ended_us = ckpt_r64(r);
        ckpt_rref(r, &t->watch);
        t->watch_tag = ckpt_r64(r);
        if (t->watch.obj != NULL && !chan_is_tx(t->watch.obj)) {
            ckpt_fail(r, "notify-Bindung zeigt nicht auf ein Sendeende");
            return 0;
        }
        bool live = ckpt_r8(r);
        if (state < TASK_READY || state > TASK_KILLED || live != (state == TASK_READY || state == TASK_BLOCKED)) {
            ckpt_fail(r, "unsinniger Task-Zustand");
            return 0;
        }
        t->state = (enum task_state)state;
        if (live) {
            load_vm(r, t);
            kobj_get(&t->obj);          // der Verweis des Schedulers
        }
    }
    return n;
}

void task_ckpt_abort(void) {
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (!claimed[i]) {
            continue;
        }
        if (t->vm != NULL) {
            vm_task_free(t->vm);
        }
        if (t->prog != NULL) {
            kobj_put(t->prog);
        }
        cap_ref_release(&t->watch);
        memset(t, 0, sizeof *t);        // TASK_FREE
        claimed[i] = false;
    }
}
