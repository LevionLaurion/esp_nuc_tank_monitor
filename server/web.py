"""Web page and CSV endpoints. Listens on loopback only.

CSV paths: /raw.csv[?h=N], /daily.csv, /forecast.csv, /model.csv?s=N. The
page can be installed as a web app (manifest, icons, service worker without
caching).
"""
import html
import json
import os
import struct
import sys
import time
import zlib
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

from . import analysis, config, db, forecast
from .daily import tageswerte

PORT = int(os.environ.get("TANK_MONITOR_WEB_PORT", "8773"))
STATISCH = config.BASIS / "static"

HINTERGRUND = "#111823"
THEMA_BOOT = ("<script>try{var t=localStorage.getItem('tank-monitor.theme');"
              "if(t==='hell'||t==='dunkel')document.documentElement.dataset.theme=t;"
              "}catch(e){}</script>")

# id: own PWA identity, otherwise Chrome (Android) takes the app for another
# one on the same host. PNG icons are required for installing.
MANIFEST = {"id": "tank-monitor", "name": "Tank Monitor", "short_name": "Tank Monitor",
            "start_url": "/", "scope": "/", "display": "standalone",
            "background_color": HINTERGRUND, "theme_color": HINTERGRUND,
            "icons": [{"src": "/icon-192.png", "sizes": "192x192",
                       "type": "image/png", "purpose": "any"},
                      {"src": "/icon-512.png", "sizes": "512x512",
                       "type": "image/png", "purpose": "any"},
                      {"src": "/icon-512.png", "sizes": "512x512",
                       "type": "image/png", "purpose": "maskable"},
                      {"src": "/icon.svg", "sizes": "any",
                       "type": "image/svg+xml", "purpose": "any"}]}

# No caching: the page always comes live from the server. The worker only
# exists to make the page installable.
SW_JS = """self.addEventListener('install', function(){ self.skipWaiting(); });
self.addEventListener('activate', function(e){ e.waitUntil(clients.claim()); });
"""


def _tropfen(gr):
    """Drop: circle at the bottom, tip at the top, flanks tangent to the circle.
    Stays inside the inner 80 % zone, so maskable cuts nothing off."""
    mx, my, r, spitze = gr / 2, gr * 0.58, gr * 0.24, gr * 0.20
    hoehe = my - spitze
    return (mx, my, r, spitze, my - r * r / hoehe,
            r * (1 - (r / hoehe) ** 2) ** 0.5)


def _icon_svg():
    mx, my, r, spitze, ty, tb = _tropfen(64)
    return ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">'
            f'<rect width="64" height="64" rx="12" fill="{HINTERGRUND}"/>'
            f'<path fill="#7fb4e8" d="M{mx} {spitze:.2f}L{mx + tb:.2f} {ty:.2f}'
            f'A{r:.2f} {r:.2f} 0 1 1 {mx - tb:.2f} {ty:.2f}Z"/></svg>')


def _icon_png(gr):
    """The same motif as PNG, without an image library."""
    hg, fg = bytes((17, 24, 35)), bytes((127, 180, 232))
    mx, my, r, spitze, ty, tb = _tropfen(gr)
    zeilen = bytearray()
    for zeile in range(gr):
        y = zeile + 0.5
        zeilen.append(0)
        for spalte in range(gr):
            x = spalte + 0.5 - mx
            im_kreis = x * x + (y - my) ** 2 <= r * r
            im_keil = (spitze <= y <= ty
                       and abs(x) <= tb * (y - spitze) / (ty - spitze))
            zeilen += fg if im_kreis or im_keil else hg

    def chunk(art, daten):
        return (struct.pack(">I", len(daten)) + art + daten
                + struct.pack(">I", zlib.crc32(art + daten)))

    kopf = struct.pack(">IIBBBBB", gr, gr, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", kopf)
            + chunk(b"IDAT", zlib.compress(bytes(zeilen), 9))
            + chunk(b"IEND", b""))


FEST = {
    "/manifest.webmanifest": ("application/manifest+json", json.dumps(MANIFEST)),
    "/sw.js": ("text/javascript; charset=utf-8", SW_JS),
    "/icon.svg": ("image/svg+xml", _icon_svg()),
    "/icon-192.png": ("image/png", _icon_png(192)),
    "/icon-512.png": ("image/png", _icon_png(512)),
}


