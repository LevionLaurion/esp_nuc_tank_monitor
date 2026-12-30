import unittest
from datetime import datetime

from server import collect, config, db
from server.daily import tageswerte

STATIONEN = [{"name": "a", "id": "id-a"}, {"name": "b", "id": "id-b"}]


def ts(text):
    return int(datetime.fromisoformat(text).replace(
        tzinfo=config.ORTSZEIT).timestamp())


def antwort(a=None, b=None):
    def eintrag(p):
        return {"status": "closed"} if p is None else \
            {"status": "open", "diesel": p}
    return {"id-a": eintrag(a), "id-b": eintrag(b)}


class SammellaufTest(unittest.TestCase):
    def setUp(self):
        self.con = db.verbinden(":memory:")

    def lauf(self, wann, preise):
        if isinstance(preise, Exception):
            def abruf(ids, key):
                raise preise
        else:
            def abruf(ids, key):
                return preise
        return collect.lauf(self.con, STATIONEN, "k", ts(wann), abruf)

    def zeilen(self):
        return [tuple(r) for r in self.con.execute(
            "SELECT station, preis, flags FROM preise ORDER BY id")]

    def test_nur_aenderungen_werden_geschrieben(self):
        self.assertEqual(self.lauf("2026-10-10T10:00", antwort(2.129, 2.199)),
                         (1, "OK"))
        self.lauf("2026-10-10T10:05", antwort(2.129, 2.199))
        self.lauf("2026-10-10T10:10", antwort(2.119, 2.199))
        self.assertEqual(self.zeilen(),
                         [(0, 2129, 0), (1, 2199, 0), (0, 2119, 0)])

    def test_heartbeat_nach_sechs_stunden(self):
        self.lauf("2026-10-10T10:00", antwort(2.129, 2.199))
        for minute in range(5, 360, 5):
            self.lauf(f"2026-10-10T{10 + minute // 60:02d}:{minute % 60:02d}",
                      antwort(2.129, 2.199))
        self.assertEqual(len(self.zeilen()), 2)
        self.lauf("2026-10-10T16:00", antwort(2.129, 2.199))
        self.assertEqual(self.zeilen()[2:], [(0, 2129, 2), (1, 2199, 2)])

    def test_geschlossene_station_schreibt_nichts(self):
        self.assertEqual(self.lauf("2026-10-10T10:00", antwort(2.129, None)),
                         (1, "OK 1/2"))
        self.assertEqual(self.lauf("2026-10-10T10:20", antwort(None, None)),
                         (1, "CLOSED"))
        self.assertEqual(self.zeilen(), [(0, 2129, 0)])

    def test_erster_abruf_am_neuen_tag_schreibt_anker(self):
        self.lauf("2026-10-10T23:55", antwort(2.129, 2.199))
        self.lauf("2026-10-11T00:05", antwort(None, 2.199))
        self.assertEqual(self.zeilen()[2:], [(1, 2199, 2)])
        self.assertEqual(tageswerte(self.con)[("2026-10-11", 1)], (2199, 2199))

    def test_fehlversuch_wird_protokolliert_und_schreibt_keinen_preis(self):
        self.lauf("2026-10-10T10:00", antwort(2.129, 2.199))
        self.assertEqual(
            self.lauf("2026-10-10T10:05", collect.AbrufFehler("HTTP 503")),
            (0, "HTTP 503"))
        self.assertEqual(len(self.zeilen()), 2)
        self.assertEqual(self.lauf("2026-10-10T10:10", {}), (0, "NOSTAT"))

    def test_luecke_bekommt_marker(self):
        self.lauf("2026-10-10T10:00", antwort(2.129, 2.199))
        self.lauf("2026-10-10T10:40", antwort(2.129, 2.199))
        self.assertEqual(self.zeilen()[2:], [(0, 0, 1)])

    def test_preis_ohne_diesel_wird_uebergangen(self):
        self.lauf("2026-10-10T10:00",
                  {"id-a": {"status": "open", "diesel": False},
                   "id-b": {"status": "open"}})
        self.assertEqual(self.zeilen(), [])


if __name__ == "__main__":
    unittest.main()
