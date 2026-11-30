# VL — die Sprache von void

VL ist eine kleine, **streng statisch typisierte** Sprache für void-Programme. Der Compiler
`tools/vlc.py` prüft alles, was sich vor dem Start prüfen lässt, und übersetzt dann in
void-Assembler (`tools/vasm.py`) und weiter in Bytecode (`docs/vbc.md`). Der Verifier im Kernel
prüft den Bytecode danach noch einmal — er vertraut dem Compiler nicht.

```
import "std.vl";

const GRENZE: int = 10;
buf puffer[64];

fn quadrat(n: int) -> int {
    return n * n;
}

fn main() -> int {
    let con: handle = cap(0);          // Handle aus Platz 0 (Konsole)
    let i: int = 1;
    while i <= GRENZE {
        print_int(con, quadrat(i));
        print(con, " ");
        i = i + 1;
    }
    return 0;
}
```

## Typen

| Typ | Werte | Bemerkung |
|---|---|---|
| `int` | 64-Bit-Ganzzahl | Überlauf rechnet modulo 2^64 |
| `bool` | `true`, `false` | Ergebnis von Vergleichen; `if`/`while` verlangen `bool` |
| `handle` | Handle | nur von `cap(n)` und `restrict`; nie aus einer Zahl |
| `ptr` | Adresse im Programmspeicher | Puffername, `addr(x)`, `ptr + int` — damit erreicht man jede Stelle des eigenen Speichers (nie fremden); `let p: ptr = 5;` geht nicht |
| `str` | Text (Adresse + Länge) | Literale `"..."`, `text(p, n)`, `s[a..b]`; unveränderlich |
| `[N]T` | Feld mit N Elementen | nur im Programmspeicher (`var`, Strukturfeld); seit VL 2.0 |
| `[]T` | Ausschnitt (Adresse + Länge) | `x[a..b]`, `x[..]`; als Variable und Parameter; seit VL 2.0 |
| `S` | Struktur `struct S { ... }` | nur im Programmspeicher; seit VL 2.0 |
| `&S` | Verweis auf eine Struktur | `&x`, `&feld[i]`; als Variable, Parameter, Ergebnis; seit VL 2.0 |
| `byte` | 8 Bit, gelesen als `int` | nur als Element oder Feld im Speicher |

Es gibt **keine stillen Umwandlungen**: `1 + true`, `if 1`, `let h: handle = 0;` und
`store8(1234, 5)` sind Übersetzungsfehler.

## Regeln, die der Compiler durchsetzt

- Jede Variable wird mit Typ und Anfangswert angelegt: `let x: int = 0;`
- Kein Überdecken: ein Name, den es im selben oder einem äußeren Block schon gibt, ist verboten.
- Variablen und Parameter, die nie gelesen werden, sind Fehler (Namen mit `_` ausgenommen).
- Ergebnisse dürfen nicht stillschweigend verworfen werden: `_ = f();`
- Jeder Weg durch eine Funktion mit Ergebnis endet mit `return`.
- Code nach `return`, `break` oder `continue` ist ein Fehler.
- Vergleiche lassen sich nicht verketten (`a < b < c`).
- `cap(n)` nimmt nur eine feste Zahl 0–31.
- Eingebaute Namen (`len`, `kind`, `text`, `R_READ` ...) lassen sich nicht neu vergeben (seit VL 2.0).
- Namen mit `__` sind für den Compiler reserviert (er setzt Modul und Name damit zusammen: `std__print`).
- Zahlen mit führender 0 (`07`) gibt es nicht — VL kennt keine Oktalzahlen.
- Ein Index oder Bereich, der schon beim Übersetzen feststeht, wird schon beim Übersetzen geprüft.

Zur **Laufzeit** prüft VL zusätzlich jeden Zugriff `puffer[i]` gegen die Puffergröße, bei
`recv`, `program_name`, `last_error` und `task_list` mit einem Puffernamen als Ziel, dass `max` in den Puffer
passt, bei `disk_read`/`disk_write`, dass n ganze Sektoren hineinpassen, und jeden Zugriff `text[i]` gegen die Textlänge (Abbruch "Index außerhalb des Puffers"). Seit VL 2.0 ebenso jeden Zugriff
auf ein Feld oder einen Ausschnitt (`feld[i]`, `xs[i]`: "Index außerhalb des Feldes") und jeden Bereich
`x[a..b]` (0 ≤ a ≤ b ≤ len, sonst "Bereich ungültig"). Die VM selbst
prüft nur gegen den ganzen Programmspeicher — ohne diese Prüfung könnte ein Programm über
das Ende eines Puffers in den nächsten schreiben.

## Syntax

```
programm    = { import | [ "pub" ] ( const | buf | var | struct | fn ) }
import      = "import" TEXT [ "as" NAME ] ";"           // aus dem eigenen Ordner oder programs/lib/
const       = "const" NAME ":" "int" "=" konstanter-ausdruck ";"
buf         = "buf" NAME "[" ZAHL "]" ";"               // Byte-Puffer, mit Nullen gefüllt
var         = "var" NAME ":" typ [ "=" konstanter-ausdruck ] ";"    // im Programmspeicher, sonst Nullen
struct      = "struct" NAME "{" NAME ":" typ { "," NAME ":" typ } [ "," ] "}"
fn          = "fn" NAME "(" [ NAME ":" typ { "," NAME ":" typ } ] ")" [ "->" typ ] block
typ         = "int" | "bool" | "handle" | "ptr" | "str" | "byte"
            | "[" konstanter-ausdruck "]" typ | "[" "]" typ | "&" typ | [ NAME "." ] NAME
block       = "{" { anweisung } "}"
anweisung   = "let" NAME ":" typ "=" ausdruck ";"
            | platz ( "=" | "+=" | "-=" ) ausdruck ";"    // platz: Variable, x[i], x.feld
            | "_" "=" ausdruck ";"
            | "if" ausdruck block [ "else" ( block | if ) ]
            | "while" ausdruck block
            | "for" NAME "in" ausdruck ".." ausdruck block
            | "break" ";" | "continue" ";"
            | "return" [ ausdruck ] ";"
            | aufruf ";"                                   // nur Funktionen ohne Ergebnis
```

