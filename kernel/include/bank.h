#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Speicherbänke (Etappe 17) — nach den "Space Banks" von EROS/KeyKOS.
 *
 * Bisher bezahlte niemand für Speicher: jeder Task bekam, was sein Programm brauchte, und jeder
 * Kanal, jede Liste kam einfach aus dem Kernel-Heap. Jetzt kommt alles, was ein Task anlegt, aus
 * SEINER Speicherbank — der Bank, in der er gestartet wurde:
 *
 *   sein eigener Speicher (Programmspeicher und Stapel), auch wenn er wächst (mem.grow)
 *   Kanäle, Handle-Listen, Widerrufer, geöffnete Programme, Unter-Bänke
 *
 * Eine Bank hat eine Grenze (limit) und zählt, was aus ihr bezahlt ist (used). Ist sie voll,
 * scheitert das Anlegen — wie bei open/spawn mit einem leeren Handle (mem.grow: -1).
 *
 *   sub(b, bytes)         Unter-Bank mit der Grenze bytes: was aus ihr bezahlt wird, zählt in ihr
 *                         und in b (und allen darüber) — eine Obergrenze, keine Reservierung
 *   spawn_in(b, p, ...)   neuer Task in Bank b — er und alles, was er anlegt, zählt dort
 *   destroy(b)            die Bank zerstören: ALLES, was aus ihr (und ihren Unter-Bänken) kommt,
 *                         endet sofort — ihre Tasks werden beendet, jedes Handle auf ihre Kanäle,
 *                         Listen, Widerrufer ... wird überall abgeschnitten (wie beim Widerruf).
 *                         Danach kann kein Programm mehr etwas davon benutzen, und der Speicher
 *                         geht an die Bank darüber zurück. (Hält der Kernel selbst noch einen
 *                         Verweis — das Programm eines Tasks aus einer anderen Bank —, bleibt dieses
 *                         eine Objekt abgerechnet, bis der Verweis endet.)
 *
 * So bekommt jeder Job der Shell eine eigene Bank: er kann nur so viel Speicher belegen, wie
 * sie hat (und die Wurzel noch frei hat), und endet er, räumt destroy alles weg, was er (und
 * seine Kinder) angelegt haben.
 */

#define BANK_PAGE     4096u
#define VM_GROW_MAX   (16u << 20)       // so groß darf ein Programmspeicher höchstens werden

struct task;

/* Ein Eintrag "das hier ist aus Bank b bezahlt" — steckt in jedem abgerechneten Objekt */
struct bank_charge {
    struct kobj        *bank;           // NULL: nicht abgerechnet (Kernel, Programme beim Start)
    uint64_t            bytes;
    struct kobj        *obj[2];         // was beim Zerstören abgeschnitten wird (Kanal: beide Enden)
    struct task        *task;           // ... oder: dieser Task wird beendet
    bool                hit;            // beim Zerstören schon behandelt
    bool                counted;        // in used aller Bänke darüber gezählt (beim Laden erst am Ende)
    struct bank_charge *prev, *next;
};

void         bank_init(void);                   // die Wurzel-Bank: der freie Speicher, den es gibt
struct kobj *kobj_bank_root(void);
bool         bank_is(const struct kobj *o);

/* Wer bezahlt, was dieser Task anlegt? (NULL: niemand — Programme beim Start, Kernel) */
struct kobj *bank_of(const struct vm_task *t);
/* Abrechnen; false = in der Bank ist nicht genug frei (oder sie ist zerstört). bank NULL: immer ok */
bool         bank_charge(struct bank_charge *c, struct kobj *bank, uint64_t bytes, struct kobj *o0,
                         struct kobj *o1, struct task *task);
bool         bank_charge_more(struct bank_charge *c, uint64_t more);
bool         bank_has_room(struct kobj *bank, uint64_t bytes);   // reicht es (noch ohne abzubuchen)? NULL: ja
void         bank_uncharge(struct bank_charge *c);
const char  *bank_full_reason(struct kobj *bank, uint64_t bytes);   // Text für err.text

/* Kosten eines Tasks mit so viel Programmspeicher (Speicher, Stapel, Rahmen, Verwaltung) */
uint64_t     bank_task_bytes(uint64_t mem_size);

/* cap.call auf eine Bank: 0 limit, 1 used, 2 destroy; cap.callh 0 sub(bytes) */
const char  *bank_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       uint64_t *out);
const char  *bank_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out);
/* Zerstören (auch für die Schritt-Seite): Rückgabe Anzahl beendeter Tasks + abgeschnittener Handles */
void         bank_destroy(struct kobj *b, uint32_t *tasks, uint32_t *handles);

/* mem.grow: Programmspeicher um pages Seiten verlängern -> alte Größe in Seiten, -1 = geht nicht */
int64_t      bank_grow(struct vm_task *t, uint64_t pages);

struct bank_stats {
    uint64_t created, destroyed, refused, grown_pages;
    uint64_t root_limit, root_used;
    uint32_t alive;
};
const struct bank_stats *bank_stats(void);
uint64_t     bank_limit(const struct kobj *b);
uint64_t     bank_used(const struct kobj *b);
uint32_t     bank_id(const struct kobj *b);

/* Etappe 15: sichern und laden (ckpt.c) */
struct ckpt_w;
struct ckpt_r;
void         bank_ckpt_collect(struct ckpt_w *w);
void         bank_ckpt_write(struct ckpt_w *w, const struct kobj *o);           // Eintrag der Objekttabelle
struct kobj *bank_ckpt_read(struct ckpt_r *r, bool apply);
void         bank_ckpt_save(struct ckpt_w *w, struct kobj *const *objs, uint32_t n);  // wer zahlt für wen
void         bank_ckpt_load(struct ckpt_r *r, struct kobj *const *objs, uint32_t n);
void         bank_ckpt_check(struct ckpt_r *r, struct kobj *const *objs, uint32_t n);   // nach den Tasks
void         bank_ckpt_recount(void);           // danach: belegt neu zusammenzählen
void         bank_ckpt_abort(struct kobj *const *objs, uint32_t n);             // gescheitert: Abrechnungen lösen
struct bank_charge *bank_charge_of(struct kobj *o);
