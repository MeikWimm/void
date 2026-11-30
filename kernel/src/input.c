#include "input.h"
#include "event.h"
#include "keyboard.h"
#include "serial.h"
#include "ckpt.h"
#include "task.h"
#include "term.h"
#include "trace.h"

/*
 * Alle Eingaben (Tastatur-Puffer aus dem Interrupt, Terminal über die serielle
 * Schnittstelle) landen hier in einem Ring, als ganze Unicode-Zeichen.
 *
 * Etappe 12: input_poll() holt regelmäßig alles ab — auch wenn gerade niemand
 * liest. Nur so sieht der Kernel Strg+C, während ein Programm in einer
 * Endlosschleife hängt. Hört jemand auf die Unterbrechung (notify), wird
 * Strg+C (Zeichen 3) zur Nachricht an ihn und kommt nicht in den Ring.
 */

#define RING 128
static int32_t ring[RING];
static uint32_t head, tail;     // frei laufend; head - tail = belegt
static uint64_t dropped;

static uint32_t cp;             // UTF-8-Dekoder für das Terminal
static int      left;

/* Etappe 20b: die Tastatur als Objekt */
static struct kobj kbd_obj = { .type = KOBJ_KEYBOARD, .refs = 1, .name = "Tastatur" };
#define KQ 64
static int32_t kq[KQ];
static uint32_t khead, ktail;
static int owner;               // wer sie übernommen hat (0: niemand — Tasten gehen an die Konsole)

static bool kbd_ready(void) {
    input_poll();
    return khead != ktail;
}

struct ev_source kbd_source = { .type = KOBJ_KEYBOARD, .what = "Tastatur: Taste", .ready = kbd_ready };

static void put(int32_t c) {
    if (term_main() != NULL) {
        term_push(term_main(), c);      // die Shell lebt in einem Terminal (dort auch Strg+C)
        return;
    }
    if (c == 3 && event_interrupt()) {
        return;                 // Strg+C ging als Nachricht an den, der zuhört
    }
    if (head - tail >= RING) {
        dropped++;              // niemand liest, und es wurde viel getippt
        return;
    }
    ring[head++ % RING] = c;
}

static void serial_byte(int b) {
    if (b == '\r') {
        b = '\n';               // Enter im Terminal
    } else if (b == 0x7F) {
        b = '\b';               // Rücktaste im Terminal
    }
    if (b < 0x80) {
        left = 0;
        put(b);
    } else if ((b & 0xC0) == 0x80) {
        if (left > 0) {
            cp = (cp << 6) | (b & 0x3F);
            if (--left == 0) {
                put((int32_t)cp);
            }
        }
    } else if ((b & 0xE0) == 0xC0) {
        cp = b & 0x1F; left = 1;
    } else if ((b & 0xF0) == 0xE0) {
        cp = b & 0x0F; left = 2;
    } else if ((b & 0xF8) == 0xF0) {
        cp = b & 0x07; left = 3;
    }
}

void input_poll(void) {
    for (int32_t c; (c = keyboard_getc()) >= 0;) {
        if (owner != 0) {
            if (khead - ktail < KQ) {   // übernommen: an den Fenster-Dienst (voll: verloren, wie getippt ohne Leser)
                kq[khead++ % KQ] = c;
            }
            continue;
        }
        put(c);
    }
    for (int b; (b = serial_poll()) >= 0;) {
        serial_byte(b);
    }
}

bool input_available(void) {
    input_poll();
    return head != tail;
}

int32_t input_getc(void) {
    if (!input_available()) {
        return -1;
    }
    return ring[tail++ % RING];
}

/* ===== Etappe 20b: die Tastatur als Objekt =================================== */

struct kobj *kobj_keyboard(void) {
    return &kbd_obj;
}

int kbd_owner(void) {
    return owner;
}

void kbd_task_ended(int id) {
    if (id != 0 && owner == id) {
        owner = 0;
        khead = ktail = 0;
        TRACE(TC_DEV, "Tastatur: Task %lu ist zu Ende — Tasten gehen wieder an die Konsole", (uint64_t)id);
    }
}

const char *kbd_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n, uint64_t *out) {
    (void)e;
    (void)a;
    int id = t->owner ? ((struct task *)t->owner)->id : 0;
    if (op == 0 && n == 0) {                    // take()
        if (id == 0 || (owner != 0 && owner != id && task_live(owner))) {
            *out = (uint64_t)-1;
            return NULL;
        }
        owner = id;
        khead = ktail = 0;
        TRACE(TC_DEV, "Tastatur: Task %lu übernimmt", (uint64_t)id);
        *out = 0;
        return NULL;
    }
    if (op == 1 && n == 0) {                    // recv()
        input_poll();
        *out = owner == id && khead != ktail ? (uint64_t)(int64_t)kq[ktail++ % KQ] : (uint64_t)-1;
        return NULL;
    }
    if (op == 2 && n == 0) {                    // release()
        *out = (uint64_t)-1;
        if (owner != 0 && owner == id) {
            kbd_task_ended(id);
            *out = 0;
        }
        return NULL;
    }
    return "Tastatur kennt diese Operation nicht";
}

void kbd_ckpt_save(struct ckpt_w *w) {
    ckpt_w32(w, (uint32_t)owner);
}

static int pending_owner;

void kbd_ckpt_load(struct ckpt_r *r) {
    pending_owner = (int)ckpt_r32(r);
    if (pending_owner < 0) {
        ckpt_fail(r, "Besitzer der Tastatur unsinnig");
    }
}

void kbd_ckpt_end(bool ok) {
    if (ok && task_live(pending_owner)) {
        owner = pending_owner;
        khead = ktail = 0;
    }
    pending_owner = 0;
}