Operatoren, schwach nach stark bindend: `||` · `&&` · `== != < > <= >=` · `|` · `^` · `&` ·
`<< >>` · `+ -` · `* / %` · einstellig `- ! &` · dahinter `f(...)`, `x[i]`, `x[a..b]`, `x.feld`. `&&` und `||` werten rechts nur bei Bedarf aus.
Zahlen dezimal oder `0x...`, Zeichen `'a'` (Unicode-Wert), Texte `"..."` mit `\n \t \\ \" \xNN`.
Kommentare `// ...`.

## Eingebaute Funktionen

| Funktion | Bedeutung |
|---|---|
| `cap(n) -> handle` | Handle aus Platz n der Handle-Tabelle |
| `write(h, s: str)` | Text ausgeben (Konsole, Schreibrecht) |
| `write_bytes(h, p: ptr, n: int)` | n Bytes ab p ausgeben |
| `getc(h) -> int` | nächstes Zeichen (Konsole, Leserecht; wartet) |
| `now(h) -> int` | Mikrosekunden seit dem Start (Uhr) |
| `restrict(h, maske) -> handle` | Kopie mit weniger Rechten (`R_READ`, `R_WRITE`, `R_TRANSFER`) |
| `drop(h)` | Handle schließen |
| `rights(h) -> int`, `kind(h) -> int` | Rechte, Objekttyp (`T_NONE`, `T_CONSOLE`, `T_CLOCK`, `T_CATALOG`, `T_PROGRAM`, `T_TASK`, `T_CHANNEL`, `T_INTERRUPT`, `T_TASKLIST`, `T_REVOKER`, `T_DISK`, `T_CHECKPOINT`, `T_HLIST`, `T_BANK`, `T_NIC`, `T_CANVAS`, `T_SCREEN`, `T_POINTER`, `T_KEYBOARD`) |
| `load8(p)`, `store8(p, v)`, `load64(p)`, `store64(p, v)` | Speicherzugriff über `ptr` |
| `len(x) -> int` | Länge eines Textes, Ausschnitts oder Feldes (Elemente) |
| `addr(x) -> ptr` | Anfangsadresse eines Textes, Ausschnitts oder Speicherplatzes |
| `text(p, n) -> str`, `text(b) -> str` | Text aus Adresse und Länge, oder aus einem `[]byte` |
| `size(x) -> int` | Größe eines Puffers oder Speicherplatzes in Bytes |
| `abort()` | Programm mit Fehler beenden |
| `open(katalog, name) -> handle` | Programm aus dem Katalog öffnen (wird dabei geprüft) |
| `spawn(programm, h1, …, h8) -> handle` | neuer Task mit genau diesen Handles (jedes braucht `R_TRANSFER`) |
| `wait(task) -> int` | auf das Ende warten, Exit-Code (-1 bei Abbruch) |
| `status(task) -> int`, `kill(task)` | 0 läuft, 1 fertig, 2 abgebrochen, 3 beendet |
| `sleep(uhr, ms)` | Millisekunden schlafen (andere Tasks laufen weiter) |
| `programs(katalog) -> int`, `program_name(katalog, i, puffer, max) -> int` | Programme auflisten |
| `channel() -> handle`, `sender(empfang) -> handle` | Kanal anlegen (Empfangsende), Sendeende dazu |
| `send(sendeende, text, h1, …, h4) -> int` | Nachricht mit Text und bis zu 4 Handles; -1 = niemand empfängt mehr |
| `recv(empfang, puffer, max) -> int` | Nachricht empfangen (wartet), Länge; -1 = keine Sender mehr, -2 = Handle-Tabelle voll |
| `recv_for(empfang, puffer, max, ms) -> int` | wie `recv`, wartet aber höchstens ms Millisekunden: -3 = Zeit um; 0 = nur nachsehen; negativ oder mehr als ein Tag: Abbruch (Etappe 19) |
| `take(empfang, i) -> handle`, `pending(empfang) -> int` | i-tes mitgeschicktes Handle; wartende Nachrichten |
| `sender(empfang, marke) -> handle` | Sendeende mit eingeprägter Marke (Etappe 18) — nur mit dem Empfangsende |
| `badge(empfang) -> int` | Marke des Sendeendes, über das die zuletzt empfangene Nachricht kam (0: ohne Marke oder vom Kernel) |
| `handles(empfang) -> int` | so viele Handles trug die zuletzt empfangene Nachricht (für `take`) |
| `try_send(sendeende, text, h1, …, h4) -> int` | wie `send`, wartet aber nie: -2 = Schlange voll; -1 = niemand empfängt (auch: Sendeende widerrufen); widerrufene Handles reisen als Grabstein |
| `none() -> handle` | das leere Handle (z. B. als Anfangswert) |
| `is_none(h) -> bool` | ist h leer oder widerrufen? (gleichbedeutend mit `kind(h) == T_NONE`; ein *geschlossenes* Handle bricht ab wie bei `kind`) |
| `last_error(puffer, max) -> int` | warum das letzte `open`/`spawn` ein leeres Handle lieferte; Länge, 0 = kein Fehler |
| `notify(quelle, sendeende, marke)` | Ereignis als Nachricht: Task (sein Ende), Unterbrechung (Strg+C), Netzkarte (Rahmen da), Zeiger (Ereignisse da), Bildschirm (neu zeichnen) |
| `task_list(liste, puffer, max) -> int` | Schnappschuss aller Tasks (64 Bytes pro Task, Aufbau in docs/vbc.md); nur mit der Taskliste |
| `cap_at(i) -> handle`, `slot_of(h) -> int` | eigenes Handle über seinen Platz in der Handle-Tabelle (leer, wenn dort keins liegt; `slot_of` auf ein leeres Handle bricht ab) |
| `revoker() -> handle` | neuer Widerrufer (Etappe 13) |
| `wrap(h, w) -> handle` | Kopie von h, die an Widerrufer w hängt — zum Verleihen |
| `revoke(w) -> int` | alle Kopien weg, die an w hängen, überall; 1 = umgelegt, 0 = war es schon |
| `revoked(w) -> bool` | ist w schon umgelegt? |
| `disk_size(p) -> int` | Sektoren (à 512 Bytes, `SECTOR`) in diesem Ausschnitt der Platte (Etappe 14) |
| `disk_read(p, sektor, puffer, n) -> int` | bis zu n Sektoren lesen (höchstens 8 pro Aufruf, nur bis zum Ende); -1 = außerhalb, -2 = Gerätefehler. Der Task schläft, bis die Platte fertig ist |
| `disk_write(p, sektor, puffer, n) -> int` | wie `disk_read`, schreibt (braucht Schreibrecht) |
| `checkpoint(s) -> int` | die ganze Welt sichern (Etappe 15): 1 gesichert, 2 = nach einem Neustart aus dieser Sicherung wiederhergestellt, -1 ging nicht |
| `last_checkpoint(s) -> int` | Nummer der letzten Sicherung (0 = keine) |
| `disk_flush(p) -> int` | Schreibcache des Geräts leeren: 0 (-2 Fehler); erst danach übersteht das Geschriebene auch einen Absturz des Wirts (Schreibrecht) |
| `slice(p, erster, anzahl) -> handle` | Handle auf einen Ausschnitt: dessen Sektor 0 ist Sektor `erster` von p; gleiche Rechte und Widerrufer |
| `hlist(n) -> handle` | neue Handle-Liste mit n leeren Plätzen, 1..256 (Etappe 16) |
| `hput(l, i, h)` | Kopie von h in Platz i (Schreibrecht auf l, Weitergaberecht auf h); `none()` leert den Platz |
| `hget(l, i) -> handle` | Kopie aus Platz i in die eigene Tabelle (Leserecht auf l); leerer Platz: das leere Handle |
| `hlen(l) -> int` | Anzahl Plätze |
| `new [n]T` | (Ausdruck) Feld mit n Elementen im gewachsenen Speicher, als `[]T`; Länge 0: die Bank ist voll (Etappe 17) |
| `grow(seiten) -> int` | eigenen Speicher um so viele Seiten (`PAGE` = 4096 Bytes) verlängern; alte Größe in Seiten, -1 = geht nicht |
| `mem_size() -> int` | so groß ist der eigene Speicher gerade (Bytes) |
| `bank_limit(b)`, `bank_used(b)` | Grenze einer Speicherbank, und wie viel aus ihr bezahlt ist (Bytes) |
| `bank_sub(b, bytes) -> handle` | Unter-Bank mit dieser Grenze (Schreibrecht): eine Obergrenze — was aus ihr bezahlt wird, zählt auch in b; leer, wenn es nicht reicht |
| `bank_destroy(b) -> int` | alles aus b endet (Schreibrecht); Anzahl beendeter Tasks, -1 = die eigene Bank (oder eine darüber) |
| `spawn_in(b, programm, h1, …, h8) -> handle` | wie `spawn`, aber der neue Task bezahlt aus Bank b (Schreibrecht) |
| `sends_to(h, empfang) -> bool` | schreibt h in den Kanal dieses Empfangsendes? (leer/widerrufen: false) — damit erkennt ein Dienst, ob man ihm seinen eigenen Kanal als Antwort-Kanal unterschiebt (Etappe 19) |
| `canvas(b, h) -> handle` | neue Leinwand (Pixelfläche im Kernel), bezahlt aus der eigenen Bank; leer, wenn sie voll ist (Etappe 20) |
| `canvas_w(l)`, `canvas_h(l)` | Größe einer Leinwand |
| `fill(l, x, y, b, h, farbe)` | Rechteck füllen (0xRRGGBB); am Rand abgeschnitten (Schreibrecht) |
| `blit(l, x, y, b, h, p)` | b·h Pixel ab p (je 8 Bytes — ein Feld `[n]int`) auf die Leinwand |
| `draw_text(l, x, y, text, vg, hg) -> int` | Text in der Kernel-Schrift (8 × 16); hg = -1: durchsichtig; Breite in Pixeln |
| `canvas_key(l, farbe)` | diese Farbe ist beim Zeigen durchsichtig (-1: keine) |
| `screen_w(s)`, `screen_h(s)`, `screen_take(s)`, `screen_release(s)` | Bildschirm: Größe; übernehmen (die Text-Konsole hält an) und zurückgeben |
| `screen_clip(s, x, y, b, h)`, `screen_fill(s, …)`, `screen_text(s, …)` | in den Rückpuffer zeichnen, nur im Clip-Rechteck |
| `screen_draw(s, l, x, y, sx, sy, b, h)` | Ausschnitt einer Leinwand in den Rückpuffer (Leserecht auf die Leinwand) |
| `screen_show(s, x, y, b, h) -> int` | Rechteck des Rückpuffers auf den Bildschirm (-1: nicht übernommen) |
| `terminal(l) -> handle` | ein Terminal über der Leinwand l: eine Konsole (`write`, `getc`), die auf l malt (Etappe 20b) |
| `term_push(t, zeichen) -> int` | ein Zeichen in die Eingabe des Terminals (der Fenster-Dienst: Tasten) |
| `term_redraw(t)` | die Leinwand aus dem Zeichengitter neu malen |
| `canvas_dirty(l, p) -> int` | was der Kernel (ein Terminal) auf l geändert hat: x, y, b, h (je 8 Bytes) -> 32, 0 = nichts |
| `console_to(konsole, t)`, `console_back(konsole)` | Haupt-Terminal setzen (serielle Ein-/Ausgabe, Strg+C) bzw. zurück zur Text-Konsole |
| `screen_log(s, t)` | Kernel-Meldungen auch in das Terminal t (das Protokoll-Fenster) |
| `kbd_take(k)`, `kbd_recv(k)`, `kbd_release(k)` | die Tastatur übernehmen (-1: hat ein anderer), nächstes Zeichen (-1: keins), zurückgeben |
| `mouse_recv(z, puffer, max) -> int` | ältestes Zeiger-Ereignis: x, y, Tasten, Rad (je 8 Bytes) -> 32, 0 = keins; wartet nie |
| `nic_mac(n) -> int` | MAC-Adresse der Netzkarte als Zahl (48 Bit) — Etappe 19; nur der Netz-Dienst hat die Karte |
| `nic_recv(n, puffer, max) -> int` | ältesten empfangenen Ethernet-Rahmen abholen (Leserecht): kopierte Bytes (Rest abgeschnitten; 1514 reichen immer), 0 = keiner da; max < 14 bricht ab; wartet nie |
| `nic_send(n, p, len) -> int` | Rahmen abschicken (Schreibrecht): 0, -1 = Länge nicht 14..1514, -2 = alle Sendepuffer belegt |
| `nic_count(n, i) -> int` | Zähler der Karte: 0 empfangen, 1 gesendet, 2 abgewiesen, 3 kaputt, 4 Interrupts |

