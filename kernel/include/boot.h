#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limine.h>

/*
 * Alles, was wir vom Bootloader wissen.
 *
 * Limines Antworten liegen in "bootloader-reclaimable" Speicher, den die
 * Speicherverwaltung (Etappe 3) zurückholt und neu vergibt. Deshalb kopiert
 * boot_init() alles Nötige einmal in kernel-eigene Variablen; danach liest
 * niemand mehr die Original-Antworten.
 */

void boot_init(void);   // prüfen + kopieren; panic, wenn das Boot-Protokoll nicht passt

/* Ein Eintrag der Speicherkarte. type = LIMINE_MEMMAP_* */
struct mem_region {
    uint64_t base;
    uint64_t length;
    uint64_t type;
};

size_t                   boot_memmap_count(void);
const struct mem_region *boot_memmap_entry(size_t i);

struct limine_framebuffer *boot_framebuffer(void);   // NULL = keiner (Kopie, edid/modes ungültig)
uint64_t                   boot_hhdm_offset(void);
const char                *boot_firmware_name(void);
const char                *boot_loader_name(void);
const char                *boot_loader_version(void);
uint64_t                   boot_kernel_phys_base(void);
uint64_t                   boot_kernel_virt_base(void);
const char                *boot_cmdline(void);       // aus limine.conf, "" wenn keine
uint64_t                   boot_rsdp(void);          // ACPI-RSDP, virtuelle Adresse (0 = keiner)

/* Von Limine mitgeladene Dateien (module_path in limine.conf), z. B. programs.tar */
#define BOOT_MAX_MODULES 8
struct boot_module {
    const uint8_t *data;    // über die HHDM, nur lesbar
    uint64_t       size;
    char           path[64];
};
size_t                    boot_module_count(void);
const struct boot_module *boot_module(size_t i);

/* Wert von "key=wert" aus der Kommandozeile nach `out` kopieren; false, wenn nicht vorhanden. */
bool boot_cmdline_get(const char *key, char *out, size_t size);
