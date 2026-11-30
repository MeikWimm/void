#include <stdbool.h>
#include <stdint.h>
#include "kprintf.h"
#include "console.h"
#include "term.h"
#include "cpu.h"
#include "serial.h"
#include "idt.h"

/*
 * Ein einziger Formatierer (format()), der jedes erzeugte Zeichen an eine
 * Ausgabefunktion weiterreicht. kprintf schreibt die Zeichen in den
 * Ausgabe-Ring (unten), ksnprintf in einen Puffer.
 */

typedef void (*emit_fn)(char c, void *ctx);

struct spec {
    bool left, zero, plus, alt;
    int  width;
    int  precision;     // -1 = nicht angegeben
};

static int emit_repeat(emit_fn emit, void *ctx, char c, int n) {
    for (int i = 0; i < n; i++) {
        emit(c, ctx);
    }
    return n > 0 ? n : 0;
}

static int emit_str(emit_fn emit, void *ctx, const char *s, const struct spec *sp) {
    if (s == NULL) {
        s = "(null)";
    }
    int len = 0;
    while (s[len] && (sp->precision < 0 || len < sp->precision)) {
        len++;
    }
    // Für die Breite zählen Zeichen, nicht Bytes: "ü" ist in UTF-8 zwei Bytes,
    // steht auf dem Bildschirm aber nur in einer Spalte. Folgebytes (10xxxxxx)
    // zählen deshalb nicht mit. (Anders als libc-printf — dort zählen Bytes.)
    int cols = 0;
    for (int i = 0; i < len; i++) {
        cols += ((unsigned char)s[i] & 0xC0) != 0x80;
    }
    int n = 0;
    if (!sp->left) {
        n += emit_repeat(emit, ctx, ' ', sp->width - cols);
    }
    for (int i = 0; i < len; i++) {
        emit(s[i], ctx);
    }
    n += len;
    if (sp->left) {
        n += emit_repeat(emit, ctx, ' ', sp->width - cols);
    }
    return n;
}

static int emit_num(emit_fn emit, void *ctx, uint64_t v, bool negative,
                    unsigned base, bool upper, const struct spec *sp) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[24];       // 2^64 hat höchstens 22 Oktalziffern
    int len = 0;
    do {
        tmp[len++] = digits[v % base];
        v /= base;
    } while (v != 0);

    const char *prefix = "";
    if (negative)              prefix = "-";
    else if (sp->plus)         prefix = "+";
    if (sp->alt && base == 16) prefix = upper ? "0X" : "0x";
    int plen = 0;
    while (prefix[plen]) {
        plen++;
    }

    int pad = sp->width - len - plen;
    int n = 0;
    if (!sp->left && !sp->zero) {
        n += emit_repeat(emit, ctx, ' ', pad);
    }
    for (int i = 0; i < plen; i++) {
        emit(prefix[i], ctx);
    }
    n += plen;
    if (!sp->left && sp->zero) {
        n += emit_repeat(emit, ctx, '0', pad);
    }
    for (int i = len - 1; i >= 0; i--) {
        emit(tmp[i], ctx);
    }
    n += len;
    if (sp->left) {
        n += emit_repeat(emit, ctx, ' ', pad);
    }
    return n;
}

