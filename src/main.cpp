#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <WebServer.h>
#include <mbedtls/md.h>
#include <sys/time.h>
#include <time.h>
#include "config.h"

// Tank monitor: display only. The NUC fetches, computes and pushes the
// finished values by HTTP POST. This device only receives: it requests
// nothing and stores nothing. ST7735S 160x128 landscape, four buttons on a
// resistor ladder, presence by HLK-LD2450 radar.

#define VERTRAG                 1     // version of the push protocol
#define NUC_STALE_MS       180000UL   // no packet for this long: values are old
#define DISPLAY_REFRESH_MS  10000UL   // clock in the status line
#define MAX_STA                 6     // stations the NUC may send


// ------------------------------------------------------------ Hardware pins
#define PIN_SCK    D8      // TFT SCL
#define PIN_MOSI   D10     // TFT SDA
#define PIN_CS     D7
#define PIN_DC     D5
#define PIN_BLK    D3      // backlight, PWM
#define PIN_KEYS   D4      // resistor ladder K1..K4 (ADC)
#define PIN_RADRX  D2      // LD2450 TX -> ESP RX
#define PIN_RADTX  D1      // LD2450 RX <- ESP TX

// Landscape: buttons below the display (from the left K4 K3 K2 K1).
// DISP_ROT 1 or 3: the two landscape positions, 180 degrees apart.
#define SCR_W 160
#define SCR_H 128
#define DISP_ROT 3

// Backlight: LEDC channel 0, 5 kHz, 8 bit (Arduino core 2.x)
#define BLK_CH   0
#define BLK_FREQ 5000
#define BLK_RES  8

Adafruit_ST7735 tft(PIN_CS, PIN_DC, -1);   // RST tied to 3V3

// Draw the full frame in RAM and push it in one go, otherwise every redraw
// flickers. 40 KB, in PSRAM.
static GFXcanvas16 *cv = nullptr;

// ------------------------------------------------------------------- Colors
#define C_BG      0x0000
#define C_TEXT    0xFFFF
#define C_DIM     0x8410   // grey for secondary text
#define C_FRAME   0x2965   // frame and grid
#define C_LINE    0x5D7F   // curve (single line)
#define C_LINE_HI 0xFD20   // high curve (two lines)
#define C_LINE_LO 0x07FF   // low curve
#define C_WARN    0xF800
#define C_LO24    0x07E0   // 24 h low (green)
#define C_HI24    0xF9A6   // 24 h high (red)

// -------------------------------------------------------------- Layout 160x128
#define AMPEL_W   9
#define AMPEL_X   (SCR_W - AMPEL_W)      // level bar on the right, full height
#define CONT_W    (AMPEL_X - 1)          // usable width left of it
#define PRICE_Y   3
#define ARROW_X   122      // center of the arrow right of the price
#define SUB_Y     30
#define TITLE_Y   41
#define CHART_X   4
#define RANGE_HI_Y TITLE_Y // high of the period, right in the title line
#define CHART_Y   52
#define CHART_H   54
#define RANGE_LO_Y (CHART_Y + CHART_H + 2)   // low, right below the chart
#define STATUS_Y  120

// State of the NUC as of the last display packet
struct State {
  char     status[12]     = "INIT";  // fetch status on the NUC
  uint32_t failStreak     = 0;       // failed fetches in a row
  bool     haveDisplay    = false;   // got a valid packet
  uint32_t lastDisplayMs  = 0;
  time_t   lastDisplayTs  = 0;
  uint32_t lastTs         = 0;       // newest accepted ts (replay)
  bool     versionMismatch = false;
  int      otherV         = 0;
} st;

// Per station, index as on the NUC (stations.json)
struct Station {
  char     name[12]     = "";
  float    diesel       = 0.0f;
  bool     havePrice    = false;
  bool     open         = false;
  time_t   priceChanged = 0;    // price valid since
  uint16_t lo24         = 0;    // low of the last 24 h (overview)
  uint16_t hi24         = 0;    // high of the last 24 h
  uint8_t  rang         = 0;    // 0 = cheapest, sets the price color
};
static Station sta[MAX_STA];
static uint8_t nSta     = 0;
static uint8_t curSta   = 0;        // station shown
static bool    overview = false;    // K4: overview of all stations
static uint8_t selSta   = 0;        // K3 marker in the overview
static uint32_t selSince = 0;       // marker rests since (dwell)
static inline Station &cur() { return sta[curSta]; }

// Forecasts per station: at most today and tomorrow
struct Fc {
  struct { uint16_t p; int8_t h; uint32_t ts; } pred[2] = {{0, -1, 0}, {0, -1, 0}};
};
static Fc fcs[MAX_STA];

// Level: position of the price in the window, yellow and red point. The NUC
// computes it; it comes with the curve because the window follows the view
// (7/14/30 days, otherwise 90).
struct Ampel {
  int8_t   pct  = -1;             // position of the price in the window, 0..100
  float    medT = 0.45f;          // median as a share of the range (yellow)
  float    redT = 0.75f;          // full red from here
  uint16_t med  = 0;              // median in tenths of a cent, 0 = unknown
};
static Ampel amp;                 // of the station shown (curSta)
static Ampel ampMkt;              // overview: one bar, shared scale

#define KURVE_N 110          // columns per curve as sent by the NUC (protocol)
#define CHART_W (CONT_W - 2 * CHART_X)   // drawing width (142), the curve is stretched
#define VIEW_COUNT 8
#define KURVEN_JE_STA 4      // 24h, 7d, 14d, 30d
#define PREIS_ZURUECK_MS 30000UL   // without a key press back to the price view
#define NACHT_AB  22               // 22:00 to 05:59 the price view shows only the clock
#define NACHT_BIS 6
#define UHR_TEST  0                // 1 = night clock right away, for testing

// V_PREIS: default view for a glance, only the price of the selected station
// in 7 segments, color = position in the 14-day window. K2 leads on to 24h,
// K1 back to NUC.
enum ViewId { V_24H = 0, V_7D = 1, V_14D = 2, V_30D = 3, V_WETTE = 4,
              V_RADAR = 5, V_NUC = 6, V_PREIS = 7 };

// One curve, prepared by the NUC for the drawing width
struct View {
  bool     valid    = false;
  uint8_t  n        = 0;          // columns used
  uint16_t lo[KURVE_N];           // low per column (0 = no data)
  uint16_t hi[KURVE_N];           // high per column
  uint16_t minY     = 0;
  uint16_t maxY     = 0;
  uint16_t rawMin   = 0;          // without margin, for the labels
  uint16_t rawMax   = 0;
  bool     twoLines = false;
  uint8_t  ticks    = 4;          // divisions on the bottom frame
  char     label[16] = "";
  int8_t   pct      = -1;         // position of the price in the range (arrow)
  Ampel    amp;
};
static View  views[MAX_STA][KURVEN_JE_STA];
static View  leer;                // as long as a view has no data
static View *vw     = &leer;      // curve shown
static uint8_t viewId = V_PREIS;
static int8_t  pctNow = -1;       // percentile 0..100, -1 = not enough data

// NUC status page: the status file of your own health check, passed on by
// the NUC. Four states: ok green, partial blue, warn orange, alarm red.
// Grey is no state from the NUC: no packet, or no status file.
enum { Z_OK = 0, Z_TEIL = 1, Z_WARN = 2, Z_ALARM = 3 };
static const uint16_t ZCOL[4] = { 0x07E0, 0x351F, 0xFD20, 0xF800 };  // green, blue, orange, red
struct NucRow { char name[10]; uint8_t z; char text[20]; };
// Next to it the update level as a triangle: yellow small, orange important,
// red critical updates, grey unknown. The rules live on the NUC.
enum { U_FELD_FEHLT = -2, U_UNBEKANNT = -1, U_KEINE = 0, U_GELB = 1, U_ORANGE = 2, U_ROT = 3 };
static const uint16_t UCOL[4] = { 0, 0xFFE0, 0xFD20, 0xF800 };  // -, yellow, orange, red
static struct {
  int8_t  gesamt = -2;            // -2 nothing yet, -1 no status file, 0..3 (Z_OK..Z_ALARM)
  uint8_t n      = 0;
  NucRow  rows[10];
  int8_t  upd    = U_FELD_FEHLT;  // without the field "updates": no triangle
  char    updText[16] = "";
} nuc;

static void buttonsBegin();
static void buttonsUpdate();
static void setOutputs(bool on);
static void radarBegin();
static void radarUpdate();
static void applyOutputs();
static void netOnline();
static void draw();
static void drawAmpel();
static void drawRadarView();
static void drawNucView();
static void drawAmpelOverview();
static uint16_t compareColor(uint8_t s);
static bool outputsOn = true;

