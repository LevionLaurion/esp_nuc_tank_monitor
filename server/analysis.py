"""Everything the web page and the display read from the raw data.

Current state, level (median and range of the daily values), comparison rank
and the curves reduced to 110 columns. None of it is stored.
"""
from datetime import datetime, timedelta

from . import config
from .daily import tageswerte

KURVE_BREITE = 110
AMPEL_TAGE_LANG = 90
AMPEL_MEDIAN_MIN_TAGE = 14     # never a median from fewer days
ANSICHTEN = {"24h": None, "7d": 7, "14d": 14, "30d": 30}
LABEL = {"24h": "24h", "7d": "7 days", "14d": "14 days", "30d": "30 days"}


def abruf_stand(con):
    """State of the collector: last attempt, last success, failures in a row."""
    letzte = con.execute(
        "SELECT ts, ok, status, offen FROM abrufe ORDER BY ts DESC LIMIT 50"
    ).fetchall()
    fehler = 0
    for z in letzte:
        if z["ok"]:
            break
        fehler += 1
    ok = next((z for z in letzte if z["ok"]), None)
    return {
        "status": letzte[0]["status"] if letzte else "INIT",
        "letzter": letzte[0]["ts"] if letzte else 0,
        "letzter_ok": ok["ts"] if ok else 0,
        "fehler_in_folge": fehler,
        "offen": {int(i) for i in ok["offen"].split(",") if i} if ok else set(),
    }


def stationen_stand(con, stationen, jetzt):
    """Per station: price, since when, open, 24 h low/high, comparison rank."""
    offen = abruf_stand(con)["offen"]
    stand = []
    for i, station in enumerate(stationen):
        letzter = con.execute(
            "SELECT preis FROM preise WHERE station = ? AND preis > 0 "
            "ORDER BY ts DESC, id DESC LIMIT 1", (i,)).fetchone()
        # Since when the price is valid: first record after the last other
        # price. Heartbeats repeat the same price and must not move it.
        seit = con.execute(
            "SELECT min(ts) FROM preise WHERE station = ?1 AND preis = ?2 "
            "AND ts > coalesce((SELECT max(ts) FROM preise WHERE station = ?1 "
            "AND preis > 0 AND preis != ?2), 0)",
            (i, letzter[0])).fetchone()[0] if letzter else 0
        # 24 h range: records in the window plus the price valid at its start
        fenster = [p for (p,) in con.execute(
            "SELECT preis FROM preise WHERE station = ? AND preis > 0 "
            "AND ts >= ?", (i, jetzt - 86400))]
        davor = con.execute(
            "SELECT preis FROM preise WHERE station = ? AND preis > 0 "
            "AND ts < ? ORDER BY ts DESC, id DESC LIMIT 1",
            (i, jetzt - 86400)).fetchone()
        if davor:
            fenster.append(davor[0])
        stand.append({
            "name": station["name"],
            "preis": letzter[0] if letzter else 0,
            "seit": seit or 0,
            "offen": i in offen,
            "t24": min(fenster, default=0),
            "h24": max(fenster, default=0),
        })
    for s in stand:
        # rank = number of different prices that are strictly cheaper
        guenstiger = {t["preis"] for t in stand
                      if t["preis"] and t["preis"] < s["preis"]}
        s["rang"] = min(len(guenstiger), 2) if s["preis"] else 0
    return stand


def tage_je_station(con, anzahl_stationen, jetzt):
    """Per station the daily values in order of time: [(day, min, max)]."""
    werte = tageswerte(con, bis_ts=jetzt + 1)
    je = [[] for _ in range(anzahl_stationen)]
    for (tag, station), (lo, hi) in sorted(werte.items()):
        if station < anzahl_stationen:
            je[station].append((tag, lo, hi))
    return je


def _letzte_tage(tage, n, jetzt):
    """The daily values of the last n calendar days (today included)."""
    ab = (datetime.fromtimestamp(jetzt, config.ORTSZEIT).date()
          - timedelta(days=n - 1)).isoformat()
    return [t for t in tage if t[0] >= ab]


