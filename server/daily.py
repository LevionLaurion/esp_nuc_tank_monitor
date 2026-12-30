"""Compute daily values from the raw data. They are not stored."""
from datetime import datetime

from . import config


def tageswerte(con, bis_ts=None):
    """{(date, station): (min, max)} per local day from the price records."""
    sql = "SELECT ts, station, preis FROM preise WHERE preis > 0"
    args = []
    if bis_ts is not None:
        sql += " AND ts < ?"
        args.append(bis_ts)
    werte = {}
    for ts, station, preis in con.execute(sql + " ORDER BY ts, id", args):
        tag = datetime.fromtimestamp(ts, config.ORTSZEIT).date().isoformat()
        lo, hi = werte.get((tag, station), (preis, preis))
        werte[tag, station] = (min(lo, preis), max(hi, preis))
    return werte
