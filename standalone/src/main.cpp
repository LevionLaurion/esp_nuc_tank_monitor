#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <LittleFS.h>
#include <WebServer.h>
#include <time.h>
#include "config.h"

// Tank monitor, standalone: fetches the prices itself every 5 minutes, stores
// them on the device and serves a web page. ST7735S 128x160 portrait, four
// buttons on a resistor ladder, presence by HLK-LD2450 radar.

#define POLL_INTERVAL_MS   300000UL   // 5 minutes (mind the API limit)
#define DISPLAY_REFRESH_MS  10000UL   // resolution of the countdown
#define HTTP_TIMEOUT_MS      5000
#define STALE_AFTER_S          900    // a price is old after 15 min

// ------------------------------------------------------------ Hardware pins
#define PIN_SCK    D8      // TFT SCL
#define PIN_MOSI   D10     // TFT SDA
#define PIN_CS     D7
#define PIN_DC     D5
#define PIN_BLK    D3      // backlight, PWM
#define PIN_KEYS   D4      // resistor ladder K1..K4 (ADC)
#define PIN_RADRX  D2      // LD2450 TX -> ESP RX
#define PIN_RADTX  D1      // LD2450 RX <- ESP TX

#define SCR_W 128
#define SCR_H 160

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

// -------------------------------------------------------------- Layout 128x160
#define AMPEL_X   119      // level bar on the right, full height
#define AMPEL_W   9
#define CONT_W    (AMPEL_X - 1)          // usable width left of it
#define PRICE_Y   4
#define SUB_Y     32
#define TITLE_Y   46
#define CHART_X   4
#define RANGE_HI_Y 58      // high of the period, right above the curve
#define CHART_Y   68
#define CHART_H   64
#define RANGE_LO_Y (CHART_Y + CHART_H + 2)   // low, right below
#define STATUS_Y  150

// Fetch state (shared by all stations, one API call returns all)
struct State {
  time_t   lastOk      = 0;     // last successful fetch
  char     status[12]  = "INIT";
  uint32_t failStreak  = 0;
  uint32_t okCount     = 0;
  uint32_t nextPollAt  = 0;
} st;

// Per station: price, time of change and the running daily aggregate.
// Index = position in STATION_IDS (config.h), stored like that in the files.
#if STATION_COUNT < 1 || STATION_COUNT > 16
#error "STATION_COUNT must be 1..16 (4 bits in the record flag)"
#endif
struct Station {
  const char *id   = "";
  const char *name = "";
  float    diesel      = 0.0f;
  bool     havePrice   = false;
  bool     open        = false;
  time_t   priceChanged = 0;    // time of the last price change
  time_t   lastWrite   = 0;     // last record (for the heartbeat)
  uint32_t curDay      = 0;     // running day (aggregate, RAM only)
  uint16_t curMin      = 0xFFFF;
  uint16_t curMax      = 0;
  uint16_t curCnt      = 0;
  uint16_t lo24        = 0;     // low of the last 24 h (overview)
  uint16_t hi24        = 0;     // high of the last 24 h
};
static const char *STA_IDS[STATION_COUNT]   = STATION_IDS;
static const char *STA_NAMES[STATION_COUNT] = STATION_NAMES;
static Station sta[STATION_COUNT];
static uint8_t curSta   = 0;        // active station: display, level, curve
static bool    overview = true;     // K4: overview of all stations (start view)
static uint8_t selSta   = 0;        // K3 marker in the overview
static uint32_t selSince = 0;       // marker rests since (dwell)
static inline Station &cur() { return sta[curSta]; }

// ------------------------------------------------- Storage (declarations)

#define RAW_PATH        "/prices.bin"
#define DAILY_PATH      "/daily.bin"
#define RAW_MAX_BYTES   (2UL * 1024UL * 1024UL)   // upper limit of the ring buffer
#define HEARTBEAT_S     (6 * 3600)                // sign of life without a change

#define FLAG_STATION_MASK 0x0F
#define FLAG_RESTART      0x10
#define FLAG_HEARTBEAT    0x20

struct __attribute__((packed)) PriceRecord {
  uint32_t ts;       // Unix time
  uint16_t price;    // tenths of a cent: 2129 = 2.129 EUR
  uint8_t  flags;    // bit 0-3 station index, bit 4 restart, bit 5 heartbeat
  uint8_t  crc;      // XOR of the 7 bytes before
};

struct __attribute__((packed)) DailyRecord {
  uint32_t day;      // Unix time 00:00 local
  uint16_t minP;
  uint16_t maxP;
  uint16_t count;
  uint8_t  station;
  uint8_t  crc;
};

static struct {
  bool     ready    = false;
  uint32_t rawCount = 0;
} store;

// Forecast (Holt-Winters): data structures early, so draw() and handleRoot()
// can use them. One model per station. An old forecast.bin (9 bytes per
// record, no station) is taken over once as station 0 and then deleted.
#define FORECAST_PATH     "/forecast2.bin"
#define FORECAST_OLD_PATH "/forecast.bin"

struct __attribute__((packed)) ForecastRecordV1 {
  uint32_t ts; uint16_t nowP; uint16_t predLow; uint8_t predHour; uint8_t crc;
};

struct __attribute__((packed)) ForecastRecord {
  uint32_t ts;        // time of the forecast
  uint16_t nowP;      // price at that time (tenths of a cent)
  uint16_t predLow;   // forecast 24 h low
  uint8_t  predHour;  // local hour 0-23 of the expected low
  uint8_t  station;   // station index
  uint8_t  crc;
};

struct Fc {
  bool  ready = false;
  float L = 0, T = 0, S[24] = {0};
  bool  hasData[24] = {false};
  uint8_t seen = 0;                  // number of different hours while seeding
  float seedHour[24] = {0};
  uint32_t curHour = 0;              // epoch start of the running hour
  float sum = 0; uint16_t n = 0;
  uint16_t lastPredLow = 0; int8_t lastPredHour = -1;
  // For the display: per target day the latest forecast (p=0 = empty)
  struct { uint16_t p; int8_t h; uint32_t ts; } pred[2] = {{0, -1, 0}, {0, -1, 0}};
};
static Fc fcs[STATION_COUNT];

static const float HW_A = 0.30f;   // level
static const float HW_B = 0.05f;   // trend
static const float HW_G = 0.15f;   // season

static bool appendRecord(uint8_t s, uint16_t price, uint8_t flags, time_t ts);
static void dailyUpdate(uint8_t s, uint16_t price, time_t ts);
static bool sameLocalDay(time_t a, time_t b);
static void fcFeed(uint8_t s, uint16_t price, time_t ts, bool live);
static void fcWarmStart();
static void storageBegin();
static void updatePercentile();
static uint8_t crc8(const uint8_t *p, size_t n);
static uint32_t dayStart(time_t t);

// ------------------------------------------------- Views (declarations)

#define CHART_W 110          // drawing width of the curve
#define VIEW_COUNT 6
#define VIEW_SWITCH_MS 8000UL

enum ViewId { V_24H = 0, V_7D = 1, V_14D = 2, V_30D = 3, V_WETTE = 4,
              V_RADAR = 5 };

static struct {
  uint8_t  id       = V_24H;
  uint8_t  n        = 0;          // columns used
  uint16_t lo[CHART_W];           // low per column (0 = no data)
  uint16_t hi[CHART_W];           // high per column
  uint16_t minY     = 0;
  uint16_t maxY     = 0;
  uint16_t rawMin   = 0;          // without margin, for the arrow
  uint16_t rawMax   = 0;
  bool     twoLines = false;
  uint8_t  ticks    = 4;          // divisions on the bottom frame
  char     label[16] = "24h";
  uint32_t builtAt  = 0;
} view;

static int8_t  pctNow = -1;       // percentile 0..100, -1 = not enough data
static uint8_t burnShift = 0;

static void viewRebuild();
static void viewNext();
static void drawChart(int x0, int y0, int w, int h);
static void drawTrendArrow(int cx, int cy, int8_t pct);
static void webBegin();
static void webLoop();
static void drawAmpel();
static void drawRadarView();
static void updatePercentileFixed();
static void rebuildToday();
static void buttonsBegin();
static void buttonsUpdate();
static void setOutputs(bool on);

static void radarBegin();
static void radarUpdate();
static void applyOutputs();
static void netOnline();
static void draw();
static bool outputsOn = true;

static bool     masterOn  = true;   // main switch (always on for now)

// Radar (HLK-LD2450 on D1/D2): presence switches the display
#define RADAR_MAX_CM        600    // range of the LD2450
#define RADAR_PRESENCE_CM   150    // presence (display on) within about 1.5 m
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

// The window of the level follows the view: 7/14/30 days like the chart,
// all other views (24h, forecast, radar) AMPEL_DAYS_LONG. Yellow point of
// the gradient = median of the daily values of the window.
#define AMPEL_DAYS_LONG 90
#define AMPEL_MED_MIN_DAYS 14      // never a median from fewer days
struct Ampel {
  int8_t   pct  = -1;             // position of the price in the window, 0..100
  uint8_t  days = AMPEL_DAYS_LONG;
  float    medT = 0.45f;          // median as a share of the range (yellow)
  float    redT = 0.75f;          // full red from here
  uint16_t med  = 0;              // median in tenths of a cent, 0 = unknown
};
static Ampel amp;                     // of the station shown (curSta)
static Ampel ampMkt;                  // overview: one bar, shared scale
static void ampelCompute(uint8_t s, uint8_t days, Ampel &a);
static void overviewRefresh();     // 24 h low/high and level per station
static void stationDwell();        // make the K3 marker active after 3 s
static uint16_t compareColor(uint8_t s);  // comparison color of the current prices
static void drawAmpelOverview();   // one market bar over the full height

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

static void syncTime() {
  // time zone Europe/Berlin with the DST rule
  configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.nist.gov");
  struct tm tmNow;
  if (getLocalTime(&tmNow, 10000)) {
    Serial.printf("NTP: %04d-%02d-%02d %02d:%02d:%02d\n",
                  tmNow.tm_year + 1900, tmNow.tm_mon + 1, tmNow.tm_mday,
                  tmNow.tm_hour, tmNow.tm_min, tmNow.tm_sec);
  } else {
    Serial.println("NTP: no time received");
  }
}

static void setStatus(const char *s) {
  strncpy(st.status, s, sizeof(st.status) - 1);
  st.status[sizeof(st.status) - 1] = '\0';
}

