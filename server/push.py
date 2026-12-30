"""Sends display values, curves and the NUC status to the ESP.

The ESP only receives. This service is the only one talking to it: every
60 s `display` and `status`, after every new collect run all curves. If the
ESP reports fewer curves than it should hold (reboot), they follow at once.

    python -m server.push          runs forever (unit tank-monitor-push)
    python -m server.push --once   one round, for checking
"""
import hashlib
import hmac
import json
import os
import sys
import time
import urllib.error
import urllib.request

from . import analysis, config, db, forecast

VERTRAG = 1
TAKT_S = 60
HTTP_TIMEOUT_S = 8
STAND_DATEI = config.DB_PFAD.parent / "push_stand.json"
STATUS_MAX_ALTER_S = 15 * 60     # an older status file counts as missing
ZUSTAENDE = ("ok", "partial", "warn", "alarm")
# update level (triangle next to the dot)
UPDATE_STUFEN = ("none", "yellow", "orange", "red", "unknown")


class PushFehler(Exception):
    pass


UMLAUTE = str.maketrans({"ä": "ae", "ö": "oe", "ü": "ue", "Ä": "Ae",
                           "Ö": "Oe", "Ü": "Ue", "ß": "ss"})


def anzeigbar(text):
    """The display font only knows ASCII."""
    text = str(text).translate(UMLAUTE)
    return text.encode("ascii", "replace").decode("ascii")


def display_nachricht(con, stationen, jetzt):
    stand = analysis.stationen_stand(con, stationen, jetzt)
    for s in stand:
        s["name"] = anzeigbar(s["name"])
    abruf = analysis.abruf_stand(con)
    tage = analysis.tage_je_station(con, len(stationen), jetzt)
    markt = analysis.markt_ampel(tage, stand, jetzt)
    for i, s in enumerate(stand):
        s["wetten"] = [{"tief": tief, "stunde": h, "ziel": ziel}
                       for tief, h, ziel in
                       forecast.wetten_je_tag(con, i, jetzt)]
    return {
        "v": VERTRAG, "ts": jetzt,
        "abruf": {"status": abruf["status"], "letzter": abruf["letzter_ok"],
                  "fehler_in_folge": abruf["fehler_in_folge"]},
        "markt": {"pct": markt["pct"], "gelb": markt["gelb"],
                  "rot": markt["rot"]},
        "stationen": stand,
    }


def kurven_nachrichten(con, stationen, jetzt):
    stand = analysis.stationen_stand(con, stationen, jetzt)
    tage = analysis.tage_je_station(con, len(stationen), jetzt)
    for i in range(len(stationen)):
        for ansicht in analysis.ANSICHTEN:
            k = analysis.kurve(con, i, ansicht, tage[i], stand[i]["preis"],
                               jetzt)
            yield {"v": VERTRAG, "ts": jetzt, **k}


def zustand(wert):
    """ok, partial, warn or alarm - anything else is alarm."""
    return wert if wert in ZUSTAENDE else "alarm"


def status_nachricht(jetzt):
    """Pass on the status file of your own health check, otherwise "missing".

    Also "missing" if the file is older than STATUS_MAX_ALTER_S: a check that
    got stuck must not report "ok" forever. The display then shows a grey dot.
    """
    pfad = os.environ.get("TANK_MONITOR_STATUS_FILE", "")
    try:
        daten = json.loads(open(pfad, encoding="utf-8").read())
        if (isinstance(daten, dict) and "checks" in daten
                and jetzt - int(daten.get("ts", 0)) <= STATUS_MAX_ALTER_S):
            pruefungen = [
                {"name": anzeigbar(p.get("name", "?")),
                 "state": zustand(p.get("state")),
                 "text": anzeigbar(p.get("text", ""))}
                for p in daten["checks"][:10]]
            nachricht = {"v": VERTRAG, "ts": jetzt,
                         "overall": zustand(daten.get("overall")),
                         "checks": pruefungen}
            # optional: without the field the display shows no triangle
            upd = daten.get("updates")
            if isinstance(upd, dict) and upd.get("level") in UPDATE_STUFEN:
                nachricht["updates"] = {"level": upd["level"],
                                        "text": anzeigbar(upd.get("text", ""))[:24]}
            return nachricht
    except (OSError, ValueError, TypeError, AttributeError):
        pass
    return {"v": VERTRAG, "ts": jetzt, "missing": True}


