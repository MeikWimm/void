#include "keyboard.h"
#include "apic.h"
#include "cpu.h"
#include "idt.h"
#include "io.h"
#include "trace.h"

#define PS2_DATA   0x60
#define PS2_STATUS 0x64     // lesen: Status
#define PS2_CMD    0x64     // schreiben: Befehl an den Controller

/* ===== Layout: Scancode-Satz 1 -> Zeichen (deutsch) ========================
 *
 * Der Controller übersetzt das, was die Tastatur schickt, in "Satz 1" (die
 * Codes des IBM PC/XT). Index = Scancode, Wert = Unicode-Zeichen; 0 = keine
 * druckbare Taste. Drei Ebenen: normal, mit Shift, mit AltGr.
 */
static const uint16_t map_normal[0x59] = {
    [0x01] = 0x1B, [0x02] = '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xDF /* ß */, 0xB4 /* ´ */, '\b',
    [0x0F] = '\t', 'q', 'w', 'e', 'r', 't', 'z', 'u', 'i', 'o', 'p', 0xFC /* ü */, '+', '\n',
    [0x1E] = 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', 0xF6 /* ö */, 0xE4 /* ä */, '^',
    [0x2B] = '#', 'y', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '-',
    [0x37] = '*', [0x39] = ' ', [0x56] = '<',
};
static const uint16_t map_shift[0x59] = {
    [0x01] = 0x1B, [0x02] = '!', '"', 0xA7 /* § */, '$', '%', '&', '/', '(', ')', '=', '?', '`', '\b',
    [0x0F] = '\t', 'Q', 'W', 'E', 'R', 'T', 'Z', 'U', 'I', 'O', 'P', 0xDC /* Ü */, '*', '\n',
    [0x1E] = 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xD6 /* Ö */, 0xC4 /* Ä */, 0xB0 /* ° */,
    [0x2B] = '\'', 'Y', 'X', 'C', 'V', 'B', 'N', 'M', ';', ':', '_',
    [0x37] = '*', [0x39] = ' ', [0x56] = '>',
};
static const uint16_t map_altgr[0x59] = {
    [0x03] = 0xB2 /* ² */, [0x04] = 0xB3 /* ³ */, [0x08] = '{', [0x09] = '[', [0x0A] = ']', [0x0B] = '}',
    [0x0C] = '\\', [0x10] = '@', [0x12] = 0x20AC /* € */, [0x1B] = '~', [0x32] = 0xB5 /* µ */, [0x56] = '|',
};

#define SC_LSHIFT 0x2A
#define SC_RSHIFT 0x36
#define SC_CTRL   0x1D
#define SC_ALT    0x38      // mit 0xE0 davor: AltGr
#define SC_CAPS   0x3A

static bool shift_l, shift_r, ctrl, altgr, caps, caps_down, extended;

/* ===== Ringpuffer: Handler schreibt, Hauptprogramm liest ==================== */

#define BUF 64
static volatile int32_t  chars[BUF];
static volatile uint32_t chars_head, chars_tail;
static volatile int32_t  codes[BUF];
static volatile uint32_t codes_head, codes_tail;
static volatile uint64_t irqs;
static bool    ready;
static uint8_t config;

static void push(volatile int32_t *buf, volatile uint32_t *head, volatile uint32_t *tail, int32_t v) {
    if (*head - *tail < BUF) {      // voll: neue Zeichen verwerfen
        buf[*head % BUF] = v;
        (*head)++;
    }
}

static int32_t pop(volatile int32_t *buf, volatile uint32_t *head, volatile uint32_t *tail) {
    uint64_t f = irq_save();        // Handler darf nicht gleichzeitig schreiben
    int32_t v = -1;
    if (*tail != *head) {
        v = buf[*tail % BUF];
        (*tail)++;
    }
    irq_restore(f);
    return v;
}

static void handle_scancode(uint8_t sc) {
    push(codes, &codes_head, &codes_tail, sc);
    if (sc == 0xE0) {
        extended = true;            // nächster Code gehört zu einer "erweiterten" Taste
        return;
    }
    bool release = sc & 0x80;       // Loslassen = Drücken-Code + 0x80
    uint8_t key = sc & 0x7F;
    bool ext = extended;
    extended = false;

    switch (key) {
    case SC_LSHIFT: if (!ext) shift_l = !release; return;    // E0 2A = "falsches" Shift der grauen Tasten
    case SC_RSHIFT: shift_r = !release; return;
    case SC_CTRL:   ctrl = !release; return;
    case SC_ALT:    if (ext) altgr = !release; return;     // linkes Alt ignorieren wir
    case SC_CAPS:   // nur beim Wechsel losgelassen -> gedrückt umschalten (gehaltene Taste wiederholt sich)
        if (!release && !caps_down) caps = !caps;
        caps_down = !release;
        return;
    }
    if (release) {
        return;
    }
    if (ext) {
        int32_t k = key == 0x48 ? KEY_UP : key == 0x50 ? KEY_DOWN : key == 0x4B ? KEY_LEFT
                  : key == 0x4D ? KEY_RIGHT : key == 0x1C ? '\n' : key == 0x35 ? '/' : 0;
        if (k) {
            push(chars, &chars_head, &chars_tail, k);
        }
        return;
    }
    if (key >= sizeof map_normal / sizeof map_normal[0]) {
        return;
    }
    uint32_t c;
    if (altgr) {
        c = map_altgr[key];
    } else {
        bool upper = shift_l || shift_r;
        uint32_t base = map_normal[key];
        // Caps Lock wirkt nur auf Buchstaben (auch Umlaute), nicht auf Ziffern und Zeichen
        bool letter = (base >= 'a' && base <= 'z') || base == 0xE4 || base == 0xF6 || base == 0xFC;
        if (caps && letter) {
            upper = !upper;
        }
        c = upper ? map_shift[key] : base;
    }
    if (ctrl && c >= 'a' && c <= 'z') {
        c = c - 'a' + 1;            // Strg+A = 1 ... (Steuerzeichen, wie im Terminal)
    }
    if (c != 0) {
        push(chars, &chars_head, &chars_tail, (int32_t)c);
    }
}