## VL 2.0 (Etappe 16)

Bis Etappe 15 kannte VL nur Zahlen, Handles und Byte-Puffer — ein Job der Shell war über fünf
Puffer verteilt (`job_platz`, `job_start`, `job_name` ...) und wurde mit `load64(job_start + (k - 1) * 8)`
gelesen. VL 2.0 bringt Strukturen, Felder, Ausschnitte, Module und bessere Fehlermeldungen
(`programs/strukturen.vl` zeigt alles, `programs/shell.vl` benutzt es).

### Strukturen, Felder, Verweise

```
struct Job {
    laeuft: bool,
    start: int,
    namelen: int,
    name: [40]byte,
}

var jobs: [8]Job;                       // im Programmspeicher, mit Nullen gefüllt
var zaehler: int = 1;                   // var mit festem Anfangswert (int und bool)

fn job(k: int) -> &Job {                // ein Verweis: nur die Adresse
    return &jobs[k - 1];                // k = 9: Abbruch "Index außerhalb des Feldes"
}

fn main() -> int {
    let j: &Job = job(3);
    j.laeuft = true;
    j.start += 100;
    j.namelen = copy(j.name[..], "uhrwerk");
    ...
}
```

Strukturen und Felder liegen **nur im Programmspeicher** (`var` außerhalb von Funktionen): die VM
hat keinen Stapelspeicher, nur Locals für Zahlen und Handles. Funktionen bekommen sie über einen
**Verweis** `&S` oder einen **Ausschnitt** `[]T` — beides wird nicht kopiert. Ganze Strukturen
lassen sich nicht zuweisen (`a = b`), nur Feld für Feld. Felder einer Struktur liegen in der
Reihenfolge der Deklaration, `int` und `bool` auf 8 Bytes ausgerichtet (`size(x)` sagt, wie groß).

