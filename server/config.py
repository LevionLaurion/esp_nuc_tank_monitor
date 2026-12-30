"""Configuration of the NUC service.

Stations are listed in stations.json. The position in the list is the station
index in the database. The Tankerkoenig key comes from the environment
(EnvironmentFile of the unit, mode 600), never from the repo.
"""
import json
import os
from pathlib import Path
from zoneinfo import ZoneInfo

BASIS = Path(__file__).resolve().parent
DB_PFAD = Path(os.environ.get("TANK_MONITOR_DB", BASIS / "data" / "tank-monitor.db"))
ORTSZEIT = ZoneInfo("Europe/Berlin")

ABRUF_URL = "https://creativecommons.tankerkoenig.de/json/prices.php"
HTTP_TIMEOUT_S = 10
HEARTBEAT_S = 6 * 3600      # sign of life without a change
LUECKE_S = 30 * 60          # no fetch attempt for this long -> gap marker


class KonfigFehler(Exception):
    pass


def stationen():
    daten = json.loads((BASIS / "stations.json").read_text(encoding="utf-8"))
    fehlend = [s["name"] for s in daten if not s.get("id")]
    if fehlend:
        raise KonfigFehler(
            "stations.json: station id missing for " + ", ".join(fehlend))
    return daten


def api_key():
    key = os.environ.get("TANKERKOENIG_APIKEY", "").strip()
    if not key:
        raise KonfigFehler("TANKERKOENIG_APIKEY is not set")
    return key
