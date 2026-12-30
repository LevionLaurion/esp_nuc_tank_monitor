"""Collect run: one Tankerkoenig request for all stations.

A record is written only when a price changes, plus a heartbeat after 6 h
without a change and with the first successful fetch of an open station on a
new local day. So every price valid on a day is a record of that day, and the
daily values need no day before.

A failed fetch is no failure of the unit (exit 0): it is logged in `abrufe`
and in the journal, the watchdog reports it when it is overdue. Exit 1 only
on a broken configuration or database.
"""
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime

from . import config, db


class AbrufFehler(Exception):
    """The text is the status code shown on the display."""


def abrufen(ids, key):
    url = config.ABRUF_URL + "?" + urllib.parse.urlencode(
        {"ids": ",".join(ids), "apikey": key})
    anfrage = urllib.request.Request(url, headers={"User-Agent": "tank-monitor"})
    try:
        with urllib.request.urlopen(anfrage, timeout=config.HTTP_TIMEOUT_S) as r:
            koerper = r.read()
    except urllib.error.HTTPError as e:
        raise AbrufFehler(f"HTTP {e.code}") from None
    except (urllib.error.URLError, TimeoutError, OSError):
        raise AbrufFehler("NET") from None
    try:
        daten = json.loads(koerper)
    except ValueError:
        raise AbrufFehler("JSON") from None
    if not daten.get("ok"):
        raise AbrufFehler("NOTOK")
    preise = daten.get("prices")
    if not isinstance(preise, dict):
        raise AbrufFehler("NOSTAT")
    return preise


def _ortstag(ts):
    return datetime.fromtimestamp(ts, config.ORTSZEIT).date()


def luecke_markieren(con, jetzt):
    """If the collector did not run for a while, a marker explains the gap."""
    letzter = con.execute("SELECT max(ts) FROM abrufe").fetchone()[0]
    if letzter is not None and jetzt - letzter > config.LUECKE_S:
        con.execute(
            "INSERT INTO preise (ts, station, preis, flags, quelle) "
            "VALUES (?, 0, 0, ?, 'nuc')", (jetzt, db.FLAG_NEUSTART))
        return True
    return False


def verarbeiten(con, stationen, preise, jetzt):
    """Evaluate the answer and write. Returns (status, open indices)."""
    offen, fehlend = [], 0
    for i, station in enumerate(stationen):
        eintrag = preise.get(station["id"])
        if not isinstance(eintrag, dict):
            fehlend += 1
            print(f"API: {station['name']} not in the result")
            continue
        if eintrag.get("status") != "open":
            print(f"API: {station['name']} {eintrag.get('status', '')}")
            continue
        offen.append(i)

        diesel = eintrag.get("diesel")
        if isinstance(diesel, bool) or not isinstance(diesel, (int, float)) \
                or diesel <= 0:
            continue
        preis = round(diesel * 1000)

        alt = con.execute(
            "SELECT preis FROM preise WHERE station = ? AND preis > 0 "
            "ORDER BY ts DESC, id DESC LIMIT 1", (i,)).fetchone()
        zuletzt = con.execute(
            "SELECT max(ts) FROM preise WHERE station = ? AND preis > 0",
            (i,)).fetchone()[0]

        if alt is None or alt["preis"] != preis:
            flags = 0
            vorher = "-" if alt is None else f"{alt['preis'] / 1000:.3f}"
            print(f"API: {station['name']} {preis / 1000:.3f} (before {vorher})")
        elif jetzt - zuletzt >= config.HEARTBEAT_S \
                or _ortstag(zuletzt) != _ortstag(jetzt):
            flags = db.FLAG_HEARTBEAT
        else:
            continue
        con.execute(
            "INSERT INTO preise (ts, station, preis, flags, quelle) "
            "VALUES (?, ?, ?, ?, 'nuc')", (jetzt, i, preis, flags))

    if fehlend == len(stationen):
        status = "NOSTAT"
    elif not offen:
        status = "CLOSED"
    elif len(offen) < len(stationen):
        status = f"OK {len(offen)}/{len(stationen)}"
    else:
        status = "OK"
    return status, offen


def lauf(con, stationen, key, jetzt=None, abruf=abrufen):
    jetzt = int(time.time()) if jetzt is None else jetzt
    try:
        preise = abruf([s["id"] for s in stationen], key)
        fehler = None
    except AbrufFehler as e:
        fehler = str(e)

    with con:
        con.execute("BEGIN IMMEDIATE")
        luecke_markieren(con, jetzt)
        if fehler:
            ok, status, offen = 0, fehler, []
        else:
            status, offen = verarbeiten(con, stationen, preise, jetzt)
            # NOSTAT: an answer came, but none of our stations in it
            ok = 0 if status == "NOSTAT" else 1
        con.execute(
            "INSERT OR REPLACE INTO abrufe (ts, ok, status, offen) "
            "VALUES (?, ?, ?, ?)",
            (jetzt, ok, status, ",".join(map(str, offen))))
    return ok, status


def main():
    try:
        stationen = config.stationen()
        key = config.api_key()
    except config.KonfigFehler as e:
        print(f"Configuration: {e}", file=sys.stderr)
        return 1
    con = db.verbinden()
    ok, status = lauf(con, stationen, key)
    print(f"Fetch {'ok' if ok else 'FAILED'}: {status}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