Was **nicht** in den Speicher darf: `handle` (dort wäre es nur eine Zahl — fälschbar; dafür gibt es
Handle-Listen, siehe unten), `str`, `[]T`, `&S` und `ptr` (die zeigen auf Speicher; im Speicher
stünden sie als Zahl, die jeder überschreiben könnte). Verweise gibt es nur auf Strukturen; sie
entstehen nur aus `&platz`, nie aus einer Zahl.

### Ausschnitte und Texte

`x[a..b]` ist der Teil von a bis b-1, `x[..b]`, `x[a..]` und `x[..]` lassen eine Grenze weg. Das
geht auf Feldern und Puffern (Ergebnis `[]T` bzw. `[]byte`), auf Ausschnitten und auf Texten
(Ergebnis `str`). Ein Ausschnitt kennt seine Länge: `xs[len(xs)]` bricht ab, auch wenn das Feld
dahinter weitergeht. `text(b)` macht aus einem `[]byte` einen `str` (dieselben Bytes); Texte sind
unveränderlich (`s[0] = 'x'` lehnt der Compiler ab).

Funktionen dürfen seit VL 2.0 `str` und `[]T` **zurückgeben**. Die VM kennt nur ein Ergebnis pro
Funktion; die Länge geht über einen versteckten Platz im Programmspeicher (ein Task läuft nie
parallel zu sich selbst, also kann ihn niemand dazwischen überschreiben).

```
fn mitte(s: str) -> str {
    return s[1..len(s) - 1];            // "[void]" -> "void", ohne etwas zu kopieren
}
```

