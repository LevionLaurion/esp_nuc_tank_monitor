# ESP NUC Tank Monitor

**A small desk display for the diesel prices of your fuel stations. A home server does the work, the ESP32 only shows it.**

| Price | History |
|:-:|:-:|
| ![Price view](photos/price.jpg) | ![30-day chart](photos/chart.jpg) |

- Price of your station in big digits, colored by how cheap it is compared with the last 14 days
- Charts for 24 hours, 7, 14 and 30 days, overview of all stations, expected low for today and tomorrow
- Radar switches the display on when someone comes near, at night it shows a clock
- Web app for the phone with history and CSV export
- Optional: a status dot for your home server and a triangle for pending updates

Prices come from [Tankerkönig](https://creativecommons.tankerkoenig.de) (Germany, CC BY 4.0).

## How it works

```
Tankerkönig  ->  NUC (collect, forecast, web page)  ->  ESP32 display (WiFi)
```

The NUC fetches the prices every 5 minutes, keeps them in SQLite and pushes the finished values to the display every minute, signed with a shared key. The ESP32 requests nothing and stores nothing.

## Hardware

Seeed XIAO ESP32S3 Plus · 1.8" TFT ST7735S 128x160 · HLK-LD2450 radar · 4 buttons on a resistor ladder · 3D-printed case · any always-on Linux box (NUC, Raspberry Pi)

**[Case and print files](print)**

| Part | Pin |
|---|---|
| TFT SCL / SDA / CS / DC | D8 / D10 / D7 / D5 |
| TFT RST / BLK | 3V3 / D3 |
| Buttons K1 to K4 (ladder) | D4 |
| LD2450 TX / RX | D2 / D1 |
| LD2450 VCC | 5V |

## Build

1. Copy `src/config.example.h` to `src/config.h`, add your WiFi and a push key.
2. Flash with [PlatformIO](https://platformio.org): `pio run -t upload`
3. Set up the [server](server/README.md).

Your button ladder will differ: set `EINMESSEN` to 1 in `src/main.cpp`, read the voltages on the display and put them into `KEYS[]`.

## Buttons

| Button | Action |
|---|---|
| K1 / K2 | previous / next view: price, 24 h, 7, 14 and 30 days, forecast, radar, NUC status |
| K3 | next station |
| K4 | overview of all stations |

After 30 seconds the display returns to the price.

## No home server?

[`standalone`](standalone) is the first version: the ESP32 fetches the prices itself, stores them and serves its own web page. Same parts, display upright.

## License

Code: [GPL-3.0](LICENSE). Case and photos: [CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/).