static int format(emit_fn emit, void *ctx, const char *fmt, va_list ap) {
    int n = 0;

    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            emit(*fmt, ctx);
            n++;
            continue;
        }
        fmt++;

        struct spec sp = { .precision = -1 };

        // Flags
        for (;; fmt++) {
            if      (*fmt == '-') sp.left = true;
            else if (*fmt == '0') sp.zero = true;
            else if (*fmt == '+') sp.plus = true;
            else if (*fmt == '#') sp.alt  = true;
            else break;
        }
        // Breite
        if (*fmt == '*') {
            sp.width = va_arg(ap, int);
            if (sp.width < 0) {
                sp.left = true;
                sp.width = -sp.width;
            }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9') {
                sp.width = sp.width * 10 + (*fmt++ - '0');
            }
        }
        // Präzision
        if (*fmt == '.') {
            fmt++;
            sp.precision = 0;
            if (*fmt == '*') {
                sp.precision = va_arg(ap, int);
                fmt++;
            } else {
                while (*fmt >= '0' && *fmt <= '9') {
                    sp.precision = sp.precision * 10 + (*fmt++ - '0');
                }
            }
        }
        // Länge: 0 = int, 1 = long, 2 = long long, -1 = short, -2 = char, 3 = size_t
        int length = 0;
        if (*fmt == 'h') {
            length = -1;
            if (*++fmt == 'h') { length = -2; fmt++; }
        } else if (*fmt == 'l') {
            length = 1;
            if (*++fmt == 'l') { length = 2; fmt++; }
        } else if (*fmt == 'z') {
            length = 3;
            fmt++;
        }

        switch (*fmt) {
        case 'd':
        case 'i': {
            int64_t v;
            switch (length) {
            case 1:  v = va_arg(ap, long); break;
            case 2:  v = va_arg(ap, long long); break;
            case 3:  v = (int64_t)va_arg(ap, size_t); break;
            case -1: v = (short)va_arg(ap, int); break;
            case -2: v = (signed char)va_arg(ap, int); break;
            default: v = va_arg(ap, int); break;
            }
            // -v würde bei INT64_MIN überlaufen, deshalb über uint64_t
            uint64_t mag = v < 0 ? -(uint64_t)v : (uint64_t)v;
            n += emit_num(emit, ctx, mag, v < 0, 10, false, &sp);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            uint64_t v;
            switch (length) {
            case 1:  v = va_arg(ap, unsigned long); break;
            case 2:  v = va_arg(ap, unsigned long long); break;
            case 3:  v = va_arg(ap, size_t); break;
            case -1: v = (unsigned short)va_arg(ap, unsigned int); break;
            case -2: v = (unsigned char)va_arg(ap, unsigned int); break;
            default: v = va_arg(ap, unsigned int); break;
            }
            unsigned base = (*fmt == 'u') ? 10 : (*fmt == 'o') ? 8 : 16;
            n += emit_num(emit, ctx, v, false, base, *fmt == 'X', &sp);
            break;
        }
        case 'p': {
            // Zeiger immer als 0x + 16 Hexziffern: Kerneladressen sind dann gut vergleichbar
            struct spec p = { .alt = true, .zero = true, .width = 18, .precision = -1 };
            n += emit_num(emit, ctx, (uintptr_t)va_arg(ap, void *), false, 16, false, &p);
            break;
        }
        case 'c': {
            char s[2] = { (char)va_arg(ap, int), 0 };
            n += emit_str(emit, ctx, s, &sp);
            break;
        }
        case 's':
            n += emit_str(emit, ctx, va_arg(ap, const char *), &sp);
            break;
        case '%':
            emit('%', ctx);
            n++;
            break;
        case '\0':
            return n;   // "%" am Stringende
        default:
            // Unbekannt: unverändert ausgeben, damit der Fehler sichtbar ist
            emit('%', ctx);
            emit(*fmt, ctx);
            n += 2;
            break;
        }
    }
    return n;
}

/* --- kprintf: über einen Ring auf Serial + Bildschirm ------------------------ */

