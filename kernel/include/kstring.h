#pragma once
#include <stddef.h>

/* Kleine Teilmenge von <string.h> — ohne libc schreiben wir sie selbst (string.c). */

void  *memcpy(void *restrict dst, const void *restrict src, size_t n);
void  *memset(void *dst, int c, size_t n);
void  *memmove(void *dst, const void *src, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
size_t strchr_count(const char *s, char c);     // wie oft kommt c vor?

#include <stdint.h>
/* Unicode-Zeichen als UTF-8 nach out (mit abschließender 0); Rückgabe: Anzahl Bytes. */
int    utf8_encode(uint32_t cp, char out[5]);