static bool     masterOn  = true;   // main switch (always on for now)

// Radar (HLK-LD2450 on D1/D2): presence switches the display
#define RADAR_MAX_CM        600    // range of the LD2450
#define RADAR_PRESENCE_CM   250    // presence (display on) within about 2.5 m
#define PRESENCE_HOLD_MS  20000UL  // hold time after the last contact
#define DIST_STALE_MS      2000UL  // distance is stale without a fresh target
#define RADAR_TARGETS       3      // the LD2450 tracks up to three targets

struct RadarTarget {
  int16_t x;      // mm, positive = right of the sensor axis
  int16_t y;      // mm, distance along the axis
  int16_t speed;  // cm/s, negative = approaching
  bool    valid;
};
static RadarTarget radarTgt[RADAR_TARGETS];
static uint8_t  radarCount   = 0;    // targets tracked right now
static bool     radarPresent = false;
static int      radarDistCm  = -1;   // nearest target
static uint32_t radarSeen    = 0;
static uint32_t radarDbgBytes = 0;   // bytes last seen in the RX buffer
static uint32_t radarFramesOk = 0;   // valid frames since boot

// Display brightness (PWM on BLK), fixed in config.h
static const uint8_t dispBright = DISP_BRIGHT;

// Calibration aid for the resistor ladder: last key press with its voltage
static char     lastKeyName[12] = "-";
static int      lastKeyMv       = 0;
static int      liveKeyMv       = 0;   // live reading on the ladder pin

// Calibration mode for the resistor ladder: shows the voltage on the key pin
// and the last key detected, redraws every 400 ms. Set to 1 after building
// the ladder, then put your values into KEYS[].
#define EINMESSEN 0

// A key press forces an immediate redraw (otherwise up to 10 s delay)
static bool     redrawNow = false;
static uint32_t lastKeyAt = 0;      // last key press (return to the price view)

// No more packets from the NUC: the values shown are old.
static bool nucStale() {
  return !st.haveDisplay || millis() - st.lastDisplayMs > NUC_STALE_MS;
}

// Select the curve of the station and view. Forecast, radar and NUC status
// have no curve of their own and use the level of the 24 h view (90-day
// window). The price view uses the level of the 14-day curve.
static void selectView() {
  uint8_t k = viewId <= V_30D ? viewId : (viewId == V_PREIS ? (uint8_t)V_14D : (uint8_t)V_24H);
  View &v = views[curSta][k];
  vw     = (viewId <= V_30D && v.valid) ? &v : &leer;
  amp    = v.valid ? v.amp : Ampel();
  pctNow = v.valid ? v.pct : -1;
}


// Wait without blocking the buttons. With several networks and 12 s timeout
// each, the start can take over a minute.
static void warten(uint32_t ms) {
  static uint32_t lastDraw = 0;
  uint32_t bis = millis() + ms;
  while ((int32_t)(millis() - bis) < 0) {
    buttonsUpdate();
    if (redrawNow || millis() - lastDraw > 1000) {
      redrawNow = false;
      lastDraw = millis();
      draw();
    }
    delay(20);
  }
}

static bool tryNetwork(const char *ssid, const char *pass, uint32_t timeoutMs) {
  Serial.printf("WiFi: trying '%s'\n", ssid);
  WiFi.begin(ssid, pass);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    warten(250);
  }
  return WiFi.status() == WL_CONNECTED;
}

static bool connectWifi(uint32_t timeoutMs = 12000) {
  if (WiFi.status() == WL_CONNECTED) return true;

  WiFi.mode(WIFI_STA);
  WiFi.setHostname("tank-monitor");
  WiFi.setAutoReconnect(true);

  // Try the networks in order. More can be added in config.h.
  struct WifiNet { const char *ssid; const char *pass; };
  static const WifiNet nets[] = {
    { WIFI_SSID,  WIFI_PASSWORD  },
#ifdef WIFI2_SSID
    { WIFI2_SSID, WIFI2_PASSWORD },
#endif
#ifdef WIFI3_SSID
    { WIFI3_SSID, WIFI3_PASSWORD },
#endif
#ifdef WIFI4_SSID
    { WIFI4_SSID, WIFI4_PASSWORD },
#endif
  };

  for (const WifiNet &n : nets) {
    if (tryNetwork(n.ssid, n.pass, timeoutMs)) {
      Serial.printf("WiFi: %s  %s  RSSI %d dBm  MAC %s\n",
                    WiFi.SSID().c_str(),
                    WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                    WiFi.macAddress().c_str());
      return true;
    }
    WiFi.disconnect();
    delay(200);
  }

  Serial.printf("WiFi: no network reachable (status %d)\n", WiFi.status());
  return false;
}

// ------------------------------------------------------------- Drawing

// Small text helpers. Adafruit GFX puts the cursor top left, the default
// font is 6x8 px per size step.
static void putL(int x, int y, uint16_t col, uint8_t size, const char *t) {
  cv->setTextSize(size);
  cv->setTextColor(col);
  cv->setCursor(x, y);
  cv->print(t);
}

static void putR(int xr, int y, uint16_t col, uint8_t size, const char *t) {
  putL(xr - (int)strlen(t) * 6 * size, y, col, size, t);
}

// Level color: 0.0 = green, amp.medT (median) = yellow, full red from
// amp.redT, continuous in between. Red starts well before 1.0 on purpose,
// otherwise "expensive" would only look orange.
static uint16_t ampelColorA(const Ampel &a, float t, uint8_t div) {
  if (t < 0.0f) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  float r, g;
  if (t < a.medT) {
    r = 255.0f * (t / a.medT); g = 255.0f;
  } else if (t < a.redT) {
    r = 255.0f;
    g = 255.0f * (1.0f - (t - a.medT) / (a.redT - a.medT));
  } else {
    r = 255.0f; g = 0.0f;
  }
  uint8_t R = (uint8_t)(r / div), G = (uint8_t)(g / div);
  return (uint16_t)(((R & 0xF8) << 8) | ((G & 0xFC) << 3));
}
static inline uint16_t ampelColor(float t, uint8_t div) {
  return ampelColorA(amp, t, div);   // station shown
}

// Level bar on the right edge, filled from the bottom up to the position of
// the price in the window of the view. The rest stays visible as a dark
// gradient, so the scale can be read at a low level too.
static void drawAmpel() {
  const int x = AMPEL_X, w = AMPEL_W, h = SCR_H;

  // Setup aid: until a valid radar frame arrived, the bar shows the RX
  // data stream instead of the price position.
  if (radarFramesOk == 0) {
    int n = (int)(radarDbgBytes > 30 ? 30 : radarDbgBytes);
    int fill = n * h / 30;
    cv->fillRect(x, 0, w, h, 0x10A2);
    if (fill > 0) cv->fillRect(x, h - fill, w, fill, 0x04FF);
    return;
  }

  bool stale = nucStale();
  // Only complain after two failed fetches in a row, a single timeout
  // heals itself with the next fetch.
  bool err = (st.failStreak >= 2) || stale || !cur().havePrice;

  for (int y = 0; y < h; y++) {
    float lvl = (float)(h - 1 - y) / (float)(h - 1);
    bool on = (amp.pct >= 0) && (lvl <= (float)amp.pct / 100.0f);
    cv->drawFastHLine(x, y, w, ampelColor(lvl, on ? 1 : 7));
  }

  if (amp.pct >= 0) {                        // median mark (yellow), fill level (white)
    int ym = (h - 1) - (int)lroundf((h - 1) * amp.medT);
    cv->drawFastHLine(x, ym, w, 0xFFE0);
    int y = (h - 1) - (int)((h - 1) * amp.pct / 100);
    cv->drawFastHLine(x, y, w, C_TEXT);
  }

  if (err && (millis() / 500) % 2) {         // error: the foot blinks red
    cv->fillRect(x, h - 8, w, 8, C_WARN);
  }
}