### for, += und -=

```
for i in 0..len(xs) {                   // i = 0, 1, ..., len(xs) - 1; das Ende wird einmal berechnet
    summe += xs[i];                     // auch auf Speicherplätzen: j.start -= 5; feld[i] += 1;
}
```

Die Schleifenvariable lässt sich nicht zuweisen; `break` und `continue` gehen wie bei `while`.
Wird sie nie gelesen, heißt sie `_i`.

### Module

Jede Datei ist ein Modul. Von außen sichtbar ist nur, was `pub` davor hat; alles andere bleibt
privat und kann nicht mit Namen anderer Module zusammenstoßen.

```
import "std.vl";                        // die pub-Namen direkt: print, print_int, copy ...
import "text.vl" as text;               // nur über den Modulnamen: text.word, text.to_int ...
```

Zwei direkt importierte Module mit demselben Namen machen ihn mehrdeutig (Fehler beim Benutzen) —
dann hilft `as`. Ein eigener Name darf keinen direkt importierten verdecken. Importe im Kreis
lehnt der Compiler ab. Nur Funktionen, die von `main` aus erreichbar sind, landen im Bytecode.

| Bibliothek | pub |
|---|---|
| `std.vl` | `print`, `print_int`, `print_pad(con, n, breite)`, `print_hex`, `str_eq`, `starts_with`, `copy(ziel: []byte, s: str) -> int`, `fmt_int(ziel: []byte, n) -> int` |
| `text.vl` | `skip_spaces(s, pos)`, `word_end(s, pos)`, `word(s, pos) -> str`, `trim(s) -> str`, `find(s, c)`, `to_int(s)` (-1: keine Zahl) |
| `schublade.vl` | mit der Ablage reden (Etappe 18, siehe unten) |
| `ip.vl` | mit dem Netz-Dienst reden (Etappe 19, siehe unten): `oeffnen`, `senden`, `empfangen`, `schliessen`, `ping`, `nur_port`, `info`, `adresse`, `adresse_lesen`, `adresse_zeigen`, `mac_zeigen`, `fehler` |

### Handle-Listen

Handles dürfen nicht in den Programmspeicher, und die eigene Handle-Tabelle hat 32 Plätze. Eine
**Handle-Liste** ist ein Kernel-Objekt, das bis zu 256 Handles aufbewahrt — mit ihren Rechten und
Widerrufern, wie ein Schlüsselbund (in KeyKOS heißt so etwas *Node*, in seL4 *CNode*):

```
let jt: handle = hlist(8);              // 8 leere Plätze
hput(jt, k - 1, task);                  // eine Kopie wandert hinein (task braucht das Weitergaberecht)
drop(task);                             // die eigene Tabelle ist wieder frei
...
let t: handle = hget(jt, k - 1);        // eine Kopie zurück in die eigene Tabelle
kill(t);
drop(t);
hput(jt, k - 1, none());                // Platz leeren
```

`hlist` liefert das leere Handle, wenn es nicht geht, obwohl das Programm alles richtig macht (kein
Speicher, Handle-Tabelle voll, alle Listen zusammen haben schon 8192 Plätze — echte Kontingente kommen
mit Etappe 17); der Grund steht dann in `last_error`.

Die Liste ist selbst ein Handle: `restrict(l, R_READ)` ist ein Bund, aus dem man nur nehmen kann,
`restrict(l, R_WRITE)` ein Briefkasten, in den man nur legen kann (`programs/bund.vl`). Ein
Widerruf schneidet auch Handles in Listen ab (`hget` liefert dann einen Grabstein), die Sicherung
nimmt Listen mit. Rechte und Widerrufer gelten für die Liste, nicht für ihren Inhalt: wer mit
einer Leseliste `hget` macht, bekommt die Handles mit den Rechten, die sie beim Hineinlegen hatten —
und wird eine geliehene Liste widerrufen, bleiben Handles, die schon herausgeholt sind (wie bei jedem
Caretaker: zurückgenommen wird das Verliehene). Listen in Listen und Empfangsenden in Listen gibt es nicht — wie bei Nachrichten:
keine Kreise, die sich selbst am Leben halten.

### Speicher, der wächst (Etappe 17)

Ein Programm beginnt mit so viel Speicher, wie seine Puffer und `var` brauchen. `new [n]T` legt
zur Laufzeit ein Feld an — dahinter, im **gewachsenen** Speicher (`mem.grow`), bezahlt aus der
Speicherbank, in der der Task läuft:

```
let werte: []int = new [n]int;          // mit Nullen gefüllt
if len(werte) == 0 {
    print(con, "kein Speicher mehr in meiner Bank\n");
}
```

Freigegeben wird nichts einzeln: der Speicher gehört dem Task, bis er endet (dann bekommt die Bank
ihn zurück). Ein Programmspeicher wird höchstens 16 MiB groß.

Die **Speicherbank** eines Tasks (nach den *Space Banks* von EROS) bezahlt alles, was er anlegt:
seinen Speicher, Kanäle, Handle-Listen, Widerrufer, geöffnete Programme. Ist sie voll, liefern
`channel()`, `revoker()`, `hlist()`, `open()`, `spawn()` und `bank_sub()` das leere Handle (`last_error`
sagt, warum). Eine Bank ist voll, wenn sie selbst oder eine Bank darüber voll ist. Wer ein Handle auf eine Bank hat, kann Unter-Bänke abzweigen, Tasks darin starten und
sie **zerstören** — dann endet alles, was aus ihr kommt: ihre Tasks, und jedes Handle auf ihre
Kanäle, Listen ... wird überall abgeschnitten (wie beim Widerruf). Die Shell gibt jedem Job eine
eigene Bank (`run x +speicher=512`, `run x +bank` reicht sie in Platz 4 weiter) und zerstört sie, wenn
der Job endet: was er angelegt hat, bleibt nie übrig (`programs/speicher.vl`, `programs/wachsen.vl`).

