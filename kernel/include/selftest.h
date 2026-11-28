#pragma once

/*
 * Absichtliche Fehler zum Ausprobieren, ausgewählt über die Kernel-Kommandozeile
 * test=<name> (siehe Boot-Menü "Tests" in limine.conf).
 */
void selftest_run(const char *name);

/* Kurzer Selbsttest der Speicherverwaltung — läuft bei jedem Start, panic bei Fehler. */
void mm_selftest(void);