/*
 * Ausgeben ist langsam: die serielle Schnittstelle schafft ~11.500 Zeichen pro
 * Sekunde (87 µs pro Zeichen), und Zeichnen + Scrollen kostet auch. Früher lief
 * das alles mit gesperrten Interrupts — eine lange Zeile hielt den Timer über
 * 10 ms auf, und Ticks gingen verloren.
 *
 * Jetzt in zwei Schritten:
 *   1. Formatieren in einen Ring im RAM. Das geht in Mikrosekunden, nur dafür
 *      sind die Interrupts kurz aus — so kann ein Interrupt-Handler nie mitten
 *      in eine Zeile (oder eine Farb-Escape-Sequenz) hineinschreiben.
 *   2. Den Ring leeren ("drain"): Serial + Bildschirm, mit eingeschalteten
 *      Interrupts. Das tut genau einer zur Zeit (draining). Kommt währenddessen
 *      ein Interrupt-Handler mit eigener Ausgabe, reiht er sie nur ein — wer
 *      gerade leert, nimmt sie mit. Handler selbst leeren nie: in ihnen sind
 *      die Interrupts aus, und genau das soll nicht lange dauern.
 *
 * In der Panic (kprintf_panic_mode) geht alles wieder direkt hinaus — dort
 * soll jede Zeile sofort erscheinen, auch wenn der Fehler beim Leeren passierte.
 */

#define RING_SIZE (64 * 1024)           // Zweierpotenz: Index = Zähler % RING_SIZE
static char ring[RING_SIZE];
static volatile uint32_t ring_head, ring_tail;   // laufen frei über; head - tail = belegt
static volatile bool draining;
static volatile bool direct;            // Panic: am Ring vorbei
static uint8_t serial_only[RING_SIZE / 8];  // Etappe 20b: dieses Zeichen nur seriell (Spiegel des Haupt-Terminals)
static volatile bool put_serial_only;       // ring_put: das nächste Zeichen so markieren
static struct kprintf_stats st;

static void emit_direct(char c) {
    serial_putc(c);
    console_putc(c);
}

/* Nur mit gesperrten Interrupts aufrufen. */
static void ring_put(char c, void *ctx) {
    (void)ctx;
    if (direct) {
        emit_direct(c);
        return;
    }
    if (ring_head - ring_tail >= RING_SIZE) {
        st.dropped++;               // voll (nur denkbar, wenn Handler sehr viel ausgeben): verwerfen
        return;
    }
    uint32_t at = ring_head % RING_SIZE;
    ring[at] = c;
    if (put_serial_only) {
        serial_only[at / 8] |= (uint8_t)(1u << (at % 8));
    } else {
        serial_only[at / 8] &= (uint8_t)~(1u << (at % 8));
    }
    ring_head++;
    uint32_t used = ring_head - ring_tail;
    if (used > st.max_used) {
        st.max_used = used;
    }
    st.bytes++;
}

void kprintf_flush(void) {
    if (direct) {
        console_flush();
        return;
    }
    if (in_interrupt()) {
        return;                     // Handler: nur einreihen (siehe oben)
    }
    uint64_t f = irq_save();
    if (draining) {                 // leert schon jemand (wir haben ihn unterbrochen): der nimmt es mit
        irq_restore(f);
        return;
    }
    draining = true;
    irq_restore(f);
    st.drains++;

    for (;;) {
        // Zeichen erst ausgeben, DANN aus dem Ring nehmen: kommt mittendrin eine Panic,
        // gibt sie den Rest des Rings selbst aus — höchstens ein Zeichen doppelt, keins verloren.
        // (Nur der Leerende verändert ring_tail; ring_put liest es nur.)
        while (ring_tail != ring_head) {
            uint32_t at = ring_tail % RING_SIZE;
            char c = ring[at];
            serial_putc(c);         // Interrupts sind hier AN
            if (!(serial_only[at / 8] & (1u << (at % 8)))) {
                console_putc(c);
                term_log_putc(c);   // Etappe 20b: Kernel-Meldungen auch ins Protokoll-Fenster
            }
            ring_tail++;
        }
        console_flush();            // Bildschirm nachziehen — dabei kann neue Ausgabe kommen
        f = irq_save();
        if (ring_tail == ring_head) {
            draining = false;
            irq_restore(f);
            return;
        }
        irq_restore(f);
    }
}

