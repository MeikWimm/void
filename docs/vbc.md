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
| `0x05` | `trap` | u8 Grund | Laufzeitfehler mit Grund (1 Puffer-Index, 2 abort, 3 Text-Index, 4 Feld-Index, 5 Bereich a..b, 6 falsche Art von Handle) |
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
| `0x73` | `cap.drop` | | `[h] → []` Handle schließen (das leere Handle: nichts zu tun) |
| `0x74` | `cap.rights` | | `[h] → [i]` Rechte (Bits: 1 lesen, 2 schreiben, 4 weitergeben; leeres oder widerrufenes Handle: 0) |
| `0x75` | `cap.type` | | `[h] → [i]` Objekttyp (0 leer, 1 Konsole, 2 Uhr, 3 Katalog, 4 Programm, 5 Task, 6 Kanal, 7 Unterbrechung, 8 Taskliste, 9 Widerrufer, 10 Platte, 11 Sicherung, 12 Handle-Liste, 13 Speicherbank, 14 Netzkarte, 15 Leinwand, 16 Bildschirm, 17 Zeiger, 18 Tastatur; widerrufen: 0 — ein Terminal ist Typ 1, eine Konsole) |
| `0x76` | `cap.callh` | u8 Operation, u8 n | `[h, i × n] → [h']` Operation, die ein Handle liefert |
| `0x77` | `task.spawn` | u8 n | `[Programm, h × n] → [Task]` neuer Task mit genau diesen Handles (Recht "weitergeben"); das leere Handle lässt seinen Platz frei |
| `0x78` | `chan.new` | | `[] → [h]` neuer Kanal, Empfangsende |
| `0x79` | `chan.send` | u8 n | `[Sendeende, i Adresse, i Länge, h × n] → [i]` Nachricht mit bis zu 4 Handles; 0 gesendet, -1 niemand empfängt mehr. Empfangsenden dürfen nicht mitreisen |
| `0x7A` | `cap.none` | | `[] → [h]` das leere Handle |
| `0x7B` | `err.text` | | `[i Adresse, i max] → [i Länge]` Grund, warum das letzte `open`/`spawn` ein leeres Handle lieferte (0 = keiner) |
| `0x7C` | `ev.bind` | | `[h Quelle, h Sendeende, i Marke] → []` Ereignis der Quelle als Nachricht an den Kanal (siehe unten) |
| `0x7D` | `cap.at` | | `[i Platz] → [h]` eigenes Handle in diesem Platz (leer, wenn dort keins liegt) |
| `0x80` | `cap.slot` | | `[h] → [i]` Platz eines eigenen Handles |
| `0x81` | `cap.revoker` | | `[] → [h]` neuer Widerrufer (lesen, schreiben, weitergeben) |
| `0x82` | `cap.wrap` | | `[h, h Widerrufer] → [h']` Kopie von h, die zusätzlich an diesem Widerrufer hängt (Leserecht auf ihn) |
| `0x83` | `list.new` | | `[i n] → [h]` neue Handle-Liste mit n leeren Plätzen (1–256, sonst Abbruch), Rechte lesen, schreiben, weitergeben; kein Speicher, Tabelle voll oder alle Listen zusammen schon 8192 Plätze: das leere Handle (`err.text`) |
| `0x85` | `mem.grow` | | `[i Seiten] → [i]` eigenen Speicher um so viele Seiten (4096 Bytes, mit Nullen) verlängern, bezahlt aus der eigenen Speicherbank; Ergebnis: alte Größe in Seiten, -1 = Bank voll oder über 16 MiB (`err.text`) |
| `0x86` | `task.spawnb` | u8 n | `[Bank, Programm, h × n] → [Task]` wie `task.spawn`, aber der neue Task bezahlt aus dieser Bank (Schreibrecht; das leere Handle: die eigene) |
| `0x87` | `chan.trysend` | u8 n | `[Sendeende, i Adresse, i Länge, h × n] → [i]` wie `chan.send`, wartet aber nie: -2 = Schlange voll; ein widerrufenes Sendeende liefert -1 (statt Abbruch), widerrufene Handles reisen als Grabstein mit (Etappe 18) |
| `0x88` | `chan.owns` | | `[h, h Empfangsende] → [i]` 1, wenn h ein Sendeende des Kanals hinter dem Empfangsende ist (Leserecht auf das Empfangsende); leer oder widerrufen: 0 — damit erkennt ein Dienst, ob man ihm seinen eigenen Kanal unterschiebt (Etappe 19) |
| `0x89` | `gfx.new` | | `[i Breite, i Höhe] → [h]` neue Leinwand (1..2048 × 1..2048, höchstens 2 Mio. Pixel; sonst Abbruch), bezahlt aus der eigenen Bank — das leere Handle, wenn sie voll ist (`err.text`) — Etappe 20 |
| `0x8A` | `gfx.draw` | | `[h Bildschirm, h Leinwand, i x, i y, i sx, i sy, i b, i h] → []` Ausschnitt (sx, sy, b, h) der Leinwand an (x, y) in den Rückpuffer des Bildschirms, abgeschnitten am Clip-Rechteck; ihre durchsichtige Farbe bleibt weg (Schreibrecht auf den Bildschirm, Leserecht auf die Leinwand); nur für den Besitzer des Bildschirms, eine widerrufene Leinwand wird übergangen (kein Abbruch) — Etappe 20 |
| `0x84` | `list.put` | | `[h Liste, i Platz, h] → []` Kopie von h in den Platz (Schreibrecht auf die Liste, Weitergaberecht auf h); das leere Handle leert ihn, ein widerrufenes legt einen Grabstein ab (seit Etappe 18) |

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
| Konsole | 4 | `redirect` | Platz | Etappe 20b: die Kernel-Konsole auf das Terminal in diesem Platz der eigenen Tabelle umleiten (-1: zurück) — es wird das Haupt-Terminal: seine Ausgabe geht auch seriell hinaus, serielle Eingabe landet darin, Strg+C dort ist das der Shell. Nur wer die Unterbrechung (Strg+C) hält, also die erste Shell; sonst -1 (Lese- und Schreibrecht). `push`/`redraw` (op 2, 3) auf der Text-Konsole tun nichts (-1 / 0) |
| Terminal | 0, 1 | `write`, `getc` | wie die Konsole | Etappe 20b: ein Terminal ist eine Konsole auf einer Leinwand (Typ 1); getc wartet auf seine Eingabe |
| Terminal | 2 | `push` | Zeichen | 0: in die Eingabe gelegt (Strg+C im Haupt-Terminal: an die Shell); -1: voll, oder der Aufrufer hat die Tastatur nicht übernommen — tippen darf nur, wer sie hat (der Desktop), nicht jeder, der ins Terminal schreiben darf; auf ein widerrufenes Handle -1 statt Abbruch (Schreibrecht) |
| Terminal | 3 | `redraw` | – | 0; die Leinwand aus dem Zeichengitter neu malen (nach dem Laden einer Sicherung tut der Kernel das selbst) (Schreibrecht) |
| Uhr | 0 | `now` | – | Mikrosekunden seit dem Start |
| Uhr | 1 | `sleep` | Millisekunden | 0 (wartet) |
| Katalog | 1 | `count` | – | Anzahl startbarer Programme |
| Katalog | 2 | `name` | i, Adresse, max | Länge des Namens |
| Katalog | callh 0 | `open` | Adresse, Länge | Programm-Handle (Programm wird geprüft); leeres Handle, wenn es fehlt oder abgelehnt wird (`err.text`) |
| Task | 0 | `wait` | – | Exit-Code (wartet; -1 bei Abbruch) |
| Task | 1 | `status` | – | 0 läuft, 1 fertig, 2 abgebrochen, 3 beendet |
| Task | 2 | `kill` | – | 0 (braucht Schreibrecht) |
| Kanal (Empfang) | 1 | `recv` | Adresse, max | Länge (wartet; -1 = keine Sender mehr, -2 = Handle-Tabelle voll, Nachricht bleibt). Nicht abgeholte Handles der vorigen Nachricht werden geschlossen |
| Kanal (Empfang) | 6 | `recv_for` | Adresse, max, ms | wie `recv`, wartet aber höchstens ms Millisekunden: -3 = Zeit um (0 = nur nachsehen; negativ oder mehr als ein Tag: Abbruch) — Etappe 19 |
| Kanal (Empfang) | 3 | `pending` | – | wartende Nachrichten |
| Kanal (Empfang) | 4 | `handles` | – | Handles in der zuletzt empfangenen Nachricht |
| Kanal (Empfang) | callh 1 | `take` | i | i-tes Handle der zuletzt empfangenen Nachricht |
| Kanal (Empfang) | 5 | `badge` | – | Marke des Sendeendes, über das die zuletzt empfangene Nachricht kam (0: ohne Marke, Kernel-Nachricht, noch keine, oder recv lieferte zuletzt -1/-2) — Etappe 18 |
| Kanal (Empfang) | callh 2 | `sender` | – oder Marke | neues Sendeende (Schreibrecht, Weitergaberecht wie das Empfangsende); mit einem Argument trägt es diese Marke, die jeder Nachricht darüber beiliegt (Etappe 18) |
| Taskliste | 0 | `task_list` | Adresse, max | Anzahl Einträge: Schnappschuss aller Tasks, 64 Bytes pro Task (siehe unten) |
| Widerrufer | 0 | `revoke` | – | 1 umgelegt, 0 war es schon (braucht Schreibrecht) |
| Widerrufer | 1 | `revoked` | – | 1 umgelegt, 0 nicht |
| Platte | 0 | `size` | – | Sektoren (à 512 Bytes) in diesem Ausschnitt; braucht kein Recht |
| Platte | 1 | `read` | Sektor, Adresse, n | gelesene Sektoren: höchstens 8 (4 KiB) pro Aufruf und nur bis zum Ende des Ausschnitts; -1 = Sektor liegt außerhalb, -2 = Gerätefehler (wartet; braucht Leserecht) |
| Platte | 2 | `write` | Sektor, Adresse, n | geschriebene Sektoren, sonst wie `read` (braucht Schreibrecht; schreibgeschützte Platte: -2) |
| Platte | 3 | `flush` | – | 0, wenn der Schreibcache des Geräts geleert ist (erst dann übersteht das Geschriebene auch einen Stromausfall); -2 Fehler (braucht Schreibrecht) |
| Sicherung | 0 | `checkpoint` | – | die ganze Welt sichern (wartet): 1 gesichert; 2 = die Welt wurde aus genau dieser Sicherung wiederhergestellt (nach einem Neustart kommt der Task hier mit 2 heraus); -1 ging nicht (braucht Schreibrecht) |
| Sicherung | 1 | `last` | – | Nummer der letzten Sicherung (0 = noch keine) |
| Speicherbank | 0 | `limit` | – | Grenze in Bytes (Leserecht) |
| Speicherbank | 1 | `used` | – | so viel ist aus ihr und ihren Unter-Bänken bezahlt (Leserecht) |
| Speicherbank | 2 | `destroy` | – | alles aus ihr endet: Anzahl beendeter Tasks; -1 = die eigene Bank des Aufrufers oder eine darüber (Schreibrecht) |
| Speicherbank | callh 0 | `sub` | bytes | Unter-Bank mit der Grenze bytes (mehr als die eigene Grenze wird gekürzt; eine Obergrenze, keine Reservierung); das leere Handle, wenn nicht einmal ihre Verwaltung passt (Schreibrecht) |
| Netzkarte | 0 | `mac` | – | MAC-Adresse als Zahl (48 Bit, erstes Byte oben); braucht kein Recht — Etappe 19 |
| Netzkarte | 1 | `recv` | Adresse, max | kopierte Bytes des ältesten empfangenen Ethernet-Rahmens (höchstens max, höchstens 1514, Rest abgeschnitten); 0 = keiner da; max < 14: Abbruch. Wartet nie (Leserecht) |
| Netzkarte | 2 | `send` | Adresse, Länge | 0 = unterwegs; -1 = Länge nicht 14..1514; -2 = alle 16 Sendepuffer belegt. Wartet nie; kürzer als 60 Bytes füllt der Treiber mit Nullen auf (Schreibrecht) |
| Netzkarte | 3 | `count` | i | Zähler: 0 empfangene, 1 gesendete Rahmen, 2 abgewiesen (voll), 3 kaputt empfangen, 4 Interrupts; sonst -1 (Leserecht) |
| Leinwand | 0, 1 | `width`, `height` | – | Größe in Pixeln; braucht kein Recht — Etappe 20 |
| Leinwand | 2 | `fill` | x, y, b, h, Farbe | 0; Rechteck füllen (0xRRGGBB), am Rand abgeschnitten (Schreibrecht) |
| Leinwand | 3 | `blit` | x, y, b, h, Adresse | 0; b·h Pixel aus dem Programmspeicher, je 8 Bytes (unten 0xRRGGBB) — so passt ein VL-Feld `[n]int` (Schreibrecht) |
| Leinwand | 4 | `text` | x, y, Adresse, Länge, Vordergrund, Hintergrund | Breite in Pixeln; UTF-8 in der Kernel-Schrift (8 × 16, bis U+00FF), Hintergrund -1 = durchsichtig (Schreibrecht) |
| Leinwand | 5 | `key` | Farbe | 0; diese Farbe ist beim Zeigen durchsichtig (-1: keine) (Schreibrecht) |
| Leinwand | 6 | `dirty` | Adresse | Etappe 20b: 32 = was der Kernel (ein Terminal) darauf geändert hat, als x, y, b, h (je 8 Bytes), und vergessen; 0 = nichts; auf ein widerrufenes Handle 0 statt Abbruch (Leserecht) |
| Leinwand | callh 0 | `terminal` | – | Etappe 20b: ein Terminal über der Leinwand (so viele Zeichen à 8 × 16, wie hineinpassen), bezahlt aus der eigenen Bank (Schreibrecht) |
| Bildschirm | 8 | `log` | Platz | Etappe 20b: Kernel-Meldungen auch in das Terminal in diesem Platz (-1: keins); nur für den Besitzer |
| Tastatur | 0 | `take` | – | Etappe 20b: übernehmen: jede Taste kommt hierher statt an die Konsole -> 0, -1 = gehört einem anderen lebenden Task (Schreibrecht) |
| Tastatur | 1 | `recv` | – | nächstes Zeichen oder -1; wartet nie (Leserecht) |
| Tastatur | 2 | `release` | – | zurückgeben (Schreibrecht); endet der Besitzer, geschieht das von selbst |
| Bildschirm | 0, 1 | `width`, `height` | – | Größe in Pixeln — Etappe 20 |
| Bildschirm | 2 | `take` | – | 0: übernommen, die Text-Konsole hält an; -1: gehört einem anderen lebenden Task (oder ohne Scheduler) (Schreibrecht) |
| Bildschirm | 3 | `release` | – | 0: zurückgegeben, die Konsole zeigt wieder ihren Text; -1: gehörte einem nicht (Schreibrecht) |
| Bildschirm | 4 | `clip` | x, y, b, h | 0; alles Weitere (fill, text, gfx.draw) nur in diesem Rechteck; `take` setzt es auf den ganzen Schirm zurück (Schreibrecht) |
| Bildschirm | 5, 6 | `fill`, `text` | wie bei der Leinwand | in den Rückpuffer (Schreibrecht). clip, fill, text und show nur für den Besitzer, sonst -1; ein Bildschirm aus einer Sicherung ohne Framebuffer liefert für alles -1 |
| Bildschirm | 7 | `show` | x, y, b, h | 0: dieses Rechteck des Rückpuffers ist jetzt auf dem Bildschirm; -1: nicht übernommen (Schreibrecht) |
| Zeiger | 0 | `recv` | Adresse, max | 32: ältestes Ereignis als x, y, Tasten (Bit 0 links, 1 rechts, 2 Mitte), Rad — je 8 Bytes; 0 = keins. max < 32: Abbruch. Wartet nie (Leserecht) — Etappe 20 |
| Zeiger | 1 | `present` | – | 1 = es gibt ein Gerät |
| Handle-Liste | 0 | `len` | – | Anzahl Plätze; braucht kein Recht |
| Handle-Liste | callh 0 | `get` | i | Kopie des Handles in Platz i in der eigenen Tabelle (Leserecht; leerer Platz: das leere Handle, widerrufener: ein Grabstein); Platz außerhalb oder Tabelle voll: Abbruch |
| Platte | callh 0 | `slice` | erster, Anzahl | Handle auf einen Ausschnitt: dessen Sektor 0 ist Sektor `erster`; gleiche Rechte, gleiche Widerrufer; ragt er hinaus: Abbruch |