### Die Art eines Handles

Für VL ist jedes Handle nur `handle` — ob Konsole, Uhr oder Widerrufer, weiß erst der Kernel. Weil
dieselbe Operationsnummer bei jedem Objekttyp etwas anderes bedeutet (`hlen` auf einem Widerrufer
wäre `revoke`), prüft VL bei `cap.call`-Operationen vor dem Aufruf mit `cap.type`, ob die Art passt
(`hlen` braucht eine Handle-Liste, `wait` einen Task ...). Sonst: Abbruch „Handle ist von der falschen
Art für diese Operation“. Leere und widerrufene Handles lässt die Prüfung durch — dann bricht die
Operation selbst ab, mit dem genaueren Grund.

### Fehlermeldungen

Der Compiler meldet jeden Fehler mit Datei, Zeile und Spalte, zeigt die Zeile und markiert die
Stelle; oft mit einem Hinweis. Er meldet bis zu 20 Fehler auf einmal (einen pro Funktion).

```
programs/x.vl:4:5: Fehler: unbekannte Funktion prnt
    4 |     prnt(con, "x");
      |     ^~~~
      = Hinweis: meintest du print?
```

`make check-vl` prüft beides: dass der Compiler Fehler findet (`tools/vl_tests/*.vl`) und dass
übersetzte Programme das Richtige tun (`tools/vl_tests/ok/*.vl` laufen in `tools/vbcrun.py`, einem
kleinen Nachbau des Interpreters auf dem Entwicklungsrechner, und ihre Ausgabe wird verglichen).

### Marken und die Ablage (Etappe 18)

Ein Dienst bekommt Anfragen von vielen über EINEN Kanal. Woher weiß er, wer fragt — und was der
darf? Er prägt jedem ein eigenes Sendeende mit einer **Marke**:

```
let rx: handle = channel();
let fuer_anna: handle = sender(rx, 1);      // Marke 1 — fest im Handle, Anna kann sie weder sehen noch ändern
let fuer_bert: handle = sender(rx, 2);
...
let n: int = recv(rx, post, size(post));
let wer: int = badge(rx);                   // 1 oder 2: über welches Sendeende die Nachricht kam
```

Marken prägen kann nur, wer das Empfangsende hat (nicht zu verwechseln mit der Marke von `notify`:
die steht als Zahl im Text einer Kernel-Nachricht; Kernel-Nachrichten haben `badge` 0). Kopien eines Sendeendes (`restrict`, in Listen,
in Nachrichten) behalten ihre Marke. So arbeitet die **Ablage** (`programs/ablage.vl`): eine
*Schublade* ist ein Sendeende zur Ablage, dessen Marke sagt, welche Schublade gemeint ist und ob
man darin schreiben darf. Mit der Bibliothek `schublade.vl` redet man mit ihr:

```
import "schublade.vl" as sch;

let s: handle = cap_at(5);                          // run NAME +schublade gibt eine in Platz 5
_ = sch.legen(s, "gruss", "hallo");                 // Text unter einem Namen (bis 1024 Bytes)
let n: int = sch.lesen(s, "gruss", puffer[..]);     // Länge oder ein Fehler (sch.FEHLT ...)
_ = sch.hinlegen(s, "post", tx);                    // ein Handle unter einem Namen (Weitergaberecht)
let h: handle = sch.holen(s, "post");               // eine Kopie (leer, wenn es keins gibt)
let u: handle = sch.schublade(s, "briefe");         // Unter-Schublade, wird angelegt
let blick: handle = sch.nur_lesen(s);               // dieselbe Schublade, nur zum Lesen
_ = sch.weg(s, "gruss");                            // entfernen (Schubladen nur, wenn leer)
let e: &sch.Eintrag = &info;                        // var info: sch.Eintrag;
while sch.eintrag(s, i, e) > 0 { ... }              // Art (sch.DATEN, sch.HANDLE, sch.SCHUBLADE), Name, Größe
```

Wer eine Schublade hat, sieht genau deren Inhalt und alles darunter — es gibt keinen Weg nach oben
und keinen Namen, der bei einer Wurzel beginnt. Die Ablage speichert nichts selbst: der Kernel sichert
die ganze Welt, also auch sie. Fehler sind negative Zahlen; `sch.fehler(r)` macht Text daraus.
Beispiele: `programs/notizbuch.vl`, `programs/klingel.vl` + `programs/rufer.vl`, `programs/schubladen.vl`.

Antworten schickt die Ablage mit `try_send`: ein Dienst darf nie auf einen Auftraggeber warten
(dessen Schlange könnte voll sein) und nicht abbrechen, weil jemand ihm ein Handle gibt und es gleich
widerruft — deshalb liefert `try_send` dann -1 statt abzubrechen, und `hput` legt einen Grabstein ab.

### Das Netz (Etappe 19)

Der Kernel kennt nur Ethernet-Rahmen: die **Netzkarte** kann `nic_send`, `nic_recv` (wartet nie) und
`notify` ("Rahmen da" als Nachricht). ARP, IPv4, ICMP und UDP sind ein ganz normales VL-Programm, der
**Netz-Dienst** (`programs/netz.vl`) — und nur er hat die Karte. Die erste Shell startet ihn und
bekommt einen **Zugang**: ein Sendeende zum Dienst mit Marke, wie eine Schublade. `run NAME +netz`
gibt einem Programm einen Zugang in Platz 6, `+netz=7` einen, der nur Port 7 öffnen kann (und nicht
pingen). Mit der Bibliothek `ip.vl`:

