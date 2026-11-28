#include <stddef.h>
#include <stdint.h>
#include <limine.h>
#include "io.h"
#include "serial.h"

/*
 * Limine-Requests
 *
 * Wir "fragen" den Bootloader nach Dingen, indem wir structs mit magischen
 * IDs in die Sektion .limine_requests legen. Limine sucht sie vor dem Start
 * im ELF, füllt das Feld `response` aus und springt dann zu kmain().
 */

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start[4] = LIMINE_REQUESTS_START_MARKER;

// Welche Version des Boot-Protokolls wir erwarten.
__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[3] = LIMINE_BASE_REVISION(5);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0,
};

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end[2] = LIMINE_REQUESTS_END_MARKER;

/* Bildschirm mit einem vertikalen Farbverlauf füllen — Beweis, dass der Framebuffer funktioniert. */
static void paint_background(struct limine_framebuffer *fb) {
    volatile uint32_t *px = fb->address;
    size_t stride = fb->pitch / 4;  // pitch ist in Bytes, ein Pixel = 4 Bytes (32 bpp)

    for (uint64_t y = 0; y < fb->height; y++) {
        uint32_t shade = (uint32_t)(y * 48 / fb->height);   // 0..47
        uint32_t color = (shade << 16) | (shade / 2 << 8) | (16 + shade);
        for (uint64_t x = 0; x < fb->width; x++) {
            px[y * stride + x] = color;
        }
    }
}

void kmain(void) {
    serial_init();
    serial_puts("\nvoid booting...\n");

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        serial_puts("panic: Limine unterstuetzt die angeforderte Base Revision nicht\n");
        halt_forever();
    }
    serial_puts("  limine protocol: base revision 5 ok\n");

    struct limine_framebuffer_response *fbr = framebuffer_request.response;
    if (fbr == NULL || fbr->framebuffer_count < 1) {
        serial_puts("panic: kein Framebuffer\n");
        halt_forever();
    }
    struct limine_framebuffer *fb = fbr->framebuffers[0];
    if (fb->bpp != 32) {
        serial_puts("panic: Framebuffer ist nicht 32 bpp\n");
        halt_forever();
    }
    paint_background(fb);
    serial_puts("  framebuffer: ok\n");

    serial_puts("void: nothing to do yet. halting.\n");
    halt_forever();
}
