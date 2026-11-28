# void-Bytecode (VBC), Version 1

Programme laufen in void nicht direkt auf der CPU, sondern in einer kleinen virtuellen
Maschine im Kernel (`kernel/src/vm.c`). Bevor ein Programm startet, prüft der **Verifier**
den gesamten Code. Was er durchlässt, kann zur Laufzeit nichts kaputt machen außer sich selbst:

- es kann nur seinen **eigenen Speicher** lesen und schreiben (jeder Zugriff hat eine Grenzprüfung),
- es kann **keine Handles fälschen**: Handles sind ein eigener Typ, den keine Anweisung aus
  einer Zahl erzeugt und der nicht im Speicher abgelegt werden kann,
- es kann nur zu **Blockgrenzen springen**, nie mitten in eine Anweisung,
- Fehler zur Laufzeit (Division durch 0, Zugriff außerhalb, Endlosschleife) beenden nur
  das Programm mit einer Meldung — nie den Kernel.

Das Vorbild ist WebAssembly; die Isolation durch Prüfung statt durch Hardware stammt aus
*Singularity* (Microsoft Research, 2007).

## Werte und Typen

| Typ | Kürzel | Kodierung | Bedeutung |
|---|---|---|---|
| Zahl   | `i` | `0x7E` | 64 Bit, Zweierkomplement |
| Handle | `h` | `0x6F` | Verweis auf ein Kernel-Objekt (Konsole, Uhr, ...) |

Die Maschine ist eine **Stackmaschine**: Anweisungen nehmen ihre Argumente vom Stapel und
legen Ergebnisse darauf ab. Jede Funktion hat zusätzlich **lokale Variablen** (Parameter
zuerst, dann deklarierte Locals), jeweils mit festem Typ. Locals beginnen mit 0, Handle-Locals
dürfen erst gelesen werden, nachdem sie gesetzt wurden (der Verifier prüft das nicht — ein
ungesetzter Handle-Local ist "leer" und `cap.call` darauf ist ein Laufzeitfehler).

## Dateiformat

Alle Zahlen little-endian.

```
Offset  Größe  Inhalt
0       4      Magie "VOID"
4       2      Version = 1
6       2      Anzahl Funktionen (1–256)
8       4      Größe des Speichers in Byte (0–1 MiB)
12      2      Index der Startfunktion (main)
14      2      Anzahl Datensegmente
16      ...    Datensegmente:  u32 Offset, u32 Länge, Bytes
        ...    Funktionen:     u8 Anzahl Parameter, je u8 Typ
                               u8 Anzahl Ergebnisse (0 oder 1), ggf. u8 Typ
                               u8 Anzahl Locals, je u8 Typ
                               u32 Codelänge, Code
        ...    optional Namen: für jede Funktion u8 Länge, Zeichen
```

Die Startfunktion hat keine Parameter und gibt eine Zahl zurück (Exit-Code).

## Anweisungen

`[a b] → [c]` heißt: nimmt a und b vom Stapel (b liegt oben), legt c darauf.
Immediates folgen direkt dem Opcode.

| Opcode | Name | Immediate | Stapel |
|---|---|---|---|
| `0x00` | `unreachable` | | Laufzeitfehler |
| `0x01` | `nop` | | |
| `0x02` | `drop` | | `[x] → []` |
| `0x03` | `dup` | | `[x] → [x x]` |
| `0x04` | `swap` | | `[a b] → [b a]` |
| `0x05` | `trap` | u8 Grund | Laufzeitfehler mit Grund (1 Puffer-Index, 2 abort, 3 Text-Index) |
| `0x10` | `i64.const` | i64 | `[] → [i]` |
| `0x20` | `local.get` | u8 Index | `[] → [t]` |
| `0x21` | `local.set` | u8 Index | `[t] → []` |
| `0x22` | `local.tee` | u8 Index | `[t] → [t]` |
| `0x30`–`0x3C` | `add sub mul div_s rem_s div_u rem_u and or xor shl shr_s shr_u` | | `[i i] → [i]` |
| `0x40`–`0x47` | `eq ne lt_s gt_s le_s ge_s lt_u gt_u` | | `[i i] → [i]` (0 oder 1) |
| `0x48` | `eqz` | | `[i] → [i]` |
| `0x50` | `load8_u` | u32 Offset | `[i Adresse] → [i]` |
| `0x51` | `load64` | u32 Offset | `[i Adresse] → [i]` |
| `0x52` | `store8` | u32 Offset | `[i Adresse, i Wert] → []` |
| `0x53` | `store64` | u32 Offset | `[i Adresse, i Wert] → []` |
| `0x54` | `mem.size` | | `[] → [i]` |
| `0x60` | `block` | u8 Blocktyp | |
| `0x61` | `loop` | u8 Blocktyp | |
| `0x62` | `if` | u8 Blocktyp | `[i Bedingung] → []` |
| `0x63` | `else` | | |
| `0x64` | `end` | | |
| `0x65` | `br` | u8 Tiefe | |
| `0x66` | `br_if` | u8 Tiefe | `[i] → []` |
| `0x67` | `return` | | |
| `0x68` | `call` | u16 Funktion | Parameter → Ergebnis |
| `0x70` | `cap.get` | u8 Platz | `[] → [h]` |
| `0x71` | `cap.call` | u8 Operation, u8 n | `[h, i × n] → [i]` |
| `0x72` | `cap.restrict` | | `[h, i Maske] → [h']` neues Handle, Rechte = alt UND Maske |
| `0x73` | `cap.drop` | | `[h] → []` Handle schließen |
| `0x74` | `cap.rights` | | `[h] → [i]` Rechte (Bits: 1 lesen, 2 schreiben, 4 weitergeben) |
| `0x75` | `cap.type` | | `[h] → [i]` Objekttyp (1 Konsole, 2 Uhr) |

