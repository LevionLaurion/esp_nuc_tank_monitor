"""SQLite access. Timestamps are UTC epoch, prices tenths of a cent."""
import sqlite3

from . import config

FLAG_NEUSTART = 1    # gap marker, preis = 0
FLAG_HEARTBEAT = 2

SCHEMA = """
CREATE TABLE IF NOT EXISTS preise (
    id      INTEGER PRIMARY KEY,
    ts      INTEGER NOT NULL,
    station INTEGER NOT NULL,
    preis   INTEGER NOT NULL,
    flags   INTEGER NOT NULL DEFAULT 0,
    quelle  TEXT    NOT NULL CHECK (quelle IN ('esp', 'nuc'))
);
CREATE INDEX IF NOT EXISTS preise_station_ts ON preise (station, ts);

CREATE TABLE IF NOT EXISTS abrufe (
    ts     INTEGER PRIMARY KEY,
    ok     INTEGER NOT NULL,
    status TEXT    NOT NULL,
    offen  TEXT    NOT NULL DEFAULT ''   -- station indices, comma separated
);

CREATE TABLE IF NOT EXISTS wetten (
    id              INTEGER PRIMARY KEY,
    ts              INTEGER NOT NULL,
    station         INTEGER NOT NULL,
    preis_jetzt     INTEGER NOT NULL,
    prognose_tief   INTEGER NOT NULL,
    prognose_stunde INTEGER NOT NULL,
    quelle          TEXT    NOT NULL CHECK (quelle IN ('esp', 'nuc'))
);
CREATE INDEX IF NOT EXISTS wetten_station_ts ON wetten (station, ts);
"""


def verbinden(pfad=None):
    pfad = pfad or config.DB_PFAD
    if str(pfad) != ":memory:":
        pfad.parent.mkdir(parents=True, exist_ok=True)
    con = sqlite3.connect(pfad, timeout=30)
    con.row_factory = sqlite3.Row
    con.execute("PRAGMA journal_mode=WAL")
    con.executescript(SCHEMA)
    return con