def iso(ts):
    return datetime.fromtimestamp(ts, config.ORTSZEIT).strftime(
        "%Y-%m-%dT%H:%M:%S")


def uhr(ts):
    return datetime.fromtimestamp(ts, config.ORTSZEIT).strftime("%H:%M")


def euro(preis):
    return f"{preis / 1000:.3f}" if preis else "&ndash;"


def raw_csv(con, stunden=0):
    ab = int(time.time()) - stunden * 3600 if stunden > 0 else 0
    zeilen = ["timestamp;station;price;flags"]
    for ts, station, preis, flags in con.execute(
            "SELECT ts, station, preis, flags FROM preise WHERE ts >= ? "
            "ORDER BY ts, id", (ab,)):
        zeilen.append(f"{iso(ts)};{station};{preis / 1000:.3f};{flags}")
    return "\n".join(zeilen) + "\n"


def daily_csv(con):
    anzahl = {}
    for ts, station in con.execute(
            "SELECT ts, station FROM preise WHERE preis > 0"):
        tag = datetime.fromtimestamp(ts, config.ORTSZEIT).date().isoformat()
        anzahl[tag, station] = anzahl.get((tag, station), 0) + 1
    zeilen = ["date;station;min;max;count"]
    for (tag, station), (lo, hi) in sorted(tageswerte(con).items()):
        zeilen.append(f"{tag};{station};{lo / 1000:.3f};{hi / 1000:.3f};"
                      f"{anzahl[tag, station]}")
    return "\n".join(zeilen) + "\n"


def forecast_csv(con):
    zeilen = ["timestamp;price_now;forecast_low;forecast_hour;"
              "station;source"]
    for ts, jetzt, tief, h, station, quelle in con.execute(
            "SELECT ts, preis_jetzt, prognose_tief, prognose_stunde, station, "
            "quelle FROM wetten ORDER BY ts, id"):
        zeilen.append(f"{iso(ts)};{jetzt / 1000:.3f};{tief / 1000:.3f};{h};"
                      f"{station};{quelle}")
    return "\n".join(zeilen) + "\n"


def model_csv(con, station):
    jetzt = int(time.time())
    m, _ = forecast.einschwingen(con, station, jetzt - jetzt % 3600)
    zeilen = ["hour;season_offset;level;trend;has_data"]
    for h in range(24):
        zeilen.append(f"{h};{m.S[h] / 1000:.4f};{m.L / 1000:.3f};"
                      f"{m.T / 1000:.4f};{int(m.hat_daten[h])}")
    return "\n".join(zeilen) + "\n"


def gross(preis):
    """Price with the last digit raised, as on a price board."""
    if not preis:
        return "&ndash;"
    text = euro(preis)
    return f"{text[:-1]}<sup>{text[-1]}</sup>"


def seitenkopf(titel):
    return ('<!doctype html><html lang="en"><head><meta charset="utf-8">'
            '<meta name="viewport" content="width=device-width, '
            'initial-scale=1, viewport-fit=cover">'
            f'<meta name="theme-color" content="{HINTERGRUND}">'
            '<link rel="manifest" href="/manifest.webmanifest">'
            '<link rel="icon" href="/icon-192.png">'
            '<link rel="apple-touch-icon" href="/icon-192.png">'
            '<meta name="apple-mobile-web-app-title" content="Tank Monitor">'
            f'<title>Tank Monitor &ndash; {html.escape(titel)}</title>{THEMA_BOOT}'
            f'<style>{(STATISCH / "page.css").read_text(encoding="utf-8")}'
            '</style></head><body>')


def nuc_kreis(jetzt):
    """Overall state of the NUC as a colored dot for the header, without text.

    Same source as the display (push.status_nachricht): green ok, blue
    partial, orange one service down, red several, grey without a fresh
    status file. Next to it the update level as a triangle, with its text as
    the tooltip; no triangle for "none" or without the field.
    """
    from . import push
    status = push.status_nachricht(jetzt)
    klasse = "grey" if status.get("missing") else status.get("overall", "alarm")
    kreis = f'<span class="nuc {klasse}" role="img" aria-label="NUC status"></span>'
    upd = status.get("updates") or {}
    if upd.get("level") in ("yellow", "orange", "red", "unknown"):
        text = html.escape(f'Updates: {upd.get("text", "")}', quote=True)
        kreis += f'<span class="upd {upd["level"]}" role="img" aria-label="{text}" title="{text}"></span>'
    return kreis


