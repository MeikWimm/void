#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limine.h>

/*
 * Alles, was wir vom Bootloader wissen. Die Limine-Requests selbst liegen in
 * boot.c; der Rest des Kernels fragt nur über diese Funktionen nach.
 * Rückgabe NULL bzw. 0 heißt: Limine hat nicht geantwortet.
 */

void boot_check(void);  // panic, wenn das Boot-Protokoll nicht passt

struct limine_framebuffer     *boot_framebuffer(void);
struct limine_memmap_response *boot_memmap(void);
uint64_t                       boot_hhdm_offset(void);
const char                    *boot_firmware_name(void);
const char                    *boot_loader_name(void);
const char                    *boot_loader_version(void);
uint64_t                       boot_kernel_phys_base(void);
uint64_t                       boot_kernel_virt_base(void);
const char                    *boot_cmdline(void);   // aus limine.conf, "" wenn keine

/* Wert von "key=wert" aus der Kommandozeile nach `out` kopieren; false, wenn nicht vorhanden. */
bool boot_cmdline_get(const char *key, char *out, size_t size);
