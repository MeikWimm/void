#include "input.h"
#include "keyboard.h"
#include "serial.h"

static int32_t pending = -1;    // ein vorausgelesenes Zeichen vom Terminal
static uint32_t cp;             // UTF-8-Dekoder für das Terminal
static int      left;

/* Bytes vom Terminal lesen, bis ein ganzes Zeichen da ist (oder keine Bytes mehr). */
static void pull_serial(void) {
    while (pending < 0) {
        int b = serial_poll();
        if (b < 0) {
            return;
        }
        if (b == '\r') {
            b = '\n';               // Enter im Terminal
        } else if (b == 0x7F) {
            b = '\b';               // Rücktaste im Terminal
        }
        if (b < 0x80) {
            left = 0;
            pending = b;
        } else if ((b & 0xC0) == 0x80) {
            if (left > 0) {
                cp = (cp << 6) | (b & 0x3F);
                if (--left == 0) {
                    pending = (int32_t)cp;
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
}

bool input_available(void) {
    if (pending >= 0) {
        return true;
    }
    int32_t c = keyboard_getc();
    if (c >= 0) {
        pending = c;
        return true;
    }
    pull_serial();
    return pending >= 0;
}

int32_t input_getc(void) {
    if (!input_available()) {
        return -1;
    }
    int32_t c = pending;
    pending = -1;
    return c;
}
