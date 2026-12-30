"""Watchdog: reports when the tank monitor stands still.

It checks the data, not whether units run:
  - last successful Tankerkoenig fetch too old
  - the ESP has not accepted anything for a while (only if push is set up)

It reports to the journal and by exit code (the unit then shows up in
`systemctl --user --failed`).
"""
import json
import os
import sys
import time

from . import analysis, db, push

ABRUF_GRENZE_S = 45 * 60
PUSH_GRENZE_S = 15 * 60


def pruefen(con, jetzt, push_stand):
    """Returns (problems, ok text)."""
    probleme = []
    abruf = analysis.abruf_stand(con)
    alter = jetzt - abruf["letzter_ok"]
    if not abruf["letzter_ok"]:
        probleme.append("no successful fetch yet")
    elif alter > ABRUF_GRENZE_S:
        probleme.append(
            f"last successful fetch {alter // 60} min ago "
            f"(limit {ABRUF_GRENZE_S // 60} min), status {abruf['status']}")
    text = f"last successful fetch {alter // 60} min ago"

    if push_stand is not None:
        seit = jetzt - push_stand.get("erfolg", 0)
        if seit > PUSH_GRENZE_S:
            probleme.append(
                f"display unreachable for {seit // 60} min: "
                f"{push_stand.get('text', '')}")
        else:
            text += ", display accepts"
    return probleme, text


def main():
    push_stand = None
    if os.environ.get("TANK_MONITOR_ESP_URL"):
        try:
            push_stand = json.loads(
                push.STAND_DATEI.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            push_stand = {"erfolg": 0, "text": "tank-monitor-push never ran"}
    probleme, text = pruefen(db.verbinden(), int(time.time()), push_stand)
    if probleme:
        for p in probleme:
            print(f"WATCHDOG: {p}")
        return 1
    print(f"ok - {text}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
