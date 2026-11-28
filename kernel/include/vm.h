#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Die void-VM: lädt, prüft und führt Programme im void-Bytecode aus
 * (Spezifikation: docs/vbc.md, Assembler: tools/vasm.py).
 *
 *   vm_load()    Datei parsen und den GANZEN Code prüfen (Verifier).
 *                Danach steht fest: dieses Programm kann den Kernel nicht beschädigen.
 *   vm_task_new() Speicher und Stapel für einen Lauf anlegen, Handles übergeben.
 *   vm_run()     Anweisungen ausführen, bis das Programm endet, einen Fehler
 *                macht oder das Zeitbudget (Anzahl Anweisungen) aufgebraucht ist.
 */

#define VM_TYPE_I    0x7E
#define VM_TYPE_H    0x6F
#define VM_TYPE_NONE 0x40

#define VM_MAX_FUNCS   256
#define VM_MAX_MEMORY  (1u << 20)
#define VM_STACK_SLOTS 4096     // Werte + Locals aller aktiven Funktionen
#define VM_MAX_FRAMES  256      // Aufruftiefe
#define VM_MAX_CTL     1024     // offene Blöcke aller aktiven Funktionen
#define VM_HANDLES     8        // Plätze in der Handle-Tabelle

struct vm_func {
    uint8_t   nparams, nlocals, nresults, result_type;
    uint8_t  *types;            // nparams + nlocals Typen
    const uint8_t *code;
    uint32_t  code_len;
    uint32_t *target;           // Sprungtabelle aus dem Verifier (siehe vm.c)
    uint16_t  max_stack;        // größte Stapelhöhe (ohne Locals)
    uint16_t  max_ctl;          // tiefste Block-Verschachtelung
    char      name[32];
};

struct vm_data {
    uint32_t       offset, len;
    const uint8_t *bytes;
};

struct vm_module {
    char            name[48];
    uint8_t        *image;      // eigene Kopie der Datei
    size_t          image_len;
    uint32_t        mem_size;
    uint16_t        nfuncs, entry, ndata;
    struct vm_func *funcs;
    struct vm_data *data;
    uint32_t        ninstr;     // Anweisungen im ganzen Modul (Statistik des Verifiers)
};

/* Objekte, auf die Handles zeigen können (Etappe 6 macht daraus mehr) */
enum vm_cap_type { CAP_NONE = 0, CAP_CONSOLE, CAP_CONSOLE_OUT /* nur schreiben */, CAP_CLOCK };

#define VM_WRITE_MAX 4096       // höchstens so viele Bytes pro Konsole.write

enum vm_status { VM_RUNNING, VM_DONE, VM_TRAP };

struct vm_frame {
    uint16_t func;
    uint32_t pc;                // im Code dieser Funktion
    uint32_t locals;            // Index des ersten Locals im Wertestapel
    uint32_t ctl_base;          // erster Kontroll-Eintrag dieser Funktion
};

struct vm_ctl {
    uint8_t  kind;              // block / loop / if
    uint8_t  arity;             // 0 oder 1 Ergebnis
    uint32_t height;            // Wertestapel-Höhe beim Eintritt
    uint32_t target;            // loop: Anfang des Rumpfs; block/if: Position des end
};

struct vm_task {
    struct vm_module *mod;
    uint8_t          *mem;
    uint64_t         *stack;
    uint32_t          sp;
    struct vm_frame  *frames;
    uint32_t          nframes;
    struct vm_ctl    *ctl;
    uint32_t          nctl;
    enum vm_cap_type  handles[VM_HANDLES];
    enum vm_status    status;
    int64_t           exit_code;
    const char       *trap;             // Grund des Abbruchs
    uint16_t          trap_func;
    uint32_t          trap_pc;
    uint64_t          executed;         // ausgeführte Anweisungen
    uint64_t          max_frames_seen;

    // Mitschnitt der ersten Anweisungen (für den Schritt-Modus)
    struct { uint16_t func; uint32_t pc; uint8_t op; uint64_t top; uint32_t depth; } log[24];
    uint32_t          nlog;
    bool              logging;
};

/* Laden + prüfen. NULL bei Fehler, Grund steht in err. */
struct vm_module *vm_load(const char *name, const uint8_t *bytes, size_t len, char *err, size_t errlen);
void              vm_module_free(struct vm_module *m);

struct vm_task *vm_task_new(struct vm_module *m);
void            vm_task_free(struct vm_task *t);
enum vm_status  vm_run(struct vm_task *t, uint64_t budget);

/* Eine Anweisung als Text (für Schritt-Modus und Fehlermeldungen); Rückgabe: Länge in Byte. */
uint32_t    vm_disasm(const struct vm_module *m, const uint8_t *code, uint32_t len, uint32_t pc,
                      char *buf, size_t size);
const char *vm_op_name(uint8_t op);
