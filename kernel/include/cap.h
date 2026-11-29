#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Capabilities: der einzige Weg, wie ein Programm etwas außerhalb seines
 * eigenen Speichers tun kann.
 *
 * Ein Kernel-Objekt (Konsole, Uhr, später Kanäle und Tasks) existiert einmal.
 * Ein Programm sieht es nur über einen Eintrag in SEINER Handle-Tabelle:
 * Objekt + Rechte. Es gibt keine globalen Namen ("/dev/console") und keine
 * Benutzer-IDs — wer kein Handle hat, kann das Objekt nicht einmal benennen.
 *
 *   Rechte       nur abgeben, nie dazubekommen: cap_restrict() verkleinert sie
 *   Weitergabe   nur mit CAP_R_TRANSFER (Etappe 8: über Kanäle)
 *   Schließen    cap_drop(); der Platz bekommt eine neue Generation, damit alte
 *                Kopien des Handle-Werts ungültig werden (kein "ABA"-Problem)
 *
 * Inspiriert von EROS/KeyKOS und seL4.
 */

/* Rechte */
#define CAP_R_READ     (1u << 0)
#define CAP_R_WRITE    (1u << 1)
#define CAP_R_TRANSFER (1u << 2)    // darf an andere Tasks weitergegeben werden
#define CAP_R_ALL      (CAP_R_READ | CAP_R_WRITE | CAP_R_TRANSFER)

/* Objekttypen (cap.type liefert diese Zahlen) */
enum kobj_type {
    KOBJ_NONE = 0,
    KOBJ_CONSOLE,
    KOBJ_CLOCK,
    KOBJ_CATALOG,       // Etappe 7: Liste der Programme in programs.tar
    KOBJ_PROGRAM,       // ein geprüftes Programm, aus dem man Tasks starten kann
    KOBJ_TASK,          // ein laufender (oder beendeter) Task
    KOBJ_CHANNEL,       // Etappe 8: Nachrichtenkanal
    KOBJ_INTERRUPT,     // Etappe 12: Strg+C (nur die Shell hat ein Handle darauf)
    KOBJ_TASKLIST,      // Etappe 12.5: alle Tasks ansehen (ps) — nur die Shell
    KOBJ_TYPE_COUNT,
};

struct kobj {
    enum kobj_type type;
    uint32_t       refs;        // Verweise (Handles, Tasks, Kernel); Singletons: nie 0
    const char    *name;
    void         (*release)(struct kobj *o);    // aufgerufen, wenn refs auf 0 fällt
    void          *data;        // gehört zum Objekttyp (Task, Modul, Kanal ...)
};

void kobj_get(struct kobj *o);
void kobj_put(struct kobj *o);

#define CAP_SLOTS 32

struct cap_entry {
    struct kobj *obj;           // NULL = Platz frei
    uint32_t     rights;
    uint64_t     gen;           // zählt bei jedem Schließen hoch (56 Bit im Handle: läuft praktisch nie über)
};

struct cap_table {
    struct cap_entry e[CAP_SLOTS];
};

/* Ein Handle-Wert, wie das Programm ihn auf dem Stapel hat: Generation << 8 | Platz */
typedef uint64_t cap_handle;
#define CAP_HANDLE_NONE UINT64_MAX
extern const char CAP_ERR_EMPTY[];      // "Handle ist leer" (cap_lookup auf das leere Handle)

struct kobj *kobj_console(void);
struct kobj *kobj_clock(void);
const char  *kobj_type_name(enum kobj_type t);

/* In einen bestimmten Platz legen (Erzeuger eines Tasks); false = belegt/ungültig. */
bool         cap_grant(struct cap_table *t, uint32_t slot, struct kobj *o, uint32_t rights);
/* In den ersten freien Platz legen; CAP_HANDLE_NONE = Tabelle voll. */
cap_handle   cap_install(struct cap_table *t, struct kobj *o, uint32_t rights);
cap_handle   cap_from_slot(const struct cap_table *t, uint32_t slot);   // für cap.get
/* Handle prüfen: gültig, Generation stimmt, Rechte reichen? Sonst Fehlertext. */
const char  *cap_lookup(const struct cap_table *t, cap_handle h, uint32_t need, struct cap_entry **out);
cap_handle   cap_restrict(struct cap_table *t, cap_handle h, uint32_t mask, const char **err);
const char  *cap_drop(struct cap_table *t, cap_handle h);
void         cap_table_clear(struct cap_table *t);
uint32_t     cap_count(const struct cap_table *t);