// The arrow shows where the price lies in the range shown:
// down = low (cheap), right = middle, up = high.
static void drawTrendArrow(int cx, int cy, int8_t pct) {
  if (pct < 0) { putL(cx - 6, cy - 4, C_DIM, 1, "--"); return; }

  uint16_t col = ampelColor((float)pct / 100.0f, 1);

  // 0 % -> down, 50 % -> level, 100 % -> up
  float a  = ((float)pct - 50.0f) * 1.8f * 0.01745329f;
  float dx = cosf(a), dy = -sinf(a);

  const float len = 20.0f;
  int x1 = cx - (int)lroundf(dx * len * 0.5f);
  int y1 = cy - (int)lroundf(dy * len * 0.5f);
  int x2 = cx + (int)lroundf(dx * len * 0.5f);
  int y2 = cy + (int)lroundf(dy * len * 0.5f);

  // shaft drawn three times -> 3 px wide, offset across the direction
  int ox = (int)lroundf(-dy), oy = (int)lroundf(dx);
  for (int k = -1; k <= 1; k++)
    cv->drawLine(x1 + k * ox, y1 + k * oy, x2 + k * ox, y2 + k * oy, col);

  // tip
  const float barb = 9.0f, spread = 0.55f;
  for (int s2 = -1; s2 <= 1; s2 += 2) {
    float b = a + (float)s2 * spread + 3.14159265f;
    int bx = x2 + (int)lroundf(cosf(b) * barb);
    int by = y2 - (int)lroundf(sinf(b) * barb);
    for (int k = -1; k <= 1; k++)
      cv->drawLine(x2 + k * ox, y2 + k * oy, bx + k * ox, by + k * oy, col);
  }
}

static int chartY(uint16_t p, int y0, int h) {
  if (vw->maxY <= vw->minY) return y0 + h / 2;
  int32_t span = (int32_t)vw->maxY - vw->minY;
  int32_t off  = ((int32_t)p - vw->minY) * (h - 1) / span;
  return y0 + h - 1 - (int)off;
}

static void drawChart(int x0, int y0, int w, int h) {
  cv->drawRect(x0 - 1, y0 - 1, w + 2, h + 2, C_FRAME);

  if (vw->n < 2) {
    putL(x0 + 6, y0 + h / 2 - 4, C_DIM, 1, "no data yet");
    return;
  }

  // divisions on the bottom frame (hours / days / weeks)
  if (vw->ticks > 1) {
    for (uint8_t t = 1; t < vw->ticks; t++) {
      int x = x0 + (int)t * (w - 1) / vw->ticks;
      cv->drawFastVLine(x, y0 + h - 3, 3, C_FRAME);
    }
  }

  // median line of the level window, dotted, only if it lies in the chart
  if (amp.med > vw->minY && amp.med < vw->maxY) {
    int ym = chartY(amp.med, y0, h);
    for (int x = x0; x < x0 + w; x += 4) cv->drawPixel(x, ym, 0xFFE0);
  }

  int prevXi = -1, prevHi = 0, prevLo = 0;
  for (uint8_t i = 0; i < vw->n; i++) {
    if (vw->hi[i] == 0) continue;
    int x  = x0 + (int)i * (w - 1) / (vw->n - 1);
    int yh = chartY(vw->hi[i], y0, h);
    int yl = chartY(vw->lo[i], y0, h);

    if (prevXi >= 0) {
      cv->drawLine(prevXi, prevHi, x, yh, vw->twoLines ? C_LINE_HI : C_LINE);
      if (vw->twoLines) cv->drawLine(prevXi, prevLo, x, yl, C_LINE_LO);
    }
    prevXi = x; prevHi = yh; prevLo = yl;
  }
}

// Top view of the radar field: sensor at the bottom center, sector +-60
// degrees, range up to RADAR_MAX_CM. Up to three targets as dots, color by
// direction of movement.
static void drawRadarView() {
  const int x0 = CHART_X, y0 = TITLE_Y + 12;
  const int w  = CONT_W - 2 * CHART_X, h = STATUS_Y - 10 - y0;
  const int cx = x0 + w / 2, cy = y0 + h - 1;
  const float rng = (float)RADAR_MAX_CM * 10.0f;   // mm

  cv->drawRect(x0 - 1, y0 - 1, w + 2, h + 2, C_FRAME);

  // range rings at 1/3 and 2/3 of the range
  for (int k = 1; k <= 3; k++)
    cv->drawCircle(cx, cy, h * k / 3, C_FRAME);
  // sector limits +-60 degrees
  for (int sgn = -1; sgn <= 1; sgn += 2)
    cv->drawLine(cx, cy, cx + sgn * (int)(h * 0.866f), cy - h / 2, C_FRAME);

  if (radarCount == 0) {
    putL(x0 + 6, y0 + h / 2 - 4, C_DIM, 1,
         radarFramesOk == 0 ? "no radar signal" : "no target");
    return;
  }

  for (int i = 0; i < RADAR_TARGETS; i++) {
    if (!radarTgt[i].valid) continue;
    float mx = (float)radarTgt[i].x, my = (float)radarTgt[i].y;
    int px = cx + (int)(mx / rng * (float)h);
    int py = cy - (int)(my / rng * (float)h);
    if (px < x0) px = x0;
    if (px > x0 + w - 1) px = x0 + w - 1;
    if (py < y0) py = y0;

    // approaching = red, moving away = green, standing = yellow
    uint16_t col = 0xFFE0;
    if (radarTgt[i].speed < -3) col = 0xF800;
    else if (radarTgt[i].speed > 3) col = 0x07E0;

    cv->fillCircle(px, py, 3, col);
    // direction of movement as a short radial line
    if (radarTgt[i].speed < -3 || radarTgt[i].speed > 3) {
      int d = radarTgt[i].speed < 0 ? 6 : -6;
      cv->drawLine(px, py, px, py + d, col);
    }

    char t[16];
    int dist = (int)(sqrtf(mx * mx + my * my) / 10.0f);
    snprintf(t, sizeof(t), "%d", dist);
    putL(px + 6, py - 3, C_DIM, 1, t);
  }
}

static bool sameLocalDay(time_t a, time_t b) {
  struct tm ta, tb;
  localtime_r(&a, &ta);
  localtime_r(&b, &tb);
  return ta.tm_yday == tb.tm_yday && ta.tm_year == tb.tm_year;
}

// Overview of all stations (K4): fixed order, equal height per station.
// Price color = comparison of the current prices (cheapest green, then
// yellow, most expensive red; equal prices share the rank). On the right low
// and high of the last 24 h. Active station slightly grey, the K3 marker as
// a yellow caret on the left with a progress bar up to 3 s.
static void drawOverview(time_t now) {
  char t[24];
  if (nSta == 0) return;            // no packet yet: only the status line
  int segH = SCR_H / nSta;

  for (uint8_t i = 0; i < nSta; i++) {
    const Station &S = sta[i];
    int y0 = i * segH;
    bool active = (i == curSta);
    bool marked = (i == selSta) && (selSta != curSta);

    if (active) {                                   // slightly grey, no frame
      int rh = segH - 2;
      if (y0 + rh > STATUS_Y - 2) rh = STATUS_Y - 2 - y0;
      cv->fillRect(0, y0 + 1, CONT_W, rh, 0x2104);
    }
    if (marked) {                                   // K3 marker + dwell bar
      cv->fillTriangle(1, y0 + 4, 1, y0 + 14, 6, y0 + 9, 0xFFE0);
      uint32_t held = millis() - selSince;
      int pw = (int)((uint32_t)held * (CONT_W - 2) / 3000UL);
      if (pw > CONT_W - 2) pw = CONT_W - 2;
      int yb = y0 + segH - 4;                       // not into the status line
      if (yb > STATUS_Y - 3) yb = STATUS_Y - 3;
      cv->drawFastHLine(1, yb, pw, 0xFFE0);
    }

    int nx = marked ? 9 : 3;
    putL(nx, y0 + 4, active ? C_TEXT : C_DIM, 1, S.name);
    // "closed" after the name, the 24 h low is already at the top right
    if (!S.open && S.havePrice)
      putL(nx + (int)strlen(S.name) * 6 + 4, y0 + 4, C_WARN, 1, "closed");

    // price, color = comparison of the current prices
    if (S.havePrice) snprintf(t, sizeof(t), "%.3f", S.diesel);
    else             snprintf(t, sizeof(t), "-.---");
    uint16_t cc = compareColor(i);
    putL(3, y0 + 16, S.havePrice && cc ? cc : C_DIM, 2, t);

    // right column: low/high of the last 24 h, below the forecast low
    if (S.lo24) { snprintf(t, sizeof(t), "L %.3f", S.lo24 / 1000.0f);
                  putR(CONT_W - 3, y0 + 4,  C_LO24, 1, t); }
    if (S.hi24) { snprintf(t, sizeof(t), "H %.3f", S.hi24 / 1000.0f);
                  putR(CONT_W - 3, y0 + 14, C_HI24, 1, t); }

    // forecast low: today if available, otherwise the next forecast
    const Fc &f = fcs[i];
    uint16_t pl = 0;
    for (int k = 0; k < 2; k++)
      if (f.pred[k].p && f.pred[k].h >= 0 && sameLocalDay((time_t)f.pred[k].ts, now)) {
        pl = f.pred[k].p; break;
      }
    if (!pl)
      for (int k = 0; k < 2; k++)
        if (f.pred[k].p && f.pred[k].h >= 0) { pl = f.pred[k].p; break; }
    if (pl) { snprintf(t, sizeof(t), "F %.3f", pl / 1000.0f);
              putR(CONT_W - 3, y0 + 24, C_LINE_LO, 1, t); }
  }
}

