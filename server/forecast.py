"""Holt-Winters, additive, 24-hour season.

Stateless: the model is rebuilt from the raw history on every call. An hour
only "has data" if a real record was ever written in it. Filled hours in
between do not count, otherwise the forecast would pick hours in which the
station is closed.

    python -m server.forecast      hourly forecast per station into the log
"""
import sys
import time
from datetime import datetime

from . import config, db

HW_A, HW_B, HW_G = 0.30, 0.05, 0.15     # level, trend, season
FUELLEN_BIS_S = 48 * 3600               # do not fill longer gaps
PLAUSIBEL = (500, 5000)


def stunde(ts):
    return datetime.fromtimestamp(ts, config.ORTSZEIT).hour


class Modell:
    def __init__(self):
        self.bereit = False
        self.L = self.T = 0.0
        self.S = [0.0] * 24
        self.hat_daten = [False] * 24
        self._anlauf = [0.0] * 24
        self._gesehen = 0
        self._stunde = None      # epoch start of the running hour
        self._summe = 0.0
        self._n = 0

    def _stunde_fertig(self, anfang, mittel):
        h = stunde(anfang)
        if not self.bereit:
            if self._anlauf[h] == 0:
                self._anlauf[h] = mittel
                self._gesehen += 1
            else:
                self._anlauf[h] = (self._anlauf[h] + mittel) / 2
            if self._gesehen >= 12:
                werte = [v for v in self._anlauf if v > 0]
                self.L, self.T = sum(werte) / len(werte), 0.0
                self.S = [v - self.L if v > 0 else 0.0 for v in self._anlauf]
                self.bereit = True
            return
        vorher = self.L
        self.L = HW_A * (mittel - self.S[h]) + (1 - HW_A) * (self.L + self.T)
        self.T = HW_B * (self.L - vorher) + (1 - HW_B) * self.T
        self.S[h] = HW_G * (mittel - self.L) + (1 - HW_G) * self.S[h]

    def fuettern(self, preis, ts, echt=True):
        anfang = ts - ts % 3600
        if self._stunde is None:
            self._stunde = anfang
        if anfang != self._stunde:
            if self._n:
                self._stunde_fertig(self._stunde, self._summe / self._n)
            self._stunde, self._summe, self._n = anfang, 0.0, 0
        self._summe += preis
        self._n += 1
        if echt:
            self.hat_daten[stunde(ts)] = True

    def kurve(self, jetzt):
        """Expected price of the next 24 hours, 0 = nothing to say."""
        h0 = stunde(jetzt)
        werte = []
        for k in range(1, 25):
            h = (h0 + k) % 24
            p = self.L + k * self.T + self.S[h] if self.hat_daten[h] else 0
            werte.append(round(p) if PLAUSIBEL[0] < p < PLAUSIBEL[1] else 0)
        return werte

    def wette(self, jetzt):
        """(low, hour, k) of the expected low, None if there is nothing to say."""
        if not self.bereit:
            return None
        kurve = self.kurve(jetzt)
        gueltig = [(p, k) for k, p in enumerate(kurve, 1) if p]
        if not gueltig:
            return None
        tief, k = min(gueltig)
        return tief, (stunde(jetzt) + k) % 24, k


def einschwingen(con, station, bis):
    """Build the model from all prices of the station before `bis`."""
    m = Modell()
    vor_ts = vor_preis = None
    zeilen = con.execute(
        "SELECT ts, preis FROM preise WHERE station = ? AND preis > 0 "
        "AND ts < ? ORDER BY ts, id", (station, bis)).fetchall()
    for ts, preis in list(zeilen) + [(bis, None)]:
        if vor_ts is not None and ts > vor_ts and ts - vor_ts < FUELLEN_BIS_S:
            # fill the hours in between with the valid price
            t = vor_ts - vor_ts % 3600 + 3600
            while t < ts:
                m.fuettern(vor_preis, t + 1, echt=False)
                t += 3600
        if preis is None:
            break
        m.fuettern(preis, ts)
        vor_ts, vor_preis = ts, preis
    # close the running hour, so `bis` is the state
    if m._n and m._stunde is not None and m._stunde < bis - bis % 3600:
        m._stunde_fertig(m._stunde, m._summe / m._n)
        m._n, m._summe = 0, 0.0
    return m, vor_preis


def ziel_ts(ts, ziel_stunde):
    """Time a logged forecast aims at (1..24 h ahead)."""
    k = (ziel_stunde - stunde(ts) + 23) % 24 + 1
    return ts + k * 3600


def wetten_quelle(con):
    hat_nuc = con.execute(
        "SELECT 1 FROM wetten WHERE quelle = 'nuc' LIMIT 1").fetchone()
    return "nuc" if hat_nuc else "esp"


def wetten_je_tag(con, station, jetzt):
    """Latest forecast per target day, only today and tomorrow: [(low, hour, target)]."""
    seit = jetzt - 2 * 86400
    je_tag = {}
    for ts, tief, h in con.execute(
            "SELECT ts, prognose_tief, prognose_stunde FROM wetten "
            "WHERE station = ? AND quelle = ? AND ts >= ? ORDER BY ts, id",
            (station, wetten_quelle(con), seit)):
        if h > 23 or tief == 0:
            continue
        ziel = ziel_ts(ts, h)
        tag = datetime.fromtimestamp(ziel, config.ORTSZEIT).date()
        je_tag[tag] = (tief, h, ziel)
    heute = datetime.fromtimestamp(jetzt, config.ORTSZEIT).date()
    return [w for tag, w in sorted(je_tag.items())
            if 0 <= (tag - heute).days <= 1]


def lauf(con, stationen, jetzt=None):
    jetzt = int(time.time()) if jetzt is None else jetzt
    voll = jetzt - jetzt % 3600
    n = 0
    with con:
        for i, station in enumerate(stationen):
            if con.execute(
                    "SELECT 1 FROM wetten WHERE station = ? AND ts = ? "
                    "AND quelle = 'nuc'", (i, voll)).fetchone():
                continue                      # this run is already done
            modell, preis = einschwingen(con, i, voll)
            wette = modell.wette(voll)
            if wette is None or preis is None:
                print(f"Forecast {station['name']}: nothing to say yet")
                continue
            tief, h, _ = wette
            con.execute(
                "INSERT INTO wetten (ts, station, preis_jetzt, prognose_tief, "
                "prognose_stunde, quelle) VALUES (?, ?, ?, ?, ?, 'nuc')",
                (voll, i, preis, tief, h))
            n += 1
            print(f"Forecast {station['name']}: low {tief / 1000:.3f} around "
                  f"{h:02d}:00 (now {preis / 1000:.3f})")
    return n


def main():
    try:
        stationen = config.stationen()
    except config.KonfigFehler as e:
        print(f"Configuration: {e}", file=sys.stderr)
        return 1
    lauf(db.verbinden(), stationen)
    return 0


if __name__ == "__main__":
    sys.exit(main())
