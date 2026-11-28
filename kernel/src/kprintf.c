#include <stdbool.h>
#include <stdint.h>
#include "kprintf.h"
#include "console.h"
#include "cpu.h"
#include "serial.h"

/*
 * Ein einziger Formatierer (format()), der jedes erzeugte Zeichen an eine
 * Ausgabefunktion weiterreicht. kprintf schickt die Zeichen an Serial +
 * Bildschirm, ksnprintf schreibt sie in einen Puffer.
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

/* --- kprintf: Serial + Bildschirm ------------------------------------------ */

static void emit_console(char c, void *ctx) {
    (void)ctx;
    serial_putc(c);
    console_putc(c);
}

int kvprintf(const char *fmt, va_list ap) {
    // Interrupts aus: sonst könnte eine Ausgabe aus einem Handler mitten in
    // diese hineinplatzen (z. B. in eine halbe Farb-Escape-Sequenz).
    uint64_t f = irq_save();
    int n = format(emit_console, NULL, fmt, ap);
    irq_restore(f);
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

void kwrite(const char *s, size_t n) {
    // In Stücken: zwischendurch dürfen Interrupts kommen (lange Ausgaben dauern seriell ~87 µs pro Byte)
    for (size_t done = 0; done < n; ) {
        size_t chunk = n - done < 64 ? n - done : 64;
        uint64_t f = irq_save();
        for (size_t i = 0; i < chunk; i++) {
            emit_console(s[done + i], NULL);
        }
        irq_restore(f);
        done += chunk;
    }
}