def ampel(tage_listen, tage, preis, jetzt):
    """Position of the price in the range of the last `tage` days.

    tage_listen: one list of daily values per station involved. Yellow is the
    median of the daily values, taken from at least 14 days.
    """
    aus = {"pct": -1, "gelb": 0.45, "rot": 0.75, "tage": tage, "median": 0}
    median_tage = max(tage, AMPEL_MEDIAN_MIN_TAGE)
    lo, hi, werte = None, None, []
    for liste in tage_listen:
        fenster = _letzte_tage(liste, median_tage, jetzt)
        if len(fenster) < 3:
            continue
        spanne = {t[0] for t in _letzte_tage(liste, tage, jetzt)}
        for tag, t_lo, t_hi in fenster:
            if tag in spanne:
                lo = t_lo if lo is None else min(lo, t_lo)
                hi = t_hi if hi is None else max(hi, t_hi)
            werte += [t_lo, t_hi]
    if len(werte) < 6 or lo is None or hi <= lo or not preis:
        return aus
    werte.sort()
    m = len(werte)
    median = (werte[m // 2 - 1] + werte[m // 2]) // 2
    gelb = (min(max(median, lo), hi) - lo) / (hi - lo)
    gelb = min(max(gelb, 0.10), 0.90)        # never let the gradient degenerate
    return {
        "pct": (min(max(preis, lo), hi) - lo) * 100 // (hi - lo),
        "gelb": round(gelb, 3),
        "rot": round(gelb + (1 - gelb) * 0.5, 3),
        "tage": tage,
        "median": median,
    }


def markt_ampel(tage_je, stand, jetzt):
    """One bar for all: cheapest open price, otherwise the cheapest."""
    mit_preis = [s for s in stand if s["preis"]]
    wahl = [s for s in mit_preis if s["offen"]] or mit_preis
    preis = min((s["preis"] for s in wahl), default=0)
    listen = [tage_je[i] for i, s in enumerate(stand) if s["preis"]]
    return ampel(listen, AMPEL_TAGE_LANG, preis, jetzt)


def _rand(lo, hi):
    """Margin above and below, so the curve does not stick to the frame."""
    if hi <= lo:
        return max(lo - 10, 0), hi + 10
    rand = max((hi - lo) // 10, 2)
    return max(lo - rand, 0), hi + rand


def kurve(con, station, ansicht, tage, preis, jetzt):
    """Curve of a view, ready for the display (a column of 0 is empty)."""
    lo = [0] * KURVE_BREITE
    hi = [0] * KURVE_BREITE

    def setzen(spalte, p):
        if not p or not 0 <= spalte < KURVE_BREITE:
            return
        lo[spalte] = p if not lo[spalte] else min(lo[spalte], p)
        hi[spalte] = max(hi[spalte], p)

    if ansicht == "24h":
        ab = jetzt - 86400
        davor = con.execute(
            "SELECT preis FROM preise WHERE station = ? AND preis > 0 "
            "AND ts < ? ORDER BY ts DESC, id DESC LIMIT 1",
            (station, ab)).fetchone()
        for ts, p in con.execute(
                "SELECT ts, preis FROM preise WHERE station = ? AND preis > 0 "
                "AND ts >= ? AND ts <= ? ORDER BY ts, id",
                (station, ab, jetzt)):
            setzen(min((ts - ab) * (KURVE_BREITE - 1) // 86400,
                       KURVE_BREITE - 1), p)
        # fill gaps: a price is valid until the next change
        geltend = davor[0] if davor else 0
        for i in range(KURVE_BREITE):
            if hi[i]:
                geltend = hi[i]
            else:
                setzen(i, geltend)
        n, zwei, ticks = KURVE_BREITE, False, 4
    else:
        n_tage = ANSICHTEN[ansicht]
        fenster = tage[-n_tage:]
        for i, (_, t_lo, t_hi) in enumerate(fenster):
            setzen(i, t_lo)
            setzen(i, t_hi)
        n, zwei = len(fenster), True
        ticks = n_tage if n_tage <= 7 else n_tage // 7

    belegt = [p for p in lo[:n] + hi[:n] if p]
    rmin, rmax = min(belegt, default=0), max(belegt, default=0)
    ymin, ymax = _rand(rmin, rmax) if belegt else (0, 0)
    pfeil = -1
    if preis and n >= 2 and rmax > rmin:
        pfeil = (min(max(preis, rmin), rmax) - rmin) * 100 // (rmax - rmin)
    ampel_tage = ANSICHTEN[ansicht] or AMPEL_TAGE_LANG
    a = ampel([tage], ampel_tage, preis, jetzt)
    return {
        "s": station, "ansicht": ansicht, "label": LABEL[ansicht],
        "n": n, "zwei": zwei, "ticks": ticks,
        "lo": lo[:n], "hi": hi[:n],
        "ymin": ymin, "ymax": ymax, "rmin": rmin, "rmax": rmax,
        "pfeil": pfeil,
        "ampel": {"pct": a["pct"], "gelb": a["gelb"], "rot": a["rot"],
                  "median": a["median"]},
    }
