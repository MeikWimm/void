#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Etappe 15: orthogonale Persistenz — nach EROS (Shapiro, SOSP 1999) und KeyKOS.
 *
 * Programme speichern nichts, und es gibt keine Dateien: der KERNEL hält von Zeit zu Zeit die
 * ganze Welt an — alle Tasks mit Speicher, Stapel und Handle-Tabelle, alle Kanäle mit ihren
 * wartenden Nachrichten, Widerrufer, Ausschnitte der Platte, notify-Bindungen — und schreibt sie
 * als SICHERUNG auf die Platte. Startet void neu, lädt es die letzte Sicherung, und alles läuft
 * weiter, als wäre nichts gewesen. Ein Programm merkt davon nichts ("orthogonal": Persistenz ist
 * keine Eigenschaft, um die sich ein Programm kümmern müsste).
 *
 * Das geht hier besonders einfach: ein Task ist nur Daten (struct vm_task) — kein Kernel-Stack,
 * keine Register, kein Adressraum. Zwischen zwei Anweisungen ist die Welt in sich stimmig.
 *
 * Aufteilung der Platte (S Sektoren, Q = S/4):
 *   [0, S-2Q)      für Programme — die Shell bekommt nur diesen Ausschnitt
 *   [S-2Q, S-Q)    Sicherung A     } abwechselnd: die neue Sicherung überschreibt nie die letzte
 *   [S-Q, S)       Sicherung B     } gute. Erst Inhalt, flush, dann der Kopf (Sektor 0 des Bereichs)
 *                                    mit Nummer und Prüfsumme, flush — ein halber Schreibvorgang
 *                                    hinterlässt einen ungültigen Kopf, und die ältere gilt.
 *
 * Sicherungen entstehen alle `ckpt=N` Sekunden (Kommandozeile, Standard 30, 0 = nie) und wenn ein
 * Programm mit einem Handle auf die Sicherung (die erste Shell: Befehl `sichern`) darum bittet.
 * Endet die Welt (die Shell mit `ende`), wird das vermerkt: der nächste Start beginnt frisch.
 * `fresh=1` auf der Kommandozeile ignoriert die Sicherung.
 */

void         ckpt_layout(void);                 // nach disk_init: Platte aufteilen (Ausschnitt für Programme)
void         ckpt_scan(void);                   // Köpfe beider Bereiche lesen
bool         ckpt_available(void);              // gibt es Platz für Sicherungen?
struct kobj *kobj_checkpoint(void);             // das Objekt "Sicherung" (nur die erste Shell)

bool         ckpt_restore(int *first);          // Welt laden; *first = ihr Start-Task (die Shell)
void         ckpt_world_begin(int first);       // eine (frische) Welt beginnt: ab jetzt sichern
void         ckpt_world_end(void);              // ihr Start-Task ist zu Ende: vermerken, nicht mehr sichern
void         ckpt_tick(void);                   // vom Scheduler zwischen zwei Scheiben: fällig? dann sichern

const char  *ckpt_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       uint64_t *out);
bool         ckpt_wakeable(const struct vm_task *t);

/* Für Schritt-Modus, Viewer und Tests */
struct ckpt_area_info {
    uint64_t first, sectors;
    bool     valid, empty;              // gültiger Kopf? Welt war zu Ende?
    uint64_t generation, bytes, world_us;
};
struct ckpt_stats {
    bool     enabled, restored, active;
    uint64_t user_first, user_sectors;
    struct ckpt_area_info area[2];
    uint64_t taken, failed, last_bytes, last_us, last_generation, interval_s;
    uint32_t last_tasks, last_objects, last_channels;
    uint64_t restored_generation;
    uint32_t restored_tasks;
    const char *restore_error;           // warum nicht geladen (NULL: geladen oder keine Sicherung)
};
const struct ckpt_stats *ckpt_stats(void);
/* Etappe 17: so viel Inhalt passt in eine Sicherung (0: es wird nicht gesichert) — danach richtet
   sich die Wurzel-Bank, damit die Welt immer gesichert werden kann */
uint64_t ckpt_capacity(void);

/* ===== Für die Module (task.c, chan.c, event.c): ihr Inneres schreiben und lesen ===== */

struct ckpt_w;      // beim Sichern
struct ckpt_r;      // beim Laden

void ckpt_w8(struct ckpt_w *w, uint8_t v);
void ckpt_w32(struct ckpt_w *w, uint32_t v);
void ckpt_w64(struct ckpt_w *w, uint64_t v);
void ckpt_wbytes(struct ckpt_w *w, const void *p, size_t n);
void ckpt_wstr(struct ckpt_w *w, const char *s);
/* Sammeln (erster Durchlauf): jedes Objekt, auf das etwas zeigt, bekommt eine Nummer */
void ckpt_collect(struct ckpt_w *w, struct kobj *o);
void ckpt_collect_ref(struct ckpt_w *w, const struct cap_ref *r);
void ckpt_collect_entry(struct ckpt_w *w, const struct cap_entry *e);
/* Schreiben (zweiter Durchlauf): Verweise als Nummern */
void ckpt_wobj(struct ckpt_w *w, const struct kobj *o);
void ckpt_wref(struct ckpt_w *w, const struct cap_ref *r);
void ckpt_wentry(struct ckpt_w *w, const struct cap_entry *e);

uint8_t  ckpt_r8(struct ckpt_r *r);
uint32_t ckpt_r32(struct ckpt_r *r);
uint64_t ckpt_r64(struct ckpt_r *r);
void     ckpt_rbytes(struct ckpt_r *r, void *p, size_t n);
void     ckpt_rstr(struct ckpt_r *r, char *buf, size_t max);
struct kobj *ckpt_robj(struct ckpt_r *r);                 // ohne Verweis (zum Vergleichen, block_obj)
void     ckpt_rref(struct ckpt_r *r, struct cap_ref *out);       // mit Verweisen
void     ckpt_rentry(struct ckpt_r *r, struct cap_entry *out);   // mit Verweisen
void     ckpt_fail(struct ckpt_r *r, const char *why);
bool     ckpt_failed(const struct ckpt_r *r);