void kprintf_panic_mode(void) {
    if (direct) {
        return;
    }
    direct = true;
    // Was noch im Ring steht, ist älter als die Panic-Meldung: zuerst ausgeben.
    while (ring_tail != ring_head) {
        emit_direct(ring[ring_tail % RING_SIZE]);
        ring_tail++;
    }
}

const struct kprintf_stats *kprintf_stats(void) {
    st.ring_size = RING_SIZE;
    return &st;
}

int kvprintf(const char *fmt, va_list ap) {
    // Formatieren mit gesperrten Interrupts: dauert nur Mikrosekunden (kein I/O),
    // und eine Ausgabe aus einem Handler kann so nicht mitten in diese hineinplatzen.
    // Grenze: ein einzelnes kprintf, das größer ist als der freie Platz im Ring, verliert
    // seinen Rest (zählt in dropped) — beim Formatieren kann nicht geleert werden.
    uint64_t f = irq_save();
    int n = format(ring_put, NULL, fmt, ap);
    irq_restore(f);
    kprintf_flush();
    return n;
}

int kprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = kvprintf(fmt, ap);
    va_end(ap);
    return n;
}

/* --- ksnprintf: in einen Puffer -------------------------------------------- */

struct buf {
    char  *p;
    size_t size, pos;
};

static void emit_buf(char c, void *ctx) {
    struct buf *b = ctx;
    if (b->pos + 1 < b->size) {
        b->p[b->pos] = c;
    }
    b->pos++;
}

int kvsnprintf(char *out, size_t size, const char *fmt, va_list ap) {
    struct buf b = { .p = out, .size = size };
    int n = format(emit_buf, &b, fmt, ap);
    if (size > 0) {
        out[b.pos < size ? b.pos : size - 1] = '\0';
    }
    return n;   // wie snprintf: Länge, die es *ohne* Abschneiden geworden wäre
}

int ksnprintf(char *out, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(out, size, fmt, ap);
    va_end(ap);
    return n;
}

/* Etappe 20b: nur über die serielle Schnittstelle (was im Haupt-Terminal steht, für make run/make test) */
void kwrite_serial(const char *s, size_t n) {
    if (direct) {
        for (size_t i = 0; i < n; i++) {
            serial_putc(s[i]);
        }
        return;
    }
    for (size_t done = 0; done < n; ) {
        uint64_t f = irq_save();
        size_t room = RING_SIZE - (ring_head - ring_tail);
        size_t chunk = n - done < 256 ? n - done : 256;
        if (chunk > room) {
            chunk = room;
        }
        put_serial_only = true;
        for (size_t i = 0; i < chunk; i++) {
            ring_put(s[done + i], NULL);
        }
        put_serial_only = false;
        irq_restore(f);
        done += chunk;
        if (chunk == 0 && (in_interrupt() || draining)) {
            f = irq_save();
            st.dropped += n - done;     // wie kwrite: niemand kann gerade leeren — der Rest geht verloren
            irq_restore(f);
            return;
        }
        kprintf_flush();            // wie kwrite: gleich hinaus (ein Programm, das danach nur rechnet, hält sonst alles auf)
    }
}

void kwrite(const char *s, size_t n) {
    // In Stücken in den Ring; ist er voll, erst leeren (außerhalb von Handlern geht das immer)
    for (size_t done = 0; done < n; ) {
        uint64_t f = irq_save();
        size_t room = RING_SIZE - (ring_head - ring_tail);
        size_t chunk = n - done < 256 ? n - done : 256;
        if (chunk > room && !direct) {
            chunk = room;
        }
        for (size_t i = 0; i < chunk; i++) {
            ring_put(s[done + i], NULL);
        }
        irq_restore(f);
        done += chunk;
        if (chunk == 0) {
            if (in_interrupt() || draining) {
                f = irq_save();
                st.dropped += n - done;     // niemand kann gerade leeren: der Rest geht verloren
                irq_restore(f);
                return;
            }
        }
        kprintf_flush();
    }
}
