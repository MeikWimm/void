#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Etappe 20b: das Terminal — eine Konsole, die auf eine Leinwand schreibt.
 *
 * Für ein Programm ist ein Terminal eine KONSOLE (Typ 1): write und getc gehen wie immer. Dahinter
 * stehen eine Leinwand (die Anzeige: Zeichen in der Kernel-Schrift, ANSI-Farben wie die
 * Text-Konsole), ein Gitter aus Zeichen (der Zustand — damit lässt sich die Leinwand nach dem Laden
 * einer Sicherung neu malen) und eine Eingabe-Schlange, in die der Fenster-Dienst Tasten legt.
 *
 *   canvas.callh 0  terminal(l)   neues Terminal über der Leinwand l (Schreibrecht auf l), so viele
 *                                 Spalten und Zeilen, wie hineinpassen; bezahlt aus der eigenen Bank
 *   op 0  write(adr, len)         Text ausgeben (schreiben)
 *   op 1  getc()                  nächstes Zeichen aus der Eingabe; wartet (lesen)
 *   op 2  push(zeichen)           ein Zeichen in die Eingabe legen -> 0, -1 = voll — nur wer die Tastatur
 *                                 übernommen hat (der Desktop): tippen ist mehr als schreiben (schreiben)
 *   op 3  redraw()                die ganze Leinwand aus dem Gitter neu malen (schreiben)
 *
 * Was ein Terminal malt, merkt sich die Leinwand als "geändert" (canvas.dirty); der Fenster-Dienst
 * erfährt es über notify auf eine Leinwand (event.h, canvas_source) und zeigt es.
 *
 * DAS HAUPT-TERMINAL (Kernel-Konsole op 4: redirect(platz), Lese- und Schreibrecht; -1: zurück): die erste Shell richtet die Konsole auf
 * ihr Terminal um. Dann geht alles, was dort ausgegeben wird, AUCH über die serielle Schnittstelle,
 * und was von dort kommt, landet in seiner Eingabe — so bleibt die Shell aus dem Terminal von
 * make run und für make test bedienbar. Strg+C in diesem Terminal ist das Strg+C der Shell.
 */

struct kobj *term_create(struct vm_task *t, struct cap_entry *canvas, const char **err, cap_handle *out);
bool         term_is(const struct kobj *o);             // ein Terminal (Konsole mit Leinwand)?
const char  *term_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       uint64_t *out);
bool         term_available(const struct kobj *o);      // liegt ein Zeichen in der Eingabe? (BLOCK_KEY)
void         term_write(struct kobj *o, const char *s, size_t n);   // Text hinein (schon gefiltert)
bool         term_push(struct kobj *o, int32_t c);      // ein Zeichen in die Eingabe
struct bank_charge *term_charge(struct kobj *o);

/* Haupt-Terminal: serielle Ein- und Ausgabe, Strg+C (NULL: die Text-Konsole) */
void         term_set_main(struct kobj *o);             // übernimmt einen Verweis
struct kobj *term_main(void);
bool         term_to_console(const struct kobj *o);    // ehemaliges Haupt-Terminal: Ausgabe an die Text-Konsole
void         term_orphan_main(void);    // der Desktop ist weg: das Haupt-Terminal schreibt an die Text-Konsole
struct kobj *term_canvas(const struct kobj *o);         // seine Leinwand (für die Sicherung)
/* Protokoll-Terminal: Kernel-Meldungen (kprintf) kommen auch hierhin (NULL: keins) */
void         term_set_log(struct kobj *o);
void         term_log_putc(char c);                     // aus kprintf_flush

struct term_stats {
    uint64_t created, alive, written, pushed, scrolls;
    bool     main, log;
};
const struct term_stats *term_stats(void);

/* Etappe 15: sichern und laden. Im Objekt-Eintrag nur Spalten und Zeilen; Gitter, Leinwand, Eingabe
   in einem eigenen Abschnitt hinter der Objekttabelle (sie verweisen auf andere Objekte). */
struct ckpt_w;
struct ckpt_r;
void         term_ckpt_info(const struct kobj *o, uint32_t *cols, uint32_t *rows);
struct kobj *term_ckpt_make(uint32_t cols, uint32_t rows);
void         term_ckpt_collect(struct ckpt_w *w);
void         term_ckpt_save(struct ckpt_w *w, struct kobj *const *objs, uint32_t n);
void         term_ckpt_load(struct ckpt_r *r, struct kobj *const *objs, uint32_t n);
void         term_ckpt_end(bool ok);
