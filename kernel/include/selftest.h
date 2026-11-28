#pragma once

/*
 * Absichtliche Fehler zum Ausprobieren, ausgewählt über die Kernel-Kommandozeile
 * test=<name> (siehe Boot-Menü "Tests" in limine.conf).
 */
void selftest_run(const char *name);