// Comparison color of the current prices: cheapest rank green, next yellow,
// most expensive red. The NUC computes the rank.
static uint16_t compareColor(uint8_t s) {
  if (!sta[s].havePrice) return 0;
  static const uint16_t COL[3] = { 0x07E0, 0xFFE0, 0xF800 };  // green/yellow/red
  return COL[sta[s].rang > 2 ? 2 : sta[s].rang];
}

// Update level only with a fresh status from the NUC
static bool updFrisch() { return !nucStale() && nuc.gesamt >= 0 && nuc.upd != U_FELD_FEHLT; }
// Triangle in the price view: only if there is something to show
static bool updZeigen() { return updFrisch() && nuc.upd != U_KEINE; }
static uint16_t updFarbe() { return nuc.upd >= U_GELB ? UCOL[nuc.upd > U_ROT ? U_ROT : nuc.upd] : C_DIM; }
// Triangle pointing up, center (cx, cy), half width r
static void updDreieck(int cx, int cy, int r, uint16_t col) {
  cv->fillTriangle(cx, cy - r, cx - r, cy + r, cx + r, cy + r, col);
}

// NUC status page over the full height: on top the overall state as a
// colored bar, below up to ten checks. The text is cut to the width, so a
// check has to be brief. An update level takes the last row (triangle
// instead of square).
static void drawNucView() {
  static const char *ZTXT[4] = { "NUC ok", "NUC partly down", "NUC one service down", "NUC ALARM" };
  const bool updZeile = updFrisch();
  const int  yMax = updZeile ? STATUS_Y - 24 : STATUS_Y - 10;

  const char *kopf = "NUC";
  uint16_t col = C_FRAME;
  if (nucStale())           { kopf = "NUC gone";       col = C_WARN; }
  else if (nuc.gesamt == -1)  kopf = "no status file";
  else if (nuc.gesamt >= 0) { kopf = ZTXT[nuc.gesamt]; col = ZCOL[nuc.gesamt]; }

  cv->fillRect(0, 0, CONT_W, 14, col);
  putL(3, 3, col == C_FRAME ? C_TEXT : C_BG, 1, kopf);

  for (uint8_t i = 0; i < nuc.n; i++) {
    const NucRow &r = nuc.rows[i];
    int y = 18 + i * 13;
    if (y > yMax) break;                         // landscape fits 8 rows, with updates 7 + 1
    cv->fillRect(2, y + 1, 5, 5, ZCOL[r.z > Z_ALARM ? Z_ALARM : r.z]);
    putL(10, y, C_TEXT, 1, r.name);
    int x = 10 + ((int)strlen(r.name) + 1) * 6;
    char t[20];
    int platz = (CONT_W - x) / 6;
    if (platz > (int)sizeof(t) - 1) platz = sizeof(t) - 1;
    if (platz > 0) {
      snprintf(t, (size_t)platz + 1, "%s", r.text);
      putL(x, y, C_DIM, 1, t);
    }
  }

  if (updZeile) {                              // last row: "Updates  2 crit +11"
    const int y = 18 + 7 * 13;
    if (nuc.upd == U_KEINE) cv->fillRect(2, y + 1, 5, 5, ZCOL[Z_OK]);
    else                    updDreieck(4, y + 3, 3, updFarbe());
    putL(10, y, C_TEXT, 1, "Updates");
    putL(10 + 8 * 6, y, C_DIM, 1, nuc.upd == U_KEINE ? "none" : nuc.updText);  // 15 chars
  }
}


// Level bar of the overview: one bar over the full height. The stations
// follow the same market, so it shows the position of the cheapest open
// price; the comparison between stations is in the price and its color.
static void drawAmpelOverview() {
  const int x = AMPEL_X, w = AMPEL_W, h = SCR_H;
  const Ampel &a = ampMkt;

  for (int y = 0; y < h; y++) {
    float lvl = (float)(h - 1 - y) / (float)(h - 1);
    bool on = (a.pct >= 0) && (lvl <= (float)a.pct / 100.0f);
    cv->drawFastHLine(x, y, w, ampelColorA(a, lvl, on ? 1 : 7));
  }
  if (a.pct >= 0) {
    int ym = (h - 1) - (int)lroundf((h - 1) * a.medT);
    cv->drawFastHLine(x, ym, w, 0xFFE0);                 // median
    int yf = (h - 1) - (int)((h - 1) * a.pct / 100);
    cv->drawFastHLine(x, yf, w, C_TEXT);                 // fill level
  }
}

// ------------------------------------------------------- Price view
// Like a fuel station sign: three 7-segment digits, price rounded up to whole
// cents (1.689 -> 1.69). Color = position in the 14-day window in 12 steps
// (green cheap, yellow median, red expensive), the unlit segments are a very
// dark version of the same color.

// Segment horizontal/vertical as a hexagon, half thickness s (thickness 2s+1)
static void segH(int x0, int x1, int y, int s, uint16_t c) {
  cv->fillRect(x0 + s, y - s, x1 - x0 - 2 * s + 1, 2 * s + 1, c);
  cv->fillTriangle(x0, y, x0 + s, y - s, x0 + s, y + s, c);
  cv->fillTriangle(x1, y, x1 - s, y - s, x1 - s, y + s, c);
}
static void segV(int x, int y0, int y1, int s, uint16_t c) {
  cv->fillRect(x - s, y0 + s, 2 * s + 1, y1 - y0 - 2 * s + 1, c);
  cv->fillTriangle(x, y0, x - s, y0 + s, x + s, y0 + s, c);
  cv->fillTriangle(x, y1, x - s, y1 - s, x + s, y1 - s, c);
}
// Digit ch ('0'..'9', '-') in the box x, y, w, h
static void seg7(int x, int y, int w, int h, int s, char ch, uint16_t on, uint16_t off) {
  static const uint8_t MASK[10] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };
  uint8_t m = (ch >= '0' && ch <= '9') ? MASK[ch - '0'] : (ch == '-' ? 0x40 : 0);
  const int g = 1, xl = x + s, xr = x + w - 1 - s, ym = y + h / 2;
  const int yo = y + s, yu = y + h - 1 - s;
  segH(xl + g, xr - g, yo, s, (m & 0x01) ? on : off);   // a top
  segV(xr, yo + g, ym - g, s, (m & 0x02) ? on : off);   // b top right
  segV(xr, ym + g, yu - g, s, (m & 0x04) ? on : off);   // c bottom right
  segH(xl + g, xr - g, yu, s, (m & 0x08) ? on : off);   // d bottom
  segV(xl, ym + g, yu - g, s, (m & 0x10) ? on : off);   // e bottom left
  segV(xl, yo + g, ym - g, s, (m & 0x20) ? on : off);   // f top left
  segH(xl + g, xr - g, ym, s, (m & 0x40) ? on : off);   // g middle
}

// 12 color steps for the price view: below the median 6 steps from green to
// just before yellow, from the median 6 steps from yellow to red. Red only at
// the very top. Hue 120 (green) to 0 degrees (red) in equal steps.
#define PREIS_STUFEN 12
static uint8_t preisStufe(float t) {
  float m = amp.medT;
  if (m <= 0.01f) m = 0.01f;
  if (m >= 0.99f) m = 0.99f;
  int k;
  if (t < m) k = (int)(t / m * 6.0f);
  else       k = 6 + (int)((t - m) / (1.0f - m) * 6.0f);
  if (k < 0) k = 0;
  if (k > PREIS_STUFEN - 1) k = PREIS_STUFEN - 1;
  return (uint8_t)k;
}
static uint16_t preisFarbe(uint8_t k, uint8_t div) {
  float h = 120.0f * (1.0f - (float)k / (PREIS_STUFEN - 1));   // hue in degrees
  float r = h >= 60.0f ? 255.0f * (120.0f - h) / 60.0f : 255.0f;
  float g = h >= 60.0f ? 255.0f : 255.0f * h / 60.0f;
  uint8_t R = (uint8_t)(r / div), G = (uint8_t)(g / div);
  return (uint16_t)(((R & 0xF8) << 8) | ((G & 0xFC) << 3));
}

