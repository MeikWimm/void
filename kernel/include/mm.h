#pragma once
#include <stdint.h>

/*
 * Gemeinsame Definitionen der Speicherverwaltung.
 *
 * Virtuelles Adresslayout von void (nur die obere Hälfte wird benutzt;
 * die untere Hälfte ist komplett ungemappt -> jeder NULL-Zugriff fällt auf):
 *
 *   0xffff800000000000  HHDM: der gesamte physische Speicher, 1:1 verschoben
 *                       (virtuell = physisch + HHDM-Offset, von Limine vorgegeben)
 *   0xffffc00000000000  Kernel-Heap: große Allokationen (heap.c), jede mit Guard-Seite
 *   0xffffe00000000000  Kernel-Stacks mit Guard-Seiten (vmm_alloc_stack)
 *   0xffffffff80000000  Kernel-Image (Code, Daten, Boot-Stack)
 */

#define PAGE_SIZE   4096ULL
#define PAGE_MASK   (~(PAGE_SIZE - 1))

#define KHEAP_BASE   0xffffc00000000000ULL
#define KHEAP_END    0xffffd00000000000ULL
#define KSTACKS_BASE 0xffffe00000000000ULL
#define KSTACKS_END  0xfffff00000000000ULL

static inline uint64_t align_down(uint64_t x, uint64_t a) { return x & ~(a - 1); }
static inline uint64_t align_up(uint64_t x, uint64_t a)   { return (x + a - 1) & ~(a - 1); }

/* Physische Adresse <-> Zeiger über die HHDM. */
extern uint64_t hhdm_offset;
static inline void *phys_to_virt(uint64_t phys) { return (void *)(phys + hhdm_offset); }
static inline uint64_t virt_to_phys_hhdm(const void *p) { return (uint64_t)p - hhdm_offset; }
