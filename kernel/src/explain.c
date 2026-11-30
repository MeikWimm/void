#include <stdarg.h>
#include <stdint.h>
#include "explain.h"
#include "boot.h"
#include "console.h"
#include "cpu.h"
#include "font.h"
#include "heap.h"
#include "acpi.h"
#include "apic.h"
#include "idt.h"
#include "keyboard.h"
#include "timer.h"
#include "vm.h"
#include "vmboot.h"
#include "cap.h"
#include "task.h"
#include "revoke.h"
#include "hlist.h"
#include "bank.h"
#include "chan.h"
#include "pci.h"
#include "blk.h"
#include "disk.h"
#include "net.h"
#include "nic.h"
#include "gfx.h"
#include "mouse.h"
#include "term.h"
#include "input.h"
#include "ckpt.h"
#include "io.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "pmm.h"
#include "serial.h"
#include "vmm.h"

static bool enabled;
static bool skip_rest;      // "q" gedrückt: ohne weitere Seiten zu Ende booten

/* ===== Seitenaufbau ======================================================== */

static const char *const titles[PH_COUNT] = {
    [PH_FIRMWARE] = "Vor void: Firmware und Limine",
    [PH_ENTRY]    = "_start: der erste eigene Befehl",
    [PH_GDT]      = "GDT und TSS: Segmente und Notfall-Stacks",
    [PH_IDT]      = "IDT: wohin die CPU bei Fehlern springt",
    [PH_BOOTINFO] = "Limines Antworten: die Speicherkarte",
    [PH_CONSOLE]  = "Bildschirm: Pixel und Schrift",
    [PH_PMM]      = "PMM: wer hat welche physische Seite?",
    [PH_VMM]      = "VMM: eigene Seitentabellen",
    [PH_RECLAIM]  = "Bootloader-Speicher zurückholen",
    [PH_HEAP]     = "Heap: kmalloc und kfree",
    [PH_OUTPUT]   = "Ausgabe: Ring und Schattenbild",
    [PH_SELFTEST] = "Selbsttest der Speicherverwaltung",
    [PH_ACPI]     = "ACPI: die Hardware-Beschreibung der Firmware",
    [PH_APIC]     = "Interrupt-Controller: PIC aus, APIC an",
    [PH_TIMER]    = "Timer: drei Uhren und eine Messung",
    [PH_KEYBOARD] = "Tastatur: vom Tastendruck zum Zeichen",
    [PH_PCI]      = "PCI und virtio-blk: Geräte finden, eine Platte ansprechen",
    [PH_VM]       = "VM: Programme prüfen und ausführen",
    [PH_CAPS]     = "Capabilities: was ein Programm darf",
    [PH_TASKS]    = "Tasks ohne fork: der Scheduler",
    [PH_CHANNELS] = "Kanäle: Nachrichten mit Text und Handles",
    [PH_REVOKE]   = "Widerruf: Handles verleihen und zurücknehmen",
    [PH_HLIST]    = "Handle-Listen: ein Schlüsselbund im Kernel",
    [PH_BANK]     = "Speicherbänke: wer anlegt, bezahlt",
    [PH_ABLAGE]   = "Die Ablage: Schubladen statt Dateien",
    [PH_DISK]     = "Die Platte als Capability: Ausschnitte und Rechte",
    [PH_NET]      = "Die Netzkarte: der Kernel bewegt nur Rahmen",
    [PH_GFX]      = "Grafik: Leinwände, Bildschirm, Zeiger",
    [PH_PERSIST]  = "Persistenz: die ganze Welt überlebt den Neustart",
    [PH_SHELL]    = "Die Shell: Rechte an der Kommandozeile",
    [PH_DONE]     = "Zusammenfassung",
};

/* Stabile Namen der Phasen für den Viewer (die Nummern verschieben sich, wenn Phasen dazukommen). */
static const char *const keys[PH_COUNT] = {
    [PH_FIRMWARE] = "firmware", [PH_ENTRY] = "entry", [PH_GDT] = "gdt", [PH_IDT] = "idt",
    [PH_BOOTINFO] = "bootinfo", [PH_CONSOLE] = "console", [PH_PMM] = "pmm", [PH_VMM] = "vmm",
    [PH_RECLAIM] = "reclaim", [PH_HEAP] = "heap", [PH_OUTPUT] = "output", [PH_SELFTEST] = "selftest", [PH_ACPI] = "acpi",
    [PH_APIC] = "apic", [PH_TIMER] = "timer", [PH_KEYBOARD] = "keyboard", [PH_PCI] = "pci", [PH_VM] = "vm", [PH_CAPS] = "caps", [PH_TASKS] = "tasks", [PH_CHANNELS] = "channels", [PH_REVOKE] = "revoke", [PH_HLIST] = "hlist", [PH_BANK] = "bank", [PH_ABLAGE] = "ablage", [PH_DISK] = "disk", [PH_NET] = "net", [PH_GFX] = "gfx", [PH_PERSIST] = "persist", [PH_SHELL] = "shell", [PH_DONE] = "done",
};