def startseite(con, stationen, s):
    jetzt = int(time.time())
    stand = analysis.stationen_stand(con, stationen, jetzt)
    abruf = analysis.abruf_stand(con)
    tage = analysis.tage_je_station(con, len(stationen), jetzt)
    S = stand[s]
    heute = datetime.fromtimestamp(jetzt, config.ORTSZEIT).date()
    heute_iso = heute.isoformat()

    offene = [t for t in stand if t["preis"] and t["offen"]]
    guenstig = min((t["preis"] for t in offene), default=0)

    h = [seitenkopf(S["name"]), '<nav><span class="marke">Tank Monitor</span>',
         nuc_kreis(jetzt)]
    for i, t in enumerate(stand):
        an = ' class="aktiv"' if i == s else ""
        h.append(f'<a href="?s={i}"{an}>{html.escape(t["name"])}</a>')
    h.append('<a href="#" id="thema" title="Theme: system / light / dark">'
             '</a></nav><main><h2>Diesel now</h2><div class="stationen">')

    for i, t in enumerate(stand):
        tag = next((x for x in tage[i] if x[0] == heute_iso), None)
        zu = t["preis"] and not t["offen"]
        klassen = ["karte", "station"]
        if zu:
            klassen.append("zu")
            abstand = "closed"
        elif t in offene and t["preis"] == guenstig:
            klassen.append("guenstig")
            abstand = "cheapest"
        elif t in offene:
            abstand = f"+{(t['preis'] - guenstig) / 10:.1f} ct"
        else:
            abstand = "&nbsp;"
        if i == s:
            klassen.append("gewaehlt")
        seit = f"since {uhr(t['seit'])}" if t["seit"] else "&nbsp;"
        spanne = (f"&darr; {euro(tag[1])}<br>&uarr; {euro(tag[2])}"
                  if tag else "nothing yet today")
        h.append(
            f'<a class="{" ".join(klassen)}" href="?s={i}">'
            f'<div class="name">{html.escape(t["name"])}</div>'
            f'<div class="preis">{gross(t["preis"])}</div>'
            f'<span class="dim abstand">{abstand}</span>'
            f'<span class="dim">{seit}</span>'
            f'<span class="dim">{spanne}</span></a>')
    h.append(f'</div><h2>{html.escape(S["name"])}</h2>'
             '<div class="karte"><div class="kennzahlen">')

    wetten = {}
    for tief, stunde, ziel in forecast.wetten_je_tag(con, s, jetzt):
        tag = datetime.fromtimestamp(ziel, config.ORTSZEIT).date()
        wetten["heute" if tag == heute else "morgen"] = (tief, stunde)
    for titel, schluessel in (("Expected low today", "heute"),
                              ("Expected low tomorrow", "morgen")):
        tief, stunde = wetten.get(schluessel, (0, None))
        wann = f"around {stunde:02d}:00" if tief else "no forecast"
        h.append(f'<div><div class="titel">{titel}</div>'
                 f'<div class="preis">{gross(tief)}</div>'
                 f'<div class="dim">{wann}</div></div>')

    a = analysis.ampel([tage[s]], analysis.AMPEL_TAGE_LANG, S["preis"],
                       jetzt)
    h.append(f'<div class="ampel"><span class="titel">Price level '
             f'({a["tage"]} days)</span> ')
    if a["pct"] >= 0:
        lage = a["pct"] / 100
        farbe, name = (("gruen", "green") if lage < a["gelb"] else
                       ("gelb", "yellow") if lage < a["rot"] else ("rot", "red"))
        h.append(
            f'<span class="badge {farbe}">{name} &middot; {a["pct"]} %</span>'
            f'<div class="skala" style="--g:{a["gelb"] * 100:.0f}%;'
            f'--r:{a["rot"] * 100:.0f}%"><i style="left:{a["pct"]}%"></i></div>'
            '<div class="dim">Position in the price range, '
            f'median {euro(a["median"])}</div>')
    else:
        h.append('<span class="badge neutral">off</span>'
                 '<div class="dim">not enough days yet</div>')
    h.append('</div></div></div><h2>History</h2><div class="karte">'
             '<div class="ansichten">')
    for kennung, titel in (("h24", "24 h"), ("t7", "7 days"), ("t30", "30 days"),
                           ("alle", "All"), ("prog", "Forecast")):
        h.append(f'<button data-a="{kennung}">{titel}</button>')
    h.append('</div><div class="kurvenkopf"><div><div class="preis" id="wert">'
             '&ndash;</div><div class="dim" id="wann"></div></div>'
             '<div class="dim" id="spanne"></div></div>'
             '<canvas id="kurve"></canvas></div>'
             '<h2>Service</h2><div class="karte"><table>')

    erfolgreich = con.execute(
        "SELECT count(*) FROM abrufe WHERE ok = 1").fetchone()[0]
    datensaetze = con.execute("SELECT count(*) FROM preise").fetchone()[0]
    letzter = uhr(abruf["letzter_ok"]) if abruf["letzter_ok"] else "&ndash;"
    lauft = "gruen" if not abruf["fehler_in_folge"] and abruf["letzter_ok"] \
        else "rot"
    status = f'<span class="badge {lauft}">{html.escape(abruf["status"])}</span>'
    for name, wert in (("Status", status),
                       ("Last successful fetch", letzter),
                       ("Failed fetches in a row", abruf["fehler_in_folge"]),
                       ("Successful fetches", erfolgreich),
                       ("Records", datensaetze)):
        h.append(f"<tr><td>{name}</td><td>{wert}</td></tr>")
    h.append('</table></div><footer><a href="raw.csv">raw.csv</a>'
             '<a href="daily.csv">daily.csv</a>'
             '<a href="forecast.csv">forecast.csv</a>'
             f'<a href="model.csv?s={s}">model.csv</a>'
             '<br>Price data: tankerkoenig.de (MTS-K), CC BY 4.0</footer></main>'
             f"<script>const S={s},JETZT='{iso(jetzt)}';</script><script>")
    h.append((STATISCH / "page.js").read_text(encoding="utf-8"))
    h.append("</script></body></html>")
    return "".join(h)


