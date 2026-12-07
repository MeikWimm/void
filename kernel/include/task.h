#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"
#include "bank.h"

/*
 * Tasks und Scheduler.
 *
 * Ein Task ist ein laufendes VM-Programm mit eigenem Speicher, Stapel und
 * eigener Handle-Tabelle. Neue Tasks entstehen NICHT durch fork (Kopie des
 * Erzeugers), sondern leer: task.spawn bekommt ein Programm-Handle und die
 * Handles, die der neue Task haben soll — sonst nichts. Jedes weitergegebene
 * Handle braucht das Recht "weitergeben".
 *
 * Der Scheduler wechselt reihum (round robin). Der Timer setzt 100-mal pro
 * Sekunde vm_preempt, der Interpreter gibt dann beim nächsten Befehl ab —
 * ein Programm kann das nicht verhindern. Ein Wechsel kostet keinen
 * Hardware-Kontextwechsel: der ganze Zustand eines Tasks steckt in seiner
 * struct vm_task.
 */

#define MAX_TASKS 16
#define TASK_ANCESTORS 32   // so viele Vorfahren merkt sich ein Task (tiefere Ketten: die ältesten fallen weg)

enum task_state { TASK_FREE = 0, TASK_READY, TASK_BLOCKED, TASK_DONE, TASK_TRAPPED, TASK_KILLED };

struct task {
    enum task_state state;
    int             id;
    char            name[40];
    struct vm_task *vm;
    struct kobj     obj;            // das Objekt hinter Task-Handles (wait, status, kill)
    struct kobj    *prog;           // Programm, aus dem der Task stammt
    int             parent;         // id des Erzeugers (0 = Kernel)
    int             anc[TASK_ANCESTORS];    // Vorfahren (ids), ältester zuerst — für kill auf ganze Bäume
    int             nanc;
    int64_t         exit_code;
    char            trap[96];
    uint64_t        slices, preempted, blocked, executed;
    uint64_t        started_us, ended_us;
    struct cap_ref  watch;          // Etappe 12: an dieses Sendeende melden, wenn der Task endet
    uint64_t        watch_tag;
    struct bank_charge ch;          // Etappe 17: sein Speicher ist aus dieser Bank bezahlt
};

static inline struct bank_charge *task_charge(struct task *t) {
    return &t->ch;
}
/* Etappe 17: die Bank des Tasks wird zerstört — er endet (false: war schon zu Ende) */
bool task_end_by_bank(struct task *t, uint32_t bank_id);
/* Etappe 17: Programm-Objekte sind aus der Bank dessen bezahlt, der sie geöffnet hat */
struct bank_charge *program_charge(struct kobj *o);

/* notify(task, tx, marke): beim Ende eine Nachricht an tx (übernimmt den Verweis auf tx) */
void task_watch(struct kobj *task_obj, struct cap_ref *tx, uint64_t tag);
/* Etappe 13: in allen Tasks abschneiden, was an Widerrufer w hängt (revoke.c) */
uint32_t task_revoke_sweep(const struct cap_cut *w, struct cap_drops *d);
bool task_waits_on(int id, const struct kobj *chan_end);    // wartet dieser Task gerade in recv auf diesem Kanal?
void task_changed(void);            // etwas, das Wartende wecken kann, hat sich geändert (Verklemmungs-Suche)

/* Etappe 15: Tasks sichern und laden (ckpt.c) */
struct ckpt_w;
struct ckpt_r;
int          task_ckpt_slot(const struct kobj *o);
int          task_ckpt_next_id(void);
void         task_ckpt_set_next_id(int id);
void         task_ckpt_collect(struct ckpt_w *w);
uint32_t     task_ckpt_save(struct ckpt_w *w);          // Rückgabe: Anzahl Tasks
void         task_ckpt_done(int result);                // wer auf die Sicherung wartet: Ergebnis
bool         task_ckpt_begin(void);                     // false: es laufen noch Tasks
struct kobj *task_ckpt_obj(struct ckpt_r *r, uint32_t slot);
uint32_t     task_ckpt_load(struct ckpt_r *r);          // Rückgabe: Anzahl Tasks
void         task_ckpt_abort(void);

void        task_init(void);
struct kobj *kobj_catalog(void);
struct kobj *kobj_tasklist(void);   // Etappe 12.5: alle Tasks ansehen (ps)

/* Ein Eintrag der Taskliste, wie task_list() ihn in den Programmspeicher schreibt (64 Bytes). */
#define TASKLIST_RECORD 64

/* Ein Programm aus programs.tar als Programm-Objekt öffnen (prüft es dabei). */
struct kobj *program_open(const char *name, char *err, size_t errlen);

/* Etappe 21: ein Programm aus Bytes bauen (Katalog.build) — geprüft wie jedes andere */
#define PROGRAM_NAME_MAX  40
#define PROGRAM_BYTES_MAX (1u << 20)
struct kobj *program_build(const char *name, const uint8_t *bytes, size_t len, char *err, size_t errlen);
struct kobj *program_rebuild(const char *name, const uint8_t *bytes, size_t len, char *err, size_t errlen);
bool         program_built(const struct kobj *o);       // gebaut (true) oder aus dem Archiv?
void         program_build_stats(uint64_t *ok, uint64_t *rejected);   // für explain
const char  *program_name_problem(const uint8_t *name, size_t len);    // NULL: der Name taugt
struct vm_task;
const char  *task_program_make(struct vm_task *t, uint64_t name_adr, uint64_t name_len, uint64_t adr,
                               uint64_t len, cap_handle *out);

/* Task aus einem Programm-Objekt starten; die Handles legt der Aufrufer danach mit cap_grant an. */
struct task *task_create(struct kobj *prog, int parent);

/* Scheduler: läuft, bis kein Task mehr bereit oder blockiert ist. Der Timer-Interrupt setzt
   dafür nur vm_preempt (timer.c) — gewechselt wird hier, zwischen zwei Anweisungen. */
void        sched_run(int first);   // first: Start-Task — endet er, beendet der Kernel alle übrigen

/* Für Schritt-Modus und Viewer: Verlauf aller Tasks seit dem Start */
#define TASK_HISTORY 32
struct task_record {
    int      id, parent;
    char     name[40];
    enum task_state state;
    int64_t  exit_code;
    char     trap[96];
    uint64_t slices, preempted, blocked, executed, us;
};
size_t                    task_history_count(void);
const struct task_record *task_history(size_t i);
uint64_t                  sched_switches(void);