static void keyboard_irq(struct interrupt_frame *f) {
    (void)f;
    irqs++;
    // Alles abholen, was der Controller hat (Bit 0 im Status: Daten da; Bit 5: von der Maus)
    while (inb(PS2_STATUS) & 1) {
        uint8_t st = inb(PS2_STATUS);
        uint8_t sc = inb(PS2_DATA);
        if (!(st & 0x20)) {
            handle_scancode(sc);
        }
    }
}

static void ctrl_wait_write(void) {
    for (int i = 0; i < 100000 && (inb(PS2_STATUS) & 2); i++) {     // Bit 1: Eingabepuffer voll
        __asm__ volatile ("pause");
    }
}

static bool ctrl_wait_read(void) {
    for (int i = 0; i < 100000; i++) {
        if (inb(PS2_STATUS) & 1) {
            return true;
        }
        __asm__ volatile ("pause");
    }
    return false;
}

void keyboard_init(void) {
    if (inb(PS2_STATUS) == 0xFF) {
        // Kein Controller an dieser Adresse (z. B. reine USB-Rechner ohne Emulation)
        TRACE(TC_INT, "kein PS/2-Controller (Status 0xff) — keine Tastatur");
        return;
    }
    // Controller vorbereiten: beide Ports aus, Ausgabepuffer leeren
    ctrl_wait_write(); outb(PS2_CMD, 0xAD);     // Port 1 (Tastatur) aus
    ctrl_wait_write(); outb(PS2_CMD, 0xA7);     // Port 2 (Maus) aus
    for (int i = 0; i < 64 && (inb(PS2_STATUS) & 1); i++) {
        inb(PS2_DATA);      // liegengebliebene Bytes (z. B. vom Schritt-Modus) verwerfen
    }
    // Konfigurationsbyte: Bit 0 = IRQ für Port 1 an, Bit 1 = IRQ für Port 2 aus,
    // Bit 6 = Übersetzung in Scancode-Satz 1 an
    ctrl_wait_write(); outb(PS2_CMD, 0x20);
    if (!ctrl_wait_read()) {
        TRACE(TC_INT, "PS/2-Controller antwortet nicht — keine Tastatur");
        return;
    }
    config = inb(PS2_DATA);
    config = (config | 0x01 | 0x40) & ~0x02;
    ctrl_wait_write(); outb(PS2_CMD, 0x60);
    ctrl_wait_write(); outb(PS2_DATA, config);

    // ERST die Leitung routen und freischalten, DANN den Port einschalten: Ein Byte,
    // das genau beim Einschalten ankommt, löst sonst eine Flanke aus, während die
    // Leitung noch maskiert ist. Echte I/O APICs vergessen solche Flanken — und weil
    // IRQ 1 dann "oben" bleibt, käme nie wieder ein Interrupt.
    idt_set_handler(VEC_KEYBOARD, keyboard_irq);
    if (!ioapic_route_isa(1, VEC_KEYBOARD)) {
        TRACE(TC_INT, "IRQ 1 nicht routbar — keine Tastatur");
        return;
    }
    ready = true;
    ctrl_wait_write(); outb(PS2_CMD, 0xAE);     // Port 1 wieder an
    // Sicherheitshalber: was schon im Puffer liegt, selbst abholen (mit Interrupts aus)
    uint64_t f = irq_save();
    keyboard_irq(NULL);
    irqs--;     // war kein echter Interrupt
    irq_restore(f);
    TRACE(TC_INT, "PS/2-Tastatur bereit: Konfigurationsbyte %#lx, deutsches Layout", (uint64_t)config);
}

bool     keyboard_ready(void)        { return ready; }
uint8_t  keyboard_config(void)       { return config; }
uint64_t keyboard_irqs(void)         { return irqs; }
int32_t  keyboard_getc(void)         { return pop(chars, &chars_head, &chars_tail); }
int32_t  keyboard_get_scancode(void) { return pop(codes, &codes_head, &codes_tail); }