def senden(basis, schluessel, pfad, nachricht):
    """POST with HMAC signature. Returns the answer of the ESP as a dict."""
    koerper = json.dumps(nachricht, separators=(",", ":"),
                         ensure_ascii=False).encode("utf-8")
    signatur = hmac.new(schluessel, koerper, hashlib.sha256).hexdigest()
    anfrage = urllib.request.Request(
        basis.rstrip("/") + pfad, data=koerper, method="POST",
        headers={"Content-Type": "application/json",
                 "X-Tank-Monitor-Sig": signatur})
    try:
        with urllib.request.urlopen(anfrage, timeout=HTTP_TIMEOUT_S) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        raise PushFehler(f"{pfad}: HTTP {e.code}") from None
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        raise PushFehler(f"{pfad}: {getattr(e, 'reason', e)}") from None
    except ValueError:
        raise PushFehler(f"{pfad}: answer is not JSON") from None


def durchgang(con, stationen, basis, schluessel, merker, jetzt=None):
    """One round. `merker` keeps the state between rounds."""
    jetzt = int(time.time()) if jetzt is None else jetzt
    antwort = senden(basis, schluessel, "/push/display",
                     display_nachricht(con, stationen, jetzt))
    senden(basis, schluessel, "/push/status", status_nachricht(jetzt))

    soll = len(stationen) * len(analysis.ANSICHTEN)
    letzter = analysis.abruf_stand(con)["letzter"]
    if antwort.get("kurven", 0) < soll or letzter != merker.get("abruf"):
        for nachricht in kurven_nachrichten(con, stationen, jetzt):
            senden(basis, schluessel, "/push/kurve", nachricht)
        merker["abruf"] = letzter
    return antwort


def stand_schreiben(ok, text, jetzt):
    """For the watchdog: when the ESP last accepted something."""
    alt = {}
    try:
        alt = json.loads(STAND_DATEI.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        pass
    neu = {"versuch": jetzt, "text": text,
           "erfolg": jetzt if ok else alt.get("erfolg", 0)}
    tmp = STAND_DATEI.with_suffix(".tmp")
    tmp.write_text(json.dumps(neu), encoding="utf-8")
    tmp.replace(STAND_DATEI)


def main():
    try:
        stationen = config.stationen()
        basis = os.environ["TANK_MONITOR_ESP_URL"]
        schluessel = os.environ["TANK_MONITOR_PUSH_KEY"].encode("utf-8")
        if len(schluessel) < 16:
            raise KeyError("TANK_MONITOR_PUSH_KEY too short")
    except (config.KonfigFehler, KeyError) as e:
        print(f"Configuration: {e}", file=sys.stderr)
        return 1

    einmal = "--once" in sys.argv
    merker, letzter_text = {}, None
    while True:
        jetzt = int(time.time())
        con = db.verbinden()
        try:
            antwort = durchgang(con, stationen, basis, schluessel, merker)
            ok, text = True, f"ok, ESP up for {antwort.get('up', '?')} s"
        except PushFehler as e:
            ok, text = False, str(e)
        finally:
            con.close()
        stand_schreiben(ok, text, jetzt)
        # only changes go to the journal, not the same line every minute
        kurz = "ok" if ok else text
        if kurz != letzter_text:
            print(f"Push: {text}")
            letzter_text = kurz
        if einmal:
            return 0 if ok else 2
        time.sleep(max(1, TAKT_S - (time.time() - jetzt)))


if __name__ == "__main__":
    sys.exit(main())