/* Einleitungstext jeder Seite — auch der HTML-Viewer bekommt ihn (explain_export). */
static const char *const intros[PH_COUNT] = {
    [PH_FIRMWARE] =
        "Bevor der erste Befehl von void läuft, ist schon viel passiert:\n"
        "  1. Die Firmware (BIOS oder UEFI) prüft die Hardware und lädt den Bootloader Limine vom Boot-Medium.\n"
        "  2. Limine bringt die CPU in den 64-Bit-\"Long Mode\" (unter BIOS aus dem alten 16-Bit-Modus heraus;\n"
        "     unter UEFI läuft die Firmware schon in 64 Bit). Long Mode geht nur mit Paging — also baut Limine\n"
        "     eigene Seitentabellen: den Kernel nach 0xffffffff80000000, den ganzen RAM als \"HHDM\".\n"
        "  3. Limine lädt void.elf Segment für Segment (mit den Rechten aus dem Linker-Skript), beantwortet\n"
        "     die Requests in boot.c (Speicherkarte, Framebuffer, ...) und springt nach _start.\n"
        "Hineinsehen können wir in diese Schritte nicht — aber den Zustand prüfen, in dem Limine die CPU übergibt:\n",
    [PH_ENTRY] =
        "_start (entry.S) ist der Einstiegspunkt aus dem Linker-Skript. Er macht nur vier Dinge:\n"
        "  1. Limines Stack-Zeiger merken (damit wir ihn hier zeigen können),\n"
        "  2. auf einen eigenen Stack wechseln — Limines Stack liegt in Speicher, den wir später\n"
        "     zurückholen und neu vergeben; der Boden würde uns unter den Füßen weggezogen,\n"
        "  3. rbp = 0 setzen: dort endet jeder Stack-Trace,\n"
        "  4. kmain() aufrufen — ab hier ist alles C.\n",
    [PH_GDT] =
        "Die GDT stammt aus der Zeit der Segmentierung. Im 64-Bit-Modus haben Segmente keine Basis und\n"
        "keine Grenze mehr — die CPU verlangt aber trotzdem einen Code- und einen Daten-Eintrag, und das\n"
        "TSS (mit den Notfall-Stacks) wird ebenfalls hier eingetragen. void braucht nur Ring 0: Programme\n"
        "laufen später in einer VM, nicht im User-Modus der CPU. Limines GDT lag in Bootloader-Speicher.\n",
    [PH_IDT] =
        "Die IDT hat 256 Einträge, einen pro Vektor: 0–31 sind CPU-Fehler (Exceptions), ab 32 kommen in\n"
        "Etappe 4 die Hardware-Interrupts. Jeder Eintrag zeigt auf einen kleinen Assembler-Stub (isr.S):\n"
        "der sichert alle Register, baut ein einheitliches \"Interrupt-Frame\" und ruft interrupt_dispatch()\n"
        "in C auf. Vorher gab es gar keine IDT (Limine übergibt IDTR = 0): jeder Fehler wäre zum Triple Fault\n"
        "geworden — der PC startet dann ohne jede Meldung neu.\n",
    [PH_BOOTINFO] =
        "Limine hat die Requests aus boot.c beantwortet. Die Antworten liegen aber in Bootloader-Speicher,\n"
        "den wir bald neu vergeben — deshalb kopiert boot_init() alles, was wir brauchen. Das Wichtigste\n"
        "ist die Speicherkarte: welche physischen Adressen RAM sind, welche frei, welche belegt, und wo\n"
        "Geräte liegen. Die Firmware erzeugt sie; Limine ergänzt, was er selbst belegt hat.\n",
    [PH_CONSOLE] =
        "Der Bildschirm ist einfach Speicher: Limine hat einen Grafikmodus eingestellt und sagt uns, wo der\n"
        "\"Framebuffer\" liegt. Pixel (x, y) steht bei Adresse + y * pitch + x * 4. Text gibt es nicht —\n"
        "console.c malt jedes Zeichen Pixel für Pixel aus einer eingebauten 8x16-Schrift (Terminus).\n"
        "Dieselben Bytes gehen auch an die serielle Schnittstelle, deshalb sieht das Terminal dasselbe.\n",
    [PH_PMM] =
        "Der PMM (Physical Memory Manager) führt Buch über jede physische 4-KiB-Seite: in einer Bitmap mit\n"
        "1 Bit pro Seite (1 = belegt, 0 = frei), dazu eine zweite, die sich merkt, welche Seiten er überhaupt\n"
        "verwaltet. Am Anfang ist alles belegt; dann werden nur die Bereiche freigegeben, die die Speicherkarte\n"
        "als \"frei\" meldet. Bootloader-Speicher bleibt belegt: CR3 zeigt noch auf Limines Seitentabellen,\n"
        "und die liegen dort. Seite 0 wird nie vergeben (0 heißt \"kein Speicher\").\n",
    [PH_VMM] =
        "Jede Adresse, die der Kernel benutzt, ist virtuell. Die CPU übersetzt sie über 4 Stufen von\n"
        "Tabellen (PML4 -> PDPT -> PD -> PT) in eine physische Adresse; CR3 zeigt auf die oberste. Limine\n"
        "hat großzügige Tabellen gebaut (vieles ist beschreibbar UND ausführbar). void baut eigene: jedes\n"
        "Kernel-Segment mit passenden Rechten (W^X: nie W und X zugleich), RAM ohne X, Guard-Seiten ungemappt.\n"
        "Dann: CR3 umschalten. Limines Tabellen existieren noch — nur deshalb können wir sie hier vergleichen.\n",
    [PH_RECLAIM] =
        "Jetzt benutzt void nichts mehr, was Limine gehört: eigener Stack (Schritt 2), eigene GDT und IDT\n"
        "(3, 4), kopierte Antworten (5), eigene Seitentabellen (8). Erst JETZT darf der Bootloader-Speicher an\n"
        "den PMM — vorher hätten wir uns die eigenen Seitentabellen oder den Stack unter den Füßen weggezogen.\n"
        "Limines Tabellen sind damit Geschichte; die Vergleichsspalte aus Schritt 8 gäbe es jetzt nicht mehr.\n",
    [PH_HEAP] =
        "kmalloc ist zweigeteilt. Kleine Objekte (bis 1 KiB) kommen aus \"Slabs\": eine Seite voller gleich\n"
        "großer Fächer (16, 32, ... 1024 Byte), angesprochen über die HHDM. Große Objekte bekommen eigene\n"
        "Seiten im Heap-Bereich, rechtsbündig vor einer ungemappten Guard-Seite — wer über das Ende schreibt,\n"
        "löst sofort einen Page Fault aus. Hier ein echtes Beispiel, gerade eben angelegt:\n",
    [PH_OUTPUT] =
        "Jede Ausgabe geht auf zwei langsame Geräte: die serielle Schnittstelle (87 µs pro Zeichen) und den\n"
        "Bildschirm. Liefe das mit gesperrten Interrupts, hielte eine lange Zeile den Timer auf — mehr als\n"
        "10 ms, und ein Tick ginge verloren. Deshalb zwei Schritte:\n"
        "  1. kprintf formatiert in einen Ring im RAM. Nur das (Mikrosekunden) geschieht mit gesperrten\n"
        "     Interrupts, damit kein Handler mitten in eine Zeile schreibt.\n"
        "  2. Den Ring leeren, mit eingeschalteten Interrupts. Ein Handler, der etwas ausgibt, reiht es nur\n"
        "     ein; wer gerade leert, nimmt es mit. In der Panic geht alles wieder direkt hinaus.\n"
        "Und ab jetzt (es gibt einen Heap) zeichnet die Konsole in ein Schattenbild im RAM. Framebuffer-\n"
        "Speicher lässt sich schnell beschreiben, aber nur sehr langsam lesen — Scrollen musste bisher den\n"
        "ganzen Bildschirm lesen. Jetzt sind die Zeilen des Schattenbilds ein Ring (Scrollen = \"oben\" eine\n"
        "Zeile weiter), und auf den Bildschirm kommen nur geänderte Stellen.\n",
    [PH_SELFTEST] =
        "mm_selftest() prüft bei jedem Start, ob die Speicherverwaltung tut, was sie verspricht:\n"
        "  - PMM: 64 Seiten holen, keine doppelt, Muster schreiben und prüfen, alles zurückgeben\n"
        "  - Seitentabellen: W^X für jedes Kernel-Segment, Guard-Seite ungemappt, NULL ungemappt,\n"
        "    Unsinn wird von vmm_map abgelehnt\n"
        "  - Heap: unmögliche Größen ergeben NULL, Klassengrenzen, 2000 große Zyklen ohne Leck,\n"
        "    viele zufällige Objekte ohne Überlappung — und die Bilanz geht auf die Seite genau auf\n"
        "Ein Fehler hier wäre eine Kernel-Panic mit Stack-Trace.\n",
    [PH_ACPI] =
        "Woher weiß ein Betriebssystem, welche Hardware es gibt? Bei PCs beschreibt die Firmware das in den\n"
        "ACPI-Tabellen. Limine gibt uns die Adresse der RSDP; die zeigt auf eine Liste aller Tabellen. Jede hat\n"
        "eine Signatur aus 4 Buchstaben und eine Prüfsumme (alle Bytes zusammen ergeben 0). void braucht vorerst\n"
        "nur die MADT (Signatur \"APIC\"): welche CPUs es gibt, wo die Interrupt-Controller liegen und welche\n"
        "alten Interrupt-Leitungen auf andere umgebogen sind (\"Interrupt Source Overrides\").\n",
    [PH_APIC] =
        "Ein Interrupt ist die Art, wie ein Gerät die CPU unterbricht: \"Taste gedrückt!\", \"Zeit um!\".\n"
        "Der PC von 1981 hatte dafür den 8259-PIC; heute gibt es pro CPU einen Local APIC und für die Geräte\n"
        "einen I/O APIC. Der Weg eines Tastendrucks:\n"
        "  Tastatur -> I/O APIC (Leitung -> Vektor) -> Local APIC -> CPU -> IDT[Vektor] -> isr.S -> Handler -> EOI\n"
        "EOI (\"End of Interrupt\") sagt dem Local APIC: erledigt, der nächste darf kommen. Den alten PIC legt\n"
        "void auf harmlose Vektoren um (er meldet sich sonst auf 8–15, mitten in den CPU-Exceptions) und\n"
        "maskiert ihn komplett.\n",
    [PH_TIMER] =
        "Ein PC hat mehrere Uhren. Der PIT von 1981 ist langsam, aber seine Frequenz ist genau bekannt:\n"
        "1.193.182 Hz. Der TSC zählt CPU-Takte — sehr fein, aber wie schnell, verrät niemand. Der Timer im\n"
        "Local APIC kann Interrupts auslösen, seine Frequenz ist ebenfalls unbekannt. Also: PIT auf 10 ms\n"
        "stellen, währenddessen TSC und APIC-Timer mitzählen lassen — und schon kennen wir beide Frequenzen.\n"
        "Danach löst der APIC-Timer 100-mal pro Sekunde einen Interrupt aus, und alle Zeiten im Trace sind\n"
        "ab jetzt in Mikrosekunden statt Takten.\n",
    [PH_KEYBOARD] =
        "Die Tastatur schickt keine Buchstaben, sondern Scancodes: eine Nummer pro Taste, beim Drücken\n"
        "(\"make\") und beim Loslassen (\"break\" = make + 0x80). Manche Tasten (Pfeile, AltGr) schicken\n"
        "vorher 0xE0. Der PS/2-Controller meldet jedes Byte über IRQ 1; der Handler in keyboard.c liest es\n"
        "von Port 0x60 und übersetzt es — je nachdem, ob Shift, AltGr oder Caps Lock gerade gedrückt sind —\n"
        "über Tabellen mit deutschem Layout in ein Zeichen (auch ä, ö, ü, ß).\n",
    [PH_VM] =
        "Jetzt das Herzstück von void: Programme laufen nicht direkt auf der CPU, sondern in einer kleinen\n"
        "virtuellen Maschine im Kernel. Bevor eines startet, prüft der Verifier den GANZEN Code: jede\n"
        "Anweisung bekannt, an jeder Stelle die richtigen Typen auf dem Stapel, Sprünge nur zu Blockgrenzen,\n"
        "Handles nie aus Zahlen gebaut. Was durchkommt, kann nur seinen eigenen Speicher anfassen und nur\n"
        "über die Handles nach draußen, die man ihm gegeben hat — ohne Ring 3 und ohne eigene Seitentabellen\n"
        "(die Idee stammt aus Singularity). Fehler zur Laufzeit beenden nur das Programm, nie den Kernel.\n",
    [PH_CAPS] =
        "In void gibt es keine Dateinamen wie /dev/console und keine Benutzer-IDs. Ein Programm kann nur\n"
        "benutzen, wofür es ein Handle hat: einen Eintrag in SEINER Handle-Tabelle mit einem Kernel-Objekt\n"
        "und Rechten (lesen, schreiben, weitergeben). Rechte kann man abgeben (cap.restrict), aber nie\n"
        "dazubekommen. Ein Handle-Wert enthält Platz UND Generation: wird ein Platz geschlossen und neu\n"
        "vergeben, passen alte Kopien nicht mehr. So entstehen keine Zugriffe \"aus Versehen\" auf fremde Objekte.\n",
    [PH_TASKS] =
        "Unix erzeugt neue Prozesse mit fork: eine Kopie des Erzeugers mit ALLEM, was er hat. void macht\n"
        "es umgekehrt: task.spawn startet ein Programm leer, nur mit den Handles, die man ausdrücklich\n"
        "mitgibt — und jedes davon braucht das Recht \"weitergeben\". Der Scheduler wechselt reihum; der\n"
        "Timer setzt 100-mal pro Sekunde ein Flag, und der Interpreter gibt beim nächsten Befehl ab. Ein\n"
        "Programm kann das nicht verhindern (präemptiv), und ein Wechsel kostet fast nichts: der ganze\n"
        "Zustand eines Tasks steckt in seiner VM-Struktur. Wer wartet (Taste, Zeit, anderer Task), schläft.\n",
    [PH_CHANNELS] =
        "Tasks reden über Kanäle miteinander. Ein Kanal hat ein Empfangsende (chan.new) und beliebig\n"
        "viele Sendeenden (sender). Eine Nachricht trägt bis zu 256 Bytes und bis zu 4 Handles — so\n"
        "verteilt man Rechte: der Auftraggeber legt dem Dienst das Sendeende seines Antwortkanals bei,\n"
        "und der Dienst antwortet genau dorthin. Es gibt keine globalen Namen, keine Prozess-IDs zum\n"
        "Adressieren: wer kein Handle bekommen hat, kann niemanden erreichen. Ist die Schlange voll,\n"
        "wartet der Sender; ist sie leer, der Empfänger; gibt es keinen Sender mehr, liefert recv -1.\n",
    [PH_REVOKE] =
        "Ein Handle weiterzugeben ist bisher endgültig: was der andere hat, kann man ihm nicht wieder\n"
        "wegnehmen. Der Ausweg ist der Caretaker (Redell 1974, so auch in KeyKOS und E): man gibt nicht\n"
        "das Handle selbst weiter, sondern eine Kopie, die an einem WIDERRUFER hängt — wrap(h, w). Legt\n"
        "man ihn um (revoke), sind alle diese Kopien weg, überall: in den Tabellen aller Tasks, in Nach-\n"
        "richten unterwegs, in notify-Bindungen. Auch Kopien von Kopien — restrict, spawn und send geben\n"
        "die Widerrufer mit, ein Handle kann sich nicht von ihnen lösen. Das Objekt verliert diese Verweise\n"
        "sofort; der alte Handle-Wert bleibt als Grabstein: is_none ist wahr, benutzen bricht ab.\n",
    [PH_HLIST] =
        "Handles dürfen nie im Programmspeicher stehen — dort wären sie nur Zahlen, und Zahlen kann man\n"
        "fälschen. Bisher lebten sie deshalb nur in der Handle-Tabelle eines Tasks (32 Plätze) und in\n"
        "Nachrichten. Eine HANDLE-LISTE ist ein Kernel-Objekt, das Handles aufbewahrt, wie ein Schlüssel-\n"
        "bund (in KeyKOS und EROS heißt so etwas Node, in seL4 CNode): hlist(n) legt eine mit n Plätzen\n"
        "an, hput(l, i, h) legt eine Kopie hinein (Schreibrecht auf l, Weitergaberecht auf h), hget(l, i)\n"
        "holt eine Kopie in die eigene Tabelle (Leserecht). Die Liste ist selbst ein Handle: nur lesen\n"
        "ergibt einen Bund zum Herausnehmen, nur schreiben einen Briefkasten. Der Widerruf reicht hinein,\n"
        "die Sicherung nimmt sie mit. Listen in Listen und Empfangsenden darin gibt es nicht: keine Kreise.\n",
    [PH_BANK] =
        "Bisher bezahlte niemand für Speicher: jeder Task bekam, was sein Programm brauchte, und jeder\n"
        "Kanal, jede Liste kam einfach aus dem Kernel-Heap — ein einziges Programm konnte alles belegen.\n"
        "Jetzt kommt alles, was ein Task anlegt, aus SEINER SPEICHERBANK (nach den Space Banks von EROS):\n"
        "sein Programmspeicher, auch wenn er wächst (mem.grow), seine Kanäle, Listen, Widerrufer,\n"
        "geöffneten Programme. Eine Bank hat eine Grenze; ist sie voll, liefert das Anlegen ein leeres\n"
        "Handle. sub(b, bytes) reserviert eine Unter-Bank, spawn_in(b, ...) startet einen Task darin.\n"
        "Und destroy(b) zerstört sie: ALLES, was aus ihr kommt, endet sofort — ihre Tasks werden beendet,\n"
        "jedes Handle auf ihre Objekte wird überall abgeschnitten, wie beim Widerruf. Dann ist garantiert\n"
        "nichts übrig, und der Speicher geht an die Bank darüber zurück. Die Shell gibt jedem Job eine.\n",
    [PH_ABLAGE] =
        "Unix hat Dateien mit Pfaden ab einer Wurzel: wer \"/etc/passwd\" tippen kann, kann danach fragen.\n"
        "void hat keine globalen Namen — also auch kein Dateisystem im Kernel. Stattdessen die ABLAGE: ein\n"
        "ganz normales Programm, das Daten und Handles unter Namen aufbewahrt, in SCHUBLADEN. Eine\n"
        "Schublade ist ein Handle; wer eins hat, sieht genau deren Inhalt und alles darunter, und es gibt\n"
        "keinen Weg nach oben. Speichern muss die Ablage nichts: der Kernel sichert die ganze Welt.\n"
        "Woran erkennt die Ablage, welche Schublade gemeint ist? An einer MARKE: sender(rx, marke) prägt\n"
        "ein Sendeende mit einer fest eingebauten Zahl (wie Badges in seL4, Start-Schlüssel in KeyKOS).\n"
        "Der Kernel legt sie jeder Nachricht bei (badge(rx)); prägen kann nur, wer das Empfangsende hat.\n"
        "Antworten schickt die Ablage mit try_send — sie wartet nie auf einen Auftraggeber.\n",
    [PH_PCI] =
        "Tastatur, Timer und APIC sind \"schon immer\" an festen Adressen. Alles andere steckt am PCI-Bus,\n"
        "und der Kernel muss erst nachsehen, was da ist: jedes Gerät hat einen Konfigurationsraum mit\n"
        "Hersteller, Gerätenummer, Klasse und BARs — dort steht, wo die Firmware seine Register hingelegt\n"
        "hat. Erreichbar ist er über zwei I/O-Ports (0xCF8 Adresse, 0xCFC Daten); void probiert alle\n"
        "256 Busse × 32 Steckplätze durch.\n"
        "Die Platte ist ein virtio-blk-Gerät: kein nachgebauter Festplatten-Controller, sondern eine\n"
        "Schnittstelle für virtuelle Maschinen. Aufträge liegen in einer VIRTQUEUE im RAM — Deskriptoren\n"
        "(Kopf, Daten, Status), ein avail-Ring (Treiber -> Gerät) und ein used-Ring (Gerät -> Treiber).\n"
        "Das Gerät holt sie per DMA ab und meldet sich per MSI-X: ein Interrupt, der keine Leitung braucht —\n"
        "das Gerät SCHREIBT den Vektor an die Adresse des Local APIC (0xFEE00000).\n",
    [PH_DISK] =
        "Für Programme ist die Platte ein Handle wie jedes andere — kein Gerätename, keine Dateirechte.\n"
        "read(h, sektor, puffer, n) und write(...) brauchen die Rechte lesen bzw. schreiben, size(h) keins.\n"
        "slice(h, erster, anzahl) liefert ein Handle auf einen AUSSCHNITT: dessen Sektor 0 ist Sektor\n"
        "`erster` des Ganzen, und wer nur den Ausschnitt hat, kommt nicht hinaus (-1). So verteilt man eine\n"
        "Platte an mehrere Programme, ohne Dateisystem und ohne dass der Kernel wissen müsste, wem was\n"
        "gehört. Ausschnitte behalten Rechte und Widerrufer; restrict nimmt das Schreibrecht weg.\n"
        "Während das Gerät arbeitet, schläft der Task (wartet auf Platte) — die anderen laufen weiter.\n",
    [PH_NET] =
        "Unix hat den Netzwerk-Stack im Kernel und Sockets als Dateien: jedes Programm darf socket()\n"
        "aufrufen. void trennt anders: der KERNEL kennt nur Ethernet-Rahmen. Der Treiber (virtio-net) hat\n"
        "zwei Virtqueues — Empfang (leere 2-KiB-Puffer, die das Gerät füllt) und Senden —, und das\n"
        "Capability-Objekt NETZKARTE kann nur: mac(), recv(puffer) (wartet nie), send() und Zähler lesen.\n"
        "Liegen Rahmen bereit, schickt der Kernel dem Halter eine Nachricht (notify, wie bei Strg+C).\n"
        "ARP, IP, ICMP und UDP sind ein ganz normales VL-Programm (programs/netz.vl), und NUR es hat die\n"
        "Netzkarte. Alle anderen bekommen von ihm einen ZUGANG und daraus PORTS — Sendeenden mit Marken,\n"
        "wie Schubladen. Wer +netz=7 bekommt, kann nur Port 7 öffnen; wer nichts bekommt, hat kein Netz.\n",
    [PH_GFX] =
        "Der Bildschirm wird eine Capability wie die Platte. Der Kernel kennt dabei keine Fenster, Farben\n"
        "oder Formen: eine LEINWAND ist eine Pixelfläche, bezahlt aus der Bank ihres Erzeugers; man kann\n"
        "Rechtecke füllen, Pixel hineinkopieren und Text in der Kernel-Schrift setzen. Den BILDSCHIRM hat\n"
        "nur einer: wer ihn übernimmt (take), hält die Text-Konsole an und setzt das Bild aus Leinwänden\n"
        "zusammen (gfx.draw) — der Kernel kopiert, das Programm entscheidet, was wohin kommt. Endet es,\n"
        "zeigt die Konsole wieder ihren Text. Dazu der ZEIGER (virtio-tablet): absolute Koordinaten,\n"
        "Ereignisse per notify. Der Fenster-Dienst (programs/desktop.vl, Shell-Befehl desktop) macht daraus\n"
        "Fenster; wie sie aussehen, steht in EINER Datei: programs/lib/aussehen.vl.\n",
    [PH_PERSIST] =
        "Programme speichern nichts, und es gibt keine Dateien. Stattdessen hält der Kernel alle 30 s\n"
        "(ckpt=N) die ganze Welt an — zwischen zwei Anweisungen, da ist sie in sich stimmig — und schreibt\n"
        "sie als SICHERUNG auf die Platte: jeden Task mit Speicher, Stapel und Handle-Tabelle, jeden Kanal\n"
        "mit seinen wartenden Nachrichten, Widerrufer, Ausschnitte, notify-Bindungen. Beim nächsten Start\n"
        "lädt er sie, und alles läuft weiter, als wäre nichts gewesen (EROS, KeyKOS: \"orthogonale\n"
        "Persistenz\" — kein Programm muss sich darum kümmern). Bei void geht das besonders leicht: ein Task\n"
        "ist nur Daten, ohne Kernel-Stack, Register oder Adressraum. Zwei Bereiche wechseln sich ab; erst\n"
        "kommt der Inhalt, dann der Kopf mit Nummer und Prüfsumme — wer mittendrin abstürzt, behält die\n"
        "letzte gute Sicherung. Programme bekommen nur den Rest der Platte (einen Ausschnitt).\n",
    [PH_SHELL] =
        "Gleich startet die Shell — ein ganz normales VL-Programm (programs/shell.vl) ohne Sonderrechte.\n"
        "Sie bekommt vom Kernel acht Handles: Konsole (lesen, schreiben, weitergeben), Uhr, Katalog, die\n"
        "Unterbrechung (Strg+C) und die Taskliste (ps) — beide nur lesen, nicht weitergeben —, die Platte\n"
        "(nur den Teil für Programme), die Sicherung (sichern; nicht weitergeben) und die Wurzel-Speicherbank\n"
        "(Etappe 17: jeder Job bekommt eine Unter-Bank daraus — endet er, zerstört die Shell sie).\n"
        "Startet sie ein Programm, gibt sie ihm nur, was im Befehl steht:\n"
        "    run hello                Konsole zum Schreiben + Uhr (beide mit Weitergaberecht)\n"
        "    run echo +lesen          ... und die Tastatur\n"
        "    run tasks +katalog       ... und den Katalog: das Programm darf selbst Programme starten\n"
        "    run zaehler &            im Hintergrund; jobs zeigt, kill N beendet\n"
        "    run notiz +platte        ... und die Platte (Etappe 14; die Shell hat sie in Platz 5)\n"
        "    sichern                  die ganze Welt jetzt sichern (Etappe 15; Platz 6: die Sicherung)\n"
        "Fehlt ein Recht, scheitert das Programm — nicht der Kernel. Gibt es ein Programm nicht oder sind\n"
        "alle Plätze belegt, liefern open/spawn ein leeres Handle (Etappe 11).\n"
        "Etappe 12: Die Shell wartet auf mehrere Dinge zugleich — Ende ihrer Jobs und Strg+C. Mit\n"
        "notify(quelle, sendeende, marke) bindet sie jede Quelle an EINEN Kanal; der Kernel schickt beim\n"
        "Ereignis eine Nachricht mit der Marke, und ein recv wartet auf alles. Strg+C sieht der Kernel auch,\n"
        "wenn das Programm in einer Endlosschleife hängt: der Scheduler holt in jeder Runde die Eingaben ab.\n",
    [PH_DONE] =
        "Das war der Weg von der Firmware bis zur Shell: CPU, Speicher, Interrupts, Zeit, Eingabe, die VM\n"
        "mit Verifier, Capabilities, Tasks ohne fork und Nachrichten. Ab hier gehört der Rechner der Shell.\n",
};

