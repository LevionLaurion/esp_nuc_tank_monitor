import hashlib
import hmac
import json
import threading
import unittest
from datetime import datetime
from http.server import BaseHTTPRequestHandler, HTTPServer

from server import analysis, config, db, forecast, push, watchdog, web

STATIONEN = [{"name": "a", "id": "id-a"}, {"name": "b", "id": "id-b"}]
KEY = b"secret-secret-secret"


def ts(text):
    return int(datetime.fromisoformat(text).replace(
        tzinfo=config.ORTSZEIT).timestamp())


def fuellen(con, tage=20):
    """Two stations with a daily pattern: expensive at noon, cheap in the evening."""
    for tag in range(1, tage + 1):
        for s, versatz in ((0, 0), (1, 20)):
            for uhr, preis in (("06:00", 2200), ("12:00", 2400),
                               ("15:00", 2300), ("19:00", 2150)):
                con.execute(
                    "INSERT INTO preise (ts, station, preis, flags, quelle) "
                    "VALUES (?, ?, ?, 0, 'nuc')",
                    (ts(f"2026-09-{tag:02d}T{uhr}"), s, preis + versatz))
    jetzt = ts(f"2026-09-{tage:02d}T20:00")
    con.execute("INSERT INTO abrufe VALUES (?, 1, 'OK 1/2', '0')", (jetzt,))
    con.commit()
    return jetzt


class AuswertungTest(unittest.TestCase):
    def setUp(self):
        self.con = db.verbinden(":memory:")
        self.jetzt = fuellen(self.con)

    def test_stand(self):
        a, b = analysis.stationen_stand(self.con, STATIONEN, self.jetzt)
        self.assertEqual((a["preis"], a["offen"], a["rang"]), (2150, True, 0))
        self.assertEqual((b["preis"], b["offen"], b["rang"]), (2170, False, 1))
        self.assertEqual(a["seit"], ts("2026-09-20T19:00"))
        self.assertEqual((a["t24"], a["h24"]), (2150, 2400))

    def test_seit_ueberspringt_wiederholten_preis(self):
        self.con.execute(
            "INSERT INTO preise (ts, station, preis, flags, quelle) "
            "VALUES (?, 0, 2150, 0, 'nuc')", (self.jetzt,))
        a = analysis.stationen_stand(self.con, STATIONEN, self.jetzt)[0]
        self.assertEqual(a["seit"], ts("2026-09-20T19:00"))

    def test_ampel_und_kurven(self):
        tage = analysis.tage_je_station(self.con, 2, self.jetzt)
        self.assertEqual(len(tage[0]), 20)
        a = analysis.ampel([tage[0]], 90, 2150, self.jetzt)
        self.assertEqual((a["pct"], a["median"]), (0, 2275))
        self.assertEqual(analysis.ampel([tage[0]], 90, 2400,
                                          self.jetzt)["pct"], 100)
        k = analysis.kurve(self.con, 0, "24h", tage[0], 2150, self.jetzt)
        self.assertEqual((k["n"], k["zwei"], k["rmin"], k["rmax"]),
                         (110, False, 2150, 2400))
        self.assertNotIn(0, k["lo"])            # gaps are filled
        self.assertEqual(k["pfeil"], 0)
        k = analysis.kurve(self.con, 0, "7d", tage[0], 2150, self.jetzt)
        self.assertEqual((k["n"], k["zwei"], k["ticks"]), (7, True, 7))
        self.assertEqual((k["lo"][0], k["hi"][0]), (2150, 2400))

    def test_ampel_ohne_daten_ist_aus(self):
        self.assertEqual(analysis.ampel([[]], 90, 2150, self.jetzt)["pct"],
                         -1)