static void drawPreis(bool stale) {
  const Station &S = cur();
  bool zu  = S.havePrice && !S.open;
  bool err = (st.failStreak >= 2) || stale || !S.havePrice;

  // color: position in the window; old, missing or closed price grey
  uint16_t an = C_TEXT, aus = 0x1082;
  if (!S.havePrice || stale || zu) {
    an = C_DIM;
  } else if (amp.pct >= 0) {
    uint8_t k = preisStufe((float)amp.pct / 100.0f);
    an  = preisFarbe(k, 1);
    aus = preisFarbe(k, 16);
  }

  // head: fuel as a sign on the left (closed: red "closed"), station on the right
  int16_t bx, by;
  uint16_t bw, bh;
  cv->setFont(&FreeSansBold9pt7b);
  cv->setTextSize(1);
  const char *tag = zu ? "closed" : "Diesel";
  cv->getTextBounds(tag, 0, 0, &bx, &by, &bw, &bh);
  cv->fillRect(6, 4, bw + 12, 20, zu ? C_WARN : 0x2945);
  cv->setTextColor(0xDEFB);
  cv->setCursor(12 - bx, 19);
  cv->print(tag);
  // NUC status as a colored dot right after the sign, without text. Grey: no
  // packet from the NUC, no status yet or no status file. Details are on the
  // NUC status page.
  const int kx = 6 + (int)bw + 12 + 11;
  cv->fillCircle(kx, 14, 6,
                 (stale || nuc.gesamt < 0) ? C_DIM : ZCOL[nuc.gesamt > Z_ALARM ? Z_ALARM : nuc.gesamt]);
  cv->getTextBounds(S.name, 0, 0, &bx, &by, &bw, &bh);
  int xn = 154 - (int)bw - bx;
  // Update level as a triangle right of the dot. If there is no room up to
  // the station name or the error dot (long name), it is left out here.
  const int tx = kx + 15;
  if (updZeigen() && (err ? xn - 12 : xn) - 2 > tx + 6) updDreieck(tx, 14, 6, updFarbe());
  cv->setTextColor(C_DIM);
  cv->setCursor(xn, 19);
  cv->print(S.name);
  if (err) cv->fillCircle(xn - 9, 13, 3, C_WARN);     // fetch failing or price old
  cv->setFont(nullptr);                                // 6x8 font for the other views

  // price in whole cents, rounded up
  char d[3] = { '-', '-', '-' };
  if (S.havePrice) {
    uint32_t cent = ((uint32_t)lroundf(S.diesel * 1000.0f) + 9) / 10;
    if (cent > 999) cent = 999;
    d[0] = (char)('0' + cent / 100);
    d[1] = (char)('0' + (cent / 10) % 10);
    d[2] = (char)('0' + cent % 10);
  }
  const int y0 = 36, w = 40, h = 80, s = 4;
  seg7(6, y0, w, h, s, d[0], an, aus);
  cv->fillRect(50, y0 + h - 9, 8, 9, S.havePrice ? an : aus);   // decimal point
  seg7(62, y0, w, h, s, d[1], an, aus);
  seg7(112, y0, w, h, s, d[2], an, aus);
}

// Below the price one line, only on trouble: the display is the only place
// outside the NUC that shows an outage.
static void drawPreisStoerung(bool stale) {
  char t[32];
  if (st.versionMismatch) {
    snprintf(t, sizeof(t), "mismatch: srv v%d", st.otherV);
  } else if (!st.haveDisplay) {
    snprintf(t, sizeof(t), "%s", WiFi.status() == WL_CONNECTED ? "waiting for NUC" : "no WiFi");
  } else if (stale) {
    struct tm tmL;
    localtime_r(&st.lastDisplayTs, &tmL);
    snprintf(t, sizeof(t), "NUC gone since %02d:%02d", tmL.tm_hour, tmL.tm_min);
  } else {
    return;
  }
  putL(6, STATUS_Y, C_WARN, 1, t);
}

// ------------------------------------------------------- Night clock
// From 22 to 6 the stations are closed: the price view then shows only the
// time (24 h, no seconds) in the same 7-segment style. The first key press
// brings back the price and does nothing else; 30 s after the last key press
// the clock returns. The NUC sets the clock with every packet.
static bool nachtJetzt() {
  time_t now = time(nullptr);
  if (now < 1700000000) return false;
#if UHR_TEST
  return true;
#endif
  struct tm t;
  localtime_r(&now, &t);
  return t.tm_hour >= NACHT_AB || t.tm_hour < NACHT_BIS;
}

static bool uhrZeigt() {
  return !overview && viewId == V_PREIS && nachtJetzt() &&
         (lastKeyAt == 0 || millis() - lastKeyAt >= PREIS_ZURUECK_MS);
}

static void drawUhr() {
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  // warm, dimmed amber like a bedside clock, no blue
  const uint16_t an = 0xDBC2, aus = 0x0840;      // RGB 220/120/16, ghost segments almost black
  const int y0 = 32, w = 32, h = 64, s = 3;
  seg7(4,   y0, w, h, s, (char)('0' + t.tm_hour / 10), an, aus);
  seg7(40,  y0, w, h, s, (char)('0' + t.tm_hour % 10), an, aus);
  cv->fillRect(77, y0 + 18, 6, 6, an);           // colon, does not blink
  cv->fillRect(77, y0 + 40, 6, 6, an);
  seg7(88,  y0, w, h, s, (char)('0' + t.tm_min / 10), an, aus);
  seg7(124, y0, w, h, s, (char)('0' + t.tm_min % 10), an, aus);
}

