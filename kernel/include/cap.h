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
 *   Widerruf     Etappe 13: ein Handle kann an Widerrufern hängen (cap.wrap). Wer den
 *                Widerrufer umlegt, nimmt ALLEN Kopien das Handle weg — auch denen, die
 *                inzwischen weitergegeben wurden (revoke.h)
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
    KOBJ_REVOKER,       // Etappe 13: Widerrufer (Caretaker) — legt man ihn um, sind seine Handles weg
    KOBJ_DISK,          // Etappe 14: eine Platte oder ein Ausschnitt davon (disk.h)
    KOBJ_CHECKPOINT,    // Etappe 15: die Sicherung der Welt (ckpt.h) — nur die erste Shell
    KOBJ_HLIST,         // Etappe 16: Handle-Liste — bewahrt Handles außerhalb der Tabelle auf (hlist.h)
    KOBJ_BANK,          // Etappe 17: Speicherbank — wer anlegt, bezahlt aus ihr (bank.h)
    KOBJ_NIC,           // Etappe 19: die Netzkarte — Ethernet-Rahmen senden und empfangen (nic.h)
    KOBJ_CANVAS,        // Etappe 20: Leinwand — eine Pixelfläche, aus der Bank des Erzeugers (gfx.h)
    KOBJ_SCREEN,        // Etappe 20: der Bildschirm — nur der Fenster-Dienst (gfx.h)
    KOBJ_POINTER,       // Etappe 20: der Zeiger (Maus, virtio-tablet) — nur der Fenster-Dienst (mouse.h)
    KOBJ_KEYBOARD,      // Etappe 20b: die Tastatur — wer sie übernimmt, bekommt jede Taste (input.h)
    KOBJ_TYPE_COUNT,
};

struct kobj {
    enum kobj_type type;
    uint32_t       refs;        // Verweise (Handles, Tasks, Kernel); Singletons: nie 0
    const char    *name;
    void         (*release)(struct kobj *o);    // aufgerufen, wenn refs auf 0 fällt
    void          *data;        // gehört zum Objekttyp (Task, Modul, Kanal ...)
    uint32_t       listed;      // Etappe 16: so viele Plätze in Handle-Listen zeigen hierher
};

void kobj_get(struct kobj *o);
void kobj_put(struct kobj *o);

#define CAP_SLOTS 32
#define CAP_VIA   4             // an so vielen Widerrufern kann ein Handle höchstens hängen (verschachtelt)

struct cap_entry {
    struct kobj *obj;           // NULL = Platz frei
    uint32_t     rights;
    uint8_t      nvia;
    bool         revoked;       // obj == NULL und widerrufen: "Grabstein", bis der Platz neu vergeben wird
    struct kobj *via[CAP_VIA];  // Widerrufer, an denen dieses Handle hängt (jeder hält einen Verweis)
    uint64_t     badge;         // Etappe 18: Marke eines Sendeendes (0 = ohne); reist mit jeder Kopie mit
    uint64_t     gen;           // zählt bei jedem Schließen hoch (56 Bit im Handle: läuft praktisch nie über)
};

/* Ein Handle außerhalb einer Tabelle: unterwegs in einer Nachricht oder in einer notify-Bindung.
   Hält je einen Verweis auf obj und alle Widerrufer. obj == NULL: leer (oder widerrufen). */
struct cap_ref {
    struct kobj *obj;
    uint32_t     rights;
    uint8_t      nvia;
    struct kobj *via[CAP_VIA];
    uint64_t     badge;         // Etappe 18: Marke (nur bei Sendeenden, sonst 0)
};

struct cap_table {
    struct cap_entry e[CAP_SLOTS];
};

/* Ein Handle-Wert, wie das Programm ihn auf dem Stapel hat: Generation << 8 | Platz */
typedef uint64_t cap_handle;
#define CAP_HANDLE_NONE UINT64_MAX
extern const char CAP_ERR_EMPTY[];      // "Handle ist leer" (cap_lookup auf das leere Handle)
extern const char CAP_ERR_REVOKED[];    // "Handle wurde widerrufen"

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

/* ===== Etappe 13: Weitergeben mit allen Widerrufern ===== */
/* Kopie in einen bestimmten Platz (spawn): gleiche Rechte, gleiche Widerrufer. */
bool         cap_grant_copy(struct cap_table *t, uint32_t slot, const struct cap_entry *src);
/* Ein Handle als cap_ref herausnehmen (neue Verweise) — für Nachrichten und Bindungen. */
void         cap_ref_from(struct cap_ref *r, const struct cap_entry *src);
/* cap_ref in die Tabelle legen; die Verweise gehen an das Handle über. Leer: ein Grabstein. */
cap_handle   cap_install_ref(struct cap_table *t, struct cap_ref *r, uint32_t avoid);   // avoid: diese Plätze nicht
/* Neues Handle auf o, das an denselben Widerrufern hängt wie like (sender: dieselbe Kanal-Seite).
   Die Marke ist die des neuen Handles (Etappe 18: sender(rx, marke)), nicht die von like. */
cap_handle   cap_install_like(struct cap_table *t, struct kobj *o, uint32_t rights, const struct cap_entry *like,
                              uint64_t badge);
void         cap_ref_release(struct cap_ref *r);     // alle Verweise abgeben, r wird leer
/* Hängt das Handle an Widerrufer w? */
bool         cap_via_has(const struct kobj *const *via, uint8_t nvia, const struct kobj *w);
/* Neue Kopie von h, die zusätzlich an Widerrufer w hängt. */
cap_handle   cap_wrap(struct cap_table *t, cap_handle h, struct kobj *w, const char **err);

/* Für den Widerruf (revoke.c): Verweise sammeln, statt sie mitten im Durchlauf abzugeben —
   kobj_put kann Objekte freigeben, deren Listen gerade durchlaufen werden. */
#define CAP_DROPS 256
struct cap_drops {
    struct kobj *o[CAP_DROPS];
    uint32_t     n;
    bool         full;          // nicht alles passte: noch ein Durchlauf nötig
};
/* Was abgeschnitten wird: alle Handles, die an Widerrufer via hängen (Etappe 13) — oder (Etappe 17,
   eine Speicherbank wird zerstört) alle Handles auf obj[0] oder obj[1] (ein Kanal hat zwei Enden). */
struct cap_cut {
    const struct kobj *via;
    const struct kobj *obj[2];
};
/* Trifft c das Handle e? Dann Grabstein daraus machen und die Verweise in d sammeln. true = abgeschnitten. */
bool         cap_entry_cut(struct cap_entry *e, const struct cap_cut *c, struct cap_drops *d);
bool         cap_ref_cut(struct cap_ref *r, const struct cap_cut *c, struct cap_drops *d);
