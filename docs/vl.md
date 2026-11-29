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
| `ptr` | Adresse im Programmspeicher | Puffername, `addr(text)`, `ptr + int`; nie aus einer Zahl |
| `str` | Text (Adresse + Länge) | Literale `"..."`, `text(p, n)`; kein Rückgabetyp |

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

Zur **Laufzeit** prüft VL zusätzlich jeden Zugriff `puffer[i]` gegen die Puffergröße, bei
`recv`, `program_name`, `last_error` und `task_list` mit einem Puffernamen als Ziel, dass `max` in den Puffer
passt, bei `disk_read`/`disk_write`, dass n ganze Sektoren hineinpassen, und jeden Zugriff `text[i]` gegen die Textlänge (Abbruch "Index außerhalb des Puffers"). Die VM selbst
prüft nur gegen den ganzen Programmspeicher — ohne diese Prüfung könnte ein Programm über
das Ende eines Puffers in den nächsten schreiben.

## Syntax

```
programm    = { import | const | buf | fn }
import      = "import" TEXT ";"                       // aus dem eigenen Ordner oder programs/lib/
const       = "const" NAME ":" "int" "=" konstanter-ausdruck ";"
buf         = "buf" NAME "[" ZAHL "]" ";"               // Byte-Puffer, mit Nullen gefüllt
fn          = "fn" NAME "(" [ NAME ":" typ { "," NAME ":" typ } ] ")" [ "->" typ ] block
block       = "{" { anweisung } "}"
anweisung   = "let" NAME ":" typ "=" ausdruck ";"
            | NAME "=" ausdruck ";"
            | NAME "[" ausdruck "]" "=" ausdruck ";"     // Puffer-Element (Byte)
            | "_" "=" ausdruck ";"
            | "if" ausdruck block [ "else" ( block | if ) ]
            | "while" ausdruck block
            | "break" ";" | "continue" ";"
            | "return" [ ausdruck ] ";"
            | aufruf ";"                                   // nur Funktionen ohne Ergebnis
```

Operatoren, schwach nach stark bindend: `||` · `&&` · `== != < > <= >=` · `|` · `^` · `&` ·
`<< >>` · `+ -` · `* / %` · einstellig `- !`. `&&` und `||` werten rechts nur bei Bedarf aus.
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
| `rights(h) -> int`, `kind(h) -> int` | Rechte, Objekttyp (`T_NONE`, `T_CONSOLE`, `T_CLOCK`, `T_CATALOG`, `T_PROGRAM`, `T_TASK`, `T_CHANNEL`, `T_INTERRUPT`, `T_TASKLIST`, `T_REVOKER`, `T_DISK`, `T_CHECKPOINT`) |
| `load8(p)`, `store8(p, v)`, `load64(p)`, `store64(p, v)` | Speicherzugriff über `ptr` |
| `len(s) -> int`, `addr(s) -> ptr`, `text(p, n) -> str` | Texte zerlegen und bauen |
| `size(puffer) -> int` | Größe eines Puffers |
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
| `take(empfang, i) -> handle`, `pending(empfang) -> int` | i-tes mitgeschicktes Handle; wartende Nachrichten |
| `none() -> handle` | das leere Handle (z. B. als Anfangswert) |
| `is_none(h) -> bool` | ist h leer oder widerrufen? (gleichbedeutend mit `kind(h) == T_NONE`; ein *geschlossenes* Handle bricht ab wie bei `kind`) |
| `last_error(puffer, max) -> int` | warum das letzte `open`/`spawn` ein leeres Handle lieferte; Länge, 0 = kein Fehler |
| `notify(quelle, sendeende, marke)` | Ereignis als Nachricht: Task (sein Ende) oder Unterbrechung (Strg+C) |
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

Die Standardbibliothek `programs/lib/std.vl` (mit `import "std.vl";`) bringt `print`,
`print_int`, `str_eq` und `starts_with` mit — in VL geschrieben.

`make check-vl` prüft, dass der Compiler typische Fehler ablehnt (`tools/vl_tests/`).