class Anfrage(BaseHTTPRequestHandler):
    stationen = []

    def log_message(self, *args):       # keep the journal empty
        pass

    def antworten(self, code, typ, text):
        daten = text if isinstance(text, bytes) else text.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", typ)
        self.send_header("Content-Length", str(len(daten)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(daten)

    def do_GET(self):
        url = urlparse(self.path)
        arg = parse_qs(url.query)

        def zahl(name, standard=0):
            try:
                return int(arg.get(name, [standard])[0])
            except ValueError:
                return standard

        if url.path in FEST:
            return self.antworten(200, *FEST[url.path])
        s = zahl("s")
        if not 0 <= s < len(self.stationen):
            s = 0
        con = db.verbinden()
        try:
            if url.path == "/":
                self.antworten(200, "text/html; charset=utf-8",
                               startseite(con, self.stationen, s))
            elif url.path == "/raw.csv":
                self.antworten(200, "text/csv", raw_csv(con, zahl("h")))
            elif url.path == "/daily.csv":
                self.antworten(200, "text/csv", daily_csv(con))
            elif url.path == "/forecast.csv":
                self.antworten(200, "text/csv", forecast_csv(con))
            elif url.path == "/model.csv":
                self.antworten(200, "text/csv", model_csv(con, s))
            else:
                self.antworten(404, "text/plain", "not found")
        finally:
            con.close()


def main():
    try:
        Anfrage.stationen = config.stationen()
    except config.KonfigFehler as e:
        print(f"Configuration: {e}", file=sys.stderr)
        return 1
    server = ThreadingHTTPServer(("127.0.0.1", PORT), Anfrage)
    print(f"Web: http://127.0.0.1:{PORT}/")
    server.serve_forever()


if __name__ == "__main__":
    sys.exit(main())