static void draw() {
  if (!outputsOn || !cv) return;

  time_t now = time(nullptr);
  const Station &S = cur();
  bool stale = nucStale();

  cv->fillScreen(C_BG);
  char head[40];

  if (uhrZeigt()) {                               // at night: only the clock
    drawUhr();
    tft.drawRGBBitmap(0, 0, cv->getBuffer(), SCR_W, SCR_H);
    return;
  }
  if (!overview && viewId == V_PREIS) {           // price view: only the price
    drawPreis(stale);
    drawPreisStoerung(stale);
    tft.drawRGBBitmap(0, 0, cv->getBuffer(), SCR_W, SCR_H);
    return;
  }

  if (overview) {
    drawOverview(now);
  } else if (viewId == V_NUC) {
    drawNucView();
  } else {
  // current price, always on top
  char price[12];
  if (S.havePrice) snprintf(price, sizeof(price), "%.3f", S.diesel);
  else             snprintf(price, sizeof(price), "-.---");
  putL(3, PRICE_Y, (stale || !S.open) ? C_DIM : C_TEXT, 3, price);

  // arrow: position of the price in the range shown
  drawTrendArrow(ARROW_X, PRICE_Y + 12, pctNow);

  // second line: station + time of change (or "closed")
  if (S.havePrice && !S.open) {
    snprintf(head, sizeof(head), "%s  closed", S.name);
  } else if (S.priceChanged > 0) {
    struct tm tmChg;
    localtime_r(&S.priceChanged, &tmChg);
    snprintf(head, sizeof(head), "%s  since %02d:%02d", S.name,
             tmChg.tm_hour, tmChg.tm_min);
  } else {
    snprintf(head, sizeof(head), "%s", S.name);
  }
  putL(3, SUB_Y, C_DIM, 1, head);

  // radar setup aid: byte count until the first frame arrives
  if (radarFramesOk == 0) {
    char rdbg[10];
    snprintf(rdbg, sizeof(rdbg), "R:%u",
             (unsigned)(radarDbgBytes > 999 ? 999 : radarDbgBytes));
    putR(CONT_W - 2, SUB_Y, C_WARN, 1, rdbg);
  }

  if (viewId == V_RADAR) {
    putL(3, TITLE_Y, C_TEXT, 1, "Radar");
    snprintf(head, sizeof(head), "%u target%s", (unsigned)radarCount,
             radarCount == 1 ? "" : "s");
    putR(CONT_W - 2, TITLE_Y, C_DIM, 1, head);
    drawRadarView();
  } else if (viewId == V_WETTE) {
  // Forecast view: the latest forecast per target day. Today/tomorrow is
  // decided by the target timestamp, so after midnight yesterday's
  // "tomorrow" correctly counts as "today"; stale ones vanish by themselves.
    const Fc &fc = fcs[curSta];
    time_t morgenT = now + 86400;
    int y = TITLE_Y + 6;
    bool any = false;
    for (int pass = 0; pass < 2; pass++) {         // first today, then tomorrow
      for (int i = 0; i < 2; i++) {
        if (fc.pred[i].p == 0 || fc.pred[i].h < 0) continue;
        time_t tp = (time_t)fc.pred[i].ts;
        if (!sameLocalDay(tp, pass == 0 ? now : morgenT)) continue;
        snprintf(head, sizeof(head), "Low %s  %02d:00",
                 pass == 0 ? "today" : "tomorrow", (int)fc.pred[i].h);
        putL(3, y, C_DIM, 1, head);
        char val[12];
        snprintf(val, sizeof(val), "%.3f", fc.pred[i].p / 1000.0f);
        putL(3, y + 12, C_LINE_LO, 2, val);
        any = true;
        y += 36;
      }
    }
    if (!any) putL(3, TITLE_Y + 6, C_DIM, 1, "no forecast yet");
  } else {
    // chart views
    putL(3, TITLE_Y, C_TEXT, 1, vw->label);
    if (vw->n >= 2) {
      // high/low of the period shown (without margin) next to the curve
      snprintf(head, sizeof(head), "%.3f", vw->rawMax / 1000.0f);
      putR(CHART_X + CHART_W, RANGE_HI_Y, C_DIM, 1, head);
      snprintf(head, sizeof(head), "%.3f", vw->rawMin / 1000.0f);
      putR(CHART_X + CHART_W, RANGE_LO_Y, C_DIM, 1, head);
    }
    drawChart(CHART_X, CHART_Y, CHART_W, CHART_H);
  }
  }   // !overview

  // calibration lines: live voltage on the ladder pin, last key detected
#if EINMESSEN
  snprintf(head, sizeof(head), "ADC %dmV", liveKeyMv);
  putL(3, STATUS_Y - 22, 0x07E0, 1, head);
  snprintf(head, sizeof(head), "%s %dmV",
           lastKeyName, lastKeyMv);
  putL(3, STATUS_Y - 12, 0xFFE0, 1, head);
#else
  (void)liveKeyMv; (void)lastKeyMv; (void)lastKeyName;
#endif

  // Status line: fetch status on the NUC, on the right the time. If nothing
  // arrives any more, it says since when; the values above are old then.
  if (st.versionMismatch) {
    snprintf(head, sizeof(head), "mismatch: srv v%d", st.otherV);
    putL(3, STATUS_Y, C_WARN, 1, head);
  } else if (!st.haveDisplay) {
    putL(3, STATUS_Y, C_WARN, 1,
         WiFi.status() == WL_CONNECTED ? "waiting for NUC" : "no WiFi");
  } else if (stale) {
    struct tm tmL;
    localtime_r(&st.lastDisplayTs, &tmL);
    snprintf(head, sizeof(head), "NUC gone since %02d:%02d",
             tmL.tm_hour, tmL.tm_min);
    putL(3, STATUS_Y, C_WARN, 1, head);
  } else {
    putL(3, STATUS_Y, C_DIM, 1, st.status);
    if (st.failStreak > 0) {
      snprintf(head, sizeof(head), "x%lu", (unsigned long)st.failStreak);
      putL(3 + 8 * 6, STATUS_Y, C_WARN, 1, head);
    }
    struct tm tmN;
    localtime_r(&now, &tmN);
    snprintf(head, sizeof(head), "%02d:%02d", tmN.tm_hour, tmN.tm_min);
    putR(CONT_W - 2, STATUS_Y, C_DIM, 1, head);
  }

  if (overview) drawAmpelOverview();   // one bar for all stations
  else          drawAmpel();

  tft.drawRGBBitmap(0, 0, cv->getBuffer(), SCR_W, SCR_H);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== Tank monitor (display, data from the NUC) ===");

  // The NUC sets the clock with every packet (UTC). Local time for the display:
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();

  pinMode(PIN_CS, OUTPUT);
  digitalWrite(PIN_CS, HIGH);
  SPI.begin(PIN_SCK, -1, PIN_MOSI, PIN_CS);   // the display is write-only
  tft.initR(INITR_BLACKTAB);
  tft.setSPISpeed(20000000);
  tft.setRotation(DISP_ROT);
  tft.fillScreen(ST77XX_BLACK);

  ledcSetup(BLK_CH, BLK_FREQ, BLK_RES);
  ledcAttachPin(PIN_BLK, BLK_CH);
  ledcWrite(BLK_CH, dispBright);

  cv = new GFXcanvas16(SCR_W, SCR_H);
  if (!cv || !cv->getBuffer()) {
    // Without the buffer every redraw would flicker, so fail loudly
    Serial.println("ERROR: no memory for the frame buffer");
    tft.setCursor(4, 40);
    tft.setTextColor(ST77XX_RED);
    tft.print("no frame buffer");
    while (true) delay(1000);
  }

  WiFi.mode(WIFI_STA);
  Serial.printf("MAC: %s\n", WiFi.macAddress().c_str());
  Serial.printf("Frame buffer 40 KB allocated, free: %u bytes (PSRAM %u)\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());

  buttonsBegin();
  radarBegin();      // LD2450: presence switches the display
  draw();

  if (connectWifi()) netOnline();
}


// ------------------------------------------------------- Receiving from the NUC
//
// Three paths, all POST with JSON:
//   /push/display   prices, status, forecasts, market level   every 60 s
//   /push/kurve     one curve per station and view            every 5 min
//   /push/status    NUC status page                           every 60 s
// Every message carries the HMAC-SHA256 of the body with PUSH_KEY in the
// header X-Tank-Monitor-Sig. Without a valid signature nothing is accepted,
// otherwise any device in the WiFi could send wrong prices.

static WebServer server(80);
static bool      webUp = false;

static bool sigOk(const String &body) {
  if (!server.hasHeader("X-Tank-Monitor-Sig")) return false;
  const String &sig = server.header("X-Tank-Monitor-Sig");
  if (sig.length() != 64) return false;

  uint8_t mac[32];
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (mbedtls_md_hmac(info, (const uint8_t *)PUSH_KEY, strlen(PUSH_KEY),
                      (const uint8_t *)body.c_str(), body.length(), mac) != 0)
    return false;

  // compare without early exit
  static const char HEX_ZIFFERN[] = "0123456789abcdef";
  uint8_t diff = 0;
  for (int i = 0; i < 32; i++) {
    diff |= (uint8_t)(sig[2 * i]     ^ HEX_ZIFFERN[mac[i] >> 4]);
    diff |= (uint8_t)(sig[2 * i + 1] ^ HEX_ZIFFERN[mac[i] & 0x0F]);
  }
  return diff == 0;
}

// Common entry of all paths: signature, JSON, protocol version, time.
// Answers itself on error and returns false.
static bool pushBegin(JsonDocument &doc) {
  const String &body = server.arg("plain");
  if (!sigOk(body)) {
    Serial.printf("Push %s: wrong signature\n", server.uri().c_str());
    server.send(401, "application/json", "{\"error\":\"signature\"}");
    return false;
  }
  if (deserializeJson(doc, body)) {
    server.send(400, "application/json", "{\"error\":\"json\"}");
    return false;
  }
  int v = doc["v"] | 0;
  if (v != VERTRAG) {
    if (!st.versionMismatch) Serial.printf("Push: server speaks v%d\n", v);
    st.versionMismatch = true;
    st.otherV = v;
    redrawNow = true;
    char out[24];
    snprintf(out, sizeof(out), "{\"v\":%d}", VERTRAG);
    server.send(409, "application/json", out);
    return false;
  }
  // Accept nothing older than the last accepted packet. After a reboot the
  // marker is empty; one old packet could get through until the next real
  // one arrives.
  uint32_t ts = doc["ts"] | 0u;
  if (ts < 1700000000UL || ts < st.lastTs) {
    server.send(400, "application/json", "{\"error\":\"time\"}");
    return false;
  }
  st.lastTs = ts;
  st.versionMismatch = false;

  struct timeval tv = { (time_t)ts, 0 };     // the clock comes from the NUC
  settimeofday(&tv, nullptr);
  return true;
}

// Answer: uptime and number of curves held. If some are missing (after a
// reboot), the NUC sends them again right away.
static void pushEnd() {
  unsigned k = 0;
  for (uint8_t s = 0; s < nSta; s++)
    for (uint8_t v = 0; v < KURVEN_JE_STA; v++)
      if (views[s][v].valid) k++;
  char out[64];
  snprintf(out, sizeof(out), "{\"v\":%d,\"up\":%lu,\"kurven\":%u}",
           VERTRAG, (unsigned long)(millis() / 1000), k);
  server.send(200, "application/json", out);
}

static void kopieren(char *ziel, size_t n, const char *quelle) {
  strncpy(ziel, quelle ? quelle : "", n - 1);
  ziel[n - 1] = '\0';
}

static void ampelLesen(JsonObject o, Ampel &a) {
  a = Ampel();
  a.pct  = (int8_t)(o["pct"] | -1);
  a.medT = o["gelb"] | 0.45f;
  a.redT = o["rot"]  | 0.75f;
  a.med  = (uint16_t)(o["median"] | 0);
}

static void handleDisplay() {
  JsonDocument doc;
  if (!pushBegin(doc)) return;

  kopieren(st.status, sizeof(st.status), doc["abruf"]["status"] | "?");
  st.failStreak = doc["abruf"]["fehler_in_folge"] | 0u;

  JsonArray liste = doc["stationen"];
  uint8_t n = 0;
  for (JsonObject o : liste) {
    if (n >= MAX_STA) break;
    Station &S = sta[n];
    uint16_t preis = (uint16_t)(o["preis"] | 0);
    kopieren(S.name, sizeof(S.name), o["name"] | "?");
    S.havePrice    = preis > 0;
    S.diesel       = preis / 1000.0f;
    S.open         = o["offen"] | false;
    S.priceChanged = (time_t)(o["seit"] | 0u);
    S.lo24         = (uint16_t)(o["t24"] | 0);
    S.hi24         = (uint16_t)(o["h24"] | 0);
    S.rang         = (uint8_t)(o["rang"] | 0);

    fcs[n] = Fc();
    uint8_t w = 0;
    for (JsonObject wette : o["wetten"].as<JsonArray>()) {
      if (w >= 2) break;
      fcs[n].pred[w].p  = (uint16_t)(wette["tief"] | 0);
      fcs[n].pred[w].h  = (int8_t)(wette["stunde"] | -1);
      fcs[n].pred[w].ts = wette["ziel"] | 0u;
      w++;
    }
    n++;
  }
  nSta = n;
  if (curSta >= nSta) curSta = 0;
  if (selSta >= nSta) selSta = curSta;

  ampelLesen(doc["markt"], ampMkt);

  if (!st.haveDisplay) Serial.println("Push: first packet from the NUC");
  st.haveDisplay   = true;
  st.lastDisplayMs = millis();
  st.lastDisplayTs = (time_t)st.lastTs;

  selectView();
  redrawNow = true;
  pushEnd();
}

static void handleKurve() {
  JsonDocument doc;
  if (!pushBegin(doc)) return;

  static const char *NAMEN[KURVEN_JE_STA] = { "24h", "7d", "14d", "30d" };
  int s = doc["s"] | -1;
  const char *ansicht = doc["ansicht"] | "";
  int k = -1;
  for (int i = 0; i < KURVEN_JE_STA; i++)
    if (strcmp(ansicht, NAMEN[i]) == 0) k = i;
  if (s < 0 || s >= MAX_STA || k < 0) {
    server.send(400, "application/json", "{\"error\":\"curve\"}");
    return;
  }

  View &v = views[s][k];
  memset(v.lo, 0, sizeof(v.lo));
  memset(v.hi, 0, sizeof(v.hi));
  int n = doc["n"] | 0;
  if (n < 0) n = 0;
  if (n > KURVE_N) n = KURVE_N;
  int i = 0;
  for (JsonVariant p : doc["lo"].as<JsonArray>()) {
    if (i >= n) break;
    v.lo[i++] = (uint16_t)(p | 0);
  }
  i = 0;
  for (JsonVariant p : doc["hi"].as<JsonArray>()) {
    if (i >= n) break;
    v.hi[i++] = (uint16_t)(p | 0);
  }
  v.n        = (uint8_t)n;
  v.minY     = (uint16_t)(doc["ymin"] | 0);
  v.maxY     = (uint16_t)(doc["ymax"] | 0);
  v.rawMin   = (uint16_t)(doc["rmin"] | 0);
  v.rawMax   = (uint16_t)(doc["rmax"] | 0);
  v.twoLines = doc["zwei"] | false;
  v.ticks    = (uint8_t)(doc["ticks"] | 4);
  v.pct      = (int8_t)(doc["pfeil"] | -1);
  kopieren(v.label, sizeof(v.label), doc["label"] | ansicht);
  ampelLesen(doc["ampel"], v.amp);
  v.valid = true;

  selectView();
  redrawNow = true;
  pushEnd();
}

static uint8_t zustandLesen(const char *z) {
  if (strcmp(z, "ok") == 0)      return Z_OK;
  if (strcmp(z, "partial") == 0) return Z_TEIL;
  if (strcmp(z, "warn") == 0)    return Z_WARN;
  return Z_ALARM;                            // alarm and anything unknown
}

static int8_t updLesen(const char *s) {
  if (strcmp(s, "none") == 0)   return U_KEINE;
  if (strcmp(s, "yellow") == 0) return U_GELB;
  if (strcmp(s, "orange") == 0) return U_ORANGE;
  if (strcmp(s, "red") == 0)    return U_ROT;
  return U_UNBEKANNT;                        // unknown and anything else: grey
}

static void handleStatus() {
  JsonDocument doc;
  if (!pushBegin(doc)) return;

  nuc.n = 0;
  nuc.upd = U_FELD_FEHLT;
  nuc.updText[0] = '\0';
  if (doc["missing"] | false) {
    nuc.gesamt = -1;
  } else {
    JsonObject u = doc["updates"];
    if (!u.isNull()) {
      nuc.upd = updLesen(u["level"] | "");
      kopieren(nuc.updText, sizeof(nuc.updText), u["text"] | "");
    }
    nuc.gesamt = (int8_t)zustandLesen(doc["overall"] | "alarm");
    for (JsonObject o : doc["checks"].as<JsonArray>()) {
      if (nuc.n >= 10) break;
      NucRow &r = nuc.rows[nuc.n++];
      kopieren(r.name, sizeof(r.name), o["name"] | "?");
      kopieren(r.text, sizeof(r.text), o["text"] | "");
      r.z = zustandLesen(o["state"] | "alarm");
    }
  }
  if (viewId == V_NUC || viewId == V_PREIS) redrawNow = true;   // price view: status dot
  pushEnd();
}

// Everything that has to happen once when the device is online for the
// first time. If the connection fails at boot, the WiFi watch starts the
// receiver later.
static void netOnline() {
  if (webUp) return;
  webUp = true;

  static const char *KOPFZEILEN[] = { "X-Tank-Monitor-Sig" };
  server.collectHeaders(KOPFZEILEN, 1);
  server.on("/push/display", HTTP_POST, handleDisplay);
  server.on("/push/kurve",   HTTP_POST, handleKurve);
  server.on("/push/status",  HTTP_POST, handleStatus);
  server.onNotFound([]() { server.send(404, "text/plain", "not found"); });
  server.begin();
  Serial.printf("Receiving: http://%s/push/...\n",
                WiFi.localIP().toString().c_str());
}


// The device runs for weeks. If the WiFi drops, it has to come back by
// itself.
static void wifiWatch() {
  static uint32_t last = 0;
  static bool wasUp = true;

  if (millis() - last < 15000UL) return;
  last = millis();

  bool up = (WiFi.status() == WL_CONNECTED);
  if (up) netOnline();                 // start the receiver if needed
  if (up != wasUp) {
    wasUp = up;
    if (up) Serial.printf("WiFi: back, %s  RSSI %d dBm\n",
                          WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    else    Serial.println("WiFi: connection lost");
  }
  if (!up) WiFi.reconnect();
}

// K3 marker in the overview: if it rests 3 s on another station than the
// active one, that station becomes active (display, curve and level follow).
static void stationDwell() {
  if (!overview || selSta == curSta) return;
  if (millis() - selSince < 3000) return;
  curSta = selSta;
  selectView();
  redrawNow = true;
  Serial.printf("Overview: %s selected\n", cur().name);
}

void loop() {
  static uint32_t lastDraw = 0;

  if (webUp) server.handleClient();
  wifiWatch();
  buttonsUpdate();
  stationDwell();
  radarUpdate();
  applyOutputs();

  // PREIS_ZURUECK_MS after the last key press it goes back to the price
  // view, so a glance always shows the price.
  if ((overview || viewId != V_PREIS) && millis() - lastKeyAt >= PREIS_ZURUECK_MS) {
    overview = false;
    viewId = V_PREIS;
    selectView();
    redrawNow = true;
    Serial.println("View: back to the price");
  }

  // Radar view and the blinking error foot need a faster pace than the
  // clock; nothing is redrawn without a reason.
  uint32_t period = DISPLAY_REFRESH_MS;
#if EINMESSEN
  period = 400;                      // calibration mode: read the voltage live
#endif
  if (!overview && viewId == V_RADAR) period = 250;
  else if (uhrZeigt()) period = 1000;
  else if (overview && selSta != curSta) period = 150;   // dwell bar is running
  else if (st.failStreak >= 2 || nucStale()) period = 500;

  if (redrawNow || millis() - lastDraw >= period || lastDraw == 0) {
    redrawNow = false;
    lastDraw = millis();
    draw();
  }

  delay(20);
}


// --------------------------------- Buttons K1-K4 (resistor ladder on D4)
//
// Ladder: pull-up to 3V3 on the button board, each button pulls the node to
// GND through its own resistor.
//   K1        previous view (leaves the overview)
//   K2        next view (leaves the overview)
//   K3        next station (price, curve and level follow; in the overview
//             only the marker moves)
//   K4 short  overview of all stations on/off
//   K4 long   no function
// The LD2450 switches the display, not the buttons. Brightness: DISP_BRIGHT.

#define BTN_DEBOUNCE_MS  40
#define BTN_LONG_MS    1000

// Windows from ADC values measured on the device:
// K1 775 mV, K2 1323 mV, K3 2183 mV, K4 2660 mV, idle above.
// The limits lie halfway between two steps.
struct KeyDef { const char *name; int lo, hi; };
static const KeyDef KEYS[] = {
  { "K1",    0, 1050 },
  { "K2", 1050, 1750 },
  { "K3", 1750, 2420 },
  { "K4", 2420, 2880 },
};
enum { K_1, K_2, K_3, K_4 };
#define KEYS_IDLE_MV 2880

static void applyBrightness() {
  ledcWrite(BLK_CH, outputsOn ? dispBright : 0);
}

static void buttonsBegin() {
  pinMode(PIN_KEYS, INPUT);
  analogSetPinAttenuation(PIN_KEYS, ADC_11db);
}

static void setOutputs(bool on) {
  outputsOn = on;
  applyBrightness();
  Serial.printf("Display: %s\n", on ? "on" : "off");
}

static int keyReadMv() {
  long sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_KEYS);
  return (int)(sum / 16);
}

// -1 = idle, -2 = between the windows (ignore), otherwise K_*
static int keyClassify(int mv) {
  if (mv >= KEYS_IDLE_MV) return -1;
  for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++)
    if (mv >= KEYS[i].lo && mv <= KEYS[i].hi) return (int)i;
  return -2;
}