static void header(enum phase p) {
    kprintf("\x1b[2J\x1b[H");
    kprintf(ANSI_BOLD ANSI_MAGENTA "void" ANSI_RESET ANSI_GRAY " · Schritt %d/%d · " ANSI_RESET
            ANSI_BOLD "%s" ANSI_RESET "\n", p + 1, PH_COUNT, titles[p]);
    kprintf(ANSI_GRAY "────────────────────────────────────────────────────────────────────────────────"
            "────────────────────────────────" ANSI_RESET "\n\n");
}

static void section(const char *title) {
    kprintf("\n" ANSI_BOLD "%s" ANSI_RESET "\n", title);
}

static void events_of(enum phase p) {
    section(trace_tsc_hz() ? "Aufgezeichnete Ereignisse (Zeit seit Start)" : "Aufgezeichnete Ereignisse (CPU-Takte seit Start)");
    int shown = 0;
    for (size_t i = 0; i < trace_count(); i++) {
        const struct trace_event *e = trace_get(i);
        if (e->phase == p && shown < 10) {
            trace_print_event(e);
            shown++;
        }
    }
    if (shown == 0) {
        kprintf(ANSI_GRAY "  (keine)" ANSI_RESET "\n");
    }
}

/* ===== Eingabe: Tastatur (PS/2, ohne Interrupts abgefragt) oder Terminal === */

#define PS2_STATUS 0x64
#define PS2_DATA   0x60
#define SC_Q       0x10     // Scancode-Satz 1: Taste "q" gedrückt

static void drain_input(void) {
    for (int i = 0; i < 64 && (inb(PS2_STATUS) & 1); i++) {
        inb(PS2_DATA);
    }
    while (serial_poll() >= 0) {
    }
}

/* Wartet auf eine Taste. Rückgabe true = "q": nicht mehr anhalten. */
static void drain_keyboard(void) {
    while (keyboard_getc() >= 0 || keyboard_get_scancode() >= 0) {
    }
}

static bool wait_key(void) {
    // Erst alte Tasten verwerfen, DANN die Aufforderung zeigen: wer nach der Aufforderung
    // tippt, darf nicht verloren gehen (die Ausgabe kann dauern — der Bildschirm zieht nach).
    if (keyboard_ready()) {
        // Ab Etappe 4 gehört Port 0x60 dem Interrupt-Handler — wir lesen seinen Puffer.
        drain_keyboard();
        while (serial_poll() >= 0) {
        }
    } else {
        drain_input();
    }
    kprintf("\n" ANSI_GRAY "[Enter/Leertaste] weiter    [q] ohne Anhalten zu Ende booten" ANSI_RESET);
    if (keyboard_ready()) {
        for (;;) {
            int32_t c = keyboard_getc();
            if (c >= 0) {
                return c == 'q' || c == 'Q';
            }
            int s = serial_poll();
            if (s >= 0) {
                return s == 'q' || s == 'Q';
            }
            kprintf_flush();
            __asm__ volatile ("hlt");       // bis zum nächsten Interrupt schlafen (Timer weckt alle 10 ms)
        }
    }
    for (;;) {
        uint8_t st = inb(PS2_STATUS);
        if (st & 1) {
            uint8_t sc = inb(PS2_DATA);
            if (!(st & 0x20) && sc < 0x80) {        // Bit 5: Maus-Daten ignorieren; < 0x80: Taste gedrückt
                return sc == SC_Q;
            }
        }
        int c = serial_poll();
        if (c >= 0) {
            return c == 'q' || c == 'Q';
        }
        __asm__ volatile ("pause");
    }
}

/* ===== Hilfen für die Zustandsanzeigen ===================================== */

static const char *size_str(uint64_t bytes, char *buf, size_t n) {
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    int u = 0;
    uint64_t whole = bytes, rest = 0;
    while (whole >= 1024 && u < 4) {
        rest = whole % 1024;
        whole /= 1024;
        u++;
    }
    if (whole < 10 && rest != 0) {
        ksnprintf(buf, n, "%lu.%lu %s", whole, rest * 10 / 1024, units[u]);
    } else {
        ksnprintf(buf, n, "%lu %s", whole, units[u]);
    }
    return buf;
}

static void bit(const char *name, uint64_t value, int b, const char *meaning) {
    bool on = value & (1ULL << b);
    kprintf("    %s%-5s=%d%s  %s\n", on ? ANSI_GREEN : ANSI_GRAY, name, on, ANSI_RESET, meaning);
}

/* --- Speicherkarte als Farbbalken --- */

static const char *type_bg(uint64_t type) {
    switch (type) {
    case LIMINE_MEMMAP_USABLE:                 return "\x1b[42m";
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return "\x1b[43m";
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: return "\x1b[46m";
    case LIMINE_MEMMAP_FRAMEBUFFER:            return "\x1b[45m";
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
    case LIMINE_MEMMAP_ACPI_NVS:               return "\x1b[44m";
    default:                                   return "\x1b[100m";
    }
}

static void memmap_bar(uint64_t lo, uint64_t hi) {
    // Höchstens 128 Zeichen, aber nie breiter als der Bildschirm (sonst bricht der Balken um)
    int width = console_cols() > 0 && console_cols() - 4 < 128 ? (int)console_cols() - 4 : 128;
    if (width < 16) {
        width = 16;
    }
    uint64_t cell = (hi - lo + width - 1) / width;
    kprintf("  ");
    for (int c = 0; c < width; c++) {
        uint64_t a = lo + c * cell, b = a + cell;
        int best = -1;
        uint64_t best_cov = 0;
        bool must_show = false;
        for (size_t i = 0; i < boot_memmap_count(); i++) {
            const struct mem_region *r = boot_memmap_entry(i);
            uint64_t s = r->base > a ? r->base : a;
            uint64_t e = r->base + r->length < b ? r->base + r->length : b;
            if (s >= e) {
                continue;
            }
            // Kernel und Framebuffer sind klein, aber wichtig: immer sichtbar
            bool vip = r->type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES || r->type == LIMINE_MEMMAP_FRAMEBUFFER;
            if ((vip && !must_show) || (!must_show && e - s > best_cov)) {
                best = (int)i;
                best_cov = e - s;
                must_show = vip;
            }
        }
        kprintf("%s " ANSI_RESET, best < 0 ? "\x1b[49m" : type_bg(boot_memmap_entry(best)->type));
    }
    char a[16], b[16];
    kprintf("\n  " ANSI_GRAY "0%*s%s, 1 Zeichen = %s" ANSI_RESET "\n", width - 28, "", size_str(hi, a, sizeof a),
            size_str(cell, b, sizeof b));
}

static void memmap_legend(void) {
    kprintf("  \x1b[42m  " ANSI_RESET " frei   \x1b[43m  " ANSI_RESET " Bootloader   \x1b[46m  " ANSI_RESET
            " Kernel   \x1b[45m  " ANSI_RESET " Framebuffer   \x1b[44m  " ANSI_RESET " ACPI   \x1b[100m  "
            ANSI_RESET " reserviert\n  (leer = kein Speicher an dieser Adresse, z. B. die Lücke für PCI-Geräte)\n");
}

/* --- Seitentabellen-Vergleich: Limine vs. void ---
 *
 * Limines Tabellen gibt es nur zwischen CR3-Wechsel und Rückgewinnung des
 * Bootloader-Speichers. explain_capture_vmm() hält den Vergleich genau dann
 * fest (immer, nicht nur im Schritt-Modus) — für die Seite und den Viewer.
 */

struct vmm_row {
    const char *what;
    uint64_t    addr;
    bool        mapped[2];      // [0] = Limine, [1] = void
    unsigned    flags[2];
    uint64_t    size[2];
};

static struct vmm_row vrows[9];
static int            nvrows;
static uint64_t       cap_root[2];

void explain_capture_vmm(void) {
    extern char text_start[], rodata_start[], rodata_end[], kernel_stack_bottom[], data_start[];
    uint64_t bphys, bbytes, bpages, kphys = 0;
    pmm_bitmap_info(&bphys, &bbytes, &bpages);
    vmm_translate((uint64_t)text_start, &kphys);
    struct limine_framebuffer *fb = boot_framebuffer();
    const struct { const char *what; uint64_t addr; } rows[] = {
        { "Kernel-Code", (uint64_t)text_start },
        { "Kernel-Konstanten", (uint64_t)rodata_start },
        { "Guard-Seite unter dem Stack", (uint64_t)rodata_end },
        { "Kernel-Stack", (uint64_t)kernel_stack_bottom },
        { "Kernel-Daten", (uint64_t)data_start },
        { "Kernel-Code über die HHDM", (uint64_t)phys_to_virt(kphys) },
        { "RAM über die HHDM (PMM-Bitmap)", (uint64_t)phys_to_virt(bphys) },
        { "Framebuffer", fb ? (uint64_t)fb->address : 0 },
        { "Adresse 0 (NULL)", 0 },
    };
    cap_root[0] = vmm_limine_root();
    cap_root[1] = vmm_root();
    nvrows = sizeof rows / sizeof rows[0];
    for (int i = 0; i < nvrows; i++) {
        vrows[i].what = rows[i].what;
        vrows[i].addr = rows[i].addr;
        for (int t = 0; t < 2; t++) {
            uint64_t phys;
            vrows[i].mapped[t] = cap_root[t] != 0 &&
                vmm_lookup_in(cap_root[t], rows[i].addr, &phys, &vrows[i].flags[t], &vrows[i].size[t]);
        }
    }
}

/* "R-X 4K" o. ä.; mit Farbe für den Bildschirm oder ohne für den Export. */
static void mapping_str(const struct vmm_row *r, int t, bool color, char *buf, size_t n) {
    if (!r->mapped[t]) {
        ksnprintf(buf, n, "%snicht gemappt%s", color ? ANSI_GRAY : "", color ? ANSI_RESET : "");
        return;
    }
    bool w = r->flags[t] & VMM_WRITE, x = r->flags[t] & VMM_EXEC;
    uint64_t sz = r->size[t];
    ksnprintf(buf, n, "%sR%s%s%s %s%s", color ? ((w && x) ? ANSI_RED : ANSI_GREEN) : "",
              w ? "W" : "-", x ? "X" : "-", color ? ANSI_RESET : "",
              sz == PAGE_SIZE ? "4K" : sz == (2ULL << 20) ? "2M" : "1G",
              (r->flags[t] & VMM_WC) ? " WC" : "");
}

/* ===== Die Seiten ========================================================== */

