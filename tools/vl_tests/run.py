#!/usr/bin/env python3
"""Prüft den VL-Compiler (make check-vl).

1. Jede Datei *.vl hier beginnt mit "// erwartet: <Teil der Fehlermeldung>": vlc.py muss sie
   ablehnen, und die Meldung muss diesen Text enthalten.
2. Jede Datei ok/*.vl muss sich übersetzen lassen; tools/vbcrun.py führt sie auf dem
   Entwicklungsrechner aus, und die Ausgabe muss genau ok/<name>.out sein.
"""
import glob
import os
import subprocess
import sys
import tempfile

here = os.path.dirname(os.path.abspath(__file__))
vlc = os.path.join(here, "..", "vlc.py")
vbcrun = os.path.join(here, "..", "vbcrun.py")
fails = total = 0
for path in sorted(glob.glob(os.path.join(here, "*.vl"))):
    total += 1
    with open(path, encoding="utf-8") as f:
        expected = f.readline().split("erwartet:", 1)[1].strip()
    r = subprocess.run([sys.executable, "-I", vlc, path, "-S"], capture_output=True, text=True)
    ok = r.returncode != 0 and expected in r.stderr
    fails += not ok
    print("%-4s %-24s %s" % ("ok" if ok else "FEHLER", os.path.basename(path),
                              next((l for l in r.stderr.splitlines() if "Fehler:" in l), r.stderr.strip()[:80])
                              if r.stderr.strip() else "(angenommen!)"))
    if not ok and r.stderr.strip():
        print("     erwartet war: %s" % expected)

with tempfile.TemporaryDirectory() as tmp:
    for path in sorted(glob.glob(os.path.join(here, "ok", "*.vl"))):
        total += 1
        name = os.path.splitext(os.path.basename(path))[0]
        out = os.path.join(tmp, name + ".vbc")
        r = subprocess.run([sys.executable, "-I", vlc, path, "-o", out], capture_output=True, text=True)
        if r.returncode != 0:
            fails += 1
            print("FEHLER ok/%-21s lässt sich nicht übersetzen:\n%s" % (name + ".vl", r.stderr))
            continue
        r = subprocess.run([sys.executable, "-I", vbcrun, out], capture_output=True)
        with open(os.path.join(here, "ok", name + ".out"), "rb") as f:
            want = f.read()
        ok = r.stdout == want
        fails += not ok
        print("%-4s ok/%-21s %s" % ("ok" if ok else "FEHLER", name + ".vl",
                                    "läuft wie erwartet" if ok else "Ausgabe weicht ab"))
        if not ok:
            print("     erwartet: %r\n     war:      %r" % (want.decode(errors="replace"),
                                                         r.stdout.decode(errors="replace")))
print("%d von %d Fällen richtig" % (total - fails, total))
sys.exit(1 if fails else 0)
