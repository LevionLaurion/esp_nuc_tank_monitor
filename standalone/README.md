# Standalone version

The first version: the ESP32 does everything itself. It fetches the prices from Tankerkönig every 5 minutes, stores them on its own flash and serves a web page. No server needed.

Same parts and wiring as the [NUC version](../README.md), with the display mounted upright (128x160).

| | Standalone | NUC version |
|---|---|---|
| Fetching, history, forecast | on the ESP32 | on the server |
| Web page and CSV | on the ESP32 | on the server |
| Start view | overview of all stations | price in big digits |
| Night clock, server status | no | yes |

## Build

1. Copy `src/config.example.h` to `src/config.h`, add your WiFi, your [Tankerkönig](https://creativecommons.tankerkoenig.de) API key and your stations.
2. Flash from this folder with [PlatformIO](https://platformio.org): `pio run -t upload`

The web page is at `http://<address of the display>/`, the data at `/raw.csv`, `/daily.csv`, `/forecast.csv` and `/model.csv`.

## Buttons

| Button | Action |
|---|---|
| K1 / K2 | previous / next view: 24 h, 7, 14 and 30 days, forecast, radar |
| K3 | next station |
| K4 | overview of all stations, hold for 1 s to fetch now |