class PrognoseTest(unittest.TestCase):
    def setUp(self):
        self.con = db.verbinden(":memory:")
        self.jetzt = fuellen(self.con)

    def test_tief_liegt_am_abend(self):
        m, preis = forecast.einschwingen(self.con, 0, self.jetzt)
        self.assertTrue(m.bereit)
        self.assertEqual(preis, 2150)
        tief, stunde, k = m.wette(self.jetzt)
        self.assertEqual(stunde, 19)
        self.assertLess(abs(tief - 2150), 60)
        # only hours with real records count as having data
        self.assertEqual([h for h in range(24) if m.hat_daten[h]],
                         [6, 12, 15, 19])

    def test_lauf_schreibt_eine_wette_je_stunde(self):
        self.assertEqual(forecast.lauf(self.con, STATIONEN, self.jetzt + 90), 2)
        self.assertEqual(forecast.lauf(self.con, STATIONEN, self.jetzt + 200), 0)
        zeile = self.con.execute(
            "SELECT ts, quelle, prognose_stunde FROM wetten").fetchone()
        self.assertEqual(tuple(zeile), (self.jetzt, "nuc", 19))
        wetten = forecast.wetten_je_tag(self.con, 0, self.jetzt + 90)
        self.assertEqual([w[1] for w in wetten], [19])
        self.assertEqual(wetten[0][2], ts("2026-09-21T19:00"))

    def test_zu_wenig_historie_gibt_keine_wette(self):
        con = db.verbinden(":memory:")
        fuellen(con, tage=1)
        m, _ = forecast.einschwingen(con, 0, ts("2026-09-01T13:00"))
        self.assertIsNone(m.wette(ts("2026-09-01T13:00")))


class Empfaenger(BaseHTTPRequestHandler):
    """Stands in for the ESP: checks the signature and counts curves."""
    empfangen = []
    kurven = set()

    def log_message(self, *args):
        pass

    def do_POST(self):
        koerper = self.rfile.read(int(self.headers["Content-Length"]))
        soll = hmac.new(KEY, koerper, hashlib.sha256).hexdigest()
        if not hmac.compare_digest(soll, self.headers.get("X-Tank-Monitor-Sig", "")):
            self.send_response(401)
            self.end_headers()
            return
        nachricht = json.loads(koerper)
        type(self).empfangen.append((self.path, nachricht))
        if self.path == "/push/kurve":
            type(self).kurven.add((nachricht["s"], nachricht["ansicht"]))
        antwort = json.dumps(
            {"v": 1, "up": 5, "kurven": len(type(self).kurven)}).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(antwort)))
        self.end_headers()
        self.wfile.write(antwort)


class PushTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = HTTPServer(("127.0.0.1", 0), Empfaenger)
        cls.basis = f"http://127.0.0.1:{cls.server.server_address[1]}"
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        Empfaenger.empfangen.clear()
        Empfaenger.kurven.clear()
        self.con = db.verbinden(":memory:")
        self.jetzt = fuellen(self.con)

    def test_durchgang_schickt_alles_und_kurven_nur_bei_bedarf(self):
        merker = {}
        push.durchgang(self.con, STATIONEN, self.basis, KEY, merker,
                       self.jetzt)
        pfade = [p for p, _ in Empfaenger.empfangen]
        self.assertEqual(pfade[:2], ["/push/display", "/push/status"])
        self.assertEqual(pfade.count("/push/kurve"), 8)
        anzeige = Empfaenger.empfangen[0][1]
        self.assertEqual(anzeige["stationen"][0]["preis"], 2150)
        self.assertEqual(anzeige["abruf"]["status"], "OK 1/2")
        self.assertEqual(Empfaenger.empfangen[1][1]["missing"], True)
        groesste = max(len(json.dumps(n)) for _, n in Empfaenger.empfangen)
        self.assertLess(groesste, 4096)

        Empfaenger.empfangen.clear()
        push.durchgang(self.con, STATIONEN, self.basis, KEY, merker,
                       self.jetzt + 60)
        self.assertEqual(len(Empfaenger.empfangen), 2)   # no curves

        Empfaenger.empfangen.clear()
        Empfaenger.kurven.clear()                        # "ESP rebooted"
        push.durchgang(self.con, STATIONEN, self.basis, KEY, merker,
                       self.jetzt + 120)
        self.assertEqual(len(Empfaenger.empfangen), 10)

    def test_falscher_schluessel_wird_abgelehnt(self):
        with self.assertRaisesRegex(push.PushFehler, "HTTP 401"):
            push.durchgang(self.con, STATIONEN, self.basis,
                           b"wrong-wrong-wrong", {}, self.jetzt)

    def test_status_nachricht(self):
        import os
        import tempfile
        from unittest import mock
        jetzt = 1795876000
        zeilen = [{"name": "backup", "state": "warn", "text": "web down"},
                  {"name": "db", "state": "partial", "text": "replica down"},
                  {"name": "x", "state": "broken", "text": "ä"}]
        with tempfile.TemporaryDirectory() as tmp:
            datei = os.path.join(tmp, "status.json")
            schreiben = lambda d: open(datei, "w", encoding="utf-8").write(json.dumps(d))
            with mock.patch.dict(os.environ, {"TANK_MONITOR_STATUS_FILE": datei}):
                self.assertEqual(push.status_nachricht(jetzt), {"v": 1, "ts": jetzt, "missing": True})
                schreiben({"ts": jetzt - 60, "overall": "partial", "checks": zeilen})
                n = push.status_nachricht(jetzt)
                self.assertEqual(n["overall"], "partial")
                self.assertEqual([p["state"] for p in n["checks"]], ["warn", "partial", "alarm"])
                self.assertEqual(n["checks"][2]["text"], "ae")
                schreiben({"ts": jetzt - 60, "overall": "purple", "checks": []})
                self.assertEqual(push.status_nachricht(jetzt)["overall"], "alarm")
                # stuck check: file too old or without a timestamp
                schreiben({"ts": jetzt - push.STATUS_MAX_ALTER_S - 1, "overall": "ok", "checks": zeilen})
                self.assertEqual(push.status_nachricht(jetzt), {"v": 1, "ts": jetzt, "missing": True})
                schreiben({"overall": "ok", "checks": zeilen})
                self.assertTrue(push.status_nachricht(jetzt)["missing"])
                schreiben(["none", "status.json"])
                self.assertTrue(push.status_nachricht(jetzt)["missing"])
            with mock.patch.dict(os.environ, {"TANK_MONITOR_STATUS_FILE": ""}):
                self.assertTrue(push.status_nachricht(jetzt)["missing"])

    def test_status_updates(self):
        """Update level: pass it on, validate it, none without the field."""
        import os
        import tempfile
        from unittest import mock
        jetzt = 1795876000
        with tempfile.TemporaryDirectory() as tmp:
            datei = os.path.join(tmp, "status.json")
            schreiben = lambda d: open(datei, "w", encoding="utf-8").write(json.dumps(d))
            with mock.patch.dict(os.environ, {"TANK_MONITOR_STATUS_FILE": datei}):
                basis = {"ts": jetzt - 60, "overall": "ok", "checks": []}
                schreiben(basis)
                self.assertNotIn("updates", push.status_nachricht(jetzt))
                schreiben(dict(basis, updates={"level": "red", "text": "2 crit über 24 characters and more"}))
                self.assertEqual(push.status_nachricht(jetzt)["updates"],
                                 {"level": "red", "text": "2 crit ueber 24 characte"})
                schreiben(dict(basis, updates={"level": "purple", "text": "x"}))
                self.assertNotIn("updates", push.status_nachricht(jetzt))
                schreiben(dict(basis, updates="red"))
                self.assertNotIn("updates", push.status_nachricht(jetzt))
                # the update level does not change the overall state
                schreiben(dict(basis, updates={"level": "red", "text": ""}))
                self.assertEqual(push.status_nachricht(jetzt)["overall"], "ok")
                # stuck check: no triangle either
                schreiben(dict(basis, ts=jetzt - push.STATUS_MAX_ALTER_S - 1,
                               updates={"level": "red", "text": ""}))
                self.assertNotIn("updates", push.status_nachricht(jetzt))

    def test_kein_empfaenger(self):
        with self.assertRaises(push.PushFehler):
            push.senden("http://127.0.0.1:9", KEY, "/push/display", {})