**Das leere Handle** (Etappe 11) hat den Wert `0xFFFFFFFFFFFFFFFF` — kein Platz der Tabelle.
Ungesetzte Handle-Locals enthalten es, `cap.none` legt es auf den Stapel. `cap.type` liefert
dafür 0 — so (und nur so) prüft man auf "leer"; `cap.rights` liefert ebenfalls 0, aber das kann
auch ein echtes Handle nach `cap.restrict(h, 0)`. `cap.drop` tut nichts; jede andere Operation
bricht ab ("Handle ist leer"; ist vorher ein `open`/`spawn` gescheitert, steht dessen Grund dabei). `open` (Katalog) und `task.spawn` liefern es, wenn sie
an etwas scheitern, das der Aufrufer nicht in der Hand hat: Programm fehlt, Verifier lehnt ab,
Name ungültig, Handle-Tabelle voll, alle Task-Plätze belegt, kein Speicher. Den Grund holt
`err.text`. Programmierfehler — falsches oder geschlossenes Handle, fehlendes Recht, Text
außerhalb des Speichers — brechen weiterhin ab. Nur `open` und `spawn` liefern leere Handles:
`chan.new`, `sender` und `cap.restrict` brechen bei voller Handle-Tabelle weiterhin ab (32 Plätze
reichen jedem Programm, das seine Handles schließt).