static void page_firmware(void) {
    const struct entry_state *es = trace_entry_state();

    section("CPU-Zustand beim Eintritt (gesichert in trace_init, bevor void etwas ändert)");
    kprintf("  Bootloader %s %s, Firmware %s\n", boot_loader_name(), boot_loader_version(), boot_firmware_name());
    kprintf("  CR0  = %#010lx\n", es->cr0);
    bit("PE", es->cr0, 0, "Protected Mode (Voraussetzung für alles Weitere)");
    bit("WP", es->cr0, 16, "Schreibschutz gilt auch für den Kernel (sonst wären R-Seiten für Ring 0 beschreibbar)");
    bit("PG", es->cr0, 31, "Paging an: jede Adresse wird über Seitentabellen übersetzt");
    kprintf("  CR4  = %#010lx\n", es->cr4);
    bit("PAE", es->cr4, 5, "64-Bit-Seitentabelleneinträge (Pflicht im Long Mode)");
    bit("LA57", es->cr4, 12, "5-stufiges Paging (void verlangt 4 Stufen)");
    kprintf("  EFER = %#010lx\n", es->efer);
    bit("LME", es->efer, 8, "Long Mode eingeschaltet ...");
    bit("LMA", es->efer, 10, "... und aktiv: wir sind im 64-Bit-Modus");
    bit("NXE", es->efer, 11, "Seiten können \"nicht ausführbar\" sein");
    kprintf("  RFLAGS = %#lx", es->rflags);
    kprintf("  -> Interrupts sind %s\n", (es->rflags & (1 << 9)) ? "AN" : "aus (IF=0) — gut so, wir haben noch keine Handler");
    kprintf("  RSP  = %#lx  (Limines Stack, liegt in Bootloader-Speicher)\n", es->rsp);
    kprintf("  CR3  = %#lx  (Limines Seitentabellen)\n", es->cr3);
}

static void page_entry(void) {
    extern char kernel_stack_bottom[], kernel_stack_top[], rodata_end[];
    const struct entry_state *es = trace_entry_state();
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    section("Zustand");
    kprintf("  Limines Stack beim Eintritt   %#lx\n", es->rsp);
    kprintf("  void-Stack                    %#lx – %#lx (64 KiB, in .kstack)\n",
            (uint64_t)kernel_stack_bottom, (uint64_t)kernel_stack_top);
    kprintf("  Guard-Seite darunter          %#lx – %#lx (nie gemappt: Überlauf -> Page Fault)\n",
            (uint64_t)rodata_end, (uint64_t)kernel_stack_bottom);
    kprintf("  RSP gerade jetzt              %#lx (%lu Byte belegt)\n", rsp, (uint64_t)kernel_stack_top - rsp);
}

static void page_gdt(void) {
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) g;
    __asm__ volatile ("sgdt %0" : "=m"(g));
    section("Die GDT, wie die CPU sie gerade benutzt (sgdt)");
    uint64_t *d = (uint64_t *)g.base;
    int n = (g.limit + 1) / 8;
    kprintf("  Basis %#lx, %d Einträge à 8 Byte\n", g.base, n);
    for (int i = 0; i < n; i++) {
        uint64_t e = d[i];
        kprintf("  %#04x  %016lx  ", i * 8, e);
        if (e == 0) {
            kprintf("Null-Deskriptor (Pflicht, Selektor 0 = \"kein Segment\")\n");
            continue;
        }
        bool s = (e >> 44) & 1, present = (e >> 47) & 1;
        unsigned type = (e >> 40) & 0xF, dpl = (e >> 45) & 3;
        if (s) {
            if (type & 8) {
                kprintf("Code, Ring %u, %s, %s\n", dpl, ((e >> 53) & 1) ? "64-Bit (L=1)" : "32-Bit",
                        present ? "vorhanden" : "fehlt");
            } else {
                kprintf("Daten, Ring %u, beschreibbar, %s\n", dpl, present ? "vorhanden" : "fehlt");
            }
        } else if (type == 0x9 || type == 0xB) {
            uint64_t base = ((e >> 16) & 0xFFFFFF) | (((e >> 56) & 0xFF) << 24) | (d[i + 1] << 32);
            uint64_t limit = (e & 0xFFFF) | (((e >> 48) & 0xF) << 16);
            kprintf("TSS bei %#lx, %lu Byte, %s (belegt seit ltr)\n", base, limit + 1,
                    type == 0xB ? "\"busy\"" : "frei");
            for (int k = 0; k < 3; k++) {
                uint64_t ist = *(uint64_t *)(base + 36 + 8 * k);
                static const char *const what[] = { "Double Fault", "NMI", "Machine Check" };
                kprintf("          IST%d = %#lx  (%s)\n", k + 1, ist, what[k]);
            }
            i++;    // TSS-Deskriptor ist 16 Byte lang
        } else {
            kprintf("System-Deskriptor Typ %u\n", type);
        }
    }
    uint16_t cs, ds;
    __asm__ volatile ("mov %%cs, %0; mov %%ds, %1" : "=r"(cs), "=r"(ds));
    kprintf("  Segmentregister jetzt: CS=%#04x DS=%#04x TR=%#04x\n", cs, ds, read_tr());
}

static void page_idt(void) {
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) g;
    __asm__ volatile ("sidt %0" : "=m"(g));
    extern const uint64_t isr_stub_table[256];
    section("Ausgewählte Einträge, wie die CPU sie gerade benutzt (sidt)");
    kprintf("  Basis %#lx, %u Einträge à 16 Byte\n", g.base, (g.limit + 1) / 16);
    static const struct { int v; const char *name; } sel[] = {
        { 0, "Division durch 0" }, { 3, "Breakpoint (int3)" }, { 8, "Double Fault" },
        { 13, "General Protection" }, { 14, "Page Fault" }, { 32, "erster freier Vektor" },
    };
    for (size_t k = 0; k < sizeof sel / sizeof sel[0]; k++) {
        uint8_t *e = (uint8_t *)g.base + sel[k].v * 16;
        uint64_t off = *(uint16_t *)e | ((uint64_t)*(uint16_t *)(e + 6) << 16) | ((uint64_t)*(uint32_t *)(e + 8) << 32);
        unsigned ist = e[4] & 7, attr = e[5];
        kprintf("  Vektor %3d  %-22s -> %#lx %s  Selektor %#04x  %s%s\n", sel[k].v, sel[k].name, off,
                off == isr_stub_table[sel[k].v] ? "(isr_stub)" : "(?)", *(uint16_t *)(e + 2),
                (attr & 0xF) == 0xE ? "Interrupt-Gate" : "Trap-Gate", ist ? ", eigener IST-Stack" : "");
    }
    kprintf("\n  Das Frame, das interrupt_dispatch() bekommt (struct interrupt_frame, von oben nach unten):\n"
            "    ss, rsp, rflags, cs, rip     <- legt die CPU selbst ab\n"
            "    Fehlercode, Vektor            <- Stub (Fehlercode 0, wenn die CPU keinen liefert)\n"
            "    rax ... r15                   <- Stub sichert alle 15 Register\n");
}

static void page_bootinfo(void) {
    uint64_t top = 0, ram_top = 0;
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        uint64_t end = r->base + r->length;
        if (r->type != LIMINE_MEMMAP_RESERVED && r->type != LIMINE_MEMMAP_BAD_MEMORY && end > top) {
            top = end;
        }
        if ((r->type == LIMINE_MEMMAP_USABLE || r->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE
             || r->type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES) && end > ram_top) {
            ram_top = end;
        }
    }
    section("Physischer Adressraum (ohne große reservierte Bereiche am Ende)");
    memmap_bar(0, align_up(top, 1 << 20));
    section("Nur der Bereich mit RAM, vergrößert");
    memmap_bar(0, align_up(ram_top, 1 << 20));
    memmap_legend();
    uint64_t sum[16] = { 0 };
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        if (r->type < 16) {
            sum[r->type] += r->length;
        }
    }
    char a[16], b[16], c[16];
    kprintf("\n  %lu Bereiche. Frei: %s, Bootloader: %s, Kernel: %s",
            (uint64_t)boot_memmap_count(), size_str(sum[LIMINE_MEMMAP_USABLE], a, sizeof a),
            size_str(sum[LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE], b, sizeof b),
            size_str(sum[LIMINE_MEMMAP_EXECUTABLE_AND_MODULES], c, sizeof c));
    kprintf("  (Boot-Eintrag \"void (ausführlich)\" zeigt die Liste)\n");
}

static void page_console(void) {
    struct limine_framebuffer *fb = boot_framebuffer();
    section("Zustand");
    if (fb == NULL) {
        kprintf("  kein Framebuffer — nur serielle Ausgabe\n");
        return;
    }
    kprintf("  Framebuffer  virtuell %#lx (physisch %#lx)\n", (uint64_t)fb->address,
            virt_to_phys_hhdm(fb->address));
    kprintf("  Auflösung    %lu x %lu, %u Bit pro Pixel, pitch %lu Byte (= %lu Byte pro Zeile)\n",
            fb->width, fb->height, fb->bpp, fb->pitch, fb->pitch);
    kprintf("  Farbformat   Rot ab Bit %u, Grün ab Bit %u, Blau ab Bit %u\n",
            fb->red_mask_shift, fb->green_mask_shift, fb->blue_mask_shift);
    kprintf("  Text         %lu x %lu Zeichen\n\n", fb->width / FONT_WIDTH, fb->height / FONT_HEIGHT);
    kprintf("  So steht das Zeichen 'v' in der Schrift (1 Byte pro Zeile, 1 Bit pro Pixel):\n");
    const uint8_t *g = font_glyphs['v' - FONT_FIRST];
    for (int y = 2; y < 13; y++) {
        kprintf("    %#04x  ", g[y]);
        for (int x = 0; x < 8; x++) {
            kprintf("%s", (g[y] & (0x80 >> x)) ? "\x1b[45m  " ANSI_RESET : ANSI_GRAY "··" ANSI_RESET);
        }
        kprintf("\n");
    }
}

static void page_pmm(void) {
    uint64_t bphys, bbytes, bpages;
    pmm_bitmap_info(&bphys, &bbytes, &bpages);
    struct pmm_stats ps = pmm_stats();
    section("Zustand");
    char a[16], b[16];
    kprintf("  Bitmaps (belegt + verwaltet) bei phys %#lx, zusammen %lu Byte, decken %lu Seiten (%s) ab\n", bphys, bbytes, bpages,
            size_str(bpages * PAGE_SIZE, a, sizeof a));
    kprintf("  Verwaltet %lu Seiten, davon frei %lu (%s)\n", ps.total_pages, ps.free_pages,
            size_str(ps.free_pages * PAGE_SIZE, b, sizeof b));
    section("Die echte Bitmap der ersten 1 MiB (eine Zeile = 64 Seiten = 256 KiB)");
    uint64_t *bm = phys_to_virt(bphys);
    for (int row = 0; row < 4; row++) {
        kprintf("  %#08x  ", row * 64 * 4096);
        uint64_t w = bm[row];
        for (int i = 0; i < 64; i++) {
            kprintf("%s", (w >> i) & 1 ? ANSI_RED "#" ANSI_RESET : ANSI_GREEN "." ANSI_RESET);
        }
        kprintf("   = %#018lx\n", w);
    }
    kprintf("  " ANSI_GREEN "." ANSI_RESET " frei   " ANSI_RED "#" ANSI_RESET
            " belegt (oder kein RAM: z. B. BIOS-Bereich und Grafikspeicher unter 1 MiB)\n");
}

static void page_vmm(void) {
    extern char text_start[];
    struct vmm_stats vs = vmm_stats();
    uint64_t v = (uint64_t)text_start;
    section("Wie die CPU eine Adresse zerlegt (Beispiel: Anfang des Kernel-Codes)");
    kprintf("  %#lx = PML4[%lu] -> PDPT[%lu] -> PD[%lu] -> PT[%lu] + Offset %#lx\n", v,
            (v >> 39) & 511, (v >> 30) & 511, (v >> 21) & 511, (v >> 12) & 511, v & 0xFFF);

    section("Gleiche Adresse, alte und neue Tabellen");
    kprintf(ANSI_GRAY "  %-34s %-20s %-22s %s" ANSI_RESET "\n", "Was", "Adresse", "Limine", "void");
    for (int i = 0; i < nvrows; i++) {
        char l[64], o[64];
        mapping_str(&vrows[i], 0, true, l, sizeof l);
        mapping_str(&vrows[i], 1, true, o, sizeof o);
        kprintf("  %-34s %#018lx  %-31s %s\n", vrows[i].what, vrows[i].addr, l, o);
    }
    kprintf("  " ANSI_RED "rot" ANSI_RESET " = beschreibbar und ausführbar zugleich (ein Angreifer könnte Code schreiben und ausführen)\n");
    section("Zustand");
    kprintf("  CR3: %#lx (Limine) -> %#lx (void)\n", cap_root[0], cap_root[1]);
    kprintf("  %lu Mappings mit 2-MiB-Seiten, %lu mit 4-KiB-Seiten, %lu Seiten für Tabellen\n",
            vs.maps_2m, vs.maps_4k, vs.pt_pages);
}

static uint64_t reclaimed_bytes;

static void page_reclaim(void) {
    char a[16], b[16];
    struct pmm_stats ps = pmm_stats();
    section("Zustand");
    kprintf("  Zurückgeholt: %s\n", size_str(reclaimed_bytes, a, sizeof a));
    kprintf("  PMM verwaltet jetzt %lu Seiten, frei %lu (%s)\n", ps.total_pages, ps.free_pages,
            size_str(ps.free_pages * PAGE_SIZE, b, sizeof b));
}

static void page_heap(void) {
    uint8_t *small = kmalloc(64);
    uint8_t *large = kmalloc(5000);
    uint64_t phys;
    unsigned size, total, nfree, index;

    section("kmalloc(64)");
    if (small != NULL && heap_slab_info(small, &size, &total, &nfree, &index)) {
        uint64_t slab = align_down((uint64_t)small, PAGE_SIZE);
        vmm_translate(slab, &phys);
        kprintf("  Adresse %#lx  (HHDM: physisch %#lx)\n", (uint64_t)small, phys + ((uint64_t)small - slab));
        kprintf("  Slab-Seite %#lx: Kopf, dann %u Fächer à %u Byte, davon %u frei; unser Objekt ist Fach Nr. %u\n",
                slab, total, size, nfree, index);
    }
    section("kmalloc(5000)");
    if (large != NULL) {
        uint64_t end = (uint64_t)large + align_up(5000, 16);
        vmm_translate((uint64_t)large, &phys);
        uint64_t gphys;
        const char *g = vmm_translate(end, &gphys) ? ANSI_RED "gemappt?!" ANSI_RESET
                                                   : ANSI_GRAY "nicht gemappt" ANSI_RESET;
        kprintf("  Adresse %#lx  (physisch %#lx — keine HHDM, eigene Abbildung im Heap-Bereich)\n",
                (uint64_t)large, phys);
        kprintf("  Ende    %#lx  = Anfang der Guard-Seite: %s\n", end, g);
        kprintf("  belegt %lu Seiten (5000 Byte + 16 Byte Kopf, aufgerundet)\n",
                (uint64_t)(align_up(5000 + 16, PAGE_SIZE) / PAGE_SIZE));
    }
    kfree(small);
    kfree(large);
    struct heap_stats hs = heap_stats();
    section("Zustand (nach kfree der beiden)");
    kprintf("  %lu kleine Objekte, %lu große, %lu Slab-Seiten (leere Slabs bleiben als Reserve)\n",
            hs.small_objects, hs.large_objects, hs.slabs);
}