```
import "ip.vl" as ip;

var von: ip.Absender;
buf daten[248];

let zugang: handle = cap_at(6);
let rx: handle = channel();                         // hier kommen die Datagramme an
let port: handle = ip.oeffnen(zugang, 7, rx);       // 0 = irgendein freier Port
if is_none(port) {
    print(con, ip.fehler(ip.letzter_fehler()));     // z. B. "kein Recht", "Port ist schon belegt"
}
let n: int = ip.empfangen(rx, daten[..], &von, 0 - 1);     // -1: ohne Frist; sonst ms, dann ip.ZEIT
_ = ip.senden(port, von.ip, von.port, text(daten[..n]));   // zurück an den Absender
let us: int = ip.ping(zugang, ip.adresse(10, 0, 2, 2), 1, 1000);   // Laufzeit in µs, oder ip.ZEIT
```

Ein **Port** ist wieder ein Sendeende mit Marke: wer es hat, sendet von diesem Port aus; wer keins
hat, kann es nicht. Datagramme tragen höchstens 248 Bytes (eine Nachricht hat 256, davon 6 für den
Absender). Wie bei UDP üblich gibt es keine Garantie: ist der Kanal des Empfängers voll, verwirft der
Dienst das Datagramm. Endet ein Programm, ist sein Kanal weg — der Dienst merkt es beim nächsten
Datagramm — oder wenn jemand einen Port braucht und keiner frei ist: dann fragt der Dienst jeden
Liefer-Kanal mit einer leeren Nachricht, ob noch jemand empfängt (`ip.empfangen` überspringt sie).
Den eigenen Kanal des Dienstes (einen Zugang, einen Port) als Liefer-Kanal lehnt er ab (`sends_to`). Die Adresse ist fest: 10.0.2.15/24, Gateway 10.0.2.2 (so richtet
QEMU sein "user"-Netz ein). Beispiel: `programs/widerhall.vl` (UDP-Echo auf Port 7).

`recv_for(rx, puffer, max, ms)` ist `recv` mit Frist (-3 = Zeit um) — damit wartet `ping` höchstens
eine Sekunde und der Netz-Dienst wiederholt ARP-Anfragen. Die Frist läuft auch über eine Sicherung
hinweg weiter (`programs/geduld.vl`).

### Fenster (Etappe 20)

Der Kernel kennt keine Fenster: eine **Leinwand** (`canvas`) ist eine Pixelfläche, die ein Programm
bemalt (`fill`, `blit`, `draw_text`); den **Bildschirm** hat nur der Fenster-Dienst
(`programs/desktop.vl`, Shell-Befehl `desktop`). Er setzt das Bild aus den Leinwänden zusammen, zieht
Fenster mit der Maus, holt sie nach vorn — und nur das vordere Fenster bekommt Mausereignisse (Klicks
und Bewegungen mit gedrückter Taste auf seinem Inhalt, und das Loslassen).
`run NAME +fenster` gibt einem Programm einen Zugang in Platz 7. Mit der Bibliothek `fenster.vl`:

```
import "fenster.vl" as fe;

var e: fe.Ereignis;

let l: handle = canvas(320, 200);                   // bezahlt aus der eigenen Bank
fill(l, 0, 0, 320, 200, 0xfaf7f0);
let rx: handle = channel();                         // hier kommen die Ereignisse an
let f: handle = fe.oeffnen(cap_at(7), l, "malen", rx);   // der Dienst bekommt l nur zum Lesen
fe.alles_zeigen(f, l);
while fe.warten(rx, &e, 0 - 1) > 0 {
    if e.art == fe.MAUS && (e.tasten & 1) != 0 {    // x, y in der Leinwand
        fill(l, e.x, e.y, 3, 3, 0);
        fe.zeigen(f, e.x, e.y, 3, 3);               // "dieser Teil hat sich geändert"
    } else if e.art == fe.SCHLIESSEN {              // der Schließknopf — das Programm entscheidet
        fe.schliessen(f);
        return 0;
    } else if e.art == fe.NEU_ZEICHNEN {            // nach dem Laden einer Sicherung: Leinwand ist leer
        ...
    }
}
```

Ein Fenster ist mindestens `aus.MIN_B` Pixel breit (sonst passen Titel und Schließknopf nicht).
Leinwand-Pixel werden nicht gesichert (sie können MiB groß sein): nach dem Laden bekommt jedes Fenster
`NEU_ZEICHNEN`. `programs/malen.vl` hält sein Bild deshalb im eigenen Speicher und kopiert es dann mit
einem `blit` zurück. Beispiele: `malen.vl`, `uhr.vl`.

**Die Shell im Fenster** (Etappe 20b): Mit Bildschirm startet die erste Shell den Desktop gleich selbst
und zieht in ein Fenster — `terminal(l)` macht aus einer Leinwand eine Konsole, `fe.oeffnen_terminal`
zeigt sie, `console_to` leitet die Kernel-Konsole dorthin um (die Shell bleibt so auch seriell
bedienbar). Jobs bekommen das Terminal als Konsole: ihre Ausgabe steht im Shell-Fenster. Tasten gehen nur
an das vordere Fenster: ein Terminal-Fenster bekommt sie in seine Eingabe (der Dienst hat das Terminal
nur mit Schreibrecht — mitlesen kann er nicht), andere Fenster als Ereignis `fe.TASTE`. Kernel-Meldungen
stehen im Fenster „Protokoll“ (sein Schließknopf blendet es aus, `desktop protokoll` holt es zurück).
`desktop ende` holt die Shell zurück in die Text-Konsole; der Boot-Eintrag „nur Text“ (`text=1`)
startet gar keinen Desktop.