static void keyAction(int key, bool longPress) {
  switch (key) {
    case K_1:
      overview = false;
      viewId = (viewId + VIEW_COUNT - 1) % VIEW_COUNT;
      selectView();
      break;
    case K_2:
      overview = false;
      viewId = (viewId + 1) % VIEW_COUNT;
      selectView();
      break;
    case K_3:
      if (nSta == 0) break;
      if (overview) {
        selSta = (uint8_t)((selSta + 1) % nSta);
        selSince = millis();
        Serial.printf("Button: marker %s\n", sta[selSta].name);
      } else {
        curSta = (uint8_t)((curSta + 1) % nSta);
        selSta = curSta;
        selectView();                  // curve, arrow and level of the station
        Serial.printf("Button: station %s\n", cur().name);
      }
      break;
    case K_4:
      if (longPress) break;
      overview = !overview;
      if (overview) {                  // start the marker on the active one
        selSta = curSta;
        selSince = millis();
      }
      Serial.printf("Button: overview %s\n", overview ? "on" : "off");
      break;
    default:
      break;
  }
}

static void buttonsUpdate() {
  static int cand = -1, stable = -1;
  static uint32_t candSince = 0, pressedAt = 0;
  static bool longFired = false;
  static bool geschluckt = false;          // the press only ended the night clock

  int mv = keyReadMv();
  liveKeyMv = mv;
  int now = keyClassify(mv);
  if (now != cand) { cand = now; candSince = millis(); }
  if (millis() - candSince < BTN_DEBOUNCE_MS) return;

  if (cand != stable) {
    int prev = stable;
    stable = cand;
    if (stable == -2) {                     // diagnosis while calibrating
      Serial.printf("Button: unknown value %d mV\n", mv);
      snprintf(lastKeyName, sizeof(lastKeyName), "??");
      lastKeyMv = mv;
      redrawNow = true;
    }
    if (stable >= 0) {                      // key newly pressed
      Serial.printf("Button: %s (%d mV)\n", KEYS[stable].name, mv);
      snprintf(lastKeyName, sizeof(lastKeyName), "%s", KEYS[stable].name);
      lastKeyMv = mv;
      pressedAt = millis();
      longFired = false;
      radarSeen = millis();                 // a key press counts as presence
      geschluckt = uhrZeigt();              // at night: the first press only brings the price
      lastKeyAt = millis();
      redrawNow = true;
      if (geschluckt) Serial.println("Button: night clock off, price");
      else if (stable != K_4) keyAction(stable, false);
    } else if (prev == K_4 && !longFired && !geschluckt) {
      keyAction(K_4, false);                // K4 short: on release
      redrawNow = true;
    }
  } else if (stable == K_4 && !longFired && !geschluckt &&
             millis() - pressedAt >= BTN_LONG_MS) {
    longFired = true;                       // K4 long: while holding
    keyAction(K_4, true);
  }
}


