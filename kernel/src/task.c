#include "task.h"
#include "console.h"
#include "cpu.h"
#include "heap.h"
#include "initrd.h"
#include "input.h"
#include "kprintf.h"
#include "kstring.h"
#include "timer.h"
#include "trace.h"
#include "chan.h"
#include "event.h"

#define SLICE_BUDGET 200000     // höchstens so viele Anweisungen am Stück (zusätzlich zum Timer)

static struct task tasks[MAX_TASKS];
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

static void program_release(struct kobj *o) {
    vm_module_free(o->data);
    kfree(o);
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
    struct vm_module *m = vm_load(f->name, f->data, f->size, why, sizeof why);
    if (m == NULL) {
        ksnprintf(err, errlen, "%s.vbc: %s", name, why);  // meist der Verifier, selten Speichermangel
        return NULL;
    }
    struct kobj *o = kzalloc(sizeof *o);
    if (o == NULL) {
        vm_module_free(m);
        ksnprintf(err, errlen, "kein Speicher");
        return NULL;
    }
    o->type = KOBJ_PROGRAM;
    o->name = m->name;
    o->data = m;
    o->release = program_release;
    return o;       // refs = 0: wer es behält, ruft kobj_get (Handle, Task)
}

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
    if (t->prog != NULL) {
        kobj_put(t->prog);
        t->prog = NULL;
    }
    record(t);
    TRACE(TC_VM, "Task %lu beendet (Zustand %lu, Exit-Code %ld)", (uint64_t)t->id, (uint64_t)how,
          (uint64_t)t->exit_code);
    if (t->watch_tx != NULL) {          // notify: Bescheid geben (der Verweis geht an die Nachricht)
        event_post(t->watch_tx, t->watch_tag);
        t->watch_tx = NULL;
    }
    kobj_put(&t->obj);              // der Verweis des Schedulers; Handles anderer halten es am Leben
}

const char *task_spawn_vm(struct vm_task *parent, cap_handle prog, const cap_handle *hs, uint8_t n,
                          cap_handle *out) {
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
    struct task *t = task_create(pe->obj, parent->owner ? ((struct task *)parent->owner)->id : 0);
    if (t == NULL) {
        return fail_soft(parent, out, "kein Speicher für einen neuen Task");
    }
    // Kein fork: der neue Task bekommt GENAU diese Handles, in Platz 0, 1, 2 ...
    for (uint8_t i = 0; i < n; i++) {
        cap_grant(&t->vm->caps, i, es[i]->obj, es[i]->rights);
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

void task_watch(struct kobj *task_obj, struct kobj *tx, uint64_t tag) {
    struct task *t = task_obj->data;
    if (t->state == TASK_DONE || t->state == TASK_TRAPPED || t->state == TASK_KILLED) {
        event_post(tx, tag);            // schon zu Ende: sofort melden
        return;
    }
    if (t->watch_tx != NULL) {
        kobj_put(t->watch_tx);          // pro Task eine Bindung: die neue ersetzt die alte
    }
    t->watch_tx = tx;
    t->watch_tag = tag;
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
 *   24  worauf er wartet: 0 nichts, 1 Taste, 2 Zeit, 3 Task, 4 Senden, 5 Empfangen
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
        r[24] = t->state == TASK_BLOCKED ? (uint8_t)t->vm->block : 0;   // BLOCK_KEY = 1 ... BLOCK_RECV = 5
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
            if (!done) {
                ksnprintf(k->trap, sizeof k->trap, "beendet von Task %d",
                          t->owner ? ((struct task *)t->owner)->id : 0);
                task_finish(k, TASK_KILLED);
            }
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
        *out = cap_install(&t->caps, p, CAP_R_READ | CAP_R_TRANSFER);
        if (*out == CAP_HANDLE_NONE) {
            kobj_get(p);
            kobj_put(p);        // niemand hat es genommen: gleich wieder freigeben
            return fail_soft(t, out, "Handle-Tabelle ist voll");
        }
        t->last_err[0] = '\0';
        return NULL;
    }
    return chan_callh(t, e, op, a, n, out);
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
    default:         return chan_wakeable(t->vm);
    }
}

/* Warten alle blockierten Tasks nur auf andere Tasks oder Kanäle? Dann kann nichts sie wecken. */
static bool deadlocked(void) {
    bool blocked = false;
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (t->state == TASK_READY) {
            return false;
        }
        if (t->state == TASK_BLOCKED) {
            blocked = true;
            if (t->vm->block == BLOCK_KEY || t->vm->block == BLOCK_TIME) {
                return false;
            }
            // Kanal, an den Strg+C gebunden ist: den kann der Mensch an der Tastatur wecken
            if (t->vm->block == BLOCK_RECV && event_external(t->vm->block_obj)) {
                return false;
            }
        }
    }
    return blocked;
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

void sched_run(void) {
    int cur = -1;
    for (;;) {
        input_poll();       // auch wenn keiner liest: nur so sieht der Kernel Strg+C
        event_deliver();    // Kernel-Nachrichten, die beim letzten Mal nicht in ihren Kanal passten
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
        if (t == NULL && break_wait_cycles()) {
            continue;
        }
        if (t == NULL && deadlocked()) {
            // Niemand wartet auf Taste, Zeit oder Strg+C, alle warten auf Kanäle (Wartekreise sind
            // schon aufgelöst): das löst sich nie. Die abbrechen, die an Kanälen hängen — wer auf
            // deren Ende wartet, wacht dann auf.
            for (int i = 0; i < MAX_TASKS; i++) {
                struct task *b = &tasks[i];
                if (b->state == TASK_BLOCKED && b->vm->block != BLOCK_WAIT) {
                    kprintf(ANSI_YELLOW "[Task %d %s abgebrochen: Verklemmung — alle Tasks warten aufeinander]"
                            ANSI_RESET "\n", b->id, b->name);
                    b->vm->trap = "Verklemmung: alle Tasks warten aufeinander";
                    task_finish(b, TASK_TRAPPED);
                }
            }
            continue;
        }
        if (t == NULL) {
            // Alle warten: schlafen bis zum nächsten Interrupt (Timer, Taste) — ohne verlorenes Aufwachen
            // Nur nach Eingaben sehen, wenn jemand darauf wartet — sonst bliebe ein Zeichen in
            // input.c hängen, statt im Puffer der Hardware auf seinen Leser zu warten.
            bool key_wanted = false;
            for (int i = 0; i < MAX_TASKS; i++) {
                key_wanted |= tasks[i].state == TASK_BLOCKED && tasks[i].vm->block == BLOCK_KEY;
            }
            kprintf_flush();        // was Interrupt-Handler eingereiht haben, jetzt ausgeben
            __asm__ volatile ("cli");
            if (!key_wanted || !input_available()) {
                __asm__ volatile ("sti; hlt");
            } else {
                __asm__ volatile ("sti");
            }
            continue;
        }
        switches++;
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