**Ereignisse als Nachrichten** (Etappe 12). `ev.bind` bindet eine Quelle (Leserecht) an ein
Sendeende (Schreibrecht). Tritt das Ereignis ein, schickt der *Kernel* eine Nachricht: 8 Bytes, die
Marke little-endian, keine Handles. So wartet ein Programm mit einem `recv` auf mehrere Dinge.
Quellen: ein **Task** meldet einmal sein Ende (ist er schon zu Ende: sofort); die **Unterbrechung**
(Typ 7, nur die erste Shell hat ein Handle darauf, ohne Weitergaberecht) meldet jedes Strg+C —
solange sie gebunden ist, kommt Strg+C (Zeichen 3) nicht mehr bei `getc` an. Pro Quelle eine
Bindung, ein neues `ev.bind` ersetzt die alte — auf einen Task deshalb nur mit Schreibrecht (wie
`kill`). Ist die Schlange voll, hält der Kanal bis zu 32 Kernel-Nachrichten zusätzlich zurück
(`pending` zählt sie mit); darüber hinaus werden sie verworfen — das trifft nur diesen Kanal.
Strg+C wartet pro Kanal höchstens einmal (weitere werden zusammengefasst). Als Nachricht kommt es
nur, wenn der Zuhörer gerade mit `recv` auf genau diesen Kanal wartet; sonst (er tippt oder läuft)
ist es ein gewöhnliches Zeichen 3, das er selbst liest. Zurückgehaltene
Kernel-Nachrichten rücken vor wartenden Absendern nach. Der Kernel hält einen Verweis auf das Sendeende,
solange die Bindung besteht. Seit Etappe 19 ist auch die **Netzkarte** (Typ 14) eine Quelle: liegen
empfangene Rahmen bereit, schickt der Kernel eine Nachricht — aber nur, wenn keine mit dieser Marke
schon im Kanal wartet. Wer sie bekommt, holt mit `recv` (op 1) alle Rahmen ab, bis 0 kommt; kommen
danach neue, gibt es die nächste Nachricht. Ein Kanal, an den die Netzkarte gebunden ist, gilt für die
Verklemmungs-Suche als "von außen weckbar" (wie die Strg+C-Bindung), ebenso jeder `recv_for`.