class WaechterTest(unittest.TestCase):
    def test_meldungen(self):
        con = db.verbinden(":memory:")
        jetzt = fuellen(con)
        self.assertEqual(watchdog.pruefen(con, jetzt + 600, None),
                         ([], "last successful fetch 10 min ago"))
        probleme, _ = watchdog.pruefen(con, jetzt + 3600, None)
        self.assertIn("60 min ago", probleme[0])
        probleme, _ = watchdog.pruefen(
            con, jetzt + 600, {"erfolg": jetzt - 3600, "text": "HTTP 401"})
        self.assertIn("display unreachable", probleme[0])
        self.assertEqual(
            watchdog.pruefen(con, jetzt + 600, {"erfolg": jetzt})[0], [])



class WebTest(unittest.TestCase):
    def test_startseite(self):
        con = db.verbinden(":memory:")
        fuellen(con)
        seite = web.startseite(con, STATIONEN, 1)
        self.assertIn('<a href="?s=1" class="aktiv">b</a>', seite)
        self.assertIn('2.15<sup>0</sup>', seite)          # a, last at 19:00
        self.assertIn("const S=1,JETZT=", seite)
        self.assertIn('rel="manifest"', seite)

    def test_nuc_kreis_im_kopf(self):
        import os
        import tempfile
        import time
        from unittest import mock
        con = db.verbinden(":memory:")
        fuellen(con)
        with tempfile.TemporaryDirectory() as tmp:
            datei = os.path.join(tmp, "status.json")
            with mock.patch.dict(os.environ, {"TANK_MONITOR_STATUS_FILE": datei}):
                self.assertIn('<span class="marke">Tank Monitor</span><span class="nuc grey"',
                              web.startseite(con, STATIONEN, 0))          # no status file
                for gesamt in ("ok", "partial", "warn", "alarm"):
                    with open(datei, "w", encoding="utf-8") as f:
                        json.dump({"ts": int(time.time()), "overall": gesamt, "checks": []}, f)
                    seite = web.startseite(con, STATIONEN, 0)
                    self.assertIn(f'<span class="nuc {gesamt}" role="img" aria-label="NUC status"></span>', seite)
                    self.assertEqual(seite.count('class="nuc '), 1)       # only the dot, no text
                with open(datei, "w", encoding="utf-8") as f:              # stuck check
                    json.dump({"ts": int(time.time()) - 3600, "overall": "ok", "checks": []}, f)
                self.assertIn('class="nuc grey"', web.startseite(con, STATIONEN, 0))
        for klasse in ("ok", "partial", "warn", "alarm"):
            self.assertIn(f"nav .nuc.{klasse}{{", (web.STATISCH / "page.css").read_text(encoding="utf-8"))

    def test_update_dreieck_im_kopf(self):
        import os
        import tempfile
        import time
        from unittest import mock
        con = db.verbinden(":memory:")
        fuellen(con)
        css = (web.STATISCH / "page.css").read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as tmp:
            datei = os.path.join(tmp, "status.json")
            with mock.patch.dict(os.environ, {"TANK_MONITOR_STATUS_FILE": datei}):
                def seite(updates):
                    d = {"ts": int(time.time()), "overall": "ok", "checks": []}
                    if updates is not None:
                        d["updates"] = updates
                    with open(datei, "w", encoding="utf-8") as f:
                        json.dump(d, f)
                    return web.startseite(con, STATIONEN, 0)
                self.assertNotIn('class="upd', seite(None))
                self.assertNotIn('class="upd', seite({"level": "none", "text": "none"}))
                for stufe in ("yellow", "orange", "red", "unknown"):
                    s = seite({"level": stufe, "text": "2 crit <b>"})
                    self.assertIn(f'<span class="nuc ok" role="img" aria-label="NUC status"></span>'
                                  f'<span class="upd {stufe}" role="img" aria-label="Updates: 2 crit &lt;b&gt;"', s)
                    self.assertIn(f"nav .upd.{stufe}{{", css)

    def test_startseite_ohne_daten(self):
        seite = web.startseite(db.verbinden(":memory:"), STATIONEN, 0)
        self.assertIn('<span class="badge neutral">off</span>', seite)

    def test_feste_pfade(self):
        for pfad in web.MANIFEST["icons"]:
            self.assertIn(pfad["src"], web.FEST)
        self.assertEqual(web.FEST["/icon-192.png"][1][:8], b"\x89PNG\r\n\x1a\n")


if __name__ == "__main__":
    unittest.main()
