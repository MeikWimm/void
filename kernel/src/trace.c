#include "trace.h"
#include "console.h"
#include "cpu.h"

#define MAX_EVENTS 1024

/* Von entry.S gesetzt: rsp, wie Limine ihn übergeben hat. */
uint64_t boot_entry_rsp;

static struct trace_event events[MAX_EVENTS];
static size_t             nevents, dropped;
static uint64_t           tsc0;
static enum phase         current = PH_FIRMWARE;
static uint64_t           phase_start[PH_COUNT];
static uint64_t           phase_paused[PH_COUNT];
static struct entry_state entry;

void trace_init(void) {
    tsc0 = rdtsc();
    for (int i = 0; i < PH_COUNT; i++) {
        phase_start[i] = ~0ULL;
    }
    // Das Allererste: festhalten, wie Limine uns die CPU übergeben hat —
    // bevor wir selbst etwas daran ändern (GDT, IDT, CR4.MCE, CR3 ...).
    entry.rsp  = boot_entry_rsp;
    entry.cr0  = read_cr0();
    entry.cr3  = read_cr3();
    entry.cr4  = read_cr4();
    entry.efer = rdmsr(MSR_EFER);
    __asm__ volatile ("pushfq; popq %0" : "=r"(entry.rflags));
    phase_start[PH_FIRMWARE] = 0;
}

void trace_phase(enum phase p) {
    current = p;
    phase_start[p] = rdtsc() - tsc0;
}

void trace_record(uint8_t cat, const char *fmt, int nargs, const uint64_t *args) {
    if (nevents >= MAX_EVENTS) {
        dropped++;      // voll: lieber die frühen Ereignisse behalten (die Boot-Geschichte)
        return;
    }
    struct trace_event *e = &events[nevents];
    e->tsc   = rdtsc() - tsc0;
    e->fmt   = fmt;
    e->phase = (uint16_t)current;
    e->cat   = cat;
    e->nargs = (uint8_t)nargs;
    e->seq   = (uint32_t)nevents;
    for (int i = 0; i < 4; i++) {
        e->a[i] = i < nargs ? args[i] : 0;
    }
    nevents++;
}

size_t trace_count(void)   { return nevents; }
size_t trace_dropped(void) { return dropped; }
enum phase trace_current_phase(void) { return current; }
const struct entry_state *trace_entry_state(void) { return &entry; }

const struct trace_event *trace_get(size_t i) {
    return i < nevents ? &events[i] : NULL;
}

uint64_t trace_phase_start(enum phase p) {
    return phase_start[p];
}

uint64_t trace_phase_paused(enum phase p) {
    return phase_paused[p];
}

void trace_add_pause(uint64_t cycles) {
    phase_paused[current] += cycles;
}

const char *trace_cat_name(uint8_t cat) {
    static const char *const names[TC_COUNT] = {
        [TC_BOOT] = "boot", [TC_CPU] = "cpu", [TC_MEM] = "mem",
        [TC_INT] = "int", [TC_ERR] = "ERR", [TC_TEST] = "test",
    };
    return cat < TC_COUNT ? names[cat] : "?";
}

void trace_print_event(const struct trace_event *e) {
    static const char *const colors[TC_COUNT] = {
        [TC_BOOT] = ANSI_MAGENTA, [TC_CPU] = ANSI_CYAN, [TC_MEM] = ANSI_GREEN,
        [TC_INT] = ANSI_BLUE, [TC_ERR] = ANSI_RED, [TC_TEST] = ANSI_YELLOW,
    };
    kprintf(ANSI_GRAY "  %12lu " ANSI_RESET "%s%-4s" ANSI_RESET " ", e->tsc,
            e->cat < TC_COUNT ? colors[e->cat] : "", trace_cat_name(e->cat));
    kprintf(e->fmt, e->a[0], e->a[1], e->a[2], e->a[3]);
    kprintf("\n");
}
