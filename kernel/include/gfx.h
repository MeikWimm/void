#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Etappe 20: Grafik — Leinwände und der Bildschirm.
 *
 * Der Kernel kennt keine Fenster, keine Farben, keine Formen. Er kann Rechtecke füllen, Pixel
 * kopieren und Text in der Kernel-Schrift setzen — in der Farbe, die man ihm gibt. Wie ein Fenster
 * aussieht und wo es liegt, entscheidet der Fenster-Dienst (programs/desktop.vl, sein Aussehen
 * steht in programs/lib/aussehen.vl).
 *
 * LEINWAND (Typ 15): eine Pixelfläche b × h im Kernel, Pixel als 0xRRGGBB. Sie kostet b·h·4 Bytes
 * aus der Bank dessen, der sie anlegt (gfx.new). Schreibrecht = darauf zeichnen; Leserecht = sie
 * darf auf den Bildschirm (gfx.draw). Ein Programm gibt dem Fenster-Dienst also eine Kopie nur
 * mit Leserecht — er kann sie zeigen, aber nicht bemalen.
 *
 *   op 0  width()  1 height()                                    (kein Recht nötig)
 *   op 2  fill(x, y, b, h, farbe)                                (schreiben)
 *   op 3  blit(x, y, b, h, adr)   b·h Pixel (je 8 Bytes, unten 0xRRGGBB) aus dem Programmspeicher
 *   op 4  text(x, y, adr, len, vg, hg) -> Breite in Pixeln; hg = -1: durchsichtig
 *   op 5  key(farbe)              diese Farbe ist beim Zeigen durchsichtig (-1: keine)
 *   Alles wird an den Rändern abgeschnitten — außerhalb zu zeichnen ist kein Fehler.
 *
 * BILDSCHIRM (Typ 16): gibt es einmal; die erste Shell hat ihn und gibt ihn dem Fenster-Dienst.
 * Gezeichnet wird in einen Rückpuffer; show() bringt ein Rechteck auf den echten Bildschirm.
 * clip, fill, text, show und gfx.draw wirken nur für den, der ihn übernommen hat (sonst -1 bzw.
 * nichts); take setzt das Clip-Rechteck zurück. Ein Bildschirm aus einer Sicherung auf einem Rechner
 * ohne Framebuffer liefert für jede Operation -1.
 *
 *   op 0  width()  1 height()                                    (kein Recht nötig)
 *   op 2  take()     den Bildschirm übernehmen: die Text-Konsole hält an -> 0, -1 = gehört schon
 *                    einem anderen (lebenden) Task                        (schreiben)
 *   op 3  release()  zurückgeben: die Konsole zeigt wieder ihren Text     (schreiben)
 *   op 4  clip(x, y, b, h)   alles Weitere nur in diesem Rechteck          (schreiben)
 *   op 5  fill(x, y, b, h, farbe)                                         (schreiben)
 *   op 6  text(x, y, adr, len, vg, hg) -> Breite                          (schreiben)
 *   op 7  show(x, y, b, h)   Rechteck des Rückpuffers auf den Bildschirm -> 0, -1 = nicht übernommen
 *   gfx.draw [Bildschirm, Leinwand, x, y, sx, sy, b, h]: Ausschnitt (sx, sy, b, h) der Leinwand an
 *            (x, y) in den Rückpuffer — mit ihrer durchsichtigen Farbe     (Bildschirm schreiben,
 *            Leinwand lesen). Eine widerrufene Leinwand wird einfach nicht gezeigt (kein Abbruch:
 *            der Fenster-Dienst zeigt fremde Leinwände, die jederzeit widerrufen werden können)
 *   notify(bildschirm, tx, marke): nach dem Laden einer Sicherung kommt "neu zeichnen" — Rückpuffer
 *            und Leinwände sind leer (Pixel werden nicht gesichert).
 *
 * Endet der Task, der den Bildschirm übernommen hat, zeigt die Konsole wieder ihren Text.
 */

#define GFX_MAX_SIDE   2048             // so breit/hoch höchstens
#define GFX_MAX_PIXELS (1u << 21)       // und höchstens so viele Pixel (8 MiB) pro Leinwand
#define GFX_NONE_KEY   0xFFFFFFFFu

void         gfx_init(void);            // nach console_init: gibt es einen Bildschirm?
struct kobj *kobj_screen(void);         // NULL: kein Bildschirm (dann gibt es auch keinen Desktop)
struct kobj *gfx_screen_object(void);   // das Objekt, auch ohne Bildschirm (Sicherung)

cap_handle   gfx_new(struct vm_task *t, uint64_t w, uint64_t h, const char **err);  // gfx.new
const char  *gfx_draw(struct vm_task *t, cap_handle screen, cap_handle canvas, const uint64_t *a);  // gfx.draw
const char  *canvas_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                         uint64_t *out);
const char  *screen_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                         uint64_t *out);
struct bank_charge *canvas_charge(struct kobj *o);
void         gfx_task_ended(int id);    // task.c: endet der Besitzer des Bildschirms, ist die Konsole wieder dran

struct gfx_stats {
    uint64_t canvases, alive, fills, texts, blits, draws, shows, pixels_shown, takes;
    int      owner;                     // wem der Bildschirm gerade gehört (0: der Konsole)
    uint32_t width, height;
};
const struct gfx_stats *gfx_stats(void);

/* Etappe 15: sichern und laden. Leinwände ohne Pixel (sie kommen leer zurück); der Besitzer des
   Bildschirms bleibt, und der Bildschirm meldet danach "neu zeichnen". */
struct ckpt_w;
struct ckpt_r;
void         canvas_ckpt_info(const struct kobj *o, uint32_t *w, uint32_t *h, uint32_t *key);
struct kobj *canvas_ckpt_make(uint32_t w, uint32_t h, uint32_t key);
void         gfx_ckpt_save(struct ckpt_w *w);
void         gfx_ckpt_load(struct ckpt_r *r);
void         gfx_ckpt_end(bool ok);