**Blocktyp:** `0x40` = kein Ergebnis, `0x7E` = eine Zahl, `0x6F` = ein Handle.

**Speicherzugriffe:** effektive Adresse = Adresse vom Stapel + Offset. Liegt der Zugriff nicht
vollständig im Speicher des Programms, ist das ein Laufzeitfehler.

**Sprünge:** `br n` springt zum n-ten umgebenden Block (0 = innerster). Bei `block` und `if`
geht es hinter das zugehörige `end` (mit dem Ergebnis des Blocks), bei `loop` zurück an den
Anfang der Schleife. Der Funktionsrumpf ist der äußerste Block; `br` dorthin wirkt wie `return`.

**Arithmetik:** Überlauf rechnet modulo 2^64. Division oder Rest durch 0 sowie
`INT64_MIN / -1` und `INT64_MIN % -1` sind Laufzeitfehler. Schiebeweiten werden modulo 64 genommen.

## Handles, Rechte und `cap.call`

Jedes laufende Programm hat eine **Handle-Tabelle** mit 32 Plätzen, die sein Erzeuger befüllt
(void kennt kein `fork`: ein Programm startet mit genau den Handles, die man ihm gibt).
`cap.get n` legt das Handle aus Platz n auf den Stapel — ist der Platz leer, ist das ein
Laufzeitfehler. `cap.call op n` ruft Operation `op` auf dem Objekt hinter dem Handle auf.

| Objekt | op | Name | Argumente | Ergebnis |
|---|---|---|---|---|
| Konsole | 0 | `write` | Adresse, Länge | geschriebene Bytes (höchstens 4096 pro Aufruf; Steuerzeichen werden zu `?`) |
| Konsole | 1 | `getc` | – | nächstes Zeichen (Unicode), wartet |
| Uhr | 0 | `now` | – | Mikrosekunden seit dem Start |

Jedes Handle trägt **Rechte**: lesen (1), schreiben (2), weitergeben (4). `write` braucht
Schreib-, `getc` und `now` brauchen Leserecht. `cap.restrict` erzeugt ein neues Handle auf
dasselbe Objekt mit *weniger* Rechten (alt UND Maske) — mehr Rechte bekommt man nie.
`cap.drop` schließt ein Handle. Ein Handle-Wert enthält Platz und **Generation**: wird ein
Platz geschlossen und neu belegt, passen alte Kopien des Werts nicht mehr (Laufzeitfehler
"Handle ist geschlossen"). Beim Start bekommen Programme die Konsole nur mit Schreibrecht;
interaktiv gestartete (`run=NAME`) auch mit Leserecht.

## Was der Verifier prüft

1. Kopf, Größen und Grenzen: Magie, Version, ≤ 256 Funktionen, Speicher ≤ 1 MiB, alle
   Datensegmente liegen im Speicher, kein Byte des Moduls bleibt unerklärt.
2. Jede Anweisung ist bekannt, ihre Immediates liegen vollständig im Code.
3. Typen auf dem Stapel, Anweisung für Anweisung: genug Werte, richtige Typen
   (z. B. `add` nur auf Zahlen, `cap.call` nur auf einem Handle).
4. Blöcke sind korrekt verschachtelt; `else` nur in `if`; jeder Block hinterlässt genau
   seinen Ergebnistyp; ein `if` mit Ergebnis braucht ein `else`.
5. `br`-Tiefen zeigen auf existierende Blöcke; mitgenommene Ergebnisse haben den richtigen Typ.
6. Nach `br`, `return` und `unreachable` muss direkt `end` oder `else` folgen
   (Vereinfachung gegenüber WebAssembly: kein toter Code).
7. Locals- und Funktionsindizes existieren, Aufrufe haben passende Argumenttypen.
8. Die größte Stapelhöhe jeder Funktion wird bestimmt — der Interpreter prüft damit beim
   Aufruf, ob der Platz reicht.

Zur Laufzeit bleiben nur Prüfungen übrig, die von Daten abhängen: Speichergrenzen,
Division durch 0, leere Handle-Plätze, Aufruftiefe und das Zeitbudget (Anzahl Anweisungen).