static void fetchPrices() {
  if (!connectWifi()) { setStatus("NOWIFI"); st.failStreak++; return; }

  // all stations in one request (prices.php takes up to 10 ids)
  String url = "https://creativecommons.tankerkoenig.de/json/prices.php?ids=";
  for (uint8_t i = 0; i < STATION_COUNT; i++) {
    if (i) url += ',';
    url += sta[i].id;
  }
  url += "&apikey=";
  url += TANKERKOENIG_APIKEY;

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);

  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);

  if (!http.begin(client, url)) {
    setStatus("BEGIN"); st.failStreak++;
    return;
  }

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    char buf[12];
    snprintf(buf, sizeof(buf), "HTTP %d", code);
    setStatus(buf);
    st.failStreak++;
    Serial.printf("API: %s\n", buf);
    http.end();
    return;
  }

  String body = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body);
  if (err) {
    setStatus("JSON"); st.failStreak++;
    Serial.printf("API: JSON error %s\n", err.c_str());
    return;
  }

  if (!doc["ok"].as<bool>()) {
    setStatus("NOTOK"); st.failStreak++;
    Serial.println("API: ok=false");
    return;
  }

  JsonObject prices = doc["prices"];
  if (prices.isNull()) {
    setStatus("NOSTAT"); st.failStreak++;
    return;
  }

  st.lastOk = time(nullptr);
  st.failStreak = 0;
  st.okCount++;

  // Evaluate per station. If one is missing in the result or closed, its
  // last price stays; the status says how many are open.
  uint8_t nOpen = 0, nMissing = 0;
  for (uint8_t i = 0; i < STATION_COUNT; i++) {
    Station &S = sta[i];
    JsonObject station = prices[S.id];
    if (station.isNull()) {
      nMissing++;
      S.open = false;
      Serial.printf("API: %s not in the result\n", S.name);
      continue;
    }

    const char *status = station["status"] | "";
    if (strcmp(status, "open") != 0) {
      S.open = false;
      Serial.printf("API: %s %s\n", S.name, status);
      continue;
    }
    S.open = true;
    nOpen++;

    float p = station["diesel"] | 0.0f;
    if (p <= 0.0f) continue;

    uint16_t pi = (uint16_t)lroundf(p * 1000.0f);
    bool changed = !S.havePrice || fabsf(p - S.diesel) > 0.0005f;

    if (changed) {
      S.priceChanged = st.lastOk;
      Serial.printf("API: %s %.3f (before %.3f)\n", S.name, p, S.diesel);
      appendRecord(i, pi, 0, st.lastOk);
    } else if (S.lastWrite > 0 &&
               (st.lastOk - S.lastWrite) >= HEARTBEAT_S) {
      appendRecord(i, pi, FLAG_HEARTBEAT, st.lastOk);
    }

    dailyUpdate(i, pi, st.lastOk);
    fcFeed(i, pi, st.lastOk, true);   // feed the forecast
    S.diesel = p;
    S.havePrice = true;
  }

  if (nMissing == STATION_COUNT)  setStatus("NOSTAT");
  else if (nOpen == 0)            setStatus("CLOSED");
  else if (nOpen < STATION_COUNT) {
    char buf[12];
    snprintf(buf, sizeof(buf), "OK %u/%u", (unsigned)nOpen, (unsigned)STATION_COUNT);
    setStatus(buf);
  } else                          setStatus("OK");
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

  time_t now = time(nullptr);
  bool stale = cur().havePrice && st.lastOk > 0 &&
               (now - st.lastOk) > STALE_AFTER_S;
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
  if (view.maxY <= view.minY) return y0 + h / 2;
  int32_t span = (int32_t)view.maxY - view.minY;
  int32_t off  = ((int32_t)p - view.minY) * (h - 1) / span;
  return y0 + h - 1 - (int)off;
}

