// Template for src/config.h: copy, fill in, never commit (it is in .gitignore).

// WiFi. Put your home network first: every network that is not there costs
// its full 12 s at boot.
#define WIFI_SSID      "network"
#define WIFI_PASSWORD  "password"

// Fallbacks, optional. Up to WIFI4_SSID / WIFI4_PASSWORD.
// #define WIFI2_SSID      "second-network"
// #define WIFI2_PASSWORD  "password"

// Free key from https://creativecommons.tankerkoenig.de
#define TANKERKOENIG_APIKEY "your-api-key"

// Stations, up to 10 (one API request). The position is the station index in
// the stored data: append new ones, never reorder. Short ASCII names.
#define STATION_COUNT 3
#define STATION_IDS   { "11111111-1111-1111-1111-111111111111", \
                        "22222222-2222-2222-2222-222222222222", \
                        "33333333-3333-3333-3333-333333333333" }
#define STATION_NAMES { "First", "Second", "Third" }

// Display brightness 0..255
#define DISP_BRIGHT 255
