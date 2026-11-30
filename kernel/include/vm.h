#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cap.h"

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

#define VM_WRITE_MAX 4096       // höchstens so viele Bytes pro Konsole.write

/*
 * VM_RUNNING  nach vm_run(): Budget aufgebraucht oder vom Timer unterbrochen — einfach weitermachen
 * VM_BLOCKED  wartet (Taste, Zeit, anderer Task, Nachricht); die blockierende Anweisung wird
 *             beim nächsten vm_run() wiederholt — Stapel und pc sind unverändert
 */
enum vm_status { VM_RUNNING, VM_DONE, VM_TRAP, VM_BLOCKED };

enum vm_block_reason { BLOCK_NONE = 0, BLOCK_KEY, BLOCK_TIME, BLOCK_WAIT, BLOCK_SEND, BLOCK_RECV, BLOCK_DISK, BLOCK_CKPT };

/* Wird vom Timer gesetzt: der laufende Task soll beim nächsten Befehl abgeben (präemptiv). */
extern volatile bool vm_preempt;

/* Rückgabe der Objekt-Operationen, wenn sie warten müssten (statt eines Fehlertexts). */
extern const char VM_WOULD_BLOCK[];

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
    uint32_t          mem_size;         // Etappe 17: kann wachsen (mem.grow), anfangs die des Programms
    uint32_t          mem_cap;          // so viel ist angelegt (wächst in Verdopplungen: weniger Umkopieren)
    uint64_t         *stack;
    uint32_t          sp;
    struct vm_frame  *frames;
    uint32_t          nframes;
    struct vm_ctl    *ctl;
    uint32_t          nctl;
    struct cap_table  caps;             // Handle-Tabelle (cap.h): was dieses Programm darf
    void             *owner;            // struct task (task.c), falls der Scheduler ihn verwaltet
    enum vm_block_reason block;         // worauf er wartet (bei VM_BLOCKED)
    uint64_t          block_until;      // BLOCK_TIME: Zeitpunkt in µs
    struct kobj      *block_obj;        // BLOCK_WAIT/SEND/RECV: auf welches Objekt
    void             *disk_dev;         // BLOCK_DISK: welche Platte (struct blk_dev, lebt immer)
    int8_t            disk_slot;        // BLOCK_DISK: Auftrags-Platz, -1 = wartet auf einen freien
    uint32_t          disk_n;           // BLOCK_DISK: so viele Sektoren
    uint64_t          send_badge;       // Etappe 20: BLOCK_SEND über ein Sendeende mit dieser Marke (Kontingent)
    int8_t            ckpt_result;      // BLOCK_CKPT: 0 wartet, 1 gesichert, 2 wiederhergestellt, -1 ging nicht
    cap_handle        inbox[4];         // Handles der zuletzt empfangenen Nachricht (take)
    uint8_t           inbox_n;
    uint64_t          charge;           // noch abzurechnende Kosten (Ausgabe: 1 pro Byte)
    uint8_t           u8[4];            // Anfang eines UTF-8-Zeichens, das das letzte write abschnitt
    uint8_t           u8n;
    const struct kobj *inbox_from;      // Empfangsende, von dem die Nachricht kam (nur Vergleich)
    uint64_t          inbox_badge;      // Etappe 18: Marke des Sendeendes, über das sie kam (badge)
    enum vm_status    status;
    int64_t           exit_code;
    const char       *trap;             // Grund des Abbruchs
    char              last_err[96];     // Etappe 11: warum das letzte open/spawn ein leeres Handle gab
    char              trap_buf[200];    // Abbruchgrund, der erst zusammengesetzt werden musste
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

/* Objekte jenseits von Konsole und Uhr (task.c, chan.c): */
const char *kobj_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out);
const char *kobj_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out);
extern const char SPAWN_ERR_EMPTY[];
const char *task_spawn_vm(struct vm_task *parent, cap_handle prog, const cap_handle *hs, uint8_t n,
                          cap_handle *out);
/* Etappe 17: spawn in eine bestimmte Speicherbank (bank_h = leeres Handle: die eigene) — task.spawnb */
const char *task_spawn_in(struct vm_task *parent, cap_handle bank_h, cap_handle prog, const cap_handle *hs,
                          uint8_t n, cap_handle *out);
bool        vm_mem_range(struct vm_task *t, uint64_t adr, uint64_t len);

/* Eine Anweisung als Text (für Schritt-Modus und Fehlermeldungen); Rückgabe: Länge in Byte. */
uint32_t    vm_disasm(const struct vm_module *m, const uint8_t *code, uint32_t len, uint32_t pc,
                      char *buf, size_t size);
const char *vm_op_name(uint8_t op);
