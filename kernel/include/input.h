#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Eine Eingabequelle für alle: Tastatur (Interrupt) und Terminal (seriell,
 * abgefragt). Vom Terminal kommen UTF-8-Bytes — die werden hier zu Zeichen
 * zusammengesetzt, damit Programme immer Unicode-Zeichen bekommen.
 */

void    input_poll(void);       // Tastatur und Terminal abholen (Strg+C wird dabei ggf. zur Nachricht)
bool    input_available(void);  // liegt ein Zeichen bereit? (verbraucht nichts)
int32_t input_getc(void);       // nächstes Zeichen oder -1 (wartet nicht)

/*
 * Etappe 20b: die TASTATUR als Objekt (Typ 18). Wer sie übernimmt (der Fenster-Dienst), bekommt jede
 * Taste — sie geht nicht mehr an die Konsole. Er entscheidet, welches Fenster sie bekommt.
 *   op 0  take()    übernehmen -> 0, -1 = gehört schon einem anderen lebenden Task   (schreiben)
 *   op 1  recv()    nächstes Zeichen oder -1 (wartet nie)                           (lesen)
 *   op 2  release() zurückgeben                                                      (schreiben)
 *   notify(tastatur, tx, marke): es liegen Tasten bereit (kbd_source)
 * Die serielle Schnittstelle (das Terminal von make run) gehört nie dazu: was von dort kommt, geht
 * an das Haupt-Terminal (term.h) bzw. die Konsole — so bleibt die Shell immer erreichbar.
 */
#include "cap.h"
#include "vm.h"
struct kobj *kobj_keyboard(void);
const char  *kbd_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n, uint64_t *out);
void         kbd_task_ended(int id);
int          kbd_owner(void);
struct ckpt_w;
struct ckpt_r;
void         kbd_ckpt_save(struct ckpt_w *w);
void         kbd_ckpt_load(struct ckpt_r *r);
void         kbd_ckpt_end(bool ok);