**Terminals und Tastatur** (Etappe 20b): Die erste Shell (nicht mit `text=1`) bekommt die Tastatur in
Platz 11 und gibt sie dem Fenster-Dienst; der reicht Tasten nur an das vordere Fenster weiter. Die
serielle Schnittstelle gehört nie dazu: was von dort kommt, geht an das Haupt-Terminal (oder die
Konsole). Die Leinwand-Quelle von `ev.bind` meldet NEUE Änderungen durch Terminals (nicht, was noch
ungefragt liegt); binden darf sie nur, wer den Bildschirm übernommen hat. Endet der Desktop, schreibt das
Haupt-Terminal an die Text-Konsole, bis die Shell ein neues bekommt. Gibt die Shell ihr Haupt-Terminal auf (redirect -1), leitet der Kernel, was Jobs noch
hineinschreiben, an die Text-Konsole weiter. `term.push` und `canvas.dirty` auf widerrufene Handles brechen
nicht ab (wie `chan.trysend`): der Fenster-Dienst benutzt fremde Terminals und Leinwände.

**Kontingent pro Marke** (Etappe 20): über Sendeenden mit derselben Marke dürfen höchstens 4 der 8
Plätze einer Schlange belegt sein; ist das erreicht, wartet `chan.send` (bzw. `chan.trysend` liefert -2),
auch wenn noch Plätze frei sind. So kann ein Auftraggeber, der einen Dienst flutet, die anderen nicht
aussperren. Sendeenden ohne Marke und Kernel-Nachrichten zählen nicht mit.

