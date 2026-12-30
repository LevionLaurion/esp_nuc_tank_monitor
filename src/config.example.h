// Template for src/config.h: copy, fill in, never commit (it is in .gitignore).

// WiFi. Put your home network first: every network that is not there costs
// its full 12 s at boot.
#define WIFI_SSID      "network"
#define WIFI_PASSWORD  "password"

// Fallbacks, optional. Up to WIFI4_SSID / WIFI4_PASSWORD.
// #define WIFI2_SSID      "second-network"
// #define WIFI2_PASSWORD  "password"

// Key shared with the NUC (TANK_MONITOR_PUSH_KEY in ~/.config/tank-monitor/env).
// It signs every message. At least 16 random characters.
#define PUSH_KEY "at-least-16-random-chars"

// Display brightness 0..255
#define DISP_BRIGHT 255