static void page_output(void) {
    const struct console_stats *cs = console_stats();
    const struct kprintf_stats *ks = kprintf_stats();
    char a[16];
    section("Zustand");
    kprintf("  Ausgabe-Ring   %u KiB, bisher %lu Byte durch, %lu-mal geleert, höchster Füllstand %u Byte%s\n",
            ks->ring_size / 1024, ks->bytes, ks->drains, ks->max_used, ks->dropped ? " (Bytes verworfen!)" : "");
    if (cs->shadow_bytes) {
        kprintf("  Schattenbild   %s im Heap, %lu x %lu Zeichen\n", size_str(cs->shadow_bytes, a, sizeof a),
                (uint64_t)console_cols(), cs->shadow_bytes / 4 / FONT_HEIGHT / FONT_WIDTH / console_cols());
    } else {
        kprintf("  Schattenbild   " ANSI_YELLOW "keins" ANSI_RESET " (kein Bildschirm oder kein Speicher) — direkt gezeichnet\n");
    }
    kprintf("  Bildschirm     %lu Zeichen gezeichnet, %lu-mal gescrollt, %lu-mal übertragen (%lu Pixel)\n",
            cs->glyphs, cs->scrolls, cs->flushes, cs->pixels_copied);
}

static void page_selftest(void) {
    struct pmm_stats ps = pmm_stats();
    section("Zustand");
    kprintf("  Selbsttest bestanden. PMM frei: %lu Seiten, Seitentabellen: %lu Seiten\n",
            ps.free_pages, vmm_pt_pages());
}

static void page_acpi(void) {
    const struct acpi_info *ai = acpi_info();
    section("Zustand");
    if (!ai->present) {
        kprintf("  keine ACPI-Tabellen gefunden\n");
        return;
    }
    kprintf("  RSDP bei phys %#lx, ACPI-Revision %u (%s), Hersteller \"%s\"\n", ai->rsdp_phys, ai->revision,
            ai->revision >= 2 ? "XSDT mit 64-Bit-Zeigern" : "RSDT mit 32-Bit-Zeigern", ai->oem);
    kprintf("  %d Tabellen:", ai->ntables);
    for (int i = 0; i < ai->ntables; i++) {
        kprintf(" %s", ai->tables[i]);
    }
    kprintf("\n");
    section("MADT");
    kprintf("  Local APIC bei phys %#lx; %d CPU(s) mit APIC-ID:", ai->lapic_phys, ai->ncpus);
    for (int i = 0; i < ai->ncpus; i++) {
        kprintf(" %u", ai->cpu_apic_ids[i]);
    }
    kprintf("\n  alter 8259-PIC vorhanden: %s\n", ai->has_8259 ? "ja (void schaltet ihn ab)" : "nein");
    for (int i = 0; i < ai->nioapics; i++) {
        kprintf("  I/O APIC %u bei phys %#lx, zuständig ab GSI %u\n", ai->ioapics[i].id, ai->ioapics[i].phys,
                ai->ioapics[i].gsi_base);
    }
    for (int i = 0; i < ai->nisos; i++) {
        const struct acpi_iso *o = &ai->isos[i];
        unsigned pol = o->flags & 3, trig = (o->flags >> 2) & 3;
        kprintf("  Override: ISA-IRQ %2u -> GSI %2u  %s, %s%s\n", o->irq, o->gsi,
                pol == 3 ? "aktiv-low" : pol == 1 ? "aktiv-high" : "Polarität Standard",
                trig == 3 ? "pegelgesteuert" : trig == 1 ? "flankengesteuert" : "Trigger Standard",
                o->irq == 0 ? "   (der PIT hängt nicht an Leitung 0!)" : "");
    }
}

static void page_apic(void) {
    const struct apic_state *as = apic_state();
    section("Zustand");
    kprintf("  8259-PIC     %s\n", as->pic_masked ? "umgelegt auf 0xE0–0xEF, alle 16 Leitungen maskiert" : "?");
    kprintf("  Local APIC   phys %#lx, ID %u, Version %#x, max. LVT-Einträge %u\n", as->lapic_phys, as->lapic_id,
            as->lapic_version & 0xFF, ((as->lapic_version >> 16) & 0xFF) + 1);
    kprintf("               SVR = %#x: APIC %s, Phantom-Vektor %#x\n", as->svr,
            (as->svr & (1 << 8)) ? "eingeschaltet" : "AUS", as->svr & 0xFF);
    kprintf("  I/O APIC     phys %#lx, ID %u, %u Leitungen (alle maskiert, bis ein Treiber eine freischaltet)\n",
            as->ioapic_phys, as->ioapic_id, as->ioapic_entries);
    for (int i = 0; i < 2; i++) {
        uint32_t v = i == 0 ? as->lint0 : as->lint1;
        bool nmi = !(v & (1 << 16)) && ((v >> 8) & 7) == 4;
        kprintf("  LINT%d        %#x: %s\n", i, v,
                nmi ? (as->nmi_from_madt ? "NMI (laut MADT) — Hardwarefehler, Watchdog"
                                         : "NMI (PC-Standard) — Hardwarefehler, Watchdog")
                    : (v & (1 << 16)) ? "maskiert (nicht gebraucht)" : "?");
    }
    section("Vektoren, die void jetzt benutzt");
    kprintf("  0x00–0x1F  CPU-Exceptions (Etappe 2)\n"
            "  0x21       Tastatur (ISA-IRQ 1 über den I/O APIC) — nächster Schritt\n"
            "  0x40       Timer im Local APIC — übernächster Schritt\n"
            "  0x02       NMI über einen LINT-Eingang (nicht maskierbar, eigener Notfall-Stack)\n"
            "  0xE0–0xEF  alter PIC (maskiert; kommt höchstens als Phantom, dann ohne EOI)\n"
            "  0xFF       Phantom-Interrupt des Local APIC (ohne EOI)\n");
    kprintf("  Die Speicherseiten der APIC-Register sind ungecacht gemappt: jeder Zugriff muss am Chip ankommen.\n");
}

static void page_timer(void) {
    uint64_t hz = timer_tsc_hz();
    section("Messung gegen den PIT (10 ms)");
    kprintf("  TSC         %lu Hz  = %lu.%02lu GHz  -> 1 µs = %lu Takte\n", hz, hz / 1000000000,
            hz / 10000000 % 100, hz / 1000000);
    kprintf("  APIC-Timer  %lu Hz (nach Teiler 16)  -> Startwert %lu für %d Interrupts pro Sekunde\n",
            timer_lapic_hz(), timer_lapic_hz() / TIMER_HZ, TIMER_HZ);
    section("Probe: 200 ms schlafen (hlt bis zum nächsten Timer-Interrupt) und mit dem TSC nachmessen");
    uint64_t t0 = trace_now(), k0 = timer_ticks();
    timer_sleep_ms(200);
    uint64_t us = trace_tsc_to_us(trace_now() - t0);
    kprintf("  gemessen: %lu.%03lu ms, %lu Timer-Interrupts dazwischen\n", us / 1000, us % 1000, timer_ticks() - k0);
    kprintf("  Uhr seit dem Start: %lu.%03lu s\n", timer_now_us() / 1000000, timer_now_us() / 1000 % 1000);
}

static const char *key_name(uint8_t sc) {
    static const char *const names[0x59] = {
        [0x01] = "Esc", [0x0E] = "Rücktaste", [0x0F] = "Tab", [0x1C] = "Enter", [0x1D] = "Strg",
        [0x2A] = "Shift links", [0x36] = "Shift rechts", [0x38] = "Alt", [0x39] = "Leertaste",
        [0x3A] = "Caps Lock", [0x48] = "Pfeil hoch", [0x50] = "Pfeil runter", [0x4B] = "Pfeil links",
        [0x4D] = "Pfeil rechts",
    };
    return (sc & 0x7F) < 0x59 ? names[sc & 0x7F] : NULL;
}

static void page_keyboard(void) {
    const struct apic_state *as = apic_state();
    uint8_t cfg = keyboard_config();
    section("Zustand");
    if (!keyboard_ready()) {
        kprintf("  keine PS/2-Tastatur gefunden\n");
        return;
    }
    kprintf("  Controller-Konfiguration %#04x: IRQ 1 %s, IRQ 12 (Maus) %s, Übersetzung in Satz 1 %s\n", cfg,
            (cfg & 1) ? "an" : "aus", (cfg & 2) ? "an" : "aus", (cfg & 0x40) ? "an" : "aus");
    uint64_t r = as->kbd_redirection;
    kprintf("  ISA-IRQ %u -> GSI %u -> Vektor %#x, I/O-APIC-Eintrag %#lx\n", as->kbd_irq, as->kbd_gsi,
            as->kbd_vector, r);
    kprintf("     = Vektor %#lx, %s, %s, an APIC-ID %lu, %s\n", r & 0xFF,
            (r & (1 << 15)) ? "pegelgesteuert" : "flankengesteuert", (r & (1 << 13)) ? "aktiv-low" : "aktiv-high",
            r >> 56, (r & (1 << 16)) ? "MASKIERT" : "freigeschaltet");

    section("Ausprobieren: drück ein paar Tasten (Enter = weiter)");
    kprintf(ANSI_GRAY "  Scancode   Bedeutung" ANSI_RESET "\n");
    drain_keyboard();
    int shown = 0;
    bool e0 = false;
    for (;;) {
        int32_t sc = keyboard_get_scancode();
        if (sc < 0) {
            int s = serial_poll();                      // im Terminal geht nur "weiter"
            if (s == '\r' || s == '\n' || s == ' ') {
                break;
            }
            kprintf_flush();
            __asm__ volatile ("hlt");
            continue;
        }
        if (shown++ < 14) {
            const char *n = key_name((uint8_t)sc);
            if (sc == 0xE0) {
                kprintf("  %#04x       Vorsilbe: die nächste Taste ist eine \"erweiterte\"\n", sc);
            } else {
                kprintf("  %#04x       %s %s%s", sc, (sc & 0x80) ? "losgelassen:" : "gedrückt:   ",
                        n ? n : "Zeichentaste", e0 ? " (erweitert)" : "");
                int32_t c = keyboard_getc();    // was der Treiber daraus gemacht hat
                if (c >= 0x20 && c < 0x110000) {
                    char u[5];
                    utf8_encode((uint32_t)c, u);
                    kprintf("  -> '%s'", u);
                }
                kprintf("\n");
            }
        }
        bool enter = sc == 0x1C;    // Enter, auch das auf dem Ziffernblock (0xE0 0x1C)
        e0 = sc == 0xE0;
        if (enter) {
            break;
        }
    }
    // gedrückte Zeichen dieser Seite nicht an die nächste weiterreichen
    timer_sleep_ms(50);
    drain_keyboard();
}

static void page_vm(void) {
    section("Der Verifier über alle Programme in programs.tar");
    for (size_t i = 0; i < vmboot_count(); i++) {
        const struct vmboot_result *r = vmboot_get(i);
        if (r->verified) {
            kprintf("  %-20s " ANSI_GREEN "geprüft  " ANSI_RESET " %u Fkt., %u Anw.", r->name, r->nfuncs, r->ninstr);
            if (!r->ran) {
                kprintf("\n");
            } else if (r->status == VM_DONE) {
                kprintf(" -> beendet, Exit-Code %ld, %lu Anweisungen\n", r->exit_code, r->executed);
            } else {
                kprintf(" -> " ANSI_YELLOW "abgebrochen:" ANSI_RESET " %s\n", r->error);
            }
        } else {
            kprintf("  %-20s " ANSI_RED "abgelehnt" ANSI_RESET " %s\n", r->name, r->error);
        }
    }

    struct vm_task *t = vmboot_trace_hello();
    if (t == NULL) {
        return;
    }
    struct vm_module *m = t->mod;
    struct vm_func *f = &m->funcs[m->entry];
    section("hello.vbc, Funktion main — so sieht der Bytecode aus");
    char buf[64];
    for (uint32_t pc = 0; pc < f->code_len; ) {
        uint32_t n = vm_disasm(m, f->code, f->code_len, pc, buf, sizeof buf);
        kprintf("  %4u  ", pc);
        for (uint32_t k = 0; k < 9; k++) {
            kprintf(k < n ? "%02x " : "   ", k < n ? f->code[pc + k] : 0);
        }
        kprintf("%s\n", buf);
        pc += n;
    }
    section("Ausführung, Anweisung für Anweisung (Stapeltiefe, oberster Wert)");
    kprintf(ANSI_CYAN "  ");
    vm_run(t, 1000);
    kprintf(ANSI_RESET);
    for (uint32_t i = 0; i < t->nlog; i++) {
        vm_disasm(m, m->funcs[t->log[i].func].code, m->funcs[t->log[i].func].code_len, t->log[i].pc, buf,
                  sizeof buf);
        kprintf("  #%-2u %-6s %4u  %-26s Stapel %u, oben %#lx\n", i + 1, m->funcs[t->log[i].func].name,
                t->log[i].pc, buf, t->log[i].depth, t->log[i].top);
    }
    kprintf("  -> %s, %lu Anweisungen\n", t->status == VM_DONE ? "beendet" : "abgebrochen", t->executed);
    vm_task_free(t);
    vm_module_free(m);
}

static void show_handle(const char *what, cap_handle h, const struct cap_table *t) {
    if (h == CAP_HANDLE_NONE) {
        kprintf("  %-34s (kein Handle)\n", what);
        return;
    }
    struct cap_entry *e;
    const char *err = cap_lookup(t, h, 0, &e);
    kprintf("  %-34s Wert %#08lx = Platz %lu, Generation %lu  ", what, h, h & 0xFF, h >> 8);
    if (err != NULL) {
        kprintf(ANSI_YELLOW "%s" ANSI_RESET "\n", err);
    } else {
        kprintf("%s, Rechte %s%s%s", e->obj->name, (e->rights & CAP_R_READ) ? "R" : "-",
                (e->rights & CAP_R_WRITE) ? "W" : "-", (e->rights & CAP_R_TRANSFER) ? "T" : "-");
        for (uint8_t i = 0; i < e->nvia; i++) {
            kprintf("%s%u", i == 0 ? ", hängt an Widerrufer " : "+", revoker_id(e->via[i]));
        }
        kprintf("\n");
    }
}

