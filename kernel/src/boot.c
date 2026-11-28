#include <stddef.h>
#include "boot.h"
#include "kstring.h"
#include "mm.h"
#include "panic.h"
#include "trace.h"

/*
 * Limine-Requests
 *
 * Wir "fragen" den Bootloader nach Dingen, indem wir structs mit magischen
 * IDs in die Sektion .limine_requests legen (siehe linker.ld). Limine sucht
 * sie vor dem Start im ELF, trägt einen Zeiger auf die Antwort in `response`
 * ein und springt erst dann zu kmain(). `volatile`, weil der Compiler sonst
 * annehmen würde, dass `response` immer NULL bleibt — er sieht ja nirgends
 * eine Zuweisung.
 */

#define REQUEST __attribute__((used, section(".limine_requests"))) static volatile

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t requests_start[4] = LIMINE_REQUESTS_START_MARKER;

// Welche Version des Boot-Protokolls wir erwarten (Limine setzt [2] auf 0, wenn unterstützt).
REQUEST uint64_t base_revision[3] = LIMINE_BASE_REVISION(5);

REQUEST struct limine_framebuffer_request framebuffer_req = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_memmap_request memmap_req = {
    .id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_hhdm_request hhdm_req = {
    .id = LIMINE_HHDM_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_firmware_type_request firmware_req = {
    .id = LIMINE_FIRMWARE_TYPE_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_bootloader_info_request loader_req = {
    .id = LIMINE_BOOTLOADER_INFO_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_executable_address_request kaddr_req = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_module_request module_req = {
    .id = LIMINE_MODULE_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_rsdp_request rsdp_req = {
    .id = LIMINE_RSDP_REQUEST_ID, .revision = 0,
};
REQUEST struct limine_executable_cmdline_request cmdline_req = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID, .revision = 0,
};
// 4-stufiges Paging erzwingen: unsere Seitentabellen (vmm.c) kennen nur 4 Stufen.
// Ohne diesen Request dürfte Limine auf neuen CPUs 5-stufiges Paging einschalten.
REQUEST struct limine_paging_mode_request paging_req = {
    .id = LIMINE_PAGING_MODE_REQUEST_ID, .revision = 1,   // Revision 1: max/min_mode werden beachtet
    .mode = LIMINE_PAGING_MODE_X86_64_4LVL,
    .max_mode = LIMINE_PAGING_MODE_X86_64_4LVL,
    .min_mode = LIMINE_PAGING_MODE_X86_64_4LVL,
};

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t requests_end[2] = LIMINE_REQUESTS_END_MARKER;

/* --- Kopien ---------------------------------------------------------------- */

#define MAX_REGIONS 256

static struct mem_region regions[MAX_REGIONS];
static size_t            nregions;
static struct limine_framebuffer fb_copy;
static bool              have_fb;
uint64_t                 hhdm_offset;     // global (mm.h): phys_to_virt() braucht ihn überall
static uint64_t          firmware_type = ~0ULL;
static char              loader_name[32] = "?";
static char              loader_version[32] = "?";
static uint64_t          kernel_phys, kernel_virt;
static char              cmdline[256];
static uint64_t          rsdp_addr;       // virtuell (HHDM), ab Base Revision 4 garantiert
static struct boot_module modules[BOOT_MAX_MODULES];
static size_t            nmodules;

static void copy_string(char *dst, size_t size, const char *src) {
    size_t i = 0;
    if (src != NULL) {
        for (; src[i] && i + 1 < size; i++) {
            dst[i] = src[i];
        }
    }
    dst[i] = '\0';
}

void boot_init(void) {
    if (!LIMINE_BASE_REVISION_SUPPORTED(base_revision)) {
        panic("Limine unterstützt Base Revision 5 nicht");
    }
    if (memmap_req.response == NULL || hhdm_req.response == NULL || kaddr_req.response == NULL) {
        panic("Limine hat Speicherkarte, HHDM oder Kernel-Adresse nicht geliefert");
    }
    if (paging_req.response == NULL || paging_req.response->mode != LIMINE_PAGING_MODE_X86_64_4LVL) {
        panic("4-stufiges Paging nicht aktiv");
    }

    hhdm_offset = hhdm_req.response->offset;
    kernel_phys = kaddr_req.response->physical_base;
    kernel_virt = kaddr_req.response->virtual_base;

    struct limine_memmap_response *mm = memmap_req.response;
    if (mm->entry_count > MAX_REGIONS) {
        panic("Speicherkarte hat %lu Einträge, Platz ist nur für %d", mm->entry_count, MAX_REGIONS);
    }
    for (uint64_t i = 0; i < mm->entry_count; i++) {
        regions[i].base   = mm->entries[i]->base;
        regions[i].length = mm->entries[i]->length;
        regions[i].type   = mm->entries[i]->type;
    }
    nregions = mm->entry_count;

    struct limine_framebuffer_response *fbr = framebuffer_req.response;
    if (fbr != NULL && fbr->framebuffer_count >= 1) {
        fb_copy = *fbr->framebuffers[0];
        fb_copy.edid = NULL;    // zeigen in Bootloader-Speicher — nicht mitkopiert
        fb_copy.modes = NULL;
        fb_copy.mode_count = 0;
        have_fb = true;
    }

    if (firmware_req.response != NULL) {
        firmware_type = firmware_req.response->firmware_type;
    }
    if (loader_req.response != NULL) {
        copy_string(loader_name, sizeof loader_name, loader_req.response->name);
        copy_string(loader_version, sizeof loader_version, loader_req.response->version);
    }
    if (cmdline_req.response != NULL) {
        copy_string(cmdline, sizeof cmdline, cmdline_req.response->cmdline);
    }
    if (rsdp_req.response != NULL) {
        rsdp_addr = (uint64_t)rsdp_req.response->address;
    }
    // Module (z. B. programs.tar): Inhalt liegt in "Kernel und Module"-Speicher (bleibt),
    // die Beschreibung (struct limine_file) aber in Bootloader-Speicher — also kopieren.
    if (module_req.response != NULL) {
        for (uint64_t i = 0; i < module_req.response->module_count && nmodules < BOOT_MAX_MODULES; i++) {
            struct limine_file *f = module_req.response->modules[i];
            modules[nmodules].data = f->address;
            modules[nmodules].size = f->size;
            copy_string(modules[nmodules].path, sizeof modules[nmodules].path, f->path);
            nmodules++;
            TRACE(TC_BOOT, "Modul %lu: %lu Byte bei %#lx", (uint64_t)i, f->size, (uint64_t)f->address);
        }
    }
    TRACE(TC_BOOT, "Limine-Antworten kopiert: %lu Speicherbereiche, HHDM %#lx", (uint64_t)nregions, hhdm_offset);
    TRACE(TC_BOOT, "Kernel geladen: virtuell %#lx = physisch %#lx", kernel_virt, kernel_phys);
}

/* --- Zugriff --------------------------------------------------------------- */

size_t boot_memmap_count(void) {
    return nregions;
}

const struct mem_region *boot_memmap_entry(size_t i) {
    return i < nregions ? &regions[i] : NULL;
}

struct limine_framebuffer *boot_framebuffer(void) {
    return have_fb ? &fb_copy : NULL;
}

uint64_t boot_hhdm_offset(void) {
    return hhdm_offset;
}

const char *boot_firmware_name(void) {
    switch (firmware_type) {
    case LIMINE_FIRMWARE_TYPE_X86BIOS: return "BIOS";
    case LIMINE_FIRMWARE_TYPE_EFI32:   return "UEFI (32 Bit)";
    case LIMINE_FIRMWARE_TYPE_EFI64:   return "UEFI (64 Bit)";
    default:                           return "unbekannt";
    }
}

const char *boot_loader_name(void) {
    return loader_name;
}

const char *boot_loader_version(void) {
    return loader_version;
}

uint64_t boot_kernel_phys_base(void) {
    return kernel_phys;
}

uint64_t boot_kernel_virt_base(void) {
    return kernel_virt;
}

size_t boot_module_count(void) {
    return nmodules;
}

const struct boot_module *boot_module(size_t i) {
    return i < nmodules ? &modules[i] : NULL;
}

uint64_t boot_rsdp(void) {
    return rsdp_addr;
}

const char *boot_cmdline(void) {
    return cmdline;
}

bool boot_cmdline_get(const char *key, char *out, size_t size) {
    if (size == 0) {
        return false;
    }
    const char *p = cmdline;
    size_t klen = strlen(key);
    while (*p) {
        while (*p == ' ') {
            p++;
        }
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t n = 0;
            while (p[n] && p[n] != ' ' && n + 1 < size) {
                out[n] = p[n];
                n++;
            }
            out[n] = '\0';
            return true;
        }
        while (*p && *p != ' ') {
            p++;
        }
    }
    return false;
}