**Grafik** (Etappe 20): Leinwände (Typ 15) sind Pixelflächen im Kernel, bezahlt aus der Bank ihres
Erzeugers (b·h·4 Bytes); ihre Pixel werden NICHT gesichert — nach dem Laden sind sie leer, und der
Bildschirm meldet über `ev.bind` "neu zeichnen". Den Bildschirm (Typ 16) und den Zeiger (Typ 17,
virtio-tablet) hat nur die erste Shell (Platz 9 und 10); sie gibt sie dem Fenster-Dienst. Wer den
Bildschirm übernimmt (`take`), zeichnet in einen Rückpuffer und bringt Rechtecke mit `show` auf den
Schirm; die Konsole schreibt solange nur ins Schattenbild und seriell. Endet der Besitzer (oder bei einer
Panic), zeigt sie wieder alles. Der Zeiger fasst reine Bewegungen zusammen, Tastenwechsel nie; er
meldet sich wie die Netzkarte über `ev.bind`.

**Netzkarte** (Etappe 19, Typ 14): Der Kernel kennt nur Ethernet-Rahmen — keine Adressen, Ports oder
Sockets. Der Treiber (virtio-net, `kernel/src/virtio_net.c`) hält 32 Empfangs- und 16 Sendepuffer;
sind alle Empfangspuffer voll, verwirft das Gerät neue Rahmen. Die erste Shell bekommt die Karte in
Platz 8 und gibt sie an den Netz-Dienst (`programs/netz.vl`) weiter — danach hat nur er sie. Ohne
Gerät gibt es das Objekt trotzdem (für eine Sicherung von einem Rechner mit Karte): `mac` 0, `recv` 0,
`send` -1. Rahmen, die beim Sichern unterwegs waren, sind nach dem Laden verloren; die Bindung bleibt.