static void page_caps(void) {
    section("Live vorgeführt mit einer frischen Handle-Tabelle");
    static struct cap_table t;
    cap_table_clear(&t);
    cap_grant(&t, 0, kobj_console(), CAP_R_ALL);
    cap_handle orig = cap_from_slot(&t, 0);
    show_handle("cap_grant: Konsole in Platz 0", orig, &t);
    const char *err;
    cap_handle copy = cap_restrict(&t, orig, CAP_R_WRITE, &err);
    show_handle("cap.restrict(nur schreiben)", copy, &t);
    cap_handle more = cap_restrict(&t, copy, CAP_R_ALL, &err);
    show_handle("cap.restrict(alles) auf die Kopie", more, &t);
    cap_drop(&t, orig);
    show_handle("Original nach cap.drop", orig, &t);
    cap_handle again = cap_install(&t, kobj_clock(), CAP_R_READ);
    show_handle("Platz 0 neu vergeben (Uhr)", again, &t);
    show_handle("der alte Wert des Originals", orig, &t);
    cap_table_clear(&t);

    section("Kernel-Objekte");
    kprintf("  %-10s Typ %u, %u Verweise\n", kobj_console()->name, kobj_console()->type, kobj_console()->refs);
    kprintf("  %-10s Typ %u, %u Verweise\n", kobj_clock()->name, kobj_clock()->type, kobj_clock()->refs);
    kprintf("  (1 Verweis hält der Kernel selbst; die Programme oben haben ihre Handles beim Ende abgegeben)\n");

    section("Die Programme dazu");
    for (size_t i = 0; i < vmboot_count(); i++) {
        const struct vmboot_result *r = vmboot_get(i);
        if (strcmp(r->name, "caps.vbc") == 0 || strcmp(r->name, "tests/escalate.vbc") == 0
            || strcmp(r->name, "tests/usedropped.vbc") == 0) {
            kprintf("  %-22s %s%s\n", r->name, r->status == VM_DONE ? "beendet" : "abgebrochen: ",
                    r->status == VM_DONE ? "" : r->error);
        }
    }
}

static void page_pci(void) {
    section("Geräte am PCI-Bus");
    kprintf(ANSI_GRAY "  %-8s %-10s %-20s %s" ANSI_RESET "\n", "Adresse", "ID", "Klasse", "BARs (Register)");
    for (uint32_t i = 0; i < pci_count(); i++) {
        const struct pci_device *d = pci_get(i);
        kprintf("  %02x:%02x.%x  %04x:%04x  %-20s", d->bus, d->dev, d->fn, d->vendor, d->device, pci_class_name(d));
        for (int b = 0; b < 6; b++) {
            if (d->bar[b].size != 0) {
                kprintf(" %d:%s%#lx+%#lx", b, d->bar[b].io ? "Port " : "", d->bar[b].base, d->bar[b].size);
            }
        }
        kprintf("%s\n", d->driver ? ANSI_GREEN "  <- virtio-blk" ANSI_RESET : "");
    }
    if (blk_count() == 0) {
        kprintf("\n  Keine Platte in Betrieb%s%s.\n", blk_init_error() ? ": " : "",
                blk_init_error() ? blk_init_error() : "");
        return;
    }
    struct blk_dev *b = blk_get(0);
    section("virtio-blk, Platte 0");
    kprintf("  %lu Sektoren à 512 Byte%s; Warteschlange %u Einträge, %d Aufträge gleichzeitig (einer davon\n"
            "  nur für den Kernel); wer keinen Platz bekommt, stellt sich an\n",
            blk_sectors(b), blk_readonly(b) ? ", schreibgeschützt" : "", blk_queue_size(b), BLK_SLOTS);
    kprintf("  Interrupt: %s; Schreibcache leeren (flush): %s\n",
            blk_uses_msix(b) ? "MSI-X -> Vektor 0x58" : "keiner, der Scheduler fragt ab",
            blk_has_flush(b) ? "ja" : "nein");
    static uint8_t sec[512];
    if (blk_rw_sync(b, false, 0, 1, sec)) {
        kprintf("  Sektor 0, gerade gelesen (synchron: Auftrag abschicken, used-Ring abfragen):\n");
        for (int r = 0; r < 4; r++) {
            kprintf("    %03x ", r * 16);
            for (int k = 0; k < 16; k++) {
                kprintf(" %02x", sec[r * 16 + k]);
            }
            kprintf("  ");
            for (int k = 0; k < 16; k++) {
                uint8_t c = sec[r * 16 + k];
                kprintf("%c", c >= 0x20 && c < 0x7F ? c : '.');
            }
            kprintf("\n");
        }
    } else {
        kprintf(ANSI_YELLOW "  Sektor 0 ließ sich nicht lesen" ANSI_RESET "\n");
    }
}

static void page_disk(void) {
    if (blk_count() == 0) {
        section("Keine Platte");
        kprintf("  (Mit make run hängt QEMU build/disk.img als virtio-blk an.)\n");
        return;
    }
    const struct blk_stats *s = blk_stats(blk_get(0));
    section("Platte 0 bisher");
    kprintf("  %lu Lese- und %lu Schreibaufträge (%lu / %lu Sektoren), %lu Fehler\n", s->reads, s->writes,
            s->sectors_read, s->sectors_written, s->errors);
    kprintf("  %lu Interrupts, %lu fertige Aufträge, höchstens %u gleichzeitig unterwegs, %lu-mal alle Plätze belegt\n",
            s->irqs, s->completions, s->max_inflight, s->slot_waits);
    kprintf("  %u Ausschnitt(e) leben noch\n", disk_views());
}

static void page_net(void) {
    if (!net_present()) {
        section("Keine Netzkarte");
        kprintf("  %s\n  (Mit make run hängt QEMU eine an: -netdev user,... -device virtio-net-pci.)\n",
                net_init_error() ? net_init_error() : "virtio-net nicht gefunden");
        return;
    }
    const struct pci_device *p = net_pci();
    const uint8_t *m = net_mac();
    section("Die Karte");
    kprintf("  PCI %02x:%02x.%x, MAC %02x:%02x:%02x:%02x:%02x:%02x, %s\n", p->bus, p->dev, p->fn, m[0], m[1], m[2], m[3],
            m[4], m[5], net_uses_msix() ? "Interrupt über MSI-X" : "ohne Interrupt (der Scheduler fragt ab)");
    kprintf("  Virtqueue 0 (Empfang): %u Puffer à 2 KiB — das Gerät füllt einen pro Rahmen\n", net_rx_size());
    kprintf("  Virtqueue 1 (Senden):  %u Puffer, %u gerade unterwegs\n", net_tx_size(), net_tx_inflight());
    const struct net_stats *s = net_stats();
    section("Bisher");
    kprintf("  %lu Rahmen empfangen (%lu Bytes), %lu gesendet (%lu Bytes)\n", s->rx_frames, s->rx_bytes, s->tx_frames,
            s->tx_bytes);
    kprintf("  %lu-mal alle Sendepuffer belegt, %lu kaputte Rahmen verworfen, %lu Interrupts, %lu-mal angestoßen\n",
            s->tx_full, s->rx_bad, s->irqs, s->kicks);
    const struct nic_info *ni = nic_info();
    kprintf("  %lu Nachricht(en) \"Rahmen da\" verschickt; %s\n", ni->events,
            ni->bound ? "gebunden (jemand hört zu)" : "niemand hört gerade zu");
}

static void page_gfx(void) {
    const struct gfx_stats *g = gfx_stats();
    section("Bildschirm");
    if (kobj_screen() == NULL) {
        kprintf("  keiner (kein Framebuffer mit 32 Bit pro Pixel)\n");
    } else {
        kprintf("  %u × %u Pixel; gehört %s\n", g->width, g->height, g->owner ? "einem Programm" : "der Text-Konsole");
        kprintf("  %lu-mal übernommen, %lu Rechtecke gefüllt, %lu Texte, %lu Leinwände gezeigt, %lu-mal auf den\n"
                "  Bildschirm gebracht (%lu Pixel)\n", g->takes, g->fills, g->texts, g->draws, g->shows, g->pixels_shown);
    }
    section("Leinwände");
    kprintf("  %lu angelegt, %lu leben noch; %lu-mal Pixel hineinkopiert\n", g->canvases, g->alive, g->blits);
    const struct term_stats *ts = term_stats();
    section("Terminals (Etappe 20b)");
    kprintf("  %lu angelegt, %lu leben noch; %lu Bytes geschrieben, %lu Tasten hineingelegt, %lu-mal gerollt\n",
            ts->created, ts->alive, ts->written, ts->pushed, ts->scrolls);
    kprintf("  Haupt-Terminal: %s; Protokoll: %s; Tastatur: %s\n", ts->main ? "ja (die Shell im Fenster)" : "keins",
            ts->log ? "ja" : "keins", kbd_owner() ? "gehört dem Desktop" : "geht an die Konsole");
    const struct mouse_stats *m = mouse_stats();
    section("Zeiger");
    if (!m->present) {
        kprintf("  keiner (QEMU: -device virtio-tablet-pci)\n");
    } else {
        kprintf("  virtio-tablet, Achsen 0..%d × 0..%d, %s; steht bei %d,%d, Tasten %u\n", m->abs_max_x, m->abs_max_y,
                m->msix ? "MSI-X" : "abgefragt", m->x, m->y, m->buttons);
        kprintf("  %lu Roh-Ereignisse, %lu Zeiger-Ereignisse, %lu Bewegungen zusammengefasst, %lu verworfen\n", m->raw,
                m->events, m->merged, m->dropped);
    }
}

static void page_persist(void) {
    const struct ckpt_stats *s = ckpt_stats();
    if (!s->enabled) {
        section("Keine Sicherungen");
        kprintf("  (keine Platte, schreibgeschützt oder kleiner als 2 MiB — die Welt lebt nur bis zum Ausschalten)\n");
        return;
    }
    section("Aufteilung der Platte");
    kprintf("  Sektor %8lu .. %8lu   für Programme (die Shell bekommt nur diesen Ausschnitt)\n", s->user_first,
            s->user_first + s->user_sectors - 1);
    for (int a = 0; a < 2; a++) {
        const struct ckpt_area_info *ai = &s->area[a];
        kprintf("  Sektor %8lu .. %8lu   Sicherung %c: ", ai->first, ai->first + ai->sectors - 1, 'A' + a);
        if (!ai->valid) {
            kprintf(ANSI_GRAY "leer oder ungültig" ANSI_RESET "\n");
        } else if (ai->empty) {
            kprintf("Nr. %lu — die Welt war zu Ende\n", ai->generation);
        } else {
            kprintf("Nr. %lu, %lu Byte, Uhr der Welt %lu.%03lu s\n", ai->generation, ai->bytes,
                    ai->world_us / 1000000, ai->world_us / 1000 % 1000);
        }
    }
    kprintf("  Automatisch sichern: %s", s->interval_s ? "" : "aus");
    if (s->interval_s) {
        kprintf("alle %lu s", s->interval_s);
    }
    kprintf(" (Kommandozeile ckpt=N); fresh=1 lädt keine Sicherung\n");
}

static void page_revoke(void) {
    section("Live vorgeführt mit einer frischen Handle-Tabelle");
    static struct cap_table t;
    cap_table_clear(&t);
    struct kobj *w = revoker_create();
    if (w == NULL) {
        kprintf("  (kein Speicher)\n");
        return;
    }
    cap_grant(&t, 0, kobj_console(), CAP_R_ALL);
    cap_grant(&t, 1, w, CAP_R_ALL);
    cap_handle con = cap_from_slot(&t, 0), wh = cap_from_slot(&t, 1);
    show_handle("Konsole in Platz 0", con, &t);
    show_handle("Widerrufer in Platz 1", wh, &t);
    const char *err;
    cap_handle k = cap_wrap(&t, con, w, &err);
    show_handle("cap.wrap(Konsole, Widerrufer)", k, &t);
    cap_handle k2 = cap_restrict(&t, k, CAP_R_WRITE, &err);
    show_handle("cap.restrict auf die Kopie", k2, &t);
    uint32_t n = revoke_now(w, &t);
    kprintf("  revoke: %u Handle(s) abgeschnitten\n", n);
    show_handle("das Original", con, &t);
    show_handle("die Kopie", k, &t);
    show_handle("die Kopie der Kopie", k2, &t);
    cap_handle again = cap_install(&t, kobj_clock(), CAP_R_READ);
    show_handle("neues Handle (Uhr)", again, &t);
    kprintf("  (neue Handles nehmen zuerst ganz freie Plätze: die Grabsteine melden noch \"widerrufen\")\n");
    cap_table_clear(&t);

    const struct revoke_stats *rs = revoke_stats();
    section("Bisher");
    kprintf("  %lu Widerrufer angelegt, %lu umgelegt, %lu Handle(s) abgeschnitten, %lu Durchlauf/Durchläufe\n",
            rs->created, rs->revoked, rs->cut, rs->passes);
}

static void page_hlist(void) {
    section("Live vorgeführt mit einer frischen Handle-Tabelle");
    static struct cap_table t;
    cap_table_clear(&t);
    struct kobj *l = hlist_create(4);
    struct kobj *w = revoker_create();
    if (l == NULL || w == NULL) {
        kprintf("  (kein Speicher)\n");
        if (l != NULL) {        // was angelegt ist, gleich wieder freigeben
            kobj_get(l);
            kobj_put(l);
        }
        if (w != NULL) {
            kobj_get(w);
            kobj_put(w);
        }
        return;
    }
    cap_grant(&t, 0, kobj_console(), CAP_R_WRITE | CAP_R_TRANSFER);
    cap_grant(&t, 1, kobj_clock(), CAP_R_READ);         // ohne Weitergaberecht
    cap_grant(&t, 2, l, CAP_R_ALL);
    cap_grant(&t, 3, w, CAP_R_ALL);
    cap_handle con = cap_from_slot(&t, 0), uhr = cap_from_slot(&t, 1), lh = cap_from_slot(&t, 2);
    show_handle("Konsole in Platz 0", con, &t);
    show_handle("Handle-Liste (4 Plätze) in Platz 2", lh, &t);
    const char *err = hlist_put_tab(&t, lh, 0, con);
    kprintf("  hput(Liste, 0, Konsole)       %s\n", err ? err : "ok — die Liste hält jetzt eine Kopie");
    err = hlist_put_tab(&t, lh, 1, uhr);
    kprintf("  hput(Liste, 1, Uhr)           %s\n", err ? err : "ok");
    err = hlist_put_tab(&t, lh, 2, lh);
    kprintf("  hput(Liste, 2, Liste)         %s\n", err ? err : "ok");
    const char *e2;
    cap_handle k = cap_wrap(&t, con, w, &e2);
    err = hlist_put_tab(&t, lh, 3, k);
    kprintf("  hput(Liste, 3, wrap(Konsole)) %s\n", err ? err : "ok — die geliehene Kopie hängt am Widerrufer");
    cap_drop(&t, con);
    cap_drop(&t, k);
    kprintf("  Konsole und Kopie in der Tabelle geschlossen — die Liste hält sie noch:\n");
    cap_handle back = CAP_HANDLE_NONE;
    err = hlist_get_tab(&t, lh, 0, &back);
    show_handle("hget(Liste, 0)", back, &t);
    revoke_now(w, &t);
    cap_handle gone = CAP_HANDLE_NONE;
    err = hlist_get_tab(&t, lh, 3, &gone);
    show_handle("hget(Liste, 3) nach revoke", gone, &t);
    cap_table_clear(&t);        // gibt die Liste frei — und mit ihr ihren Inhalt

    const struct hlist_stats *hs = hlist_stats();
    section("Bisher");
    kprintf("  %lu Liste(n) angelegt, %lu freigegeben, %lu hput, %lu hget, %lu widerrufene Plätze\n",
            hs->created, hs->freed, hs->puts, hs->gets, hs->cut);
}

