#include <stddef.h>
#include "boot.h"
#include "kstring.h"
#include "panic.h"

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
REQUEST struct limine_executable_cmdline_request cmdline_req = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID, .revision = 0,
};

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t requests_end[2] = LIMINE_REQUESTS_END_MARKER;

void boot_check(void) {
    if (!LIMINE_BASE_REVISION_SUPPORTED(base_revision)) {
        panic("Limine unterstützt Base Revision 5 nicht");
    }
    if (memmap_req.response == NULL || hhdm_req.response == NULL) {
        panic("Limine hat keine Speicherkarte oder kein HHDM geliefert");
    }
}

struct limine_framebuffer *boot_framebuffer(void) {
    struct limine_framebuffer_response *r = framebuffer_req.response;
    if (r == NULL || r->framebuffer_count < 1) {
        return NULL;
    }
    return r->framebuffers[0];
}

struct limine_memmap_response *boot_memmap(void) {
    return memmap_req.response;
}

uint64_t boot_hhdm_offset(void) {
    return hhdm_req.response ? hhdm_req.response->offset : 0;
}

const char *boot_firmware_name(void) {
    if (firmware_req.response == NULL) {
        return "unbekannt";
    }
    switch (firmware_req.response->firmware_type) {
    case LIMINE_FIRMWARE_TYPE_X86BIOS: return "BIOS";
    case LIMINE_FIRMWARE_TYPE_EFI32:   return "UEFI (32 Bit)";
    case LIMINE_FIRMWARE_TYPE_EFI64:   return "UEFI (64 Bit)";
    default:                           return "unbekannt";
    }
}

const char *boot_loader_name(void) {
    return loader_req.response ? loader_req.response->name : "?";
}

const char *boot_loader_version(void) {
    return loader_req.response ? loader_req.response->version : "?";
}

uint64_t boot_kernel_phys_base(void) {
    return kaddr_req.response ? kaddr_req.response->physical_base : 0;
}

uint64_t boot_kernel_virt_base(void) {
    return kaddr_req.response ? kaddr_req.response->virtual_base : 0;
}

const char *boot_cmdline(void) {
    if (cmdline_req.response == NULL || cmdline_req.response->cmdline == NULL) {
        return "";
    }
    return cmdline_req.response->cmdline;
}

bool boot_cmdline_get(const char *key, char *out, size_t size) {
    if (size == 0) {
        return false;
    }
    const char *p = boot_cmdline();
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
