#!/bin/sh
# Etappe 20b: Hinweis vor make run, wenn die Platte klein ist (vor Etappe 17 hatte sie 8 MiB).
# Die Wurzel-Speicherbank ist höchstens so groß, wie eine Sicherung fassen kann — auf einer kleinen
# Platte sind das nur ~1,9 MiB für alle Programme zusammen, und Fenster melden "Bank voll".
platte="$1"
groesse=$(stat -c %s "$platte" 2>/dev/null || echo 0)
if [ "$groesse" -lt 67108864 ]; then
    echo "Hinweis: $platte hat nur $((groesse / 1048576)) MiB — die Speicherbänke werden dann sehr klein"
    echo "         (Fenster und Programme melden \"Bank voll\"). make disk-reset legt eine 64-MiB-Platte an;"
    echo "         die gesicherte Welt auf der alten Platte (auch die Ablage) geht dabei verloren."
fi
exit 0
