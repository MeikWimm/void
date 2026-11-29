#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Eine Eingabequelle für alle: Tastatur (Interrupt) und Terminal (seriell,
 * abgefragt). Vom Terminal kommen UTF-8-Bytes — die werden hier zu Zeichen
 * zusammengesetzt, damit Programme immer Unicode-Zeichen bekommen.
 */

void    input_poll(void);       // Tastatur und Terminal abholen (Strg+C wird dabei ggf. zur Nachricht)
bool    input_available(void);  // liegt ein Zeichen bereit? (verbraucht nichts)
int32_t input_getc(void);       // nächstes Zeichen oder -1 (wartet nicht)