**Taskliste** (Etappe 12.5, Typ 8): Es gibt keine globale Prozessliste — nur wer ein Handle auf
die Taskliste hat (die erste Shell, nur lesen, nicht weitergebbar), sieht alle Tasks. Ein Eintrag:
Byte 0 ID, 8 ID des Erzeugers (0 = Kernel), 16 Zustand (1 bereit, 2 wartet, 3 fertig, 4 abgebrochen,
5 beendet), 24 worauf er wartet (1 Taste, 2 Zeit, 3 Task, 4 Senden, 5 Empfangen), 25 = 1 für den
Aufrufer selbst, 32 Laufzeit in µs, 40 ausgeführte Anweisungen, 48 Name (16 Bytes, ohne `.vbc`).
Nur ansehen: beenden kann man einen Task weiterhin nur mit seinem eigenen Handle.

**Handles über die Platznummer**: `cap.at` und `cap.slot` erlauben, eigene Handles über ihren Platz in
der Handle-Tabelle anzusprechen (wie eine CPtr in seL4) — etwa, um sich in einem Puffer zu merken,
welcher Task welcher Job ist. Fälschen lässt sich damit nichts: erreichbar ist nur die eigene Tabelle.
`cap.at` liefert keine Handles einer empfangenen Nachricht, die noch nicht mit `take` abgeholt
sind; `cap.slot` auf das leere Handle bricht ab ("Handle ist leer").