**Das Aussehen** steht in einer einzigen Datei, `programs/lib/aussehen.vl`: Farben, Maße, Rahmen,
Titelleiste, Schließknopf, Mauszeiger. Der Kernel kennt keine Farben, und `desktop.vl` rechnet nur mit
den Maßen von dort. Ein anderes Aussehen: die Datei ändern, oder `aussehen_hell.vl` nehmen
(`import "aussehen_hell.vl" as aus;` in `desktop.vl`) und `make`.

### Verleihen und zurücknehmen

Wer ein Handle weitergibt, gibt es normalerweise für immer weg. Über einen Widerrufer lässt es
sich verleihen (so macht es `programs/widerruf.vl`):

```
let w: handle = revoker();
let leihe: handle = spawn(open(kat, "leiher"), wrap(con, w), uhr);
...
_ = revoke(w);          // leiher — und jeder, dem leiher die Konsole weitergegeben hat — verliert sie
```

Danach ist das geliehene Handle beim Empfänger ein *Grabstein*: `is_none` ist wahr, benutzen
bricht ab ("Handle wurde widerrufen"). Wer vorsichtig ist, prüft vorher mit `is_none`.
Kopien (`restrict`, `spawn`, `send`, auch `sender` auf ein geliehenes Empfangsende) hängen
immer an denselben Widerrufern wie das Original. Was man mit einem geliehenen Handle *Neues*
bekommt — ein Programm aus `open`, einen Task aus `spawn` — gehört einem selbst.

### Die Platte verteilen

```
let platte: handle = cap_at(3);                     // so gibt die Shell sie weiter: run NAME +platte
let wiese: handle = slice(platte, 1000, 16);        // nur die Sektoren 1000..1015
let blick: handle = restrict(wiese, R_READ | R_TRANSFER);
let k: handle = spawn(open(kat, "leser"), con, uhr, none(), blick);   // Platz 2 leer, Platte in 3
_ = disk_write(wiese, 0, puffer, 1);                // Sektor 1000 der Platte
```

`leser` sieht eine Platte mit 16 Sektoren, kann sie lesen, aber nicht beschreiben, und kommt nicht
über Sektor 15 hinaus (`disk_read` liefert -1). Es gibt kein Dateisystem und keine Gerätenamen:
wer welchen Teil der Platte bekommt, entscheidet allein, wer ihn weitergibt.

### Persistenz: nichts zu tun

VL-Programme speichern nichts — sie müssen nicht. Der Kernel sichert alle 30 Sekunden die ganze
Welt (jede Variable, jeden Stapel, jeden Kanal), und nach einem Neustart läuft jedes Programm an
der Stelle weiter, an der es gesichert wurde. `uhrwerk` zählt nur in einer Variablen und zählt
trotzdem über Neustarts hinweg weiter. Wer den Moment selbst bestimmen will, braucht ein Handle
auf die Sicherung (die erste Shell hat es):

```
let r: int = checkpoint(sicherung);     // 1: gesichert
if r == 2 {                             // ... und nach dem nächsten Start kommt man HIER heraus
    print(con, "wieder da!\n");
}
```

Was nicht mitgesichert wird, ist die Außenwelt: was nach der letzten Sicherung auf die Platte
geschrieben oder auf der Konsole ausgegeben wurde, geschieht nach dem Laden vielleicht noch einmal.

### Auf mehrere Dinge warten

Ein Programm, das auf das Ende mehrerer Tasks *und* auf Strg+C warten will, bindet alle Quellen
mit `notify` an einen eigenen Kanal. Der Kernel schickt bei jedem Ereignis eine Nachricht mit der
Marke (8 Bytes); ein `recv` wartet auf alles:

```
buf ev[8];
let rx: handle = channel();
let tx: handle = sender(rx);
notify(task, tx, 1);                   // Marke 1: task ist zu Ende (braucht Schreibrecht auf task)
let unt: handle = cap_at(3);           // Strg+C: nur die erste Shell hat dort die Unterbrechung
if kind(unt) == T_INTERRUPT {
    notify(unt, tx, 0);                // Marke 0: Strg+C
}
_ = recv(rx, ev, size(ev));
let marke: int = load64(ev);
```

Beispiel: `programs/shell.vl` (`run … &`, `jobs`, `kill N`, Strg+C).

### Fehler: leeres Handle statt Abbruch

`open` und `spawn` brechen das Programm nicht ab, wenn sie an etwas scheitern, das es nicht in
der Hand hat — das Programm fehlt, der Verifier lehnt es ab, die Handle-Tabelle oder die
Task-Plätze sind voll. Sie liefern dann ein **leeres Handle**:

```
let p: handle = open(kat, name);
if is_none(p) {
    let n: int = last_error(grund, size(grund));
    print(con, "geht nicht: ");
    write_bytes(con, grund, n);
    return 1;
}
```

Wer das leere Handle trotzdem benutzt (`spawn(p, …)`, `write(p, …)`), bricht ab — genau wie bei
fehlenden Rechten: das sind Programmierfehler. Die Abbruchmeldung nennt dann auch den Grund, an
dem `open`/`spawn` vorher gescheitert ist. `drop` auf ein leeres Handle ist erlaubt und tut
nichts. Beispiel: `programs/grenzen.vl`.

Die Standardbibliothek `programs/lib/std.vl` (mit `import "std.vl";`) und `programs/lib/text.vl`
sind in VL geschrieben (Übersicht oben bei den Modulen).
