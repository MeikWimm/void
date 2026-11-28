#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Programme kommen als Tar-Archiv (programs.tar), das Limine als Modul mitlädt.
 * Tar ist das einfachste Archivformat: pro Datei ein 512-Byte-Kopf (Name,
 * Größe als Oktalzahl, ...), dann der Inhalt, auf 512 Byte aufgefüllt.
 */

struct initrd_file {
    char           name[100];   // ohne führendes "./"
    const uint8_t *data;
    size_t         size;
};

bool   initrd_init(void);                       // programs.tar unter den Modulen suchen
size_t initrd_count(void);
const struct initrd_file *initrd_get(size_t i);
const struct initrd_file *initrd_find(const char *name);