**Widerruf** (Etappe 13, Typ 9). Ein Handle kann an bis zu 4 Widerrufern hängen: `cap.wrap`
macht eine Kopie, die zusätzlich an einem hängt. `cap.restrict`, `task.spawn`, `chan.send` und
`ev.bind` geben die Widerrufer immer mit — eine Kopie kann sich nicht von ihnen lösen. `revoke` auf
einem Widerrufer schneidet ALLE Handles ab, die an ihm hängen: in den Tabellen aller Tasks, in
wartenden Nachrichten und in `ev.bind`-Bindungen. Das Objekt verliert diese Verweise sofort (ein Kanal,
dessen Sendeenden alle widerrufen sind, liefert beim Empfänger -1). Der alte Handle-Wert bleibt als
*Grabstein* stehen, bis sein Platz neu vergeben wird (neue Handles nehmen zuerst ganz freie Plätze):
`cap.type` und `cap.rights` liefern 0 (`is_none` ist wahr), `cap.drop` räumt ihn weg, jede andere
Operation bricht ab ("Handle wurde widerrufen"). Ein Task, der gerade über ein abgeschnittenes Handle
wartet, wird geweckt; die wartende Anweisung läuft noch einmal und bricht dann ab. Ein Handle, das
in einer Nachricht unterwegs widerrufen wird, kommt als Grabstein an (`take` liefert ihn).
`sender()` auf ein geliehenes Empfangsende liefert ein Sendeende an denselben Widerrufern (es ist nur
die andere Seite desselben Kanals). *Neue* Objekte, die man über ein geliehenes Handle bekommt — ein
Programm aus `open`, ein Task aus `spawn` — hängen dagegen nicht daran: der Widerruf nimmt das
geliehene Handle zurück, nicht, was man damit schon gemacht hat (Caretaker, keine "Membran").
Wird der Platz eines Grabsteins neu vergeben (die Tabelle war voll), ist der alte Wert nur noch
"geschlossen": dann bricht auch `cap.type` ab. Wrap mit einem Widerrufer, an dem das Handle schon
hängt, kopiert nur. `cap.wrap` an einen umgelegten Widerrufer bricht ab. Der Widerrufer selbst ist ein gewöhnliches Handle:
mit nur Leserecht kann man Handles an ihn hängen, aber ihn nicht umlegen.

