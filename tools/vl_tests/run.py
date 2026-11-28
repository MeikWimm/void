#!/usr/bin/env python3
"""Prüft, dass vlc.py fehlerhafte Programme ablehnt.

Jede Datei *.vl hier beginnt mit "// erwartet: <Teil der Fehlermeldung>".
"""
import glob
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
vlc = os.path.join(here, "..", "vlc.py")
fails = 0
for path in sorted(glob.glob(os.path.join(here, "*.vl"))):
    with open(path, encoding="utf-8") as f:
        expected = f.readline().split("erwartet:", 1)[1].strip()
    r = subprocess.run([sys.executable, "-I", vlc, path, "-S"], capture_output=True, text=True)
    ok = r.returncode != 0 and expected in r.stderr
    fails += not ok
    print("%-4s %-24s %s" % ("ok" if ok else "FEHLER", os.path.basename(path),
                              r.stderr.strip().splitlines()[-1] if r.stderr.strip() else "(angenommen!)"))
print("%d von %d Fällen richtig abgelehnt" % (len(glob.glob(os.path.join(here, "*.vl"))) - fails,
                                             len(glob.glob(os.path.join(here, "*.vl")))))
sys.exit(1 if fails else 0)