static void page_bank(void) {
    const struct bank_stats *bs = bank_stats();
    section("Die Wurzel-Bank");
    kprintf("  Grenze %lu KiB (drei Viertel des freien Speichers beim Start), belegt %lu KiB\n",
            bs->root_limit / 1024, bs->root_used / 1024);
    kprintf("  Ein Task kostet seinen Programmspeicher + %lu KiB (Stapel, Rahmen, Verwaltung);\n"
            "  mem.grow verlängert den Programmspeicher in Seiten zu %u Bytes, bis %u MiB.\n",
            (bank_task_bytes(0) + 1023) / 1024, BANK_PAGE, VM_GROW_MAX >> 20);
    section("Bisher");
    kprintf("  %lu Bank/Bänke angelegt, %lu zerstört, %u leben noch; %lu Mal reichte eine Bank nicht,\n"
            "  %lu Seiten Programmspeicher dazugewachsen\n",
            bs->created, bs->destroyed, (unsigned)bs->alive, bs->refused, bs->grown_pages);
}

static void page_ablage(void) {
    uint64_t minted, badged;
    chan_badge_stats(&minted, &badged);
    section("Marken bisher");
    kprintf("  %lu Sendeende(n) mit Marke geprägt, %lu Nachricht(en) mit Marke verschickt\n", minted, badged);
    section("Eine Schublade, wie die Ablage sie prägt");
    kprintf("  Marke = Generation << 10 | Nummer << 2 | Rechte (1 lesen, 2 schreiben)\n"
            "  Wurzel:            Generation 1, Nummer 0, lesen+schreiben  -> Marke %u\n"
            "  nur_lesen(Wurzel): dieselbe Schublade, nur lesen            -> Marke %u\n"
            "  Wird eine Schublade entfernt, zählt ihre Generation beim nächsten Anlegen hoch: alte\n"
            "  Handles darauf passen nicht mehr (VERALTET) — wie die Generation in jedem Handle-Wert.\n",
            (1u << 10) | 3u, (1u << 10) | 1u);
}

static const char *task_state_name(enum task_state s) {
    switch (s) {
    case TASK_DONE:    return "fertig";
    case TASK_TRAPPED: return "abgebrochen";
    case TASK_KILLED:  return "beendet";
    case TASK_READY:   return "bereit";
    case TASK_BLOCKED: return "wartet";
    default:           return "?";
    }
}

static void page_tasks(void) {
    section("Alle Tasks seit dem Start");
    kprintf(ANSI_GRAY "  %-3s %-16s %-8s %-12s %5s %8s %9s %8s %11s %9s" ANSI_RESET "\n", "ID", "Programm",
            "Erzeuger", "Zustand", "Exit", "Scheiben", "unterbr.", "wartete", "Anweisungen", "Zeit ms");
    for (size_t i = 0; i < task_history_count(); i++) {
        const struct task_record *r = task_history(i);
        kprintf("  %-3d %-16s %-8d %-12s %5ld %8lu %9lu %8lu %11lu %9lu\n", r->id, r->name, r->parent,
                task_state_name(r->state), r->exit_code, r->slices, r->preempted, r->blocked, r->executed,
                r->us / 1000);
        if (r->trap[0]) {
            kprintf("      " ANSI_YELLOW "%s" ANSI_RESET "\n", r->trap);
        }
    }
    kprintf("\n  %lu Wechsel insgesamt. \"Scheiben\" = wie oft der Task drankam, \"unterbr.\" = wie oft der\n"
            "  Timer ihn mitten in der Arbeit abgelöst hat, \"wartete\" = wie oft er sich schlafen gelegt hat.\n",
            sched_switches());
}

static void page_done(void) {
    bool us = trace_tsc_hz() != 0;
    section(us ? "Zeitleiste (Mikrosekunden)" : "Zeitleiste (CPU-Takte)");
    kprintf(ANSI_GRAY "  %-3s %-44s %14s %14s %10s" ANSI_RESET "\n", "#", "Phase", "Start", "Dauer", "Ereign.");
    kprintf("  %-3d %-44s %14s %14s %10s\n", 1, titles[PH_FIRMWARE], "-", "nicht messbar", "-");
    for (int p = PH_ENTRY; p < PH_COUNT; p++) {
        uint64_t start = trace_phase_start(p);
        if (start == ~0ULL) {
            continue;
        }
        uint64_t next = ~0ULL;
        for (int q = p + 1; q < PH_COUNT && next == ~0ULL; q++) {
            next = trace_phase_start(q);
        }
        size_t n = 0;
        for (size_t i = 0; i < trace_count(); i++) {
            n += trace_get(i)->phase == p;
        }
        uint64_t s = us ? trace_tsc_to_us(start) : start;
        if (next != ~0ULL) {
            uint64_t d = next - start - trace_phase_paused(p);
            kprintf("  %-3d %-44s %14lu %14lu %10lu\n", p + 1, titles[p], s, us ? trace_tsc_to_us(d) : d,
                    (uint64_t)n);
        } else {
            kprintf("  %-3d %-44s %14lu %14s %10lu\n", p + 1, titles[p], s, "-", (uint64_t)n);
        }
    }
    kprintf("\n  %lu Ereignisse aufgezeichnet%s\n", (uint64_t)trace_count(),
            trace_dropped() ? " (Puffer voll — spätere fehlen)" : "");
    kprintf("  Die Dauer ist reine Rechenzeit — die Zeit, die eine Seite auf deine Taste gewartet hat, ist abgezogen.\n"
            "  \"Start\" enthält sie dagegen, deshalb springen die Startwerte ab Schritt 7.\n");
}

/* ===== Schnittstelle ======================================================= */

void explain_init(void) {
    char v[8];
    enabled = boot_cmdline_get("step", v, sizeof v) && strcmp(v, "1") == 0;
}

bool explain_enabled(void) {
    return enabled && !skip_rest;
}

void explain_set_reclaimed(uint64_t bytes) {
    reclaimed_bytes = bytes;
}

void explain_step(enum phase p) {
    if (!explain_enabled()) {
        return;
    }
    // Anzeigen und Warten zählt nicht zur Laufzeit der Phase, in der wir gerade sind.
    uint64_t t0 = trace_now();
    header(p);
    kprintf("%s", intros[p]);
    switch (p) {
    case PH_FIRMWARE: page_firmware(); break;
    case PH_ENTRY:    page_entry();    break;
    case PH_GDT:      page_gdt();      break;
    case PH_IDT:      page_idt();      break;
    case PH_BOOTINFO: page_bootinfo(); break;
    case PH_CONSOLE:  page_console();  break;
    case PH_PMM:      page_pmm();      break;
    case PH_VMM:      page_vmm();      break;
    case PH_RECLAIM:  page_reclaim();  break;
    case PH_HEAP:     page_heap();     break;
    case PH_OUTPUT:   page_output();   break;
    case PH_SELFTEST: page_selftest(); break;
    case PH_ACPI:     page_acpi();     break;
    case PH_APIC:     page_apic();     break;
    case PH_TIMER:    page_timer();    break;
    case PH_KEYBOARD: page_keyboard(); break;
    case PH_VM:       page_vm();       break;
    case PH_CAPS:     page_caps();     break;
    case PH_TASKS:    page_tasks();    break;
    case PH_CHANNELS: page_tasks();    break;      // dieselbe Tabelle: jetzt mit kanal und grossdienst
    case PH_REVOKE:   page_revoke(); page_tasks(); break;
    case PH_HLIST:    page_hlist(); page_tasks(); break;
    case PH_BANK:     page_bank(); page_tasks(); break;
    case PH_ABLAGE:   page_ablage(); page_tasks(); break;
    case PH_PCI:      page_pci();      break;
    case PH_DISK:     page_disk(); page_tasks(); break;
    case PH_NET:      page_net(); page_tasks(); break;
    case PH_GFX:      page_gfx(); page_tasks(); break;
    case PH_PERSIST:  page_persist();  break;
    case PH_DONE:     page_done();     break;
    default: break;
    }
    if (p != PH_DONE && p != PH_FIRMWARE && p != PH_VM) {   // VM-Seite: die Liste oben zeigt dasselbe
        events_of(p);
    }
    if (p == PH_DONE) {
        kprintf("\n");
        trace_add_pause(trace_now() - t0);
        return;     // letzte Seite bleibt einfach stehen
    }
    if (p == PH_KEYBOARD) {
        trace_add_pause(trace_now() - t0);
        return;     // die Seite hat schon selbst auf Enter gewartet
    }
    if (wait_key()) {
        skip_rest = true;
        kprintf("\x1b[2J\x1b[H");
    }
    if (keyboard_ready()) {
        // Ab Etappe 4 gehört Port 0x60 dem Interrupt-Handler: nur seinen Puffer leeren
        timer_sleep_ms(30);     // die Freigabe der Taste noch ankommen lassen
        drain_keyboard();
    } else {
        // Die Freigabe der Taste ("break code") nicht im Controller liegen lassen:
        // ein voller Ausgabepuffer würde später weitere Tastatur-Interrupts blockieren.
        for (int i = 0; i < 100000 && !(inb(PS2_STATUS) & 1); i++) {
            __asm__ volatile ("pause");
        }
        drain_input();
    }
    trace_add_pause(trace_now() - t0);
}

/* ===== Export für den HTML-Viewer ==========================================
 *
 * Am Ende des Starts (und bei einer Panic) geht der komplette Trace als ein
 * JSON-Dokument über COM2 hinaus, eingerahmt von Markierungszeilen.
 * tools/trace.py startet QEMU, fängt das auf und baut daraus build/trace.html.
 *
 * 64-Bit-Werte stehen als Hex-Strings im JSON: JavaScript-Zahlen sind nur bis
 * 2^53 genau, Kerneladressen wie 0xffffffff80000000 wären sonst falsch.
 * Entschlüsselt (Bits von CR0, GDT-Einträge, ...) wird erst im Browser.
 */

static char jbuf[256];

static void jraw(const char *s) {
    serial2_write(s, strlen(s));
}

__attribute__((format(printf, 1, 2)))
static void jf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(jbuf, sizeof jbuf, fmt, ap);
    va_end(ap);
    serial2_write(jbuf, n < (int)sizeof jbuf ? (size_t)n : sizeof jbuf - 1);
}

/* JSON-String mit Escapes; UTF-8 geht unverändert durch. */
static void jstr(const char *s) {
    jraw("\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            char e[2] = { '\\', (char)c };
            serial2_write(e, 2);
        } else if (c == '\n') {
            jraw("\\n");
        } else if (c < 0x20) {
            jf("\\u%04x", c);
        } else {
            serial2_write((const char *)&c, 1);
        }
    }
    jraw("\"");
}

static const char *type_name_plain(uint64_t type) {
    switch (type) {
    case LIMINE_MEMMAP_USABLE:                 return "frei";
    case LIMINE_MEMMAP_RESERVED:               return "reserviert";
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:       return "ACPI (zurückholbar)";
    case LIMINE_MEMMAP_ACPI_NVS:               return "ACPI NVS";
    case LIMINE_MEMMAP_BAD_MEMORY:             return "defekt";
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return "Bootloader";
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: return "Kernel";
    case LIMINE_MEMMAP_FRAMEBUFFER:            return "Framebuffer";
    case LIMINE_MEMMAP_RESERVED_MAPPED:        return "reserviert (gemappt)";
    default:                                   return "?";
    }
}

