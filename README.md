# void

Ein minimales Hobby-Betriebssystem für x86_64, geschrieben in C, gebootet mit [Limine](https://github.com/limine-bootloader/limine).

## Idee

void ist bewusst **kein** Unix-Klon. Es kombiniert drei Ideen aus der OS-Forschung:

1. **Software-Isolation statt Hardware-Isolation** — nach *Singularity* (Microsoft Research, 2007).
   Programme laufen als verifizierter Bytecode in einer VM im Kernel, alle in einem gemeinsamen
   Adressraum. Die VM garantiert die Isolation, nicht Ring 3 und Paging.
2. **Capabilities** — nach *EROS* (SOSP 1999), seL4, KeyKOS.
   Es gibt keine globalen Namen und keine User-IDs. Ein Programm kann nur das anfassen, wofür es
   einen Handle besitzt.
3. **Kein `fork()`** — nach *A fork() in the road* (HotOS 2019).
   Ein Programm startet „im Nichts“ (void) und bekommt vom Erzeuger explizit nur die Handles,
   die es braucht.

## Programme

void-Programme sind Bytecode für die VM im Kernel. Man schreibt sie in **VL**, einer kleinen,
streng statischen Sprache (`programs/*.vl`, [docs/vl.md](docs/vl.md)), oder direkt im Assembler
(`programs/*.vasm`, Syntax in `tools/vasm.py`, Format in [docs/vbc.md](docs/vbc.md)). `make`
übersetzt sie und packt sie in `programs.tar`, das Limine als Modul mitlädt. Beim Start prüft
der Verifier jedes Programm; `hello` und `fib` laufen sofort, die Programme in `programs/tests/`
zeigen, was der Verifier ablehnt und welche Fehler zur Laufzeit nur das Programm beenden.
Der Boot-Eintrag **void: Programm echo starten** (`run=echo`) startet ein interaktives Programm.
Seit Etappe 16 (VL 2.0) hat VL Strukturen, Felder, Ausschnitte und Module — `run strukturen` in
der Shell zeigt sie, `run bund +katalog` die Handle-Listen. Seit Etappe 17 bezahlt jeder Job aus
einer eigenen Speicherbank: `run wachsen +bank +speicher=512` wächst, bis sie voll ist, `speicher`
zeigt, wer wie viel belegt. Seit Etappe 18 gibt es statt Dateien die **Ablage**: einen Dienst
(`programs/ablage.vl`), der Texte und Handles unter Namen in Schubladen aufbewahrt — `leg`, `lies`,
`ablage` in der Shell, `run notizbuch +schublade` für Programme. Seit Etappe 19 gibt es **Netz**: der
Kernel bewegt nur Ethernet-Rahmen, ARP/IP/ICMP/UDP sind ein Programm (`programs/netz.vl`) —
`ping 10.0.2.2` und `netz` in der Shell, `run widerhall +netz=7 &` für einen UDP-Echo-Dienst.
Seit Etappe 21 lassen sich **Programme nachladen**: `tools/liefern.py` schickt eins vom Rechner per UDP,
die `annahme` in void prüft es und legt es in die Ablage, `run NAME` startet es wie jedes andere
(Beispiele zum Liefern in `beispiele/`). Seit Etappe 22 holt sich void seine Adresse per **DHCP** und
löst **Namen** auf — beides ebenfalls VL-Programme (`programs/dhcp.vl`, `programs/dns.vl`):
`ping example.org`, `dns example.org`.

## Bauen & Starten

Voraussetzungen (Fedora): `gcc`, `binutils`, `make`, `git`, `python3`, `xorriso`, `qemu-system-x86_64`, für UEFI
zusätzlich `edk2-ovmf`. Beim ersten Build wird Limine (v11.x-binary) nach `limine/` geklont (braucht Netz).

```sh
git clone git@github.com:MeikWimm/void.git && cd void
make run          # bauen und starten: nach dem Boot wartet die Shell (void>), "hilfe" zeigt alles
```

```sh
make              # build/void.iso
make run          # QEMU (BIOS), serielle Ausgabe im Terminal
make run-uefi     # QEMU mit UEFI-Firmware
make run-headless # ohne Fenster
make debug        # QEMU wartet auf GDB an :1234
make trace        # Boot aufzeichnen -> build/trace.html (Viewer im Browser)
make trace TEST=uaf   # ... mit einem Selbsttest, z. B. einem Absturz
make trace UEFI=1 MEM=1G
make test         # alle Boot-Tests in QEMU (ohne Fenster, parallel), dauert ~2 Minuten
make test ONLY="shell nmi"   # nur diese Tests; python3 tools/test.py -l listet alle
make check-vl     # nur den VL-Compiler prüfen (ohne QEMU, ein paar Sekunden)
make disk-reset   # die Platte build/disk.img leeren
```

Seit Etappe 14 hängt `make run` eine Platte an: `build/disk.img` (seit Etappe 17 64 MiB, virtio-blk; eine ältere 8-MiB-Platte geht weiter, `make disk-reset` legt eine neue an). Sie bleibt
zwischen zwei Starts erhalten — `run notiz +platte +lesen` in der Shell speichert eine Notiz, die
nach dem nächsten `make run` noch da ist. `make clean` löscht sie mit. Die Tests bekommen jeweils
eine eigene, frische Platte.

Seit Etappe 19 hängt `make run` auch eine **Netzkarte** an (virtio-net am eingebauten "user"-Netz von
QEMU: QEMU spielt das Gateway 10.0.2.2 und — seit Etappe 22 — den DHCP-Server, der void 10.0.2.15 gibt,
und den DNS-Server 10.0.2.3, der Namen beim Rechner nachfragt). UDP an Port 5555 des Rechners landet auf
Port 7 in void:

```sh
void> run widerhall +netz=7 &          # in void: UDP-Echo auf Port 7
echo hallo | nc -u -w1 localhost 5555  # auf dem Rechner (nc aus nmap-ncat): kommt als "hallo" zurück
void> ping 10.0.2.2                    # das Gateway antwortet
void> ping example.org                 # Etappe 22: der DNS-Dienst löst den Namen auf
void> sende 10.0.2.2:6000 hallo        # an Port 6000 des Rechners (z. B. nc -u -l 6000)
```

Seit Etappe 21 leitet `make run` außerdem UDP an Port 5556 auf Port 21 in void weiter — dort nimmt die
`annahme` Programme an:

```sh
void> run annahme +katalog +schublade=programme +netz=21 &
python3 tools/liefern.py beispiele/gruss.vl   # auf dem Rechner: übersetzt, schickt, wartet auf den Verifier
void> ls                                       # gruss steht unter "geliefert"
void> run gruss
```

Seit Etappe 15 überlebt die **ganze Welt** einen Neustart: der Kernel sichert alle 30 Sekunden
(und beim Shell-Befehl `sichern`) alle Tasks, Kanäle und Handles in die hintere Hälfte der Platte.
Probieren: `run uhrwerk &`, `sichern`, QEMU schließen, `make run` — die Shell und `uhrwerk` laufen
weiter, wo sie waren (`jobs`, `ps`). `ende` beendet die Welt: der nächste Start beginnt frisch.
Der Boot-Eintrag **void (frisch, ohne Sicherung)** (`fresh=1`) lädt keine Sicherung; `ckpt=N`
auf der Kommandozeile sichert alle N Sekunden (0 = nur auf `sichern`).

`make test` startet void für jeden Test in einem eigenen QEMU (parallel), tippt über die serielle
Schnittstelle Befehle ein und prüft die Ausgabe, den Trace auf COM2 und — per `screendump` aus dem
QEMU-Monitor — Pixel für Pixel, ob auf dem Bildschirm dasselbe steht wie im Terminal. Dazu gehören
alle Selbsttests aus dem Boot-Menü, der Schritt-für-Schritt-Modus, UEFI, ein NMI von außen und ein
Test, ob lange Ausgaben Timer-Interrupts verschlucken (`test=ticks`).

Im Boot-Menü gibt es unter **Tests** Einträge, die absichtlich Fehler auslösen
(`panic()`, Division durch 0, NULL-Zeiger, General Protection Fault, ungültiger Befehl,
Breakpoint, Stack-Überlauf, NULL-Funktionszeiger, Panic im Interrupt-Handler, Heap-Fehler wie
Benutzen nach `kfree`, Überlauf, doppeltes Freigeben) — siehe `kernel/src/selftest.c`.
Der Eintrag **void (ausführlich)** zeigt zusätzlich die komplette Speicherkarte.

Der Eintrag **void (Schritt für Schritt)** hält nach jeder Phase des Starts an — von der Übergabe
durch Limine über GDT, IDT, Speicherkarte und Seitentabellen bis zum Heap — und zeigt, was passiert
ist, den Zustand, wie die CPU ihn gerade sieht, und die aufgezeichneten Ereignisse. Weiter mit
Enter oder Leertaste (im QEMU-Fenster oder im Terminal), `q` bootet ohne Anhalten zu Ende.

Nach dem Start läuft die Shell (`programs/shell.vl`). Eingaben gehen über die Tastatur (im
QEMU-Fenster, deutsches Layout) oder das Terminal, in dem `make run` läuft.

## Die Shell

| Befehl | was er tut |
|---|---|
| `hilfe` | alle Befehle |
| `ls` | Programme im Katalog, darunter die gelieferten (Etappe 21, Ablage `programme/`) |
| `run NAME [+lesen] [+katalog] [+platte] [+bank] [+speicher=KiB] [+schublade[=PFAD]] [+netz[=PORT]] [+namen] [&]` | Programm starten — es bekommt nur Konsole (schreiben) und Uhr, dazu: `+lesen` die Tastatur, `+katalog` darf selbst starten, `+platte` die Platte (Platz 3), `+bank` seine Speicherbank (Platz 4), `+speicher=KiB` deren Größe (Standard 4096, höchstens die der Wurzel), `+schublade=PFAD` eine Schublade der Ablage (Platz 5; ohne PFAD die nach dem Programm benannte), `+netz` einen Zugang zum Netz-Dienst (Platz 6; `+netz=PORT`: nur dieser UDP-Port, kein ping), `+namen` einen Namen-Zugang zum DNS-Dienst (Platz 7); `&` im Hintergrund |
| `jobs`, `kill N` | Hintergrund-Jobs ansehen, beenden (mit allem, was sie gestartet und angelegt haben) |
| `ps` | alle Tasks im System |
| `rechte` | welche Handles die Shell selbst hat |
| `platte`, `sichern`, `speicher` | Plattengröße; die Welt jetzt sichern; was die Speicherbänke belegen |
| `ablage [PFAD]`, `leg PFAD TEXT`, `lies PFAD`, `weg PFAD` | Etappe 18: was in einer Schublade liegt; Text ablegen (Schubladen auf dem Weg werden angelegt, z. B. `leg briefe/gruss Hallo`); zeigen; entfernen (Schubladen nur leer) |
| `netz`, `ping ZIEL [N]`, `sende ZIEL:PORT TEXT`, `dns [NAME]` | Etappe 19/22: Adresse (von DHCP), DNS-Server und Zähler des Netz-Dienstes; N Echo-Anfragen (Standard 3); ein UDP-Datagramm schicken und 1 s auf eine Antwort warten; ZIEL ist eine Adresse oder ein Name; einen Namen auflösen (ohne NAME: was der DNS-Dienst weiß) |
| `zeit`, `echo TEXT`, `ende` | Zeit seit dem Start; Text ausgeben; Shell (und Welt) beenden |
| Strg+C | bricht den Vordergrund-Job ab |

Zum Ausprobieren (Auswahl, `ls` zeigt alle):

| Befehl | zeigt |
|---|---|
| `run tasks +katalog`, `run kanal +katalog` | Tasks ohne `fork`, Nachrichten mit Handles |
| `run widerruf +katalog` | Handles verleihen und zurücknehmen |
| `run notiz +platte +lesen` | eine Notiz auf der Platte, die den Neustart überlebt |
| `run uhrwerk &`, dann `sichern`, QEMU schließen, `make run` | die ganze Welt überlebt den Neustart |
| `run strukturen` | VL 2.0: Strukturen, Felder, Ausschnitte, Module |
| `run bund +katalog`, `run listenpost +katalog` | Handle-Listen: mehr Handles, als die Tabelle fasst |
| `run speicher +katalog +bank +speicher=512` | Speicherbänke: zerstört man eine, endet alles daraus |
| `run wachsen +bank +speicher=512`, `run anbau &` | Speicher wächst, bis die Bank voll ist; `speicher` zeigt es |
| `run endlos`, dann Strg+C | Strg+C beendet einen Job, der nie wartet |
| `leg briefe/gruss Hallo`, `ablage briefe`, `lies briefe/gruss` | die Ablage: Texte unter Namen, ohne Dateisystem — überlebt `sichern` + Neustart |
| `run notizbuch +schublade` (mehrmals) | ein Programm, das sich über die Ablage an frühere Läufe erinnert |
| `run klingel +schublade=treff &`, dann `run rufer +schublade=treff` | ein Handle unter einem Namen finden — nur in derselben Schublade |
| `run schubladen +katalog` | Marken, Schubladen nur zum Lesen, entfernte Schubladen |
| `ping 10.0.2.2`, `netz` | Netz: ARP, IP und ICMP aus einem VL-Programm |
| `ping example.org`, `dns example.org` | Etappe 22: DHCP und DNS aus VL-Programmen (braucht Internet auf dem Rechner) |
| `run widerhall +netz=7 &`, dann auf dem Rechner `echo hallo \| nc -u -w1 localhost 5555` | ein UDP-Echo-Dienst in void, vom Rechner aus erreichbar |
| `run widerhall +netz=8` | ein Zugang nur für Port 8 kann Port 7 nicht öffnen |
| `run geduld &`, `sichern`, neu starten | `recv_for`: eine Frist, die den Neustart übersteht |
| `run annahme +katalog +schublade=programme +netz=21 &`, dann auf dem Rechner `python3 tools/liefern.py beispiele/gruss.vl`, dann `run gruss` | ein Programm übers Netz nachladen — geprüft beim Annehmen und bei jedem Start |
| `run wecker &` (geliefert), `sichern`, neu starten | auch gelieferte Programme laufen nach dem Neustart weiter |

`make trace` startet void ohne Fenster, fängt den Ereignis-Trace über die zweite serielle
Schnittstelle (COM2) auf und baut daraus `build/trace.html`: Zeitleiste aller Phasen, dieselben
Erklärungen wie im Schritt-Modus, interaktive Speicherkarte, Vergleich der Seitentabellen von
Limine und void, alle Ereignisse mit Filter (Kerneladressen sind per `addr2line` zu Funktion und
Zeile aufgelöst) und die Konsolen-Ausgabe. Stürzt der Kernel ab, schickt er den Trace aus der
Panic heraus — der Viewer zeigt dann die Ursache oben an. Adressen aus dem Stack-Trace löst man so auf:

```sh
addr2line -f -i -e build/void.elf 0xffffffff8000245c
```

## Fahrplan

| # | Etappe | Status |
|---|---|---|
| 0 | Toolchain, Build, Boot in QEMU (BIOS + UEFI) | ✅ |
| 1 | Ausgabe: Text auf dem Framebuffer, `kprintf`, `panic`, Speicherkarte | ✅ |
| 2 | CPU: eigener Stack, GDT + TSS, IDT, Exceptions mit Register-Dump | ✅ |
| 3 | Speicher: physischer Allocator (Bitmap), eigene Seitentabellen mit Guard-Seiten und W^X, Kernel-Heap | ✅ |
| 3.5 | Erklär-Werkzeug: Ereignis-Rekorder ab `_start`, Boot-Eintrag „Schritt für Schritt“, HTML-Viewer (`make trace`) | ✅ |
| 4 | ACPI (MADT), PIC aus / Local + I/O APIC an, Timer (gegen PIT kalibriert, 100 Hz), PS/2-Tastatur mit deutschem Layout, interrupt-feste Sperren | ✅ |
| 5 | Bytecode-VM: eigenes Format ([docs/vbc.md](docs/vbc.md)), Assembler `tools/vasm.py`, Verifier, Interpreter, Programme als Limine-Modul | ✅ |
| 6 | Capabilities: Handle-Tabelle mit Rechten und Generationen, `cap.restrict`/`drop`/`rights`/`type` | ✅ |
| 6.5 | VL: kleine, streng statische Sprache ([docs/vl.md](docs/vl.md)), Compiler `tools/vlc.py`, Standardbibliothek | ✅ |
| 7 | Tasks ohne `fork` (`task.spawn` mit genau den übergebenen Handles), präemptiver Round-Robin-Scheduler, Warten auf Taste/Zeit/Task | ✅ |
| 8 | Kanäle: Nachrichten mit bis zu 256 Bytes und 4 Handles, Empfangs- und Sendeenden, Warten bei voll/leer, Ende-Erkennung | ✅ |
| 9 | Shell als VL-Programm (`programs/shell.vl`): `ls`, `run NAME [+lesen] [+katalog]`, `rechte`, `zeit`, `echo` — gibt gestarteten Programmen nur die genannten Rechte | ✅ |
| 10 | Fundament: `make test` (Boot-Tests in QEMU inkl. Bildschirmvergleich), Ausgabe über einen Ring mit eingeschalteten Interrupts, Schattenbild im RAM, NMI über LINT1 | ✅ |
| 11 | Fehler als Rückgabewert: `open`/`spawn` liefern bei Fehlern ein leeres Handle (`none`, `is_none`, `last_error`; Beispiel `programs/grenzen.vl`) | ✅ |
| 12 | Kontrolle über Programme in der Shell: `run … &`, `jobs`, `kill N`, Strg+C — Ereignisse (Task-Ende, Strg+C) kommen als Nachrichten (`notify`), Strg+C nur an den Halter des Unterbrechungs-Handles | ✅ |
| 12.5 | Taskliste: `ps` in der Shell zeigt alle Tasks — nur wer ein Handle auf die Taskliste hat (die erste Shell), und nur ansehen | ✅ |
| 13 | Capabilities widerrufen (Caretaker): Handles über einen Widerrufer verleihen; umlegen nimmt alle Kopien zurück, überall | ✅ |
| 14 | PCI und virtio-blk: Geräte am PCI-Bus finden, virtio-blk mit Virtqueue und MSI-X; die Platte als Capability-Objekt mit Ausschnitten (`slice`), `run … +platte`, `notiz` überlebt den Neustart | ✅ |
| 15 | Persistenz: orthogonal wie EROS — der Kernel sichert die ganze Welt (Tasks, Kanäle, Handles, Widerrufer, Bindungen) alle 30 s und auf `sichern`, abwechselnd in zwei Bereiche mit Prüfsumme; nach dem Neustart läuft alles weiter | ✅ |
| 16 | VL 2.0: Strukturen, Felder `[N]T` und Ausschnitte `[]T` mit Grenzprüfung, Verweise `&S`, `var`, `for`, `+=`, Texte als Ergebnis, Module mit `pub` und `import … as`, Fehlermeldungen mit Quellzeile und Hinweis; Handle-Listen als Kernel-Objekt (`hlist`, `hput`, `hget`) — die Shell hält ihre Jobs darin | ✅ |
| 17 | Speicher als Capability (wie die „Space Banks“ von EROS): Programme wachsen (`mem.grow`, in VL `new [n]T`), bezahlt aus ihrer Speicherbank — auch Kanäle, Listen, Widerrufer, Programme; jeder Job der Shell hat eine eigene (`+speicher=KiB`), zerstört man sie, endet alles daraus | ✅ |
| 18 | Ablage: ein Dienst als VL-Programm (`programs/ablage.vl`), der Handles und Daten unter Namen aufbewahrt — keine Dateien, lebt dank Persistenz weiter; wer ein Handle auf eine Schublade hat, sieht genau deren Inhalt. Dazu Marken an Sendeenden (`sender(rx, marke)`, `badge`) und `try_send` | ✅ |
| 19 | Netz: virtio-net als Capability (der Kernel kennt nur Ethernet-Rahmen; `notify` meldet "Rahmen da"), ARP/IPv4/ICMP/UDP als VL-Programm (`programs/netz.vl`), Zugänge und Ports als Sendeenden mit Marke (`+netz=PORT`), `ping`, `sende`, UDP-Echo `widerhall` vom Rechner aus; dazu `recv_for` (recv mit Frist) | ✅ |
| 21 | Programme nachladen: `program(katalog, name, bytes)` (Katalog-Operation `build`) baut ein Programm aus Bytes, geprüft vom Verifier; `tools/liefern.py` schickt Programme per UDP an die `annahme` (VL-Programm), die sie prüft und in die Ablage legt (`programme/`); `run NAME` startet sie über den `lader`; Ablage-Einträge bis 256 KiB; die Sicherung nimmt gebaute Programme samt Bytes mit | ✅ |
| 22 | DHCP und DNS als VL-Programme: der Netz-Dienst startet ohne Adresse; `dhcp.vl` (einziger Inhaber des Konfig-Handles) erwirbt, verlängert (T1/T2) und verliert sie; `dns.vl` löst Namen auf (CNAME, Zeiger, Gedächtnis mit TTL, Fälschungsschutz), Programme fragen mit `+namen` (Bibliothek `namen.vl`); `ping`/`sende` nehmen Namen, `dns NAME`; Kanal-Nachrichten fassen 1536 Bytes (ein ganzes Ethernet-Paket) | ✅ |
| 23 | Tempo: Interpreter messen und schneller machen (ohne JIT); offene Kontingente schließen (Task-Plätze, Listenplätze, Schubladen) | |
| 24 | TCP als VL-Programm, Vorführung: ein kleiner Webserver (zeigt freigegebene Teile der Ablage im Browser) | |

## Aufbau

```
Makefile            Build, ISO, QEMU-Targets
limine.conf         Boot-Menü
kernel/linker.ld    Speicherlayout des Kernels (higher half, 0xffffffff80000000)
kernel/include/     Header (limine.h ist aus limine-protocol übernommen, 0BSD)
kernel/src/         Kernel-Quellcode (Etappe 14: pci.c, virtio_blk.c Treiber, disk.c Platte als Capability;
                    Etappe 15: ckpt.c Sicherung der Welt, dazu *_ckpt_* in task.c, chan.c, event.c, revoke.c;
                    Etappe 16: hlist.c Handle-Listen; Etappe 17: bank.c Speicherbänke;
                    Etappe 18: Marken in cap.c/chan.c; Etappe 19: virtio.c gemeinsam für virtio-blk/-net,
                    virtio_net.c Treiber, nic.c Netzkarte als Capability, recv_for in chan.c;
                    Etappe 21: Katalog.build in task.c, gebaute Programme in ckpt.c)
tools/psf2c.py      erzeugt kernel/src/font.c aus einem PSF-Konsolenfont
tools/trace.py      make trace: QEMU starten, Trace von COM2 auffangen, HTML bauen
tools/trace-viewer.html  Vorlage des Trace-Viewers (ohne externe Abhängigkeiten)
tools/vasm.py       Assembler für den void-Bytecode
tools/vlc.py        Compiler für VL (-> vasm -> Bytecode); tools/vl_tests/: Fälle, die er ablehnen muss,
                    und ok/: Programme, deren Ausgabe stimmen muss
tools/vbcrun.py     führt Bytecode auf dem Entwicklungsrechner aus (nur Konsole und Uhr) — für make check-vl
tools/test.py       make test: Boot-Tests in QEMU (serielle Konsole, Monitor, screendump)
tools/liefern.py    Etappe 21: ein Programm (.vl oder .vbc) per UDP an die annahme in void schicken
programs/           void-Programme (VL und Bytecode-Assembler), tests/ = absichtlich fehlerhafte,
                    lib/ = VL-Bibliotheken (std.vl, text.vl, schublade.vl, ip.vl, namen.vl); ablage.vl = die Ablage
                    (Etappe 18), netz.vl = der Netz-Dienst (Etappe 19), annahme.vl + lader.vl = Programme nachladen
                    (Etappe 21), dhcp.vl + dns.vl = Adresse und Namen (Etappe 22)
beispiele/          Etappe 21: Programme, die NICHT im Katalog stehen — zum Liefern mit tools/liefern.py
docs/vbc.md         Spezifikation des Bytecodes und des Verifiers
docs/vl.md          Die Sprache VL
```

## Lizenzen von Drittanteilen

- `kernel/include/limine.h` — Limine Boot Protocol, 0BSD
- `kernel/src/font.c` — Terminus Font 8x16 © Dimitar Toshkov Zhekov, SIL Open Font License 1.1

## Entscheidungen

Design-Entscheidungen, die unterwegs getroffen wurden (mit Begründung), damit man sie später
nachvollziehen oder ändern kann.

| Etappe | Entscheidung | Warum |
|---|---|---|
| 5 | Eigener Bytecode statt WebAssembly | kleiner, auf void zugeschnitten, Handles als eigener Typ im Verifier |
| 5 | Kein toter Code nach `br`/`return` | vereinfacht den Verifier deutlich (kein "polymorpher Stapel" wie bei Wasm) |
| 5 | Programme beim Start nur mit Schreibrecht auf die Konsole | ein Programm, das auf eine Taste wartet, würde sonst den Boot anhalten |
| 5 | Programm-Ausgaben werden gefiltert (Steuerzeichen → `?`) | Programme dürfen Kernel-Meldungen nicht fälschen oder die Konsole umstellen |
| 6 | Handle = Platz + Generation (56 Bit) | alte Kopien eines geschlossenen Handles zeigen nie auf ein neues Objekt |
| 6 | Rechte nur abgeben, nie dazubekommen; kein Zurückziehen bereits vergebener Handles | einfach und sicher; Widerruf ist ein eigenes, späteres Thema |
| 6.5 | VL übersetzt nach vasm-Text statt direkt in Bytecode | ein Assembler weniger zu warten; `vlc.py -S` zeigt, was entsteht |
| 6.5 | `str` ist zwei Werte (Adresse, Länge) und kann nicht zurückgegeben werden | die VM kennt nur ein Ergebnis pro Funktion |
| 6.5 | Puffer-Grenzen prüft VL zur Laufzeit selbst (`trap 1`) | die VM prüft nur den ganzen Programmspeicher |
| 7 | Scheduler im Kernel-Hauptpfad statt Kernel-Threads | VM-Tasks brauchen keinen eigenen Kernel-Stack; ein Wechsel ist nur "anderen vm_task weiterlaufen lassen" |
| 7 | Präemption über ein Flag, das der Interpreter vor jedem Befehl prüft | Programme können nicht verhindern, abgelöst zu werden; kein Wechsel mitten in einem Befehl |
| 7 | Blockierende Operationen wiederholen die Anweisung nach dem Aufwachen | der Stapel bleibt unverändert, kein "halb ausgeführter" Befehl |
| 7 | Tasks bekommen Programme nur über ein Katalog-Handle | wer keinen Katalog bekommt, kann nichts starten |
| 9 | Shell ohne Sonderrechte; Rechte für gestartete Programme stehen im Befehl | macht sichtbar, was ein Programm darf — Standard ist "nur schreiben + Uhr" |
| 9 | Kernel startet die Shell neu, wenn sie abbricht | `open`/`spawn` brachen bei Fehlern den Aufrufer ab — seit Etappe 11 nur noch ein Sicherheitsnetz |
| 9 | Ausgaben mehrerer Tasks dürfen sich mischen | keine Konsolen-Sperre; zeigt die Präemption ehrlich |
| 8 | Empfangsenden reisen nicht in Nachrichten; stirbt ein Empfangsende, werden seine Nachrichten verworfen | verhindert Referenzkreise, die nie freigegeben würden (Review-Fund) |
| 8 | Fehler beim Senden/Empfangen sind Rückgabewerte, kein Abbruch | ein Auftraggeber darf einen Dienst nicht zum Absturz bringen können (Review-Fund) |
| 8 | Verklemmung (alle warten aufeinander) bricht die beteiligten Tasks ab | sonst stünde der Rechner still |
| 12 | Verklemmung per Lebendigkeits-Analyse: wach bleibt nur, wessen Gegenstück (Sendeende, Empfangsende, Task, notify) ein lebendiger Task hält | Handles sind das Einzige, womit man jemanden wecken kann (auch ein Empfangsende zählt: `sender()` macht daraus ein Sendeende) — deshalb lässt sich genau sagen, wer für immer wartet; ein schlafender Task verhindert die Erkennung nicht mehr |
| 11 | Bei einer Verklemmung nur aus Wartekreisen (`wait`) nur die Tasks *im* Kreis abbrechen; `wait` auf sich selbst ist ein Fehler | vorher traf es alle Wartenden — auch die Shell, die nur auf ihr Kind wartete (Test-Fund) |
| 5 | Ausgabe kostet Budget: 1 Anweisung pro Byte | eine Schleife mit großen Ausgaben flutet sonst die Konsole (Review-Fund) |
| 8 | Kanal = zwei Objekte (Empfangs- und Sendeende) | "keine Sender mehr" ist dann einfach "Sendeende hat keine Verweise mehr" |
| 8 | mitgeschickte Handles werden kopiert, nicht verschoben | einfacher; wer sein eigenes nicht mehr braucht, schließt es (drop) |
| 8 | Handles einer empfangenen Nachricht holt man mit take(i) | `recv` liefert nur eine Zahl; so bleibt der Verifier-Typ "Handle" erhalten |
| 10 | Ausgabe: formatieren in einen Ring (Interrupts kurz aus), leeren mit Interrupts an | lange Ausgaben verschluckten Timer-Ticks (gemessen: 12 von 72); Handler reihen nur ein, damit sie kurz bleiben |
| 10 | Schattenbild im RAM, Zeilen als Ring; auf den Bildschirm nur geänderte Stellen | Framebuffer lesen ist sehr langsam (write-combining); Scrollen kopiert dann nichts mehr |
| 10 | Programmtext: ein Zeichen, das ein `write` abschneidet, hebt der Task auf und setzt es mit dem nächsten zusammen; auf die Konsole kommen nur ganze, gültige Zeichen (RFC 3629) | Programme dürfen Byte für Byte schreiben, aber ein halbes Zeichen darf nie die nächste Kernel-Ausgabe verschlucken (Test-Fund) |
| 10 | Rücktaste geht nur über automatische Umbrüche zurück | sonst könnte ein Programm ältere Kernel-Meldungen auf dem Bildschirm überschreiben (Review-Fund) |
| 10 | NMI-Eingang aus der MADT (sonst LINT1), NMI bleibt fatal | ein maskiertes LINT1 verschluckt Hardwarefehler stillschweigend |
| 10 | Schritt-Modus verwirft alte Tasten *vor* der Aufforderung, nicht danach | sonst gingen Tasten verloren, die man direkt nach der Aufforderung drückt (fand `make test`) |
| 11 | Leeres Handle = bisheriger Wert für "ungesetzt" (`UINT64_MAX`); `cap.type`/`cap.rights` liefern 0, `drop` tut nichts | kein neuer Typ im Verifier nötig; ein Programm kann "leer" prüfen, ohne abzubrechen |
| 11 | Leeres Handle nur bei Fehlern, die der Aufrufer nicht in der Hand hat; fehlende Rechte brechen weiter ab | Rechte-Fehler sind Programmierfehler (oder Angriffe) — die sollen laut scheitern |
| 11 | Grund als Text über eine eigene Anweisung `err.text` statt Fehlercodes | die Shell kann ihn direkt zeigen; Codes müsste jedes Programm selbst übersetzen |
| 12 | Ereignisse (Task-Ende, Strg+C) als Kernel-Nachrichten an einen Kanal, gebunden mit `notify` | ein Programm wartet mit einem `recv` auf mehrere Dinge; kein eigenes `select` nötig, Kanäle gibt es schon |
| 12 | Strg+C über ein Kernel-Objekt „Unterbrechung“: nur die erste Shell bekommt es, ohne Weitergaberecht | entschieden: Variante (b) — Strg+C ist ein Recht wie jedes andere, kein Sonderweg im Kernel |
| 12 | Der Scheduler holt in jeder Runde die Eingaben ab (Ring in `input.c`) | sonst sähe der Kernel Strg+C nicht, solange ein Programm in einer Endlosschleife hängt |
| 12 | `cap_at(i)`/`slot_of(h)`: eigene Handles über die Platznummer | VL kann Handles nicht in Puffern speichern (sie würden fälschbar); eine Platznummer gilt nur in der eigenen Tabelle — wie CPtrs in seL4 |
| 12 | Strg+C ist nur dann eine Nachricht, wenn der Zuhörer gerade auf seinen Kanal wartet; sonst ein Zeichen | so verwirft Strg+C an der Eingabezeile die Zeile — zuverlässig, auch wenn die Shell gerade läuft statt wartet (Test-Funde) |
| 12 | Verklemmungen werden auch gesucht, während Tasks rechnen (einmal pro Timer-Tick) | ein rechnender Hintergrund-Job hielt sonst einen Wartekreis für immer am Leben (Test-Fund) |
| 12 | Verklemmungen werden aufgelöst, auch während die Shell (auf Strg+C) wartet; verschont wird, wen ein `notify` noch wecken wird | die Shell wartet jetzt auf einen Kanal, an den Strg+C gebunden ist; ohne das blieben Wartekreise und Kanal-Verklemmungen ihrer Jobs für immer hängen |
| 12.5 | Taskliste als Kernel-Objekt, nur die erste Shell, nur lesen; ein Aufruf liefert einen Schnappschuss | keine globale Prozessliste (keine globalen Namen); ansehen ist ein Recht, beenden bleibt beim Task-Handle |
| 12 | Zurückgehaltene Kernel-Nachrichten liegen im Kanal selbst (bis 32), nicht in einer Liste des Kernels | ein Programm, das nie abholt, konnte sonst eine gemeinsame Liste füllen und Strg+C für alle abschalten (Review-Fund) |
| 12 | `kill` beendet den Task samt allem, was er gestartet hat (über die gemerkten Vorfahren, auch wenn er schon fertig ist); endet der Start-Task, beendet der Kernel den Rest | ohne Erzeuger kann niemand Waisen mehr beenden — `ende` mit laufendem Hintergrund-Job hing sonst (Review-Fund) |
| 12 | Die Shell beendet beim Ende eines Jobs, was er noch laufen hat: ein Job ist ein ganzer Baum | ein Waisen-Task, der die Tastatur liest, konnte die Shell sonst für immer aussperren (Test-Fund) |
| 12 | `notify` auf einen Task braucht das Schreibrecht | eine neue Bindung ersetzt die alte; wer nur zusehen darf, soll fremde Bestellungen nicht löschen können |
| 13 | Widerruf: jedes Handle merkt sich seine Widerrufer (höchstens 4); beim Umlegen sucht der Kernel einmal alles ab (Tabellen, Nachrichten, Bindungen) | kein Weiterleitungs-Objekt wie in E: jeder Zugriff bliebe gleich schnell, und das Objekt verliert die Verweise sofort (ein Kanal ohne Sender liefert -1) |
| 13 | Kopien nehmen ihre Widerrufer immer mit (`restrict`, `spawn`, `send`, `notify`), ebenso `sender()` auf ein geliehenes Empfangsende | sonst wäre jede Kopie ein Weg am Widerruf vorbei — `sender()` war einer (Review-Fund) |
| 13 | Neue Objekte aus einem geliehenen Handle (`open` → Programm, `spawn` → Task) hängen nicht an dessen Widerrufern | klassischer Caretaker, keine „Membran“: zurückgenommen wird das Verliehene, nicht was damit schon entstanden ist; eine Membran müsste jedes Ergebnis jeder Operation einwickeln |
| 13 | Die Verklemmungs-Suche zählt Halter eines passenden Widerrufers als mögliche Wecker | sonst brach sie einen Task ab, den ein späteres `revoke` noch geweckt hätte (Review-Fund) |
| 13 | Ein widerrufenes Handle bricht beim Benutzen ab, ist aber für `is_none` leer | void hat keinen einheitlichen Fehler-Rückgabewert für alle Operationen; wer vorsichtig ist, prüft vorher (`leiher` tut das, `enkel` nicht) |
| 13 | Grabstein statt sofort freier Platz: der alte Wert meldet „widerrufen“, bis der Platz neu gebraucht wird | ein rätselhaftes „geschlossen“ wäre schwer zu verstehen — wer abbricht, soll erfahren, warum |
| 13 | Wer über ein abgeschnittenes Handle wartet, wird geweckt und bricht dann ab | sonst zeigte er auf ein Objekt, das gerade freigegeben wird — und wartete für immer |
| 13 | `wrap` braucht Leserecht auf den Widerrufer, `revoke` Schreibrecht | so kann man jemandem erlauben, Dinge widerrufbar zu machen, ohne dass er sie selbst zurücknehmen kann |
| 14 | virtio-blk über die moderne Schnittstelle (virtio 1.x, `disable-legacy=on`) statt der alten über I/O-Ports | die Register stehen in PCI-Capabilities, die Spezifikation ist aktuell, und genau so arbeiten Cloud-Hypervisoren |
| 14 | PCI über die I/O-Ports 0xCF8/0xCFC, alle 256 Busse durchprobieren | kein ACPI-MCFG nötig; virtio und MSI-X liegen in den ersten 256 Bytes des Konfigurationsraums |
| 14 | Interrupt über MSI-X statt über die INTx-Leitung | welche Leitung am I/O APIC ankommt, stünde in ACPI-Bytecode (AML, `_PRT`) — den liest void nicht. Ohne MSI-X fragt der Scheduler den used-Ring ab |
| 14 | 8 Aufträge gleichzeitig, jeder mit eigenem 4-KiB-Puffer im Kernel (Bounce-Puffer), höchstens 8 Sektoren pro Aufruf | kein DMA in den Speicher eines Programms, das inzwischen beendet sein kann; ein beendeter Task lässt seine Aufträge zurück, ihr Platz wird beim Eintreffen frei |
| 14 | Ein Platz gehört nur dem Kernel; wer keinen freien Platz bekommt, stellt sich hinten an | sonst könnten Tasks mit fertigen, noch nicht abgeholten Aufträgen den Kernel aussperren — und ohne Reihenfolge ging ein Task unter Last immer wieder leer aus (Fund aus dem Test) |
| 14 | Ausschnitte verweisen nur auf das Gerät, nicht auf den Ausschnitt, aus dem sie entstanden | eine Kette aus tausend `slice` würde sonst beim Freigeben tausendfach rekursiv freigeben und den Kernel-Stack sprengen (Fund aus dem Review) |
| 14 | `flush` als eigene Operation; `notiz` ruft sie nach dem Schreiben auf | mit ausgehandeltem Schreibcache (`VIRTIO_BLK_F_FLUSH`) bestätigt das Gerät Schreibaufträge schon, wenn sie im Cache des Wirts liegen |
| 14 | Sektor außerhalb liefert -1, Gerätefehler -2 — fehlendes Recht oder Puffer außerhalb des Programmspeichers brechen ab | wie bei `recv`: was von Daten abhängt, ist ein Rückgabewert, Programmierfehler sind Abbrüche |
| 14 | Ausschnitte (`slice`) statt Partitionstabelle oder Dateisystem im Kernel | eine Capability, die nur einen Teil zeigt, reicht zum Verteilen; ein Dateisystem kann später ein ganz normales Programm sein |
| 14 | Ausschnitte erben Rechte und Widerrufer | ein Ausschnitt ist nicht mehr wert als das Ganze — wer eine geliehene Platte zerteilt, verliert die Teile beim Widerruf mit (wie `sender`) |
| 14 | `spawn` nimmt das leere Handle als Platzhalter | so liegt die Platte bei `run … +platte` immer in Platz 3, mit oder ohne Katalog in Platz 2 |
| 14 | Platte für die Vorführung beim Start: die letzten 16 Sektoren, darin ein Startzähler | zeigt beim Booten, dass die Platte einen Neustart überlebt, ohne Daten am Anfang der Platte (`notiz`: Sektor 0) zu berühren |
| 15 | Die Welt wird zwischen zwei Scheiben des Schedulers angehalten und ganz geschrieben (kein Copy-on-Write wie bei EROS) | ein Task ist nur Daten — zwischen zwei Anweisungen ist alles stimmig; eine Sicherung dauert wenige Millisekunden |
| 15 | Zwei Bereiche im Wechsel; erst Inhalt + flush, dann Kopf mit Nummer und Prüfsumme + flush | ein Absturz mitten im Schreiben lässt die letzte gute Sicherung stehen; ist die neueste beschädigt, gilt die ältere |
| 15 | Format Feld für Feld mit Objekt-Nummern statt rohe Structs mit Zeigern | Adressen ändern sich bei jedem Start; so kann der Kernel sich ändern, ohne alte Sicherungen zu zerbrechen (nur `VERSION` in ckpt.c, wenn sich das Format ändert) |
| 15 | Programme werden über Name + Prüfsumme des Bytecodes wiedergefunden; hat sich eins geändert, startet die Welt frisch | ein gespeicherter pc in einem anderen Programm wäre Unsinn — und der Verifier kann das nicht prüfen |
| 15 | Ein Task, der `checkpoint` aufruft, wartet, bis der Scheduler gesichert hat — und steht genau so in der Sicherung: geladen bekommt er 2 statt 1 | wie `fork`, nur in der Zeit statt im Raum: dieselbe Stelle kehrt zweimal zurück, und das Ergebnis sagt, in welcher Welt man ist |
| 15 | Die Uhr einer geladenen Welt läuft weiter, wo sie stand (nie zurück); Schlafende behalten ihre Restzeit | sonst sähen Programme negative Zeitspannen (`jobs` rechnet mit Startzeiten) |
| 15 | Platten-Aufträge, die beim Sichern unterwegs waren, werden nach dem Laden noch einmal abgeschickt | der Task wartete noch und sein Puffer ist unverändert — lesen und schreiben dürfen wiederholt werden |
| 15 | Konsole, Platten-Inhalt und Zeit sind Außenwelt und werden nicht zurückgedreht | was seit der letzten Sicherung ausgegeben oder geschrieben wurde, kann nach dem Laden noch einmal geschehen — auch ein Schreibauftrag, der beim Sichern unterwegs war, und dann vielleicht über neuere Daten (EROS sichert deshalb die Plattenseiten mit; void nicht) |
| 15 | Die Vorführung beim Start bekommt einen eigenen Ausschnitt (16 Sektoren), die Shell den Rest des Programmteils | sie läuft bei jedem Start VOR dem Laden der Welt — und schrieb sonst in Sektoren, die einem gesicherten Programm gehören könnten (Fund aus dem Test) |
| 15 | Der Kopf einer Sicherung enthält die Plattengröße; eine andere Größe = keine gültige Sicherung | die Aufteilung hängt von der Größe ab. Grenze: wird die Platte verkleinert, liegen die neuen Sicherungsbereiche dort, wo vorher Programme schreiben durften — wer die Platte vergrößert oder verkleinert, sollte sie mit `make disk-reset` leeren |
| 15 | Gegen verfälschte Programmdaten mit gültiger Prüfsumme hilft keine Prüfung | der Kernel prüft, was er selbst braucht (Rahmen, Blöcke, Handles, Wartezustände) — was im Speicher eines Programms steht, kann er nicht beurteilen. Die Sicherung ist Speicher des Kernels; Programme kommen nicht an sie heran |
| 15 | Die nächste Sicherung kommt immer in den Bereich, der NICHT die letzte gute hält | nach dem Rückfall auf die ältere (die neueste war beschädigt) hätte die Nummern-Regel sonst genau die geladene überschrieben (Fund aus dem Review) |
| 15 | Gescheitertes Laden baut alles wieder ab; Wartezustände, Rahmen, Blöcke und Bindungen werden beim Laden geprüft, dazu ein Fingerabdruck des Formats im Kopf | auch ein Inhalt mit gültiger Prüfsumme kann unsinnig sein (z. B. nach einer Formatänderung ohne neue VERSION) — dann frisch starten statt abstürzen (Test `welt-unsinn`) |
| 15 | Programme bekommen nur die vordere Hälfte der Platte (ein Ausschnitt), die Sicherungen liegen dahinter | mit einer Capability auf einen Ausschnitt kommt kein Programm an die Sicherungen — ohne Sonderregel im Kernel |
| 16 | Strukturen und Felder nur im Programmspeicher (`var`), in Funktionen nur Verweise `&S` und Ausschnitte `[]T` | die VM hat keinen Stapelspeicher, nur Locals für Zahlen und Handles — ein Stapel im Programmspeicher hätte eigene Grenzen und Überläufe gebraucht; so bleibt Rekursion, wie sie ist |
| 16 | Handles, Texte, Ausschnitte, Verweise und `ptr` dürfen nicht in den Speicher | im Speicher wären sie Zahlen, die jeder überschreiben kann: ein Handle wäre fälschbar, ein Verweis zeigte irgendwohin. Ein Verweis entsteht deshalb nur aus `&platz` |
| 16 | Handle-Listen als Kernel-Objekt (wie Nodes in KeyKOS), nicht als Platznummern im Programmspeicher | Platznummern (`slot_of`) gelten nur in der eigenen Tabelle mit ihren 32 Plätzen; eine Liste hält bis zu 256 Handles außerhalb, mit Rechten und Widerrufern, und lässt sich selbst einschränken und weitergeben |
| 16 | `hget` kopiert, statt herauszunehmen; `hput` braucht das Weitergaberecht | eine Liste ist ein Aufbewahrungsort, kein Postfach; was hineinkommt, verlässt die eigene Tabelle — wie bei `send` |
| 16 | Keine Listen in Listen, keine Empfangsenden in Listen | dieselbe Regel wie bei Nachrichten: sonst könnte sich eine Liste über sich selbst (oder über die Schlange ihres eigenen Kanals) am Leben halten und würde nie freigegeben |
| 16 | Platz außerhalb, fehlendes Recht, verbotenes Handle: Abbruch; leerer Platz: das leere Handle | was vom Programm selbst abhängt, ist ein Programmierfehler; ein leerer Platz ist ein ganz normaler Zustand |
| 16 | Kernel-Speicher für Listen ist noch nicht begrenzt (nur über die 32 Plätze jeder Tabelle und die Schlangen der Kanäle) | Kontingente für Kernel-Speicher kommen mit Etappe 17 (Speicherbänke) |
| 16 | Texte und Ausschnitte als Ergebnis: die Länge geht über einen versteckten Platz im Programmspeicher | die VM kennt nur ein Ergebnis pro Funktion; ein Task läuft nie parallel zu sich selbst, also kann niemand den Platz zwischen `return` und dem Lesen überschreiben |
| 16 | Jede Datei ist ein Modul; nur `pub` ist sichtbar; `import "x.vl";` holt die pub-Namen direkt, `import … as m;` nur als `m.name` | Bibliotheken können eigene Hilfsnamen haben, ohne mit Programmen zusammenzustoßen; Mehrdeutigkeit ist ein Fehler beim Benutzen, nicht beim Importieren |
| 16 | Ein Modulname darf wie eine eingebaute Funktion heißen (`text.word` neben `text(p, n)`), sonst sind eingebaute Namen reserviert | ein Modulname steht immer vor einem Punkt, eine Funktion vor einer Klammer; eine Variable `kind` dagegen machte `kind(h)` unlesbar (Altlast aus Etappe 9) |
| 16 | Nur Funktionen, die von `main` aus erreichbar sind, kommen in den Bytecode | Bibliotheken wachsen; die VM erlaubt 256 Funktionen pro Programm |
| 16 | Bis zu 20 Fehler pro Übersetzung (einer pro Funktion), mit Quellzeile, Markierung und Hinweis („meintest du print?“) | nach dem ersten Fehler in einer Funktion stimmen die Typen danach oft nicht mehr — Folgefehler verwirren mehr, als sie helfen |
| 16 | `tools/vbcrun.py`: ein kleiner Nachbau des Interpreters für den Entwicklungsrechner (nur Konsole und Uhr) | `make check-vl` prüft damit, was übersetzte Programme tun, ohne QEMU zu starten — die Boot-Tests prüfen dasselbe noch einmal im echten Kernel |
| 16 | Namen mit `__` sind verboten; der Compiler setzt Modul und Name mit `__` zusammen, Modul-Stämme ohne `__` | sonst konnte eine Funktion `std__print` im Programm die echte `print` aus std.vl ersetzen — vasm nahm einfach die letzte von zwei gleichnamigen (Fund aus Review und Test; vasm lehnt doppelte Namen jetzt ab) |
| 16 | VL prüft vor jedem `cap.call` die Art des Handles (`cap.type`) | dieselbe Operationsnummer bedeutet bei jedem Objekt etwas anderes: `hlen` auf einem Widerrufer legte ihn um, auf der Uhr lieferte es die Zeit (Fund aus dem Test). Nicht bei `send`, `hput` und `cap.callh` — die prüfen schon selbst |
| 16 | Die Verklemmungs-Suche zählt jeden als möglichen Wecker, der irgendein Handle auf das Sendeende hat (auch ohne Schreibrecht, auch in einer Liste mit nur Schreibrecht) | er kann es schließen — ist es das letzte, liefert `recv` -1 und der Wartende wacht auf. Vorher wurde ein Task abgebrochen, den ein `hput(briefkasten, 0, none())` noch geweckt hätte (Fund aus dem Review, Test `briefkasten`) |
| 16 | Höchstens 8192 Plätze in allen Handle-Listen zusammen; `hlist` liefert sonst das leere Handle | ein einziger Task konnte über Listen in Nachrichten fast beliebig viel Kernel-Speicher binden und Sicherungen scheitern lassen (Funde aus Review und Test) — bis Etappe 17 echte Kontingente bringt |
| 16 | Locals aus geschlossenen Blöcken nimmt die nächste Variable desselben VM-Typs, Temporäre leben nur in ihrer Anweisung | die VM erlaubt 255 Locals pro Funktion; vorher bekamen zwei Variablen manchmal denselben Namen (dann lehnte der Verifier das Programm ab, Fund aus dem Review) |
| 17 | Zerstört man eine Bank, endet alles daraus — Tasks werden beendet, Handles auf ihre Objekte überall abgeschnitten | entschieden: wie bei EROS. So ist „Job beenden“ endgültig: auch was ein Kind über Umwege angelegt hat, bleibt nicht übrig |
| 17 | Programme wachsen in ihrem eigenen Speicher (wie `memory.grow` in WebAssembly), nicht über Speicher-Objekte | entschieden: Zugriffe bleiben gewöhnliche Lade- und Speicherbefehle mit derselben Grenzprüfung; nur die Grenze rückt |
| 17 | Abschneiden beim Zerstören über dieselbe Suche wie beim Widerruf (`revoke_cut` mit `cap_cut`: an einem Widerrufer hängend ODER auf ein bestimmtes Objekt) | ein Objekt einer zerstörten Bank verschwindet genau so wie ein widerrufenes Handle — Grabsteine, Aufwecken der Wartenden, Verweise freigeben: alles schon da |
| 17 | Jede Abrechnung hält einen Verweis auf ihre Bank; ein geschlossenes Bank-Handle zerstört nichts | sonst endete ein Job, sobald die Shell versehentlich sein Bank-Handle schließt; zerstört wird nur ausdrücklich |
| 17 | Unter-Bänke sind Obergrenzen, keine Reservierungen: was aus ihnen bezahlt wird, zählt in allen Bänken darüber | zuerst reservierten sie ihre Grenze sofort — dann passten in die Wurzel (so groß wie eine Sicherung) kaum Jobs, und eine zerstörte Bank hielt ihre ganze Reservierung fest, solange jemand ein Handle hatte (Funde aus Review und Test). So macht es auch EROS |
| 17 | Die Wurzel-Bank ist höchstens so groß, wie eine Sicherung fassen kann (90 % plus ein Task); `make run` hat dafür seit Etappe 17 eine 64-MiB-Platte | ein Job mit gewachsenem Speicher ließ sonst jede Sicherung scheitern — für alle (Fund aus Review und Test). Eine alte 8-MiB-Platte geht weiter (Wurzel ~1,9 MiB); `make disk-reset` legt eine neue an |
| 17 | `bank_destroy` beendet zuerst die Tasks, dann erst schneidet es Handles ab | mit den Tasks schließen sich ihre Handles, und was nur sie hielten, ist weg, ohne die Welt abzusuchen — vorher hielten 7000 Widerrufer in Listen den Rechner Sekunden lang an (Fund aus dem Test) |
| 17 | `mem.grow` legt in Verdopplungen an, bezahlt wird nur der benutzbare Teil | Seite für Seite zu wachsen kopierte sonst jedes Mal alles um (quadratisch) und verbrauchte Adressraum im Kernel-Heap (Funde aus Review und Test) |
| 17 | Beim Laden einer Sicherung wird der Baum der Bänke geprüft (Tiefe nimmt nach oben streng ab, jede Bank und jeder laufende Task ist bezahlt), erst dann zählen die Abrechnungen | eine verfälschte Sicherung konnte sonst Kreise einschleusen, an denen sich der Kernel aufhängt (Fund aus dem Review) |
| 17 | Task-Plätze (16) und die Plätze aller Handle-Listen (8192) begrenzen Bänke nicht | beide sind feste Tabellen, kein Speicher; ein Job kann sie belegen, bis er endet — dann gibt die Bank sie mit zurück |
| 17 | Die eigene Bank (oder eine darüber) lässt sich nicht zerstören (-1) | der Aufrufer müsste sich mitten in seiner Anweisung selbst beenden |
| 17 | Bank voll: das leere Handle (wie Etappe 11), `mem.grow` -1, `new [n]T` ein Ausschnitt der Länge 0 | an einer vollen Bank ist nicht das Programm schuld — es soll es erfahren und entscheiden können |
| 17 | `new [n]T` gibt nichts einzeln frei; der Speicher gehört dem Task, bis er endet | eine Freiliste wäre ein eigenes kleines Projekt — und die Bank sorgt schon dafür, dass niemand mehr bekommt, als er darf |
| 17 | Die Wurzel-Bank hat höchstens drei Viertel des freien Speichers beim Start; der Rest bleibt dem Kernel | Treiber, Sicherungen und der Kernel-Heap selbst brauchen auch noch etwas, wenn alle Bänke voll sind |
| 18 | Schubladen sind Sendeenden mit einer Marke, die der Kernel jeder Nachricht beilegt (`sender(rx, marke)`, `badge(rx)`) | entschieden: wie Badges in seL4 und Start-Schlüssel in KeyKOS — der Dienst erkennt unfälschbar, über welches Handle eine Anfrage kam, mit einem einzigen Kanal. Verworfen: ein Kanal pro Schublade (bräuchte Warten auf viele Kanäle), geheime Zahlen in der Nachricht (erratbar) |
| 18 | Marken prägt nur, wer das Empfangsende hat (Leserecht); Kopien (`restrict`, Listen, Nachrichten, `spawn`) behalten sie; Kernel-Nachrichten und `sender(rx)` haben Marke 0 | eine Marke ist Teil des Handles, nicht des Objekts — der Kanal bleibt einer, Verklemmungs-Suche und Widerruf ändern sich nicht |
| 18 | Die Ablage ist ein Programm, kein Kernel-Teil; was sie aufbewahrt, steht in ihren Variablen und einer Handle-Liste | sie muss nichts speichern: die Sicherung der Welt nimmt sie mit. Ein Dateisystem im Kernel bräuchte globale Namen |
| 18 | Marke = Generation << 10 \| Nummer << 2 \| Rechte; eine entfernte Schublade bekommt beim nächsten Anlegen eine neue Generation | alte Handles auf eine entfernte Schublade dürfen nie in einer neuen landen (dasselbe Prinzip wie die Generation im Handle-Wert) |
| 18 | Rechte einer Schublade stehen in der Marke, nicht in den Kernel-Rechten des Sendeendes | ein Sendeende hat nur Schreib- und Weitergaberecht — ob man in der Schublade schreiben darf, entscheidet die Ablage; `nur_lesen` prägt eine Marke ohne Schreibrecht, Unter-Schubladen erben sie |
| 18 | Kein Weg nach oben, keine absoluten Pfade: `schublade(s, name)` geht nur hinunter | wer eine Schublade hat, sieht genau deren Inhalt — wie ein Verzeichnis-Handle in Capsicum/Fuchsia, ohne `..`. Die Shell gibt die Wurzel nie weiter (`+schublade=` ohne Namen ist ein Fehler, Review-Fund) |
| 18 | „Nur lesen“ gilt für die Schublade, nicht für abgelegte Handles: `holen` liefert ein Handle mit den Rechten, mit denen es hineinkam | wie bei Handle-Listen (Etappe 16). Wer eine Schublade (oder gar eine darüber) in eine Schublade legt, gibt sie jedem, der dort lesen darf — einen Weg nach oben gibt es nur, wenn ihn jemand absichtlich hineinlegt (Review-Fund) |
| 18 | Die 128 Einträge und 64 Schubladen teilen sich alle; es gibt kein Kontingent pro Schublade | wie die 16 Task-Plätze: ein Job mit einer beschreibbaren Schublade kann die Ablage füllen (dann `VOLL` für alle), bis jemand aufräumt. Kontingente pro Teilbaum wären der nächste Schritt (Review-Fund) |
| 18 | Texte über 200 Bytes werden in Stücken geschrieben; das erste Stück ersetzt, die weiteren hängen an | nicht atomar: scheitert ein Stück oder schreiben zwei zugleich unter demselben Namen, bleibt ein Teil stehen. Ein Stück hängt nur an, wenn es genau ans Ende passt (Review-Fund) |
| 18 | Bricht die erste Shell ab, ist auch die Ablage weg | endet der Start-Task, beendet der Kernel alle Tasks und die Welt (Etappe 12/15) — die frische Shell startet eine leere Ablage. Wer das vermeiden wollte, müsste die Wurzel-Schublade im Kernel halten (Review-Fund) |
| 18 | `try_send` (eigene Anweisung `chan.trysend`): wartet nie (-2 = Schlange voll); ein widerrufenes Ziel liefert -1, widerrufene Anhänge reisen als Grabstein | die Ablage antwortet an Kanäle ihrer Auftraggeber — wer seine Schlange nie leert oder sein Sendeende mitten in der Anfrage widerruft (oder dessen Job endet), darf sie nicht anhalten oder abbrechen |
| 18 | `hput` mit einem widerrufenen Handle legt einen Grabstein ab, statt abzubrechen | aus demselben Grund: ein Handle, das ein Fremder gibt, kann zwischen Prüfen und Ablegen widerrufen werden |
| 18 | Jeder Aufruf von `schublade.vl` legt einen eigenen Antwort-Kanal an (die Stücke eines langen Textes teilen ihn); der Auftraggeber schließt sein Sendeende sofort | stirbt die Ablage, liefert `recv` -1 statt ewig zu warten; Antworten können nicht durcheinandergeraten |
| 18 | Feste Größen: 128 Einträge, 64 Schubladen, Namen bis 32 Bytes, Texte bis 1024 Bytes (in Stücken zu 200 Bytes übertragen) | Strukturen liegen in `var`, die VM hat keinen freigebbaren Heap — die Bank der Ablage (1 MiB) ist damit nie in Gefahr |
| 18 | Handles in der Ablage überleben das Ende des Jobs nicht, aus dessen Bank ihr Objekt bezahlt ist | die Shell zerstört die Bank eines Jobs — das Sendeende von `klingel` wird in der Ablage zum Grabstein (`ablage treff` zeigt „widerrufen“). Wer etwas Dauerhaftes ablegen will, legt es aus einer Bank an, die bleibt |
| 18 | Die Shell startet die Ablage einmal pro Welt (erste Shell, eigene Bank aus der Wurzel) | danach lebt sie mit der Welt weiter — `ende` beendet sie mit allem anderen. Sie belegt einen der 16 Task-Plätze (`grenzen` schafft jetzt 13 statt 14) |
| 19 | Der Kernel kennt nur Ethernet-Rahmen; ARP, IPv4, ICMP und UDP sind ein VL-Programm (`programs/netz.vl`) | "Treiber im Kernel, Protokoll als Programm": ein Fehler im Protokoll trifft nur diesen Dienst, nicht den Kernel. Und die Rechte sind Handles: wer keinen Zugang hat, hat kein Netz; `+netz=7` gibt einen, der nur Port 7 öffnen kann |
| 19 | Nur der Netz-Dienst hat die Netzkarte: die Shell bekommt sie in Platz 8, gibt sie beim Start an ihn weiter und schließt ihr eigenes Handle | sonst könnte die Shell (oder wem sie die Karte gibt) Rahmen mit fremden Absendern schicken oder alles mitlesen. Bricht der Dienst ab, ist das Netz bis zum nächsten frischen Start weg (wie bei der Ablage) |
| 19 | `nic.recv` und `nic.send` warten nie; "Rahmen da" kommt per `notify` als Nachricht — eine, bis sie abgeholt ist | der Dienst wartet mit EINEM `recv` auf Rahmen und auf Anfragen der Programme (wie die Shell auf Jobs und Strg+C). Der Kernel schickt die nächste erst, wenn keine mehr im Kanal wartet: ein beschäftigter Dienst wird nicht zugeschüttet |
| 19 | 32 Empfangs- und 16 Sendepuffer à 2 KiB; sind sie voll, verwirft das Gerät (empfangen) bzw. `send` liefert -2 | Ethernet darf verlieren — wer zuverlässig will, wiederholt (ping zählt, was ankommt). Ein Kernel, der für einen langsamen Dienst Rahmen aufstaut, wäre ein Speicherleck von außen |
| 19 | Feste Adresse 10.0.2.15/24, Gateway 10.0.2.2, kein DHCP (bis Etappe 21; seit 22: DHCP) | so richtet QEMU sein "user"-Netz ein. DHCP wäre ein eigenes kleines Programm (UDP 67/68) — der nächste Schritt, wenn void in anderen Netzen laufen soll |
| 19 | Datagramme höchstens 248 Bytes (bis Etappe 21; seit 22: 1472); IP-Teilstücke werden verworfen, wir senden mit "nicht zerteilen" | ein Datagramm reist als eine Nachricht (256 Bytes, 6 davon für den Absender). Größere bräuchten Stücke wie bei der Ablage — für ping, Echo und kleine Dienste reicht es |
| 19 | Zugang und Port sind Sendeenden mit Marke (Zugang: erlaubter Port << 2 \| 1; Port: Generation << 10 \| Nummer << 2 \| 2) | wie Schubladen (Etappe 18): nur der Dienst kann prägen, der Kernel legt die Marke jeder Nachricht bei. Ein geschlossener Port zählt seine Generation hoch — alte Port-Handles senden ins Leere |
| 19 | Ports werden frei auf `schliessen`, wenn der Liefer-Kanal abgeschnitten ist (der Job endete), wenn ein Datagramm ihn tot findet — oder wenn ein Port gebraucht wird: dann fragt der Dienst jeden Liefer-Kanal mit einer leeren Nachricht (`ip.empfangen` überspringt sie) | der Dienst kann nicht wissen, wann ein Programm sein Empfangsende fallen lässt; ohne Nachfrage hielte ein Programm, das 16 Ports öffnet und geht, alle für immer (Test-Fund). Die Probe nur bei Bedarf: sie landet bei jedem Empfänger |
| 19 | Den eigenen Kanal (einen Zugang oder Port) nimmt der Dienst nicht als Antwort- oder Liefer-Kanal — neue Anweisung `chan.owns` (VL `sends_to(h, rx)`) | sonst läse er seine eigenen Lieferungen als Anfragen mit der Marke des Fremden (ein Datagramm von 3.x.x.x schlösse einen fremden Port), und der Port bliebe für immer belegt — auch über `sichern` hinweg (Test-Fund) |
| 19 | Ein Ping wird höchstens 3 s gemerkt (`ip.PING_MAX_MS`); sind alle 8 Plätze belegt, verdrängt ein neuer den ältesten | wer ins Leere pingt, soll die anderen nicht aussperren (Review- und Test-Fund) |
| 19 | Keine Antwort an Absender 0.0.0.0, "an alle" oder Gruppen; 10.0.2.255 geht ohne ARP an alle | RFC 1122 — sonst ginge ein Echo an alle (Verstärker), Review- und Test-Fund |
| 19 | `recv_for(rx, puffer, max, ms)`: recv mit Frist (-3 = Zeit um); die Frist übersteht das Sichern | ping braucht eine Zeitgrenze und der Dienst ARP-Wiederholungen — ohne eine zweite Art zu warten. Für die Verklemmungs-Suche ist ein `recv_for` immer weckbar (die Zeit läuft ab) |
| 19 | Rahmen, die beim Sichern unterwegs waren, sind nach dem Laden verloren; die Bindung der Netzkarte und der Dienst (mit seiner Nachbar-Tabelle) bleiben | das Netz ist Außenwelt, wie Konsole und Platte. Nach dem Laden läuft der Dienst weiter; ARP und ping wiederholen sich ohnehin |
| 19 | Ein Paket mit 0 Bytes (nur über `-netdev dgram` möglich) legt QEMUs Empfang still | eine QEMU-Eigenheit: virtio-net nimmt "0 Bytes" an, QEMU liest das als "später noch einmal". Echte Ethernet-Rahmen sind nie leer; der Fuzz-Test in `make test` schickt deshalb mindestens 1 Byte |
| Kern | Pro Marke höchstens die halbe Schlange eines Kanals (4 von 8 Plätzen) | ein Dienst bekommt von vielen über EINEN Kanal; wer ohne Pause sendet, nahm sonst jeden frei werdenden Platz, und die anderen kamen nie dran (Fund aus dem Test zu Etappe 20, gui-dev). Gilt für Ablage und Netz-Dienst genauso |
| 22 | Eine Kanal-Nachricht fasst 1536 Bytes (vorher 256), der Platz steckt weiter fest im Kanal (8 × 1536) | ein Datagramm reist als EINE Nachricht: DHCP-Antworten sind 300–548 Bytes, DNS bis 512, TCP-Segmente (Etappe 24) bis 1460. Ein Kanal kostet dafür ~15 statt ~3 KiB aus seiner Bank (Speicher erst beim Senden anzulegen hieße: `send` kann an einer vollen Bank scheitern; Stücke in VL: höchstens ~1000 Bytes wegen der Schlange). Entschieden mit dem Nutzer |
| 22 | Der Netz-Dienst startet ohne Adresse; setzen kann sie nur, wer das **Konfig-Handle** hat (Marke 3, einmal geprägt) — die Shell gibt es dem DHCP-Client und behält es nicht | die Adresse ist Macht über das ganze Netz: wer sie setzt, lenkt alle Pakete um. Ein gewöhnlicher Zugang kann es nicht (`netzprobe` prüft das). Ohne Adresse geht nur UDP an alle — genau, was DHCP braucht |
| 22 | DHCP als eigenes Programm mit einem Zugang nur für Port 68, statt im Netz-Dienst; der Netz-Dienst bekommt die Dauer mit und vergisst die Adresse selbst, wenn sie abläuft | der Dienst bleibt klein; ein Fehler im DHCP-Client nimmt nur die Adresse (spätestens, wenn sie abläuft), nicht das Netz. T1 unter 10 s glauben wir dem Server nicht (sonst verlängert der Client ohne Pause); unbrauchbare Antworten (ohne Server-Kennung, falsche Adresse, fremder Server) zählen nicht, und ein DISCOVER geht höchstens alle 2–32 s hinaus; ein unbrauchbares Gateway oder einen unbrauchbaren DNS-Server lassen wir weg, statt die Adresse abzulehnen. Offen: keine ARP-Probe auf Doppelbelegung vor dem Benutzen (kein DECLINE). Wir bitten um Antworten "an alle" (Broadcast-Bit), weil wir vor dem ACK keine Unicast-Adresse annehmen |
| 22 | DNS als Dienst mit eigenem Zugang (`+namen`), nicht als Bibliothek, die selbst Port 53 fragt | Namen auflösen soll auch ein Programm dürfen, das sonst kein Netz hat; das Gedächtnis (TTL) teilen alle; fälschen muss man gegen zufällige Kennung + zufälligen Port (alle 32 Fragen ein neuer) + passende Frage. Jedes Programm bekommt einen eigenen Namen-Zugang (eigene Marke, `nm.zugang`) und höchstens 4 der 8 offenen Fragen. Anfragen der Programme und Antworten vom Netz kommen auf EINEM Kanal an, die Marke unterscheidet sie (`ip.oeffnen_an`). Offen: das Gedächtnis (32 Einträge) kann ein Programm mit vielen Namen verdrängen |
| 22 | Nur A-Einträge (IPv4), und nur solche, die ein Ziel sein können (nicht 0.x, 127.x, Gruppen, "an alle"); kein TCP-Rückfall bei abgeschnittenen Antworten, "gibt es nicht" 10 s gemerkt | void kann nur IPv4 und hat kein "lokal"; Antworten bis 1472 Bytes passen fast immer (größere kommen in IP-Teilstücken, die der Netz-Dienst verwirft) |
| 22 | Mit Frist beendet eine Probe des Netz-Dienstes (leere Nachricht) das Warten in `ip.empfangen` mit `ZEIT`; Proben gibt es höchstens einmal pro Sekunde | vorher fing die Frist mit jeder Probe von vorn an — wer immer wieder einen belegten Port verlangte, hielt so den DHCP-Client vom Verlängern ab (Fund aus dem Test) |
| 22 | Nach dem Laden einer Sicherung gilt die alte Adresse weiter, bis DHCP sie bei T1 verlängert; hat die Karte dann eine andere MAC, beginnt der Client von vorn | die Welt läuft einfach weiter (die Uhr auch); in QEMUs user-Netz ist es dieselbe Adresse. Sofort zu merken bräuchte eine Meldung "Karte neu" an den DHCP-Client |
| Kern | Geräte-Ereignisse laufen über eine gemeinsame "Ereignisquelle" in event.c | eine Bindung pro Quelle, eine Nachricht unterwegs, Widerruf und Sicherung an einer Stelle — Etappe 19 hatte das nur für die Netzkarte |
| 21 | Programme aus Bytes baut, wer den Katalog hat (`program(katalog, name, bytes)`, Katalog-Operation `build`, Leserecht wie `open`) | Sicherheit kommt vom Verifier und von den Handles, nicht von der Herkunft des Codes (wie bei Singularity): ein gebautes Programm bekommt nur, was sein Erbauer ihm gibt. Aber ein Programm-Handle ist das Recht, Tasks zu starten — und das war bisher an den Katalog gebunden (`+katalog`). Zuerst ging Bauen ohne Recht; dann hätte jeder Job die 16 Task-Plätze füllen können (Fund aus dem Review). Jetzt gilt wie vorher: ohne Katalog keine Tasks |
| 21 | Ein Programm-Objekt kostet ~5× seine Größe (Kopie + 4 Bytes Sprungziel pro Code-Byte + Tabellen) und wird vor dem Prüfen abgerechnet | der Verifier braucht schon Kernel-Speicher; mit 3× und erst danach abgerechnet hätte ein Job mit großer Bank den Kernel-Heap leeren können (Fund aus dem Review) |
| 21 | Gelieferte Programme liegen als DATEN in der Ablage (Schublade `programme`), nicht als Programm-Handles | so bezahlt sie die Ablage (ein Handle wäre aus der Bank des Jobs der annahme bezahlt und mit ihm weg), man sieht sie mit `ablage`, entfernt sie mit `weg` — und es ist dasselbe Werkzeug wie für Texte. Preis: der Verifier läuft bei jedem Start; was in der Ablage liegt, könnte ja jemand geändert haben, der dort schreiben darf |
| 21 | Die Bytes holt ein eigener Task (`lader`) in der Bank des neuen Jobs | ein Task kann Speicher nicht einzeln freigeben: die Shell würde mit jedem Start wachsen. Der lader endet, sein Speicher geht an die Bank zurück; das Programm-Objekt ist aus derselben Bank bezahlt und endet mit dem Job |
| 21 | Annehmen ist Absicht: ohne laufende `annahme` kommt nichts herein, und sie bekommt nur Netz (Port 21), Katalog (lesen) und ihre Schublade | Code aus dem Netz soll niemand bekommen, der es nicht will. Die annahme kann selbst nichts starten; eingebaute Namen lehnt sie ab (`run` sucht ohnehin zuerst im Katalog — ein geliefertes Programm verdeckt nie ein eingebautes) |
| 21 | Protokoll "Stopp und warte": jedes Stück (224 Bytes) wird bestätigt, Unbestätigtes nach 0,3 s wiederholt; Stücke nur vom Absender des Anfangs; die Antwort auf das Ende erst nach Verifier und Ablage | einfach und robust gegen verlorene und doppelte Datagramme (eine Nachricht im Netz-Dienst hat 248 Bytes). Schnell genug für kleine Programme (40 KB in ~2,5 s); ein Fenster wäre etwas für Etappe 23 |
| 21 | Programmnamen, die nicht aus dem Archiv kommen: 1–40 sichtbare ASCII-Zeichen, kein `/`, kein Leerzeichen (Kernel), in der Ablage höchstens 32 | Namen landen in `ps`, `jobs` und Fehlermeldungen auf der Konsole — Escape-Sequenzen darin könnten die Anzeige fälschen |
| 21 | Ablage: die Daten aller Einträge liegen lückenlos in einer wachsenden "Halde" (gewachsener Speicher); wächst ein Eintrag, der nicht hinten liegt, rückt er ans Ende; Entferntes wird zusammengeschoben; Einträge bis 256 KiB, Stellen im Protokoll 32 Bit | VL kann Speicher nicht freigeben, aber wiederverwenden: so bleibt nie ein Loch, und die Ablage braucht nur so viel Speicher, wie Daten da sind (vorher: 128 feste Fächer à 1 KiB). Offen (Etappe 23): ein Kontingent pro Schublade — heute kann jeder mit Schreibrecht die gemeinsame Halde füllen; abwechselndes Anhängen an zwei große Einträge kopiert viel um |
| 21 | Ersetzen in der Ablage ist nicht atomar (Stücke à 200 Bytes); scheitert das Ablegen eines gelieferten Programms, entfernt die annahme das halbe | ein abgeschnittenes Programm sähe sonst in `ls` wie geliefert aus. Eine ältere Version gleichen Namens ist dann allerdings auch weg — für atomares Ersetzen bräuchte die Ablage "umbenennen" |
| 21 | Der Assembler lässt Datensegmente aus lauter Nullen weg | der Programmspeicher beginnt ohnehin mit Nullen; große `var`-Felder machten Dateien riesig (die Ablage: 150 KB -> 9 KB) — wichtig, seit Programme übers Netz reisen und in der Ablage liegen |
| 21 | Sicherung (Format 7): gebaute Programme mit Name und Bytes, Katalog-Programme wie bisher mit Name und Prüfsumme; beim Laden prüft der Verifier gebaute Programme noch einmal | ein gebautes Programm steht nirgends sonst. Was in die Welt kommt, geht immer durch den Verifier — auch aus einer Sicherung, deren Prüfsumme zufällig passt |
| 6 | Objekttypen werden erst zur Laufzeit geprüft (`cap.call` auf falschem Objekt = Laufzeitfehler) | der Verifier kennt nur "Handle", nicht welche Art — das hält das Typsystem klein |