// --------------------------------------------- Radar (HLK-LD2450, UART)
//
// Data frame: AA FF 03 00 | 3 x 8 bytes target | 55 CC = 30 bytes, ~10/s.
// Target: x, y, speed, gate width, 16 bit little endian each. The sign is
// in the top bit (set = positive), the value in the lower 15 bits. A target
// of all zeros means "empty". No library on purpose: parsing 30 bytes is
// less work than patching one.

static const uint8_t LD_HEAD[4] = { 0xAA, 0xFF, 0x03, 0x00 };
#define LD_FRAME 30

static int16_t ldVal(const uint8_t *p) {
  uint16_t raw = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
  int16_t  v   = (int16_t)(raw & 0x7FFF);
  return (raw & 0x8000) ? v : (int16_t)(-v);
}

static void radarBegin() {
  memset(radarTgt, 0, sizeof(radarTgt));
  Serial1.begin(256000, SERIAL_8N1, PIN_RADRX, PIN_RADTX);
  Serial.println("LD2450: UART started (256000 baud)");
}

// Parses the 24 target bytes, returns the distance of the nearest target
// in cm or -1 if none is in range.
static int ldParse(const uint8_t *f) {
  uint8_t n = 0;
  int best = -1;

  for (int i = 0; i < RADAR_TARGETS; i++) {
    const uint8_t *t = f + i * 8;
    bool empty = true;
    for (int k = 0; k < 8; k++) if (t[k]) { empty = false; break; }

    radarTgt[i].valid = !empty;
    if (empty) continue;

    radarTgt[i].x     = ldVal(t);
    radarTgt[i].y     = ldVal(t + 2);
    radarTgt[i].speed = ldVal(t + 4);
    n++;

    float fx = (float)radarTgt[i].x, fy = (float)radarTgt[i].y;
    int d = (int)(sqrtf(fx * fx + fy * fy) / 10.0f);       // mm -> cm
    if (d > 0 && d <= RADAR_MAX_CM && (best < 0 || d < best)) best = d;
  }

  radarCount = n;
  return best;
}

static void radarUpdate() {
  static uint8_t  buf[LD_FRAME];
  static uint8_t  pos = 0;
  static uint32_t distAt = 0;

  radarDbgBytes = (uint32_t)Serial1.available();

  int guard = 0;
  while (Serial1.available() && guard++ < 900) {
    uint8_t c = (uint8_t)Serial1.read();

    if (pos < 4) {                       // find the header / resync
      if (c == LD_HEAD[pos]) { buf[pos++] = c; }
      else if (c == LD_HEAD[0]) { buf[0] = c; pos = 1; }
      else { pos = 0; }
      continue;
    }

    buf[pos++] = c;
    if (pos < LD_FRAME) continue;
    pos = 0;

    if (buf[28] != 0x55 || buf[29] != 0xCC) continue;   // wrong footer
    radarFramesOk++;

    int d = ldParse(buf + 4);
    if (d >= 0) {
      radarDistCm = d;
      distAt = millis();
      // Distance and presence run separately: the distance feeds the radar
      // view, presence (within 2.5 m) switches the display.
      if (d <= RADAR_PRESENCE_CM) radarSeen = millis();
    }
  }

  if (radarDistCm >= 0 && millis() - distAt > DIST_STALE_MS) {
    radarDistCm = -1;                    // no fresh target any more
    radarCount  = 0;
    memset(radarTgt, 0, sizeof(radarTgt));
  }

  bool now = radarSeen != 0 && millis() - radarSeen < PRESENCE_HOLD_MS;
  if (now != radarPresent) {
    radarPresent = now;
    Serial.printf("Radar: %s\n", radarPresent ? "presence" : "nobody");
  }
}

// Presence controls the display: on as soon as someone comes within 2.5 m,
// off 20 s after the last contact. masterOn is the main switch above it.
static void applyOutputs() {
  // Until a valid radar frame arrived, the display stays on, otherwise you
  // face a black display and cannot tell whether the device runs or only
  // the wiring is wrong.
  bool want = masterOn && (radarPresent || radarFramesOk == 0);
  if (want != outputsOn) setOutputs(want);
}
