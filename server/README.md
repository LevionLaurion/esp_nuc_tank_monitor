# Server

Runs on any always-on Linux box (NUC, Raspberry Pi). Plain Python 3.9+, no packages needed.

| File | Job |
|---|---|
| `collect.py` | fetches the prices every 5 minutes, writes changes to SQLite |
| `forecast.py` | hourly forecast of the next low (Holt-Winters) |
| `push.py` | sends prices, curves and status to the display every minute |
| `web.py` | web page and CSV on `127.0.0.1:8773` |
| `watchdog.py` | fails when fetching or the display stands still |

## Setup

1. Put your stations into `stations.json`. API key and station IDs: [Tankerkönig](https://creativecommons.tankerkoenig.de).
2. Copy `env.example` to `~/.config/tank-monitor/env`, fill it in, `chmod 600`.
3. Install the units. They expect the repo in `~/esp_nuc_tank_monitor`.

```
cp server/units/tank-monitor-* ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now tank-monitor-collect.timer tank-monitor-forecast.timer tank-monitor-watchdog.timer tank-monitor-web tank-monitor-push
loginctl enable-linger
```

Tests: `python3 -m unittest discover -s server/tests -t .`

The web page only listens on the machine itself. For access from your phone, put a reverse proxy in your home network in front.

**There is no login. Never expose it to the internet.**

## Optional: server status

Let a health check of your own write a JSON file and point `TANK_MONITOR_STATUS_FILE` at it. Display and web page show `overall` as a colored dot and `updates` as a triangle next to it. The NUC status view lists up to 10 checks.

```json
{ "ts": 1791561600, "overall": "ok",
  "checks": [ { "name": "backup", "state": "ok",   "text": "12 min ago" },
              { "name": "disk",   "state": "warn", "text": "81 % full" } ],
  "updates": { "level": "yellow", "text": "3 small" } }
```

| `overall`, `state` | Dot | Meaning |
|---|---|---|
| `ok` | green | all fine |
| `partial` | blue | partly down |
| `warn` | orange | one service down |
| `alarm` | red | several services down |
| | grey | no file, or `ts` older than 15 minutes |

`level` is `none`, `yellow`, `orange`, `red` or `unknown` (grey triangle).