**Handle-Listen** (Etappe 16, Typ 12): ein Kernel-Objekt, das bis zu 256 Handles außerhalb jeder
Handle-Tabelle aufbewahrt — wie ein Node in KeyKOS oder eine CNode in seL4. Jeder Platz hält eine
Kopie mit Rechten und Widerrufern (wie eine Nachricht unterwegs). `list.put` braucht Schreibrecht auf
die Liste und Weitergaberecht auf das Handle (es verlässt die eigene Tabelle); `get` Leserecht und
legt eine Kopie in die eigene Tabelle. Nicht hinein dürfen Handle-Listen und Empfangsenden — keine
Kreise, wie bei Nachrichten. Der Widerruf sucht alle Listen mit ab: ein abgeschnittener Platz
liefert bei `get` einen Grabstein. Eine Liste lebt, solange jemand ein Handle auf sie hat (auch in
einer Nachricht); wird sie freigegeben, gibt sie ihren Inhalt ab. Die Verklemmungs-Suche zählt den
Inhalt einer Liste zu dem, was ihr Halter (mit Leserecht) hat. Die Sicherung nimmt Listen samt Inhalt mit.

**Speicherbänke** (Etappe 17, Typ 13): Was ein Task anlegt — sein Speicher (auch gewachsener), Kanäle,
Handle-Listen, Widerrufer, Programme aus `open` — ist aus der Bank bezahlt, in der er läuft (die
seines Erzeugers, oder die bei `task.spawnb` angegebene). Ist sie voll, liefern `chan.new`,
`cap.revoker`, `list.new`, `open`, `task.spawn` und `sub` das leere Handle (Grund: `err.text`), `mem.grow` -1.
Eine Unter-Bank ist eine Obergrenze: was aus ihr bezahlt wird, zählt in ihr und in allen Bänken
darüber, und es passt nur, wenn es in jede davon passt.
`destroy` beendet zuerst alle Tasks, die aus der Bank (oder einer Unter-Bank) bezahlt sind, und
schneidet dann jedes Handle auf ihre übrigen Objekte ab — in allen Tabellen, Nachrichten, Listen und
Bindungen, genau wie der Widerruf; Widerrufer aus der Bank werden dabei umgelegt. Danach kann kein
Programm mehr etwas davon benutzen, und der Speicher geht zurück (hält der Kernel selbst noch einen
Verweis — das Programm eines Tasks aus einer anderen Bank —, bleibt dieses Objekt abgerechnet, bis
der Verweis endet). Die eigene Bank (oder eine darüber) kann man nicht
zerstören (-1): das wäre Selbstmord mitten in einer Anweisung. Ein Handle auf eine Bank zu schließen
zerstört sie nicht — sie lebt, solange etwas aus ihr bezahlt ist. Die Wurzel-Bank hat nur die erste
Shell (Platz 7, nicht weitergebbar). Sie ist drei Viertel des freien Speichers beim Start groß — wird
gesichert, aber höchstens so groß, wie eine Sicherung fassen kann (90 % davon plus ein Task): so passt
die Welt immer hinein. `mem.grow` legt Speicher in Verdopplungen an (bezahlt wird nur, was benutzbar
ist). Nicht über Bänke begrenzt sind die 16 Task-Plätze und die 8192 Plätze aller Handle-Listen
zusammen — ein Job kann sie belegen, bis er endet.

**Ende von Tasks**: `kill` beendet einen Task samt allem, was er (direkt oder indirekt) gestartet
hat — sonst blieben Waisen, die niemand mehr beenden kann. Dafür merkt sich jeder Task seine
Vorfahren (bis zu 32). Endet ein Task normal, laufen seine Kinder weiter; `kill` auf den fertigen
Task beendet dann nur noch seine Nachkommen (die Shell tut das beim Ende jedes Jobs: ein Job umfasst
alles, was er gestartet hat). Wer einen eigenen Vorfahren beendet, überlebt selbst samt Nachkommen. Endet der Start-Task (die Shell), beendet der Kernel alle übrigen Tasks.

Wartet eine Operation (`getc`, `sleep`, `wait`, `recv`, `recv_for`, `chan.send` bei voller Schlange), legt
der Scheduler den Task schlafen; Stapel und Befehlszeiger bleiben unverändert, und die Anweisung
wird nach dem Aufwachen wiederholt.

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
Ob ein Handle leer ist, weiß der Verifier nicht — für ihn ist es ein Handle wie jedes andere.
