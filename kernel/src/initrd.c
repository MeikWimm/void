#include "initrd.h"
#include "boot.h"
#include "kstring.h"
#include "trace.h"
#include "kprintf.h"
#include "console.h"

#define MAX_FILES 128

static struct initrd_file files[MAX_FILES];
static size_t nfiles;

static uint64_t octal(const char *s, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && s[i] >= '0' && s[i] <= '7'; i++) {
        v = v * 8 + (uint64_t)(s[i] - '0');
    }
    return v;
}

static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

bool initrd_init(void) {
    const struct boot_module *mod = NULL;
    for (size_t i = 0; i < boot_module_count(); i++) {
        if (ends_with(boot_module(i)->path, "programs.tar")) {
            mod = boot_module(i);
        }
    }
    if (mod == NULL) {
        TRACE(TC_VM, "kein programs.tar unter den Limine-Modulen");
        return false;
    }
    for (uint64_t off = 0; off + 512 <= mod->size; ) {
        const char *h = (const char *)mod->data + off;
        if (h[0] == '\0') {
            break;                              // zwei leere Blöcke = Ende des Archivs
        }
        if (memcmp(h + 257, "ustar", 5) != 0) {
            TRACE(TC_VM, "programs.tar: kein ustar-Kopf bei Byte %lu", off);
            break;
        }
        uint64_t size = octal(h + 124, 12);
        char type = h[156];
        if (size > mod->size - off - 512) {
            TRACE(TC_VM, "programs.tar: Datei bei Byte %lu ragt über das Ende", off);
            break;
        }
        if ((type == '0' || type == '\0') && nfiles == MAX_FILES) {
            kprintf(ANSI_YELLOW "  programs.tar: mehr als %d Dateien — der Rest fehlt im Katalog" ANSI_RESET "\n",
                    MAX_FILES);
            break;
        }
        if (type == '0' || type == '\0') {      // normale Datei (Verzeichnisse überspringen)
            struct initrd_file *f = &files[nfiles++];
            const char *name = h;
            if (name[0] == '.' && name[1] == '/') {
                name += 2;
            }
            size_t n = 0;
            for (; n < sizeof f->name - 1 && n < 100 && name[n]; n++) {
                f->name[n] = (name[n] >= 0x20 && name[n] < 0x7F) ? name[n] : '?';   // nur druckbar
            }
            f->name[n] = '\0';
            f->data = mod->data + off + 512;
            f->size = size;
        }
        off += 512 + ((size + 511) & ~511ULL);
    }
    TRACE(TC_VM, "programs.tar: %lu Dateien", (uint64_t)nfiles);
    return true;
}

size_t initrd_count(void) {
    return nfiles;
}

const struct initrd_file *initrd_get(size_t i) {
    return i < nfiles ? &files[i] : NULL;
}

const struct initrd_file *initrd_find(const char *name) {
    for (size_t i = 0; i < nfiles; i++) {
        if (strcmp(files[i].name, name) == 0) {
            return &files[i];
        }
    }
    return NULL;
}