static void drawChart(int x0, int y0, int w, int h) {
  cv->drawRect(x0 - 1, y0 - 1, w + 2, h + 2, C_FRAME);

  if (view.n < 2) {
    putL(x0 + 6, y0 + h / 2 - 4, C_DIM, 1, "no data yet");
    return;
  }

  // divisions on the bottom frame (hours / days / weeks)
  if (view.ticks > 1) {
    for (uint8_t t = 1; t < view.ticks; t++) {
      int x = x0 + (int)t * (w - 1) / view.ticks;
      cv->drawFastVLine(x, y0 + h - 3, 3, C_FRAME);
    }
  }

  // median line of the level window, dotted, only if it lies in the chart
  if (amp.med > view.minY && amp.med < view.maxY) {
    int ym = chartY(amp.med, y0, h);
    for (int x = x0; x < x0 + w; x += 4) cv->drawPixel(x, ym, 0xFFE0);
  }

  int prevXi = -1, prevHi = 0, prevLo = 0;
  for (uint8_t i = 0; i < view.n; i++) {
    if (view.hi[i] == 0) continue;
    int x  = x0 + (int)i * (w - 1) / (view.n - 1);
    int yh = chartY(view.hi[i], y0, h);
    int yl = chartY(view.lo[i], y0, h);

    if (prevXi >= 0) {
      cv->drawLine(prevXi, prevHi, x, yh, view.twoLines ? C_LINE_HI : C_LINE);
      if (view.twoLines) cv->drawLine(prevXi, prevLo, x, yl, C_LINE_LO);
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

// Overview of all stations (K4): fixed order, equal height per station.
// Price color = comparison of the current prices (cheapest green, then
// yellow, most expensive red; equal prices share the rank). On the right low
// and high of the last 24 h. Active station slightly grey, the K3 marker as
// a yellow caret on the left with a progress bar up to 3 s.
static void drawOverview(time_t now) {
  char t[24];
  int segH = SCR_H / STATION_COUNT;

  for (uint8_t i = 0; i < STATION_COUNT; i++) {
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
      cv->drawFastHLine(1, y0 + segH - 4, pw, 0xFFE0);
    }

    int nx = marked ? 9 : 3;
    putL(nx, y0 + 4, active ? C_TEXT : C_DIM, 1, S.name);
    // "shut" after the name, the 24 h low is already at the top right
    if (!S.open && S.havePrice)
      putL(nx + (int)strlen(S.name) * 6 + 4, y0 + 4, C_WARN, 1, "shut");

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

static void draw() {
  if (!outputsOn || !cv) return;

  time_t now = time(nullptr);
  const Station &S = cur();
  bool stale = S.havePrice && st.lastOk > 0 &&
               (now - st.lastOk) > STALE_AFTER_S;

  cv->fillScreen(C_BG);
  char head[40];

  if (overview) {
    drawOverview(now);
  } else {
  // current price, always on top
  char price[12];
  if (S.havePrice) snprintf(price, sizeof(price), "%.3f", S.diesel);
  else             snprintf(price, sizeof(price), "-.---");
  putL(3, PRICE_Y, (stale || !S.open) ? C_DIM : C_TEXT, 3, price);

  // arrow: position of the price in the range shown
  drawTrendArrow(105, PRICE_Y + 12, pctNow);

  // second line: station + time of change (or "closed")
  if (S.havePrice && !S.open) {
    snprintf(head, sizeof(head), "%s  closed", S.name);
  } else if (S.priceChanged > 0) {
    struct tm tmChg;
    localtime_r(&S.priceChanged, &tmChg);
    snprintf(head, sizeof(head), "%s since %02d:%02d", S.name,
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

  if (view.id == V_RADAR) {
    putL(3, TITLE_Y, C_TEXT, 1, "Radar");
    snprintf(head, sizeof(head), "%u target%s", (unsigned)radarCount,
             radarCount == 1 ? "" : "s");
    putR(CONT_W - 2, TITLE_Y, C_DIM, 1, head);
    drawRadarView();
  } else if (view.id == V_WETTE) {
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
        y += 44;
      }
    }
    if (!any) putL(3, TITLE_Y + 6, C_DIM, 1, "no forecast yet");
  } else {
    // chart views
    putL(3, TITLE_Y, C_TEXT, 1, view.label);
    if (view.n >= 2) {
      // high/low of the period shown (without margin) next to the curve
      snprintf(head, sizeof(head), "%.3f", view.rawMax / 1000.0f);
      putR(CHART_X + CHART_W, RANGE_HI_Y, C_DIM, 1, head);
      snprintf(head, sizeof(head), "%.3f", view.rawMin / 1000.0f);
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

  // status line
  putL(3, STATUS_Y, stale ? C_WARN : C_DIM, 1, st.status);
  if (st.failStreak > 0) {
    snprintf(head, sizeof(head), "x%lu", (unsigned long)st.failStreak);
    putL(3 + 8 * 6, STATUS_Y, C_WARN, 1, head);
  }

  int32_t remain = (int32_t)(st.nextPollAt - millis()) / 1000;
  if (remain < 0) remain = 0;
  snprintf(head, sizeof(head), "%ld:%02ld",
           (long)(remain / 60), (long)(remain % 60));
  putR(CONT_W - 2, STATUS_Y, C_DIM, 1, head);

  if (overview) drawAmpelOverview();   // one bar for all stations
  else          drawAmpel();

  tft.drawRGBBitmap(0, 0, cv->getBuffer(), SCR_W, SCR_H);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== Tank monitor standalone ===");

  for (uint8_t i = 0; i < STATION_COUNT; i++) {
    sta[i].id   = STA_IDS[i];
    sta[i].name = STA_NAMES[i];
    Serial.printf("Station %u: %s (%s)\n", (unsigned)i, sta[i].name, sta[i].id);
  }

  pinMode(PIN_CS, OUTPUT);
  digitalWrite(PIN_CS, HIGH);
  SPI.begin(PIN_SCK, -1, PIN_MOSI, PIN_CS);   // the display is write-only
  tft.initR(INITR_BLACKTAB);
  tft.setSPISpeed(20000000);
  tft.setRotation(0);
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
  setStatus("START");
  st.nextPollAt = millis();
  draw();

  storageBegin();

  // First show what is known without the network: the last stored price
  // and its curve are ready once the file system is read.
  viewRebuild();
  updatePercentile();
  updatePercentileFixed();
  draw();

  if (connectWifi()) netOnline();

  fcWarmStart();   // build the forecast model from the raw history
  viewRebuild();   // the time axes are only right with a synced clock
  overviewRefresh();   // the start view is the overview: fill its values now
}

static bool     webUp     = false;

// Everything that has to happen once when the device is online for the
// first time. If the connection fails at boot, the WiFi watch starts the
// web server later.
static void netOnline() {
  if (webUp) return;
  webUp = true;

  syncTime();
  rebuildToday();
  time_t now = time(nullptr);
  if (now > 1700000000) appendRecord(0, 0, FLAG_RESTART, now);
  webBegin();
}

// The device runs for weeks. If the WiFi drops, it has to come back by
// itself.
static void wifiWatch() {
  static uint32_t last = 0;
  static bool wasUp = true;

  if (millis() - last < 15000UL) return;
  last = millis();

  bool up = (WiFi.status() == WL_CONNECTED);
  if (up) netOnline();                 // start the web server if needed
  if (up != wasUp) {
    wasUp = up;
    if (up) Serial.printf("WiFi: back, %s  RSSI %d dBm\n",
                          WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    else    Serial.println("WiFi: connection lost");
  }
  if (!up) WiFi.reconnect();
}

void loop() {
  static uint32_t lastDraw = 0;

  webLoop();
  wifiWatch();
  buttonsUpdate();
  stationDwell();
  radarUpdate();
  applyOutputs();

  if ((int32_t)(millis() - st.nextPollAt) >= 0) {
    setStatus("...");
    draw();
    fetchPrices();
    st.nextPollAt = millis() + POLL_INTERVAL_MS;
    updatePercentileFixed();
    viewRebuild();
    if (overview) overviewRefresh();     // keep 24 h values and colors current
    lastDraw = 0;
  }

  // Radar view and the blinking error foot need a faster pace than the
  // countdown; nothing is redrawn without a reason.
  uint32_t period = DISPLAY_REFRESH_MS;
#if EINMESSEN
  period = 400;                      // calibration mode: read the voltage live
#endif
  if (view.id == V_RADAR) period = 250;
  else if (overview && selSta != curSta) period = 150;   // dwell bar is running
  else if (st.failStreak >= 2 || !cur().havePrice) period = 500;

  if (redrawNow || millis() - lastDraw >= period || lastDraw == 0) {
    redrawNow = false;
    lastDraw = millis();
    draw();
  }

  delay(20);
}

// ---------------------------------------------------------------- Storage

static uint8_t crc8(const uint8_t *p, size_t n) {
  uint8_t c = 0;
  for (size_t i = 0; i < n; i++) c ^= p[i];
  return c;
}

static uint32_t dayStart(time_t t) {
  struct tm tmT;
  localtime_r(&t, &tmT);
  tmT.tm_hour = 0; tmT.tm_min = 0; tmT.tm_sec = 0;
  return (uint32_t)mktime(&tmT);
}

// Keeps the raw file below the limit: the older half is dropped.
static void rawRotateIfNeeded() {
  File f = LittleFS.open(RAW_PATH, "r");
  if (!f) return;
  size_t sz = f.size();
  if (sz <= RAW_MAX_BYTES) { f.close(); return; }

  Serial.printf("Storage: rotating (%u bytes)\n", (unsigned)sz);
  size_t keepFrom = (sz / 2) - ((sz / 2) % sizeof(PriceRecord));
  f.seek(keepFrom);

  File tmp = LittleFS.open("/prices.tmp", "w");
  if (!tmp) { f.close(); return; }

  uint8_t buf[512];
  while (f.available()) {
    size_t n = f.read(buf, sizeof(buf));
    tmp.write(buf, n);
  }
  f.close();
  tmp.close();

  LittleFS.remove(RAW_PATH);
  LittleFS.rename("/prices.tmp", RAW_PATH);
}

static bool appendRecord(uint8_t s, uint16_t price, uint8_t flags, time_t ts) {
  if (!store.ready || s >= STATION_COUNT) return false;

  PriceRecord r;
  r.ts    = (uint32_t)ts;
  r.price = price;
  r.flags = (uint8_t)((flags & ~FLAG_STATION_MASK) | (s & FLAG_STATION_MASK));
  r.crc   = crc8((const uint8_t *)&r, sizeof(r) - 1);

  File f = LittleFS.open(RAW_PATH, "a");
  if (!f) { Serial.println("Storage: open failed"); return false; }
  size_t n = f.write((const uint8_t *)&r, sizeof(r));
  f.close();

  if (n != sizeof(r)) { Serial.println("Storage: incomplete write"); return false; }

  store.rawCount++;
  sta[s].lastWrite = ts;
  return true;
}

static void dailyFlush(uint8_t s) {
  Station &S = sta[s];
  if (S.curCnt == 0 || S.curDay == 0) return;

  DailyRecord d;
  d.day     = S.curDay;
  d.minP    = S.curMin;
  d.maxP    = S.curMax;
  d.count   = S.curCnt;
  d.station = s;
  d.crc     = crc8((const uint8_t *)&d, sizeof(d) - 1);

  File f = LittleFS.open(DAILY_PATH, "a");
  if (f) {
    f.write((const uint8_t *)&d, sizeof(d));
    f.close();
    Serial.printf("Daily value %s: %u min=%.3f max=%.3f n=%u\n", S.name,
                  (unsigned)d.day, d.minP / 1000.0f, d.maxP / 1000.0f, d.count);
  }

  S.curMin = 0xFFFF;
  S.curMax = 0;
  S.curCnt = 0;
}

static void dailyUpdate(uint8_t s, uint16_t price, time_t ts) {
  if (ts < 1700000000 || s >= STATION_COUNT) return;   // clock not synced yet
  Station &S = sta[s];
  uint32_t day = dayStart(ts);
  if (S.curDay != 0 && day != S.curDay) dailyFlush(s);
  S.curDay = day;

  if (price < S.curMin) S.curMin = price;
  if (price > S.curMax) S.curMax = price;
  S.curCnt++;
}

// Read the last valid record per station, so the prices survive a reboot.
// One pass backwards until all are found.
static void loadLastAll() {
  File f = LittleFS.open(RAW_PATH, "r");
  if (!f) return;

  size_t sz = f.size();
  store.rawCount = sz / sizeof(PriceRecord);
  uint8_t missing = STATION_COUNT;
  bool have[STATION_COUNT] = {false};

  // Read at most LOADLAST_MAX records backwards: a station without data
  // (new in config.h) would otherwise seek through the whole file.
  const size_t LOADLAST_MAX = 3000;
  size_t stop = store.rawCount > LOADLAST_MAX ? store.rawCount - LOADLAST_MAX : 0;

  for (size_t i = store.rawCount; i > stop && missing > 0; i--) {
    f.seek((i - 1) * sizeof(PriceRecord));
    PriceRecord r;
    if (f.read((uint8_t *)&r, sizeof(r)) != sizeof(r)) break;
    if (r.crc != crc8((const uint8_t *)&r, sizeof(r) - 1)) continue;
    if (r.flags & FLAG_HEARTBEAT) continue;
    if (r.price == 0) continue;
    uint8_t s = r.flags & FLAG_STATION_MASK;
    if (s >= STATION_COUNT || have[s]) continue;
    have[s] = true;
    missing--;
    sta[s].diesel       = r.price / 1000.0f;
    sta[s].havePrice    = true;
    sta[s].open         = true;   // until the first fetch knows better
    sta[s].priceChanged = (time_t)r.ts;
    sta[s].lastWrite    = (time_t)r.ts;
    Serial.printf("Storage: %s last price %.3f\n", sta[s].name, sta[s].diesel);
  }

  f.close();
}

// Self-healing at boot: remove broken daily entries and those from 1970
static void dailyPurgeInvalid() {
  File f = LittleFS.open(DAILY_PATH, "r");
  if (!f) return;
  size_t cnt = f.size() / sizeof(DailyRecord);
  File tmp = LittleFS.open("/daily.tmp", "w");
  if (!tmp) { f.close(); return; }
  bool dirty = false;
  for (size_t i = 0; i < cnt; i++) {
    DailyRecord d;
    f.seek(i * sizeof(DailyRecord));
    if (f.read((uint8_t *)&d, sizeof(d)) != sizeof(d)) break;
    // valid window 2023-2039: also catches negatively wrapped 1970 values
    // (e.g. -3600 -> ~4.29e9)
    bool ok = d.crc == crc8((const uint8_t *)&d, sizeof(d) - 1) &&
              d.day >= 1700000000UL && d.day <= 2200000000UL;
    if (ok) tmp.write((const uint8_t *)&d, sizeof(d));
    else {
      dirty = true;
      Serial.printf("Daily values: dropping invalid entry (day=%u)\n", (unsigned)d.day);
    }
  }
  f.close();
  tmp.close();
  if (dirty) {
    LittleFS.remove(DAILY_PATH);
    LittleFS.rename("/daily.tmp", DAILY_PATH);
  } else {
    LittleFS.remove("/daily.tmp");
  }
}

// ------------------------------------------------- Forecast (Holt-Winters)
// Additive Holt-Winters, season = 24 hours, on hourly means. At every full
// hour the low of the next 24 h and its hour are forecast and logged
// (/forecast.csv). Night hours without data (station closed) are neither
// learned nor forecast.

static int hourOfDay(time_t t) {
  struct tm tmT;
  localtime_r(&t, &tmT);
  return tmT.tm_hour;
}

static void fcHourDone(uint8_t s, uint32_t hStart, float mean) {
  Fc &fc = fcs[s];
  int h = hourOfDay((time_t)hStart);
  fc.hasData[h] = true;
  if (!fc.ready) {
    if (fc.seedHour[h] == 0) { fc.seedHour[h] = mean; fc.seen++; }
    else fc.seedHour[h] = (fc.seedHour[h] + mean) / 2.0f;
    if (fc.seen >= 12) {              // enough hours with data: seed the model
      float sum = 0; uint8_t n = 0;
      for (int i = 0; i < 24; i++) if (fc.seedHour[i] > 0) { sum += fc.seedHour[i]; n++; }
      fc.L = sum / n; fc.T = 0;
      for (int i = 0; i < 24; i++)
        fc.S[i] = (fc.seedHour[i] > 0) ? fc.seedHour[i] - fc.L : 0;
      fc.ready = true;
      Serial.printf("Forecast %s: model ready\n", sta[s].name);
    }
    return;
  }
  float prevL = fc.L;
  fc.L = HW_A * (mean - fc.S[h]) + (1.0f - HW_A) * (fc.L + fc.T);
  fc.T = HW_B * (fc.L - prevL)   + (1.0f - HW_B) * fc.T;
  fc.S[h] = HW_G * (mean - fc.L) + (1.0f - HW_G) * fc.S[h];
}

static bool sameLocalDay(time_t a, time_t b) {
  struct tm ta, tb;
  localtime_r(&a, &ta);
  localtime_r(&b, &tb);
  return ta.tm_yday == tb.tm_yday && ta.tm_year == tb.tm_year;
}

// Remember a forecast for the display: per target day the latest one wins.
static void fcBetStore(uint8_t s, uint16_t low, int8_t hour, time_t target) {
  Fc &fc = fcs[s];
  int i;
  for (i = 0; i < 2; i++)
    if (fc.pred[i].p != 0 && sameLocalDay((time_t)fc.pred[i].ts, target)) break;
  if (i == 2)   // new target day: replace the older slot
    i = (fc.pred[0].ts <= fc.pred[1].ts) ? 0 : 1;
  fc.pred[i].p = low; fc.pred[i].h = hour; fc.pred[i].ts = (uint32_t)target;
}

static void fcForecast(uint8_t s, uint32_t nowTs, uint16_t nowP, bool logIt = true) {
  Fc &fc = fcs[s];
  if (!fc.ready) return;
  float best = 1e9f; int bestH = -1; int bestK = 0;
  int h0 = hourOfDay((time_t)nowTs);
  for (int k = 1; k <= 24; k++) {
    int h = (h0 + k) % 24;
    if (!fc.hasData[h]) continue;    // no forecast for hours without data (station closed)
    float p = fc.L + k * fc.T + fc.S[h];
    if (p < best) { best = p; bestH = h; bestK = k; }
  }
  if (bestH < 0 || best < 500.0f || best > 5000.0f) return;  // plausibility
  fc.lastPredLow = (uint16_t)lroundf(best);
  fc.lastPredHour = (int8_t)bestH;
  fcBetStore(s, fc.lastPredLow, (int8_t)bestH, (time_t)nowTs + (time_t)bestK * 3600);
  if (!logIt) return;   // only update the values shown, log nothing

  ForecastRecord r;
  r.ts = nowTs; r.nowP = nowP;
  r.predLow = fc.lastPredLow; r.predHour = (uint8_t)bestH;
  r.station = s;
  r.crc = crc8((const uint8_t *)&r, sizeof(r) - 1);
  File f = LittleFS.open(FORECAST_PATH, "a");
  if (f) { f.write((const uint8_t *)&r, sizeof(r)); f.close(); }
  Serial.printf("Forecast %s: low %.3f around %02d:00 (now %.3f)\n",
                sta[s].name, best / 1000.0f, bestH, nowP / 1000.0f);
}

static void fcFeed(uint8_t s, uint16_t price, time_t ts, bool live) {
  if (ts < 1700000000 || price == 0 || s >= STATION_COUNT) return;
  Fc &fc = fcs[s];
  uint32_t hs = (uint32_t)(ts - (ts % 3600));
  if (fc.curHour == 0) fc.curHour = hs;
  if (hs != fc.curHour) {
    if (fc.n > 0) fcHourDone(s, fc.curHour, fc.sum / fc.n);
    fc.curHour = hs; fc.sum = 0; fc.n = 0;
    if (live) fcForecast(s, hs, price);   // one forecast every full hour
  }
  fc.sum += price;
  fc.n++;
}

// One-time migration: an old forecast.bin (9 bytes, no station) is taken
// over into forecast2.bin as station 0 and then deleted.
static void fcMigrateOld() {
  if (!LittleFS.exists(FORECAST_OLD_PATH)) return;
  if (LittleFS.exists(FORECAST_PATH)) {
    // both exist: the new format wins, just remove the old one
    LittleFS.remove(FORECAST_OLD_PATH);
    return;
  }
  File fo = LittleFS.open(FORECAST_OLD_PATH, "r");
  File fn = LittleFS.open(FORECAST_PATH, "w");
  if (!fo || !fn) { if (fo) fo.close(); if (fn) fn.close(); return; }
  ForecastRecordV1 o;
  uint32_t n = 0, bad = 0;
  while (fo.read((uint8_t *)&o, sizeof(o)) == sizeof(o)) {
    if (o.crc != crc8((const uint8_t *)&o, sizeof(o) - 1)) { bad++; continue; }
    ForecastRecord r;
    r.ts = o.ts; r.nowP = o.nowP; r.predLow = o.predLow; r.predHour = o.predHour;
    r.station = 0;
    r.crc = crc8((const uint8_t *)&r, sizeof(r) - 1);
    fn.write((const uint8_t *)&r, sizeof(r));
    n++;
  }
  fo.close();
  fn.close();
  LittleFS.remove(FORECAST_OLD_PATH);
  Serial.printf("Forecast: %u forecasts taken over from forecast.bin (%u broken)\n",
                (unsigned)n, (unsigned)bad);
}

// Warm start: replay the raw data, a price is valid per station until the
// next change. One pass through the file, state per station.
static void fcWarmStart() {
  File f = LittleFS.open(RAW_PATH, "r");
  if (!f) return;
  PriceRecord r;
  PriceRecord prev[STATION_COUNT] = {};
  bool havePrev[STATION_COUNT] = {false};
  uint32_t fed = 0;
  while (f.read((uint8_t *)&r, sizeof(r)) == sizeof(r)) {
    if (r.crc != crc8((const uint8_t *)&r, sizeof(r) - 1)) continue;
    if (r.price == 0 || r.ts < 1700000000UL) continue;
    uint8_t s = r.flags & FLAG_STATION_MASK;
    if (s >= STATION_COUNT) continue;
    if (havePrev[s] && r.ts > prev[s].ts && (r.ts - prev[s].ts) < 48UL * 3600UL) {
      // fill the hours in between with the old price
      for (uint32_t t = prev[s].ts - (prev[s].ts % 3600) + 3600; t < r.ts; t += 3600)
        fcFeed(s, prev[s].price, (time_t)(t + 1), false);
    }
    fcFeed(s, r.price, (time_t)r.ts, false);
    prev[s] = r; havePrev[s] = true;
    fed++;
  }
  f.close();
  for (uint8_t s = 0; s < STATION_COUNT; s++)
    Serial.printf("Forecast %s: model %s\n", sta[s].name,
                  fcs[s].ready ? "ready" : "still collecting");
  Serial.printf("Forecast: warm start with %u records\n", (unsigned)fed);

  // Replay the logged forecasts, so the display knows the latest one per
  // target day after a reboot.
  File fb = LittleFS.open(FORECAST_PATH, "r");
  if (fb) {
    ForecastRecord fr;
    while (fb.read((uint8_t *)&fr, sizeof(fr)) == sizeof(fr)) {
      if (fr.crc != crc8((const uint8_t *)&fr, sizeof(fr) - 1)) continue;
      if (fr.ts < 1700000000UL || fr.predLow == 0 || fr.predHour > 23) continue;
      if (fr.station >= STATION_COUNT) continue;
      int h0 = hourOfDay((time_t)fr.ts);
      int k = (((int)fr.predHour - h0 + 23) % 24) + 1;   // 1..24 hours ahead
      fcBetStore(fr.station, fr.predLow, (int8_t)fr.predHour,
                 (time_t)fr.ts + (time_t)k * 3600);
    }
    fb.close();
  }
}

static void storageBegin() {
  if (!LittleFS.begin(true)) {
    Serial.println("Storage: LittleFS not available");
    store.ready = false;
    return;
  }
  store.ready = true;

  rawRotateIfNeeded();
  dailyPurgeInvalid();
  fcMigrateOld();

  File f = LittleFS.open(RAW_PATH, "r");
  size_t sz = f ? f.size() : 0;
  if (f) f.close();
  store.rawCount = sz / sizeof(PriceRecord);

  Serial.printf("Storage: %u records (%u bytes), %u bytes free\n",
                (unsigned)store.rawCount, (unsigned)sz,
                (unsigned)(LittleFS.totalBytes() - LittleFS.usedBytes()));

  loadLastAll();
}

// ---------------------------------------------------------- Building views

static void viewClear(const char *label, bool two) {
  memset(view.lo, 0, sizeof(view.lo));
  memset(view.hi, 0, sizeof(view.hi));
  view.n = 0;
  view.minY = 0xFFFF;
  view.maxY = 0;
  view.twoLines = two;
  strncpy(view.label, label, sizeof(view.label) - 1);
  view.label[sizeof(view.label) - 1] = '\0';
}

static void viewPut(uint8_t col, uint16_t p) {
  if (col >= CHART_W || p == 0) return;
  if (view.hi[col] == 0) { view.hi[col] = p; view.lo[col] = p; }
  else {
    if (p > view.hi[col]) view.hi[col] = p;
    if (p < view.lo[col]) view.lo[col] = p;
  }
  if (p < view.minY) view.minY = p;
  if (p > view.maxY) view.maxY = p;
}

// margin above and below, so the curve does not stick to the frame
static void viewPad() {
  view.rawMin = view.minY;
  view.rawMax = view.maxY;
  if (view.maxY <= view.minY) {
    if (view.maxY == 0) return;
    view.minY = (view.minY > 10) ? view.minY - 10 : 0;
    view.maxY += 10;
    return;
  }
  uint16_t pad = (view.maxY - view.minY) / 10;
  if (pad < 2) pad = 2;
  view.minY = (view.minY > pad) ? view.minY - pad : 0;
  view.maxY += pad;
}

// 24h: read the raw data, map the step function to columns
static void build24h() {
  viewClear("24h", false);
  view.ticks = 4;              // 6-hour grid
  view.n = CHART_W;

  time_t now = time(nullptr);
  time_t from = now - 24 * 3600;

  File f = LittleFS.open(RAW_PATH, "r");
  if (!f) return;

  size_t cnt = f.size() / sizeof(PriceRecord);
  PriceRecord r;
  uint16_t lastBefore = 0;

  for (size_t i = 0; i < cnt; i++) {
    f.seek(i * sizeof(PriceRecord));
    if (f.read((uint8_t *)&r, sizeof(r)) != sizeof(r)) break;
    if (r.crc != crc8((const uint8_t *)&r, sizeof(r) - 1)) continue;
    if (r.price == 0) continue;
    if ((r.flags & FLAG_STATION_MASK) != curSta) continue;

    if ((time_t)r.ts < from) { lastBefore = r.price; continue; }

    int col = (int)(((int64_t)r.ts - from) * (CHART_W - 1) / (24 * 3600));
    if (col < 0) col = 0;
    if (col >= CHART_W) col = CHART_W - 1;
    viewPut((uint8_t)col, r.price);
  }
  f.close();

  // fill gaps: a price is valid until the next change
  uint16_t carry = lastBefore;
  for (uint8_t i = 0; i < CHART_W; i++) {
    if (view.hi[i] != 0) carry = view.hi[i];
    else if (carry != 0) viewPut(i, carry);
  }
  viewPad();
}

// Load the daily aggregates of a station (including the running day), the
// last maxN in order of time. The file mixes stations, so read backwards
// until there are enough hits; it is small (12 bytes per day and station).
static uint8_t loadDaily(uint8_t s, DailyRecord *out, uint8_t maxN) {
  if (s >= STATION_COUNT || maxN == 0) return 0;
  uint8_t n = 0;

  // The running day is not written yet. Only draw it after a few readings,
  // otherwise the day just begun looks like a price drop.
  const Station &S = sta[s];
  bool today = (S.curCnt >= 3 && S.curDay != 0);
  uint8_t fromFile = today ? (uint8_t)(maxN - 1) : maxN;

  if (fromFile > 0 && LittleFS.exists(DAILY_PATH)) {
    File f = LittleFS.open(DAILY_PATH, "r");
    if (f) {
      size_t cnt = f.size() / sizeof(DailyRecord);
      for (size_t i = cnt; i > 0 && n < fromFile; i--) {
        f.seek((i - 1) * sizeof(DailyRecord));
        DailyRecord d;
        if (f.read((uint8_t *)&d, sizeof(d)) != sizeof(d)) break;
        if (d.crc != crc8((const uint8_t *)&d, sizeof(d) - 1)) continue;
        if (d.station != s) continue;
        out[n++] = d;                        // backwards, reversed below
      }
      f.close();
      for (uint8_t a = 0, b = n ? n - 1 : 0; a < b; a++, b--) {
        DailyRecord t = out[a]; out[a] = out[b]; out[b] = t;
      }
    }
  }

  if (today && n < maxN) {
    DailyRecord d;
    d.day = S.curDay; d.minP = S.curMin; d.maxP = S.curMax;
    d.count = S.curCnt; d.station = s; d.crc = 0;
    out[n++] = d;
  }
  return n;
}

static void buildDays(uint8_t days, const char *label) {
  viewClear(label, true);
  view.ticks = (days <= 7) ? days : (days / 7);   // days or weeks
  static DailyRecord buf[128];
  uint8_t n = loadDaily(curSta, buf, days);
  if (n == 0) return;

  view.n = n;
  for (uint8_t i = 0; i < n; i++) {
    viewPut(i, buf[i].minP);
    viewPut(i, buf[i].maxP);
  }
  viewPad();
}

// Forecast view: expected price curve of the next 24 h from the model
static void buildWette() {
  Fc &fc = fcs[curSta];
  if (!fc.ready) { viewClear("Learning", false); return; }

  int h0 = hourOfDay(time(nullptr));
  float best = 1e9f; int bestH = -1;
  static uint16_t curve[24];
  for (int k = 1; k <= 24; k++) {
    int h = (h0 + k) % 24;
    float p = fc.hasData[h] ? fc.L + k * fc.T + fc.S[h] : 0;
    curve[k - 1] = (p > 500.0f && p < 5000.0f) ? (uint16_t)lroundf(p) : 0;
    if (curve[k - 1] && p < best) { best = p; bestH = h; }
  }
  if (bestH < 0) { viewClear("Learning", false); return; }

  // for the display and the web page
  fc.lastPredLow  = (uint16_t)lroundf(best);
  fc.lastPredHour = (int8_t)bestH;

  viewClear("Forecast", false);
  view.ticks = 4;   // 6-hour grid
  uint8_t colsPer = CHART_W / 24;
  for (int k = 0; k < 24; k++)
    for (uint8_t c = 0; c < colsPer; c++)
      viewPut((uint8_t)(k * colsPer + c), curve[k]);
  view.n = (uint8_t)(24 * colsPer);
  viewPad();
}

static void viewRebuild() {
  switch (view.id) {
    case V_24H:   build24h();               break;
    case V_7D:    buildDays(7,  "7 days");  break;
    case V_14D:   buildDays(14, "14 days"); break;
    case V_30D:   buildDays(30, "30 days"); break;
    case V_WETTE: buildWette();             break;
    // the radar view draws live, it needs no curve buffer
    case V_RADAR: viewClear("Radar", false); break;
    default:      build24h();               break;
  }
  view.builtAt = millis();
  updatePercentile();
  updatePercentileFixed();   // the level window depends on the view
}

static void viewNext() {
  view.id = (view.id + 1) % VIEW_COUNT;
  burnShift = (burnShift + 1) % 3;
  viewRebuild();
}

// ------------------------------------------------------------- Percentile

// Percentile within the period shown
static void updatePercentile() {
  pctNow = -1;
  if (!cur().havePrice || view.n < 2) return;
  if (view.rawMax <= view.rawMin) return;

  uint16_t c = (uint16_t)lroundf(cur().diesel * 1000.0f);
  if (c < view.rawMin) c = view.rawMin;
  if (c > view.rawMax) c = view.rawMax;
  pctNow = (int8_t)(((uint32_t)(c - view.rawMin) * 100) /
                    (view.rawMax - view.rawMin));
}

// ------------------------------------------------------------- Web server

static WebServer server(80);

static void isoTime(time_t t, char *out, size_t n) {
  struct tm tmT;
  localtime_r(&t, &tmT);
  strftime(out, n, "%Y-%m-%dT%H:%M:%S", &tmT);
}

static void handleRawCsv() {
  // optional filter: /raw.csv?h=24 returns only the last 24 hours
  time_t from = 0;
  if (server.hasArg("h")) {
    long hrs = server.arg("h").toInt();
    if (hrs > 0) from = time(nullptr) - hrs * 3600;
  }

  server.sendHeader("Content-Disposition", "attachment; filename=\"raw.csv\"");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/csv", "");
  server.sendContent("timestamp;station;price;flags\n");

  File f = LittleFS.open(RAW_PATH, "r");
  if (!f) { server.sendContent(""); return; }

  String chunk;
  chunk.reserve(2048);
  char ts[24], line[64];
  PriceRecord r;

  while (f.read((uint8_t *)&r, sizeof(r)) == sizeof(r)) {
    if (r.crc != crc8((const uint8_t *)&r, sizeof(r) - 1)) continue;
    if (from > 0 && (time_t)r.ts < from) continue;
    isoTime((time_t)r.ts, ts, sizeof(ts));
    snprintf(line, sizeof(line), "%s;%u;%.3f;%u\n",
             ts, r.flags & FLAG_STATION_MASK, r.price / 1000.0f, r.flags >> 4);
    chunk += line;
    if (chunk.length() > 1800) { server.sendContent(chunk); chunk = ""; }
  }
  f.close();
  if (chunk.length()) server.sendContent(chunk);
  server.sendContent("");
}

static void handleDailyCsv() {
  server.sendHeader("Content-Disposition", "attachment; filename=\"daily.csv\"");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/csv", "");
  server.sendContent("date;station;min;max;count\n");

  File f = LittleFS.open(DAILY_PATH, "r");
  String chunk;
  chunk.reserve(1024);
  char ts[24], line[80];
  DailyRecord d;

  if (f) {
    while (f.read((uint8_t *)&d, sizeof(d)) == sizeof(d)) {
      if (d.crc != crc8((const uint8_t *)&d, sizeof(d) - 1)) continue;
      isoTime((time_t)d.day, ts, sizeof(ts));
      snprintf(line, sizeof(line), "%.10s;%u;%.3f;%.3f;%u\n",
               ts, d.station, d.minP / 1000.0f, d.maxP / 1000.0f, d.count);
      chunk += line;
      if (chunk.length() > 800) { server.sendContent(chunk); chunk = ""; }
    }
    f.close();
  }
  if (chunk.length()) server.sendContent(chunk);
  server.sendContent("");
}

// log of the hourly forecasts
static void handleForecastCsv() {
  server.sendHeader("Content-Disposition", "attachment; filename=\"forecast.csv\"");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/csv", "");
  server.sendContent("timestamp;price_now;forecast_low;forecast_hour;station\n");

  File f = LittleFS.open(FORECAST_PATH, "r");
  if (!f) { server.sendContent(""); return; }

  String chunk;
  chunk.reserve(2048);
  char ts[24], line[80];
  ForecastRecord r;
  while (f.read((uint8_t *)&r, sizeof(r)) == sizeof(r)) {
    if (r.crc != crc8((const uint8_t *)&r, sizeof(r) - 1)) continue;
    isoTime((time_t)r.ts, ts, sizeof(ts));
    snprintf(line, sizeof(line), "%s;%.3f;%.3f;%u;%u\n",
             ts, r.nowP / 1000.0f, r.predLow / 1000.0f, r.predHour, r.station);
    chunk += line;
    if (chunk.length() > 1800) { server.sendContent(chunk); chunk = ""; }
  }
  f.close();
  if (chunk.length()) server.sendContent(chunk);
  server.sendContent("");
}

// station index from ?s=N, otherwise the station on the display
static uint8_t argStation() {
  if (server.hasArg("s")) {
    long s = server.arg("s").toInt();
    if (s >= 0 && s < STATION_COUNT) return (uint8_t)s;
  }
  return curSta;
}

// Learned daily curve as the model sees it. /model.csv?s=N selects the station.
static void handleModelCsv() {
  const Fc &fc = fcs[argStation()];
  server.sendHeader("Content-Disposition", "attachment; filename=\"model.csv\"");
  String out;
  out.reserve(768);
  out += "hour;season_offset;level;trend;has_data\n";
  for (int h = 0; h < 24; h++) {
    char line[64];
    snprintf(line, sizeof(line), "%d;%.4f;%.3f;%.4f;%d\n",
             h, fc.S[h] / 1000.0f, fc.L / 1000.0f, fc.T / 1000.0f,
             fc.hasData[h] ? 1 : 0);
    out += line;
  }
  server.send(200, "text/csv", out);
}

// Cards, canvas charts with scrubbing, light/dark by prefers-color-scheme.
static const char PAGE_HEAD[] PROGMEM = R"HTML(<!doctype html>
<html lang=en><head><meta charset=utf-8>
<meta name=viewport content='width=device-width,initial-scale=1'>
<meta name=color-scheme content='light dark'>
<title>Tank Monitor</title><style>
:root{color-scheme:light dark;
 --page:#f9f9f7;--surface:#fcfcfb;--ink:#0b0b0b;--ink2:#52514e;
 --muted:#898781;--grid:#e1e0d9;--axis:#c3c2b7}
.d_c24{color:#2a78d6}.d_c7{color:#eb6834}.d_c30{color:#1baf7a}
.d_call{color:#eda100}.d_cfc{color:#e87ba4}
@media (prefers-color-scheme:dark){:root{
 --page:#0d0d0d;--surface:#1a1a19;--ink:#ffffff;--ink2:#c3c2b7;
 --muted:#898781;--grid:#2c2c2a;--axis:#383835}
.d_c24{color:#3987e5}.d_c7{color:#d95926}.d_c30{color:#199e70}
.d_call{color:#c98500}.d_cfc{color:#d55181}}
body{font-family:system-ui,-apple-system,"Segoe UI",sans-serif;background:var(--page);
 color:var(--ink);margin:0;padding:1rem;max-width:1100px;margin-inline:auto}
h1{font-size:1.2rem;font-weight:600;color:var(--ink2)}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:.7rem}
.card{background:var(--surface);border-radius:.5rem;padding:.8rem}
.card .l{font-size:.75rem;color:var(--muted)}
.card .v{font-size:1.5rem;font-weight:600;margin-top:.2rem}
.card .u{font-size:.8rem;color:var(--muted)}
.charts{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:.7rem;margin-top:.7rem}
.chart{background:var(--surface);border-radius:.5rem;padding:.8rem}
.chart .t{font-size:.8rem;color:var(--ink2);margin-bottom:.4rem}
.mm{color:var(--muted)}
canvas{width:100%;height:150px;display:block;cursor:crosshair;touch-action:pan-y}
table{border-collapse:collapse;width:100%;margin-top:.7rem;background:var(--surface)}
td{padding:.45rem .8rem;border-bottom:1px solid var(--grid);font-size:.85rem}
td:last-child{text-align:right}
.dot{display:inline-block;width:.6em;height:.6em;border-radius:50%;margin-right:.3em}
#foot{font-size:.8rem;color:var(--muted);margin-top:1rem}
#foot a{color:var(--ink2);display:inline-block;margin-right:1rem}
.nav{display:flex;flex-wrap:wrap;gap:.4rem;margin:0 0 .7rem}
.nav a{padding:.3rem .7rem;border-radius:.4rem;background:var(--surface);
 color:var(--ink2);text-decoration:none;font-size:.85rem}
.nav a.on{background:var(--ink2);color:var(--page)}
.ov{margin:0 0 .7rem}.ov td:last-child{text-align:left}
.ov td{text-align:right}.ov td:first-child{text-align:left}
.ov tr.on td{font-weight:600}.ov .lo{color:#1baf7a}
.ov a{color:inherit;text-decoration:none}
</style></head><body>)HTML";

// Canvas charts with scrubbing. On mobile touch-action:pan-y (CSS) keeps
// vertical scrolling, horizontal drags come to us; setPointerCapture keeps
// the pointer stream from breaking off.
static const char PAGE_JS[] PROGMEM = R"HTML(<script>
const P=t=>t.trim().split('\n').slice(1).filter(l=>l).map(l=>l.split(';'));
const $=id=>document.getElementById(id);
const DK=matchMedia('(prefers-color-scheme: dark)');
const CC={c24:['#2a78d6','#3987e5'],c7:['#eb6834','#d95926'],c30:['#1baf7a','#199e70'],
 call:['#eda100','#c98500'],cfc:['#e87ba4','#d55181']};
const CH={grid:['#e1e0d9','#2c2c2a'],muted:['#898781','#898781'],
 ink:['#0b0b0b','#ffffff'],page:['#f9f9f7','#0d0d0d']};
const mode=()=>DK.matches?1:0;
const D={};
function draw(id,hl){
 const d=D[id];if(!d)return;
 const cv=$(id),m=mode(),col=CC[id][m];
 const dpr=devicePixelRatio||1,w=cv.clientWidth,h=cv.clientHeight;
 cv.width=w*dpr;cv.height=h*dpr;
 const g=cv.getContext('2d');g.scale(dpr,dpr);g.clearRect(0,0,w,h);
 g.font='10px system-ui';
 const pts=d.pts,vs=pts.flatMap(p=>d.two?[p[1],p[2]]:[p[1]]).filter(Number.isFinite);
 if(vs.length<2){g.fillStyle=CH.muted[m];g.fillText('no data yet',8,h/2);return;}
 let lo=Math.min(...vs),hi=Math.max(...vs);
 $('mm_'+id).textContent=' min '+lo.toFixed(d.dec)+' / max '+hi.toFixed(d.dec);
 const pad=(hi-lo)/10||0.01;lo-=pad;hi+=pad;
 const PL=4,PR=42,PT=6,PB=16,iw=w-PL-PR,ih=h-PT-PB;
 const X=i=>PL+iw*i/((pts.length-1)||1),Y=v=>PT+ih*(1-(v-lo)/(hi-lo));
 g.strokeStyle=CH.grid[m];g.fillStyle=CH.muted[m];g.lineWidth=1;
 for(let k=0;k<=4;k++){const y=PT+ih*k/4;
  g.beginPath();g.moveTo(PL,y);g.lineTo(PL+iw,y);g.stroke();
  g.fillText((hi-(hi-lo)*k/4).toFixed(d.dec),PL+iw+4,y+4);}
 const cols=Math.max(2,Math.min(pts.length-1,6));
 for(let k=1;k<cols;k++){const x=PL+iw*k/cols;
  g.beginPath();g.moveTo(x,PT);g.lineTo(x,PT+ih);g.stroke();}
 const line=(ki,al)=>{g.strokeStyle=col;g.globalAlpha=al;g.lineWidth=2;g.lineJoin='round';
  g.beginPath();let pen=false;
  pts.forEach((p,i)=>{const v=p[ki];
   if(!Number.isFinite(v)){pen=false;return;}
   const x=X(i),y=Y(v);pen?g.lineTo(x,y):g.moveTo(x,y);pen=true;});
  g.stroke();g.globalAlpha=1;};
 if(d.two)line(2,.45);
 line(1,1);
 g.fillStyle=CH.muted[m];
 g.fillText(pts[0][0],PL,h-3);
 const le=String(pts[pts.length-1][0]);
 g.fillText(le,PL+iw-g.measureText(le).width,h-3);
 cv._h={X,Y};
 if(hl!=null)tip(cv,g,d,hl,m,col,w);
}
function tip(cv,g,d,i,m,col,w){
 const p=d.pts[i];if(!p)return;
 const x=cv._h.X(i);
 g.strokeStyle=CH.muted[m];g.lineWidth=1;
 g.beginPath();g.moveTo(x,4);g.lineTo(x,cv.clientHeight-16);g.stroke();
 for(const ki of d.two?[1,2]:[1]){
  if(!Number.isFinite(p[ki]))continue;
  g.fillStyle=col;g.beginPath();g.arc(x,cv._h.Y(p[ki]),4,0,7);g.fill();}
 let txt=p[0]+'  '+(+p[1]).toFixed(d.dec);
 if(d.two&&Number.isFinite(p[2]))txt+=' / '+(+p[2]).toFixed(d.dec);
 g.font='11px system-ui';
 const tw=g.measureText(txt).width,bx=Math.min(Math.max(x-tw/2,4),w-tw-8);
 g.fillStyle=CH.page[m];g.fillRect(bx-4,0,tw+8,16);
 g.fillStyle=CH.ink[m];g.fillText(txt,bx,12);
}
function scrub(ev){
 const cv=ev.target,d=D[cv.id];if(!d||!cv._h)return;
 const r=cv.getBoundingClientRect(),mx=ev.clientX-r.left;
 let best=-1,bd=1e9;
 d.pts.forEach((p,i)=>{if(!Number.isFinite(p[1]))return;
  const dd=Math.abs(cv._h.X(i)-mx);if(dd<bd){bd=dd;best=i;}});
 draw(cv.id,best<0||bd>40?null:best);
}
function hook(id){
 const cv=$(id);
 cv.onpointerdown=e=>{cv.setPointerCapture(e.pointerId);scrub(e);};
 cv.onpointermove=scrub;
 cv.onpointerup=cv.onpointercancel=cv.onpointerleave=()=>draw(id);
}
function rebuild(){for(const id in D)draw(id);}
async function go(){try{
 const raw=P(await (await fetch('/raw.csv?h=24')).text()).filter(r=>+r[2]>0&&+r[1]===S);
 D.c24={pts:raw.map(r=>[r[0].slice(11,16),+r[2]]),dec:3,two:0};
 const d=P(await (await fetch('/daily.csv')).text()).filter(r=>+r[1]===S).map(r=>[r[0].slice(5,10),+r[2],+r[3]]);
 D.c7={pts:d.slice(-7),dec:3,two:1};
 D.c30={pts:d.slice(-30),dec:3,two:1};
 D.call={pts:d,dec:3,two:1};
 const f=P(await (await fetch('/forecast.csv')).text()).filter(r=>(+(r[4]||0))===S);
 D.cfc={pts:f.map(r=>[r[0].slice(5,16).replace('T',' '),+r[2],+r[1]]),dec:3,two:1};
 for(const id in D)hook(id);
 rebuild();
}catch(e){$('mm_c24').textContent='Error: '+e;}}
go();
addEventListener('resize',rebuild);
DK.addEventListener('change',rebuild);
</script></body></html>)HTML";

// Start page. /?s=N shows cards and curves of station N, default is the
// station on the display. Above it always the overview of all stations.
static void handleRoot() {
  uint8_t s = argStation();
  const Station &S = sta[s];
  const Fc &fc = fcs[s];
  time_t now = time(nullptr);

  char ts[16] = "-";
  if (S.priceChanged > 0) {
    struct tm tmChg;
    localtime_r(&S.priceChanged, &tmChg);
    snprintf(ts, sizeof(ts), "%02d:%02d", tmChg.tm_hour, tmChg.tm_min);
  }

  // forecasts per target day for the cards (same logic as the display)
  char vHeute[12] = "-", uHeute[20] = "", vMorgen[12] = "-", uMorgen[20] = "";
  for (int i = 0; i < 2; i++) {
    if (fc.pred[i].p == 0 || fc.pred[i].h < 0) continue;
    time_t tp = (time_t)fc.pred[i].ts;
    if (sameLocalDay(tp, now)) {
      snprintf(vHeute, sizeof(vHeute), "%.3f", fc.pred[i].p / 1000.0f);
      snprintf(uHeute, sizeof(uHeute), "around %02d:00", (int)fc.pred[i].h);
    } else if (sameLocalDay(tp, now + 86400)) {
      snprintf(vMorgen, sizeof(vMorgen), "%.3f", fc.pred[i].p / 1000.0f);
      snprintf(uMorgen, sizeof(uMorgen), "around %02d:00", (int)fc.pred[i].h);
    }
  }

  // Level of the requested station: the display values if it is the
  // station on the display, otherwise computed with the same window.
  Ampel a;
  if (s == curSta) a = amp;
  else ampelCompute(s, amp.days, a);

  const char *ampC = "#898781";
  char ampT[24] = "off";
  if (a.pct >= 0) {
    float t = (float)a.pct / 100.0f;
    if (t < a.medT) {
      ampC = "#0ca30c"; snprintf(ampT, sizeof(ampT), "green (%d %%)", (int)a.pct);
    } else if (t < a.redT) {
      ampC = "#fab219"; snprintf(ampT, sizeof(ampT), "yellow (%d %%)", (int)a.pct);
    } else {
      ampC = "#d03b3b"; snprintf(ampT, sizeof(ampT), "red (%d %%)", (int)a.pct);
    }
  }

  // cheapest open station for the overview
  int cheapest = -1;
  for (uint8_t i = 0; i < STATION_COUNT; i++) {
    if (!sta[i].havePrice || !sta[i].open) continue;
    if (cheapest < 0 || sta[i].diesel < sta[cheapest].diesel) cheapest = (int)i;
  }
  uint32_t today = dayStart(now);

  String h;
  h.reserve(12000);
  h += FPSTR(PAGE_HEAD);
  h += "<h1>Tank Monitor &ndash; ";
  h += S.name;
  h += "</h1><div class=nav>";
  for (uint8_t i = 0; i < STATION_COUNT; i++) {
    h += "<a href='/?s=" + String(i) + "'";
    if (i == s) h += " class=on";
    h += ">";
    h += sta[i].name;
    h += "</a>";
  }
  h += "</div>";

  // overview of all stations
  h += "<table class=ov><tr><td>Station</td><td>Diesel</td><td>changed</td>"
       "<td>Low today</td><td>High today</td><td></td></tr>";
  for (uint8_t i = 0; i < STATION_COUNT; i++) {
    const Station &T = sta[i];
    h += "<tr";
    if (i == s) h += " class=on";
    h += "><td><a href='/?s=" + String(i) + "'>";
    h += T.name;
    if (i == curSta) h += " &#9679;";      // station on the display
    h += "</a></td><td";
    if ((int)i == cheapest) h += " class=lo";
    h += ">";
    h += T.havePrice ? String(T.diesel, 3) : String("-.---");
    h += "</td><td>";
    if (T.havePrice && !T.open) h += "closed";
    else if (T.priceChanged > 0) {
      struct tm tmC;
      time_t tc = T.priceChanged;
      localtime_r(&tc, &tmC);
      char b[8];
      snprintf(b, sizeof(b), "%02d:%02d", tmC.tm_hour, tmC.tm_min);
      h += b;
    } else h += "-";
    bool hasToday = T.curCnt > 0 && T.curDay == today;
    h += "</td><td>";
    h += hasToday ? String(T.curMin / 1000.0f, 3) : String("-");
    h += "</td><td>";
    h += hasToday ? String(T.curMax / 1000.0f, 3) : String("-");
    h += "</td><td>";
    if (cheapest >= 0 && (int)i != cheapest && T.havePrice && T.open) {
      h += "+" + String((T.diesel - sta[cheapest].diesel) * 100.0f, 1) + " ct";
    }
    h += "</td></tr>";
  }
  h += "</table>";

  h += "<div class=grid>";
  h += "<div class=card><div class=l>Diesel ";
  h += S.name;
  h += "</div><div class=v>";
  h += S.havePrice ? String(S.diesel, 3) : String("-.---");
  h += " &euro;</div><div class=u>";
  h += (S.havePrice && !S.open) ? "closed, last " : "changed ";
  h += ts;
  h += "</div></div>";

  h += "<div class=card><div class=l>Expected low today</div><div class=v>";
  h += vHeute;
  h += "</div><div class=u>";
  h += uHeute;
  h += "</div></div>";

  h += "<div class=card><div class=l>Expected low tomorrow</div><div class=v>";
  h += vMorgen;
  h += "</div><div class=u>";
  h += uMorgen;
  h += "</div></div>";

  h += "<div class=card><div class=l>Price level (" + String(a.days) + " days, as on the display)</div><div class=v>"
       "<span class=dot style='background:";
  h += ampC;
  h += "'></span>";
  h += ampT;
  h += "</div><div class=u>Median ";
  h += a.med ? String(a.med / 1000.0f, 3) : String("-");
  if (s == curSta) {
    h += " &middot; percentile of the view: ";
    h += (pctNow >= 0) ? String(pctNow) + " %" : String("-");
  }
  h += "</div></div></div>";

  h += "<div class=charts>"
       "<div class=chart><div class=t><b class=d_c24>&#9679;</b> Price changes of the last 24 hours"
       "<span class=mm id=mm_c24></span></div><canvas id=c24></canvas></div>"
       "<div class=chart><div class=t><b class=d_c7>&#9679;</b> 7 days &middot; low bold, high faint"
       "<span class=mm id=mm_c7></span></div><canvas id=c7></canvas></div>"
       "<div class=chart><div class=t><b class=d_c30>&#9679;</b> 30 days &middot; low bold, high faint"
       "<span class=mm id=mm_c30></span></div><canvas id=c30></canvas></div>"
       "<div class=chart><div class=t><b class=d_call>&#9679;</b> All"
       "<span class=mm id=mm_call></span></div><canvas id=call></canvas></div>"
       "<div class=chart><div class=t><b class=d_cfc>&#9679;</b> Forecast &middot; forecast bold, price at that time faint"
       "<span class=mm id=mm_cfc></span></div><canvas id=cfc></canvas></div>"
       "</div>";

  h += "<table><tr><td>Radar</td><td>";
  h += radarPresent
     ? (radarDistCm >= 0 ? String("present (") + radarDistCm + " cm)" : String("present"))
     : String("nobody");
  h += "</td></tr><tr><td>Status</td><td>";
  h += st.status;
  h += "</td></tr><tr><td>Failed fetches in a row</td><td>";
  h += st.failStreak;
  h += "</td></tr><tr><td>Successful fetches</td><td>";
  h += st.okCount;
  h += "</td></tr><tr><td>Records</td><td>";
  h += store.rawCount;
  h += "</td></tr><tr><td>Free storage</td><td>";
  h += String((LittleFS.totalBytes() - LittleFS.usedBytes()) / 1024) + " KB";
  h += "</td></tr><tr><td>Uptime</td><td>";
  h += String(millis() / 60000) + " min";
  h += "</td></tr><tr><td>WiFi</td><td>";
  h += WiFi.SSID() + " (" + String(WiFi.RSSI()) + " dBm)";
  h += "</td></tr></table>";

  h += "<div id=foot><a href='/raw.csv'>raw.csv</a><a href='/daily.csv'>daily.csv</a>"
       "<a href='/forecast.csv'>forecast.csv</a>"
       "<a href='/model.csv?s=" + String(s) + "'>model.csv</a>"
       "<br>Price data: tankerkoenig.de (MTS-K), CC BY 4.0</div>";
  h += "<script>const S=" + String(s) + ";</script>";
  h += FPSTR(PAGE_JS);

  server.send(200, "text/html; charset=utf-8", h);
}

static void webBegin() {
  server.on("/", handleRoot);
  server.on("/raw.csv", handleRawCsv);
  server.on("/daily.csv", handleDailyCsv);
  server.on("/forecast.csv", handleForecastCsv);
  server.on("/model.csv", handleModelCsv);
  server.onNotFound([]() { server.send(404, "text/plain", "not found"); });
  server.begin();
  Serial.printf("Web: http://%s/\n", WiFi.localIP().toString().c_str());
}

static void webLoop() {
  server.handleClient();
}

// ------------------------------------------------------------------ Level
//
// The level bar is drawn directly (drawAmpel above). Here is only the
// computation.

// The window follows the view: 7/14/30 days like the chart, otherwise
// AMPEL_DAYS_LONG. Range = low..high of the window, yellow point = median of
// all daily lows and highs, red starts halfway between median and high.
static void updatePercentileFixed() {
  uint8_t days;
  switch (view.id) {
    case V_7D:  days = 7;  break;
    case V_14D: days = 14; break;
    case V_30D: days = 30; break;
    default:    days = AMPEL_DAYS_LONG; break;
  }
  ampelCompute(curSta, days, amp);
}

// Level values of station s in the window days. For the display with curSta
// (amp), for the web page also for other stations.
static void ampelCompute(uint8_t s, uint8_t days, Ampel &a) {
  a = Ampel();
  a.days = days;
  if (s >= STATION_COUNT || !sta[s].havePrice) return;

  // Range (fill level) from days, median from at least AMPEL_MED_MIN_DAYS:
  // with 7 days a single outlier would be 1/7 of the values.
  uint8_t medDays = days < AMPEL_MED_MIN_DAYS ? AMPEL_MED_MIN_DAYS : days;
  static DailyRecord buf[AMPEL_DAYS_LONG];
  static uint16_t   vals[2 * AMPEL_DAYS_LONG];
  uint8_t n = loadDaily(s, buf, medDays);
  if (n < 3) return;
  uint8_t spanFrom = (n > days) ? (uint8_t)(n - days) : 0;

  uint16_t lo = 0xFFFF, hi = 0, m = 0;
  for (uint8_t i = 0; i < n; i++) {
    if (buf[i].minP == 0 || buf[i].maxP == 0) continue;
    if (i >= spanFrom) {
      if (buf[i].minP < lo) lo = buf[i].minP;
      if (buf[i].maxP > hi) hi = buf[i].maxP;
    }
    vals[m++] = buf[i].minP;
    vals[m++] = buf[i].maxP;
  }
  if (m < 6 || hi <= lo) return;

  // insertion sort is enough: at most 180 values
  for (uint16_t i = 1; i < m; i++) {
    uint16_t v = vals[i]; int16_t j = (int16_t)i - 1;
    while (j >= 0 && vals[j] > v) { vals[j + 1] = vals[j]; j--; }
    vals[j + 1] = v;
  }
  uint16_t med = (uint16_t)(((uint32_t)vals[m / 2 - 1] + vals[m / 2]) / 2);
  a.med = med;
  if (med < lo) med = lo;              // the median can lie outside the range
  if (med > hi) med = hi;

  float medT = (float)(med - lo) / (float)(hi - lo);
  if (medT < 0.10f) medT = 0.10f;      // never let the gradient degenerate
  if (medT > 0.90f) medT = 0.90f;
  a.medT = medT;
  a.redT = medT + (1.0f - medT) * 0.5f;

  uint16_t c = (uint16_t)lroundf(sta[s].diesel * 1000.0f);
  if (c < lo) c = lo;
  if (c > hi) c = hi;
  a.pct = (int8_t)(((uint32_t)(c - lo) * 100) / (hi - lo));
}

// Level for the overview: one shared scale for all stations. lo/hi and the
// median come from the daily values of all stations together. It is filled
// by the cheapest open price: the bar answers "fill up now or wait", not
// "which station".
static void ampelComputeShared(uint8_t days) {
  ampMkt = Ampel();

  uint8_t medDays = days < AMPEL_MED_MIN_DAYS ? AMPEL_MED_MIN_DAYS : days;
  static DailyRecord buf[AMPEL_DAYS_LONG];
  static uint16_t   vals[2 * AMPEL_DAYS_LONG * STATION_COUNT];

  uint16_t lo = 0xFFFF, hi = 0;
  uint16_t m = 0;

  for (uint8_t s = 0; s < STATION_COUNT; s++) {
    if (!sta[s].havePrice) continue;
    uint8_t n = loadDaily(s, buf, medDays);
    if (n < 3) continue;
    uint8_t spanFrom = (n > days) ? (uint8_t)(n - days) : 0;
    for (uint8_t i = 0; i < n; i++) {
      if (buf[i].minP == 0 || buf[i].maxP == 0) continue;
      if (i >= spanFrom) {
        if (buf[i].minP < lo) lo = buf[i].minP;
        if (buf[i].maxP > hi) hi = buf[i].maxP;
      }
      vals[m++] = buf[i].minP;
      vals[m++] = buf[i].maxP;
    }
  }
  if (m < 6 || hi <= lo) return;

  for (uint16_t i = 1; i < m; i++) {
    uint16_t v = vals[i]; int32_t j = (int32_t)i - 1;
    while (j >= 0 && vals[j] > v) { vals[j + 1] = vals[j]; j--; }
    vals[j + 1] = v;
  }
  uint16_t med = (uint16_t)(((uint32_t)vals[m / 2 - 1] + vals[m / 2]) / 2);
  if (med < lo) med = lo;
  if (med > hi) med = hi;

  float medT = (float)(med - lo) / (float)(hi - lo);
  if (medT < 0.10f) medT = 0.10f;
  if (medT > 0.90f) medT = 0.90f;
  float redT = medT + (1.0f - medT) * 0.5f;

  ampMkt.days = days;
  ampMkt.medT = medT;
  ampMkt.redT = redT;
  ampMkt.med  = med;

  // fill level: cheapest open price, otherwise the cheapest known
  int best = -1;
  for (uint8_t s = 0; s < STATION_COUNT; s++) {
    if (!sta[s].havePrice || !sta[s].open) continue;
    if (best < 0 || sta[s].diesel < sta[best].diesel) best = (int)s;
  }
  if (best < 0)
    for (uint8_t s = 0; s < STATION_COUNT; s++) {
      if (!sta[s].havePrice) continue;
      if (best < 0 || sta[s].diesel < sta[best].diesel) best = (int)s;
    }
  if (best < 0) return;

  uint16_t c = (uint16_t)lroundf(sta[best].diesel * 1000.0f);
  if (c < lo) c = lo;
  if (c > hi) c = hi;
  ampMkt.pct = (int8_t)(((uint32_t)(c - lo) * 100) / (hi - lo));
}

// Refresh the overview data per station: low/high of the last 24 h from the
// raw data and the shared level. Called when the overview opens and after
// every fetch, not on every redraw.
static void overviewRefresh() {
  time_t now = time(nullptr);
  time_t from = (now > 1700000000) ? now - 24 * 3600 : 0;

  for (uint8_t i = 0; i < STATION_COUNT; i++) { sta[i].lo24 = 0; sta[i].hi24 = 0; }

  File f = LittleFS.open(RAW_PATH, "r");
  if (f) {
    size_t cnt = f.size() / sizeof(PriceRecord);
    PriceRecord r;
    // backwards until the records are older than 24 h (ts rises monotonically)
    for (size_t i = cnt; i > 0; i--) {
      f.seek((i - 1) * sizeof(PriceRecord));
      if (f.read((uint8_t *)&r, sizeof(r)) != sizeof(r)) break;
      if (r.crc != crc8((const uint8_t *)&r, sizeof(r) - 1)) continue;
      if ((time_t)r.ts < from) break;
      if (r.price == 0) continue;
      uint8_t s = r.flags & FLAG_STATION_MASK;
      if (s >= STATION_COUNT) continue;
      if (sta[s].lo24 == 0 || r.price < sta[s].lo24) sta[s].lo24 = r.price;
      if (r.price > sta[s].hi24) sta[s].hi24 = r.price;
    }
    f.close();
  }

  ampelComputeShared(amp.days);   // shared scale for the overview bar
}

// Comparison color of the current prices: cheapest rank green, next yellow,
// most expensive red. Equal prices share a rank, so red only shows with
// three different prices. Returns RGB565, or 0 without a price.
static uint16_t compareColor(uint8_t s) {
  if (!sta[s].havePrice) return 0;
  uint16_t pi = (uint16_t)lroundf(sta[s].diesel * 1000.0f);

  // rank = number of different prices that are strictly cheaper
  uint8_t rank = 0;
  for (uint8_t j = 0; j < STATION_COUNT; j++) {
    if (!sta[j].havePrice) continue;
    uint16_t pj = (uint16_t)lroundf(sta[j].diesel * 1000.0f);
    if (pj >= pi) continue;
    bool dup = false;                       // counted an equal one already?
    for (uint8_t k = 0; k < j; k++) {
      if (!sta[k].havePrice) continue;
      if ((uint16_t)lroundf(sta[k].diesel * 1000.0f) == pj) { dup = true; break; }
    }
    if (!dup) rank++;
  }
  static const uint16_t COL[3] = { 0x07E0, 0xFFE0, 0xF800 };  // green/yellow/red
  return COL[rank > 2 ? 2 : rank];
}

// K3 marker in the overview: if it rests 3 s on another station than the
// active one, that station becomes active (display, curve and level follow).
static void stationDwell() {
  if (!overview || selSta == curSta) return;
  if (millis() - selSince < 3000) return;
  curSta = selSta;
  viewRebuild();
  redrawNow = true;
  Serial.printf("Overview: %s selected\n", cur().name);
}

// After a reboot min/max of the running day are lost (RAM only). Rebuild
// them per station from the raw data, otherwise today's column collapses.
static void rebuildToday() {
  time_t now = time(nullptr);
  if (now < 1700000000) return;          // no sensible day without NTP
  if (!LittleFS.exists(RAW_PATH)) return;

  uint32_t day = dayStart(now);
  for (uint8_t s = 0; s < STATION_COUNT; s++) {
    sta[s].curDay = day;
    sta[s].curMin = 0xFFFF;
    sta[s].curMax = 0;
    sta[s].curCnt = 0;
  }

  File f = LittleFS.open(RAW_PATH, "r");
  if (!f) return;

  PriceRecord r;
  while (f.read((uint8_t *)&r, sizeof(r)) == sizeof(r)) {
    if (r.crc != crc8((const uint8_t *)&r, sizeof(r) - 1)) continue;
    if (r.price == 0) continue;
    if (dayStart((time_t)r.ts) != day) continue;
    uint8_t s = r.flags & FLAG_STATION_MASK;
    if (s >= STATION_COUNT) continue;
    if (r.price < sta[s].curMin) sta[s].curMin = r.price;
    if (r.price > sta[s].curMax) sta[s].curMax = r.price;
    sta[s].curCnt++;
  }
  f.close();

  for (uint8_t s = 0; s < STATION_COUNT; s++) {
    if (!sta[s].curCnt) continue;
    Serial.printf("Today rebuilt %s: min=%.3f max=%.3f n=%u\n", sta[s].name,
                  sta[s].curMin / 1000.0f, sta[s].curMax / 1000.0f, sta[s].curCnt);
  }
}

// --------------------------------- Buttons K1-K4 (resistor ladder on D4)
//
// Ladder: pull-up to 3V3, each button pulls the node to GND through its own
// resistor.
//   K1        previous view (leaves the overview)
//   K2        next view (leaves the overview)
//   K3        next station (price, curve and level follow; in the overview
//             only the marker moves)
//   K4 short  overview of all stations on/off
//   K4 long   clear the error and fetch now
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
      view.id = (view.id + VIEW_COUNT - 1) % VIEW_COUNT;
      viewRebuild();
      break;
    case K_2:
      overview = false;
      viewNext();
      break;
    case K_3:
      if (overview) {
        // in the overview only mark; taken over after 3 s dwell
        selSta = (uint8_t)((selSta + 1) % STATION_COUNT);
        selSince = millis();
        Serial.printf("Button: marker %s\n", sta[selSta].name);
      } else {
        // in the views switch at once
        curSta = (uint8_t)((curSta + 1) % STATION_COUNT);
        selSta = curSta;
        viewRebuild();                 // curve, percentile and level anew
        Serial.printf("Button: station %s\n", cur().name);
      }
      break;
    case K_4:
      if (longPress) {
        st.failStreak = 0;
        setStatus("RESET");
        st.nextPollAt = millis();      // fetch now
        Serial.println("Button: error cleared, fetching now");
        break;
      }
      overview = !overview;
      if (overview) {                  // start the marker on the active one
        selSta = curSta;
        selSince = millis();
        overviewRefresh();             // fresh 24 h values and level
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
      redrawNow = true;
      if (stable != K_4) keyAction(stable, false);
    } else if (prev == K_4 && !longFired) {
      keyAction(K_4, false);                // K4 short: on release
      redrawNow = true;
    }
  } else if (stable == K_4 && !longFired &&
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
      // view, presence (within 1.5 m) switches the display.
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

// Presence controls the display: on as soon as someone comes within 1.5 m,
// off 20 s after the last contact. masterOn is the main switch above it.
static void applyOutputs() {
  // Until a valid radar frame arrived, the display stays on, otherwise you
  // face a black display and cannot tell whether the device runs or only
  // the wiring is wrong.
  bool want = masterOn && (radarPresent || radarFramesOk == 0);
  if (want != outputsOn) setOutputs(want);
}