void explain_export(bool crashed) {
    static bool done;
    if (done || !serial2_init()) {
        return;     // schon exportiert, oder kein COM2 (z. B. echte Hardware ohne zweiten Port)
    }
    done = true;

    jraw("\n@@VOID-TRACE-BEGIN@@\n{\"version\":1");
    jf(",\"crashed\":%s", crashed ? "true" : "false");
    jraw(",\"loader\":"); jstr(boot_loader_name());
    jraw(",\"loader_version\":"); jstr(boot_loader_version());
    jraw(",\"firmware\":"); jstr(boot_firmware_name());
    jraw(",\"cmdline\":"); jstr(boot_cmdline());
    jf(",\"hhdm\":\"%#lx\",\"kernel_virt\":\"%#lx\",\"kernel_phys\":\"%#lx\"",
       boot_hhdm_offset(), boot_kernel_virt_base(), boot_kernel_phys_base());

    const struct entry_state *es = trace_entry_state();
    jf(",\"entry\":{\"rsp\":\"%#lx\",\"cr0\":\"%#lx\",\"cr3\":\"%#lx\",", es->rsp, es->cr0, es->cr3);
    jf("\"cr4\":\"%#lx\",\"efer\":\"%#lx\",\"rflags\":\"%#lx\"}", es->cr4, es->efer, es->rflags);

    // Phasen mit Titel, Erklärtext und Zeiten
    jraw(",\"phases\":[");
    for (int p = 0; p < PH_COUNT; p++) {
        uint64_t start = trace_phase_start(p);
        jf("%s{\"id\":%d,\"key\":\"%s\",\"title\":", p ? "," : "", p, keys[p]);
        jstr(titles[p]);
        jraw(",\"intro\":");
        jstr(intros[p]);
        if (start == ~0ULL || p == PH_FIRMWARE) {
            jraw(",\"start\":null");
        } else {
            jf(",\"start\":%lu", start);
        }
        jf(",\"paused\":%lu}", trace_phase_paused(p));
    }
    jraw("]");

    // Ereignisse — hier wird der Text endlich formatiert
    jraw(",\"events\":[");
    char text[192];
    for (size_t i = 0; i < trace_count(); i++) {
        const struct trace_event *e = trace_get(i);
        if (e->fmt == NULL) {
            continue;
        }
        ksnprintf(text, sizeof text, e->fmt, e->a[0], e->a[1], e->a[2], e->a[3]);
        jf("%s{\"seq\":%u,\"tsc\":%lu,\"phase\":%u,\"cat\":\"%s\",\"text\":", i ? "," : "",
           e->seq, e->tsc, e->phase, trace_cat_name(e->cat));
        jstr(text);
        jraw("}");
    }
    jf("],\"dropped\":%lu", (uint64_t)trace_dropped());

    jraw(",\"memmap\":[");
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        jf("%s{\"base\":\"%#lx\",\"length\":\"%#lx\",\"type\":%lu,\"name\":", i ? "," : "",
           r->base, r->length, r->type);
        jstr(type_name_plain(r->type));
        jraw("}");
    }
    jraw("]");

    // Seitentabellen-Vergleich (in explain_capture_vmm festgehalten)
    jf(",\"vmm\":{\"limine_root\":\"%#lx\",\"void_root\":\"%#lx\",\"rows\":[", cap_root[0], cap_root[1]);
    for (int i = 0; i < nvrows; i++) {
        char l[48], o[48];
        mapping_str(&vrows[i], 0, false, l, sizeof l);
        mapping_str(&vrows[i], 1, false, o, sizeof o);
        jf("%s{\"what\":", i ? "," : "");
        jstr(vrows[i].what);
        jf(",\"addr\":\"%#lx\",\"limine\":\"%s\",\"void\":\"%s\"", vrows[i].addr, l, o);
        jf(",\"limine_wx\":%s,\"void_wx\":%s}",
           vrows[i].mapped[0] && (vrows[i].flags[0] & VMM_WRITE) && (vrows[i].flags[0] & VMM_EXEC) ? "true" : "false",
           vrows[i].mapped[1] && (vrows[i].flags[1] & VMM_WRITE) && (vrows[i].flags[1] & VMM_EXEC) ? "true" : "false");
    }
    jraw("]}");

    // GDT roh (sgdt) — der Viewer entschlüsselt die Einträge
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) g;
    __asm__ volatile ("sgdt %0" : "=m"(g));
    jf(",\"gdt\":{\"base\":\"%#lx\",\"entries\":[", g.base);
    for (int i = 0; i < (g.limit + 1) / 8; i++) {
        jf("%s\"%#lx\"", i ? "," : "", ((uint64_t *)g.base)[i]);
    }
    jraw("]}");

    struct pmm_stats ps = pmm_stats();
    struct vmm_stats vs = vmm_stats();
    struct heap_stats hs = heap_stats();
    uint64_t bphys = 0, bbytes = 0, bpages = 0;
    if (trace_phase_start(PH_PMM) != ~0ULL) {
        pmm_bitmap_info(&bphys, &bbytes, &bpages);
    }
    jf(",\"stats\":{\"pmm_total\":%lu,\"pmm_free\":%lu,\"reclaimed\":%lu,", ps.total_pages, ps.free_pages,
       reclaimed_bytes);
    jf("\"pt_pages\":%lu,\"maps_2m\":%lu,\"maps_4k\":%lu,", vs.pt_pages, vs.maps_2m, vs.maps_4k);
    jf("\"heap_slabs\":%lu,\"heap_small\":%lu,\"heap_large\":%lu,", hs.slabs, hs.small_objects,
       hs.large_objects);
    jf("\"bitmap_phys\":\"%#lx\",\"bitmap_bytes\":%lu,", bphys, bbytes);
    const struct kprintf_stats *ks = kprintf_stats();
    const struct console_stats *cs = console_stats();
    jf("\"out_bytes\":%lu,\"out_drains\":%lu,\"out_dropped\":%lu,\"out_max\":%u,\"out_ring\":%u,", ks->bytes,
       ks->drains, ks->dropped, ks->max_used, ks->ring_size);
    jf("\"shadow_bytes\":%lu,\"glyphs\":%lu,\"scrolls\":%lu,\"flushes\":%lu,\"pixels_copied\":%lu}",
       cs->shadow_bytes, cs->glyphs, cs->scrolls, cs->flushes, cs->pixels_copied);
    jraw(",\"pci\":[");
    for (uint32_t i = 0; i < pci_count(); i++) {
        const struct pci_device *d = pci_get(i);
        jf("%s{\"bdf\":\"%02x:%02x.%x\",\"id\":\"%04x:%04x\",\"class\":", i ? "," : "", d->bus, d->dev, d->fn,
           d->vendor, d->device);
        jstr(pci_class_name(d));
        jf(",\"driver\":%s,\"bars\":[", d->driver ? "\"virtio-blk\"" : "null");
        bool first = true;
        for (int b = 0; b < 6; b++) {
            if (d->bar[b].size != 0) {
                jf("%s{\"n\":%d,\"io\":%s,\"base\":\"%#lx\",\"size\":%lu}", first ? "" : ",", b,
                   d->bar[b].io ? "true" : "false", d->bar[b].base, d->bar[b].size);
                first = false;
            }
        }
        jraw("]}");
    }
    jraw("],\"disks\":[");
    for (uint32_t i = 0; i < blk_count(); i++) {
        struct blk_dev *b = blk_get(i);
        const struct blk_stats *s = blk_stats(b);
        jf("%s{\"sectors\":%lu,\"readonly\":%s,\"msix\":%s,\"queue\":%u,\"reads\":%lu,\"writes\":%lu,"
           "\"sectors_read\":%lu,\"sectors_written\":%lu,\"errors\":%lu,\"irqs\":%lu,\"max_inflight\":%u}",
           i ? "," : "", blk_sectors(b), blk_readonly(b) ? "true" : "false", blk_uses_msix(b) ? "true" : "false",
           blk_queue_size(b), s->reads, s->writes, s->sectors_read, s->sectors_written, s->errors, s->irqs,
           s->max_inflight);
    }
    jraw("]");
    const struct ckpt_stats *ck = ckpt_stats();
    jf(",\"persist\":{\"enabled\":%s,\"user_sectors\":%lu,\"interval_s\":%lu,\"areas\":[", ck->enabled ? "true" : "false",
       ck->user_sectors, ck->interval_s);
    for (int a = 0; a < 2; a++) {
        const struct ckpt_area_info *ai = &ck->area[a];
        jf("%s{\"first\":%lu,\"sectors\":%lu,\"valid\":%s,\"empty\":%s,\"generation\":%lu,\"bytes\":%lu}",
           a ? "," : "", ai->first, ai->sectors, ai->valid ? "true" : "false", ai->empty ? "true" : "false",
           ai->generation, ai->bytes);
    }
    jraw("]}");
    const struct revoke_stats *rs = revoke_stats();
    jf(",\"revoke\":{\"created\":%lu,\"revoked\":%lu,\"cut\":%lu,\"passes\":%lu}", rs->created, rs->revoked,
       rs->cut, rs->passes);
    const struct bank_stats *bks = bank_stats();
    jf(",\"bank\":{\"created\":%lu,\"destroyed\":%lu,\"refused\":%lu,\"grown_pages\":%lu,\"root_limit\":%lu,\"root_used\":%lu}",
       bks->created, bks->destroyed, bks->refused, bks->grown_pages, bks->root_limit, bks->root_used);
    uint64_t bmint, bsent;
    chan_badge_stats(&bmint, &bsent);
    jf(",\"ablage\":{\"minted\":%lu,\"badged\":%lu}", bmint, bsent);
    {
        const struct gfx_stats *gs = gfx_stats();
        const struct mouse_stats *ms = mouse_stats();
        jf(",\"gfx\":{\"screen\":%s,\"width\":%u,\"height\":%u,\"canvases\":%lu,\"alive\":%lu,\"fills\":%lu,"
           "\"texts\":%lu,\"blits\":%lu,\"draws\":%lu,\"shows\":%lu,\"takes\":%lu,\"mouse\":%s,\"mouse_events\":%lu}",
           kobj_screen() ? "true" : "false", gs->width, gs->height, gs->canvases, gs->alive, gs->fills, gs->texts,
           gs->blits, gs->draws, gs->shows, gs->takes, ms->present ? "true" : "false", ms->events);
    }
    if (net_present()) {
        const struct net_stats *ns = net_stats();
        const uint8_t *m = net_mac();
        jf(",\"net\":{\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"msix\":%s,\"rx_size\":%u,\"tx_size\":%u,"
           "\"rx_frames\":%lu,\"rx_bytes\":%lu,\"tx_frames\":%lu,\"tx_bytes\":%lu,\"tx_full\":%lu,\"rx_bad\":%lu,"
           "\"irqs\":%lu,\"events\":%lu}", m[0], m[1], m[2], m[3], m[4], m[5], net_uses_msix() ? "true" : "false",
           net_rx_size(), net_tx_size(), ns->rx_frames, ns->rx_bytes, ns->tx_frames, ns->tx_bytes, ns->tx_full,
           ns->rx_bad, ns->irqs, nic_info()->events);
    }
    const struct hlist_stats *hls = hlist_stats();
    jf(",\"hlist\":{\"created\":%lu,\"freed\":%lu,\"puts\":%lu,\"gets\":%lu,\"cut\":%lu,\"alive\":%lu}",
       hls->created, hls->freed, hls->puts, hls->gets, hls->cut, (uint64_t)hls->alive);

    // Etappe 4: Hardware, Interrupts, Zeit, Eingabe
    jf(",\"tsc_hz\":%lu", trace_tsc_hz());
    const struct acpi_info *ai = acpi_info();
    jf(",\"acpi\":{\"present\":%s,\"revision\":%u,\"oem\":", ai->present ? "true" : "false", ai->revision);
    jstr(ai->oem);
    jf(",\"rsdp\":\"%#lx\",\"lapic\":\"%#lx\",\"has_8259\":%s,\"tables\":[", ai->rsdp_phys, ai->lapic_phys,
       ai->has_8259 ? "true" : "false");
    for (int i = 0; i < ai->ntables; i++) {
        jf("%s\"%s\"", i ? "," : "", ai->tables[i]);
    }
    jraw("],\"cpus\":[");
    for (int i = 0; i < ai->ncpus; i++) {
        jf("%s%u", i ? "," : "", ai->cpu_apic_ids[i]);
    }
    jraw("],\"ioapics\":[");
    for (int i = 0; i < ai->nioapics; i++) {
        jf("%s{\"id\":%u,\"phys\":\"%#lx\",\"gsi_base\":%u}", i ? "," : "", ai->ioapics[i].id,
           ai->ioapics[i].phys, ai->ioapics[i].gsi_base);
    }
    jraw("],\"isos\":[");
    for (int i = 0; i < ai->nisos; i++) {
        jf("%s{\"irq\":%u,\"gsi\":%u,\"flags\":%u}", i ? "," : "", ai->isos[i].irq, ai->isos[i].gsi,
           ai->isos[i].flags);
    }
    jraw("]}");
    const struct apic_state *as = apic_state();
    jf(",\"apic\":{\"lapic_phys\":\"%#lx\",\"lapic_id\":%u,\"lapic_version\":\"%#x\",\"svr\":\"%#x\",",
       as->lapic_phys, as->lapic_id, as->lapic_version, as->svr);
    jf("\"ioapic_phys\":\"%#lx\",\"ioapic_entries\":%u,\"pic_masked\":%s,", as->ioapic_phys,
       as->ioapic_entries, as->pic_masked ? "true" : "false");
    jf("\"kbd_irq\":%u,\"kbd_gsi\":%u,\"kbd_vector\":%u,\"kbd_redirection\":\"%#lx\",\"spurious\":%lu}",
       as->kbd_irq, as->kbd_gsi, as->kbd_vector, as->kbd_redirection, idt_spurious_count());
    jf(",\"timer\":{\"tsc_hz\":%lu,\"lapic_hz\":%lu,\"hz\":%d,\"ticks\":%lu,\"uptime_us\":%lu}",
       timer_tsc_hz(), timer_lapic_hz(), TIMER_HZ, timer_ticks(), timer_now_us());
    jf(",\"keyboard\":{\"ready\":%s,\"config\":%u,\"irqs\":%lu}", keyboard_ready() ? "true" : "false",
       keyboard_config(), keyboard_irqs());

    // Etappe 7: Tasks
    jf(",\"switches\":%lu,\"tasks\":[", sched_switches());
    for (size_t i = 0; i < task_history_count(); i++) {
        const struct task_record *r = task_history(i);
        jf("%s{\"id\":%d,\"parent\":%d,\"name\":", i ? "," : "", r->id, r->parent);
        jstr(r->name);
        jf(",\"state\":\"%s\",\"exit\":%ld,\"slices\":%lu,\"preempted\":%lu,\"blocked\":%lu,",
           task_state_name(r->state), r->exit_code, r->slices, r->preempted, r->blocked);
        jf("\"executed\":%lu,\"us\":%lu,\"trap\":", r->executed, r->us);
        jstr(r->trap);
        jraw("}");
    }
    jraw("]");

    // Etappe 5: Programme
    jraw(",\"vm\":[");
    for (size_t i = 0; i < vmboot_count(); i++) {
        const struct vmboot_result *r = vmboot_get(i);
        jf("%s{\"name\":", i ? "," : "");
        jstr(r->name);
        jf(",\"verified\":%s,\"funcs\":%u,\"instr\":%u,\"mem\":%u,\"ran\":%s,\"status\":\"%s\",",
           r->verified ? "true" : "false", r->nfuncs, r->ninstr, r->mem_size, r->ran ? "true" : "false",
           !r->ran ? "" : r->status == VM_DONE ? "done" : "trap");
        jf("\"exit\":%ld,\"executed\":%lu,\"us\":%lu,\"error\":", r->exit_code, r->executed, r->us);
        jstr(r->error);
        jraw(",\"where\":");
        jstr(r->where);
        jraw("}");
    }
    jraw("]");
    jraw("}\n@@VOID-TRACE-END@@\n");
}
