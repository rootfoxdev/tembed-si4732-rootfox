// Rootfox T-Embed SI4732 firmware v0.7
// Boot splash + icon menu + FM radio + WiFi recon + BLE recon/tracker hunt + Net Radio + About + Power off
// "Tested, not trusted."

#include <Arduino_GFX_Library.h>
#include <SI4735.h>
#include <Wire.h>
#include <WiFi.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#include <Preferences.h>     // saves settings in flash (survives power off)
#include <WebServer.h>       // setup/edit page served to your phone
#include <DNSServer.h>       // captive portal: makes the setup page pop up
#include "Audio.h"           // ESP32-audioI2S: internet radio decoding
#include "rfqr.h"            // QR code generator (same folder)
#include "logo.h"            // Rootfox logo bitmaps (same folder)

// ---------- Pins ----------
#define PIN_POWER_ON 46
#define PIN_LCD_BL   15
#define ENC_A        2
#define ENC_B        1
#define ENC_BTN      0
#define SI_RESET     16
#define I2C_SDA      18
#define I2C_SCL      8
#define AUDIO_MUTE   17
#define FM_FUNCTION  0
#define SPK_BCLK     7    // I2S to the speaker amp (digital audio)
#define SPK_LRC      5
#define SPK_DOUT     6

// ---------- Settings ----------
#define DIRECTION      1     // -1 flips knob direction
#define LONG_PRESS_MS  800   // hold this long = "back"
#define DEFAULT_VOLUME 40    // SI4732 volume range is 0-63
#define DEFAULT_FREQ   10390 // 103.9 MHz, used until a station is saved
#define VOLUME_STEP    2     // volume change per knob click
#define DOUBLE_MS      400   // max gap between two presses for a double-press
#define SAVE_DELAY_MS  5000  // save settings this long after the last change
#define LIST_ROWS      5     // rows visible in WiFi/BLE lists
#define BLE_SCAN_SECS  5     // how long a BLE scan listens
#define BLE_MAX        40    // max BLE devices kept
#define SPLASH_MS      2500  // boot logo time

// ---------- About page ----------
#define FW_VERSION       "v0.7"
#define REPO_URL         "https://github.com/rootfoxdev/tembed-si4732-rootfox"
#define OWNER_INSTAGRAM  "@iamlovepreetsandhu2"
#define OWNER_EMAIL      "lovepreet@rootfox.dev"

// ---------- Rootfox colours (RGB565, sampled from the logo) ----------
#define C_BLACK  0x0000
#define C_RED    0xC905
#define C_CREAM  0xD698
#define C_WHITE  0xFFFF
#define C_GREY   0x8410
#define C_GREEN  0x07E0
#define C_ALERT  0xF800
#define C_AMBER  0xFD20

Arduino_DataBus *bus = new Arduino_ESP32SPI(13, 10, 12, 11, GFX_NOT_DEFINED);
Arduino_GFX *gfx = new Arduino_ST7789(bus, 9, 3, true, 170, 320, 35, 0, 35, 0);
SI4735 rx;
WebServer server(80);
DNSServer dns;
Audio audio;

// ---------- Screens (state machine) ----------
enum Screen {
  MENU, FM_APP,
  WIFI_APP, WIFI_DETAIL, WIFI_CHAN, WIFI_TWIN,
  BLE_APP, BLE_DETAIL, BLE_HUNT,
  NET_SETUP, NET_FAIL, NET_LIST, NET_PLAY, NET_EDITQR, NET_FORGET,
  POWER_CONFIRM,
  OTHER_APP
};
Screen screen = MENU;

const char *items[] = {"FM Radio", "WiFi Scan", "BLE Scan", "Net Radio", "About", "Power off"};
const int itemCount = 6;
int selected = 0;

// ---------- Input state ----------
int lastA;
bool btnState = HIGH;
bool lastReading = HIGH;
unsigned long lastChange = 0;
unsigned long pressStart = 0;
bool longFired = false;
bool pendingClick = false;      // first press of a possible double-press
unsigned long clickTime = 0;

// ---------- Radio state ----------
unsigned long lastSignal = 0;
unsigned long lastRDS = 0;
int snr = 0;
char stationName[12] = "";
enum FmMode { TUNE, VOL };
FmMode fmMode = TUNE;
int fmVolume = DEFAULT_VOLUME;
uint16_t fmFreq = DEFAULT_FREQ;
bool settingsDirty = false;     // something changed that should be saved
unsigned long lastEdit = 0;
Preferences prefs;
int netVolume = 12;             // Net Radio volume, audio library range 0-21

// ---------- WiFi state ----------
const char *wifiActions[] = {"Rescan", "Channels", "Twin check"};
#define WIFI_ACTIONS 3
int wifiCount = 0;
int wifiSel = 0;
int wifiTop = 0;

// ---------- BLE state ----------
enum { TRK_NONE, TRK_FINDMY, TRK_SMARTTAG, TRK_TILE };

struct BleDev {
  char name[21];
  char mac[18];
  int rssi;
  bool hasTx;
  int8_t tx;          // advertised transmit power (dBm)
  int mfr;            // manufacturer (company) ID, -1 if none
  uint8_t addrType;   // 0 = public, anything else = random
  uint8_t appleType;  // Apple "Continuity" message type, 0 if none
  uint16_t appearance;// what the device says it is, 0 if not sent
  uint16_t svc[6];    // 16-bit service UUIDs it advertises
  uint8_t svcCount;
  uint8_t tracker;    // TRK_* value
};
BleDev bleDevs[BLE_MAX];
int bleCount = 0;
int bleSel = 0;
int bleTop = 0;
int bleTrackers = 0;

// Hunt mode
BleDev huntDev;                 // copy of the device being hunted
float huntRssi = 0;             // smoothed signal
float huntPrev = 0;
bool huntHave = false;
unsigned long huntSeen = 0;

// ================= INPUT =================

int readKnob() {
  int a = digitalRead(ENC_A);
  if (a != lastA) {
    lastA = a;
    return (digitalRead(ENC_B) != a) ? DIRECTION : -DIRECTION;
  }
  return 0;
}

// 0 = nothing, 1 = short press, 2 = long press, 3 = double press
// Double-press is only looked for when allowDouble is true (FM screen),
// because it makes single presses wait DOUBLE_MS to be sure.
int readButton(bool allowDouble) {
  bool reading = digitalRead(ENC_BTN);
  if (reading != lastReading) {
    lastChange = millis();
    lastReading = reading;
  }
  // A press must be stable 30 ms; a release 80 ms, so a stiff switch that
  // briefly loses contact mid-hold isn't mistaken for a short press.
  unsigned long need = (reading == HIGH) ? 80 : 30;
  if (millis() - lastChange > need && reading != btnState) {
    btnState = reading;
    if (btnState == LOW) {
      pressStart = millis();
      longFired = false;
    } else if (!longFired) {                        // a short press just ended
      if (!allowDouble) return 1;
      if (pendingClick && millis() - clickTime < DOUBLE_MS) {
        pendingClick = false;
        return 3;                                   // second press in time = double
      }
      pendingClick = true;                          // wait to see if another comes
      clickTime = millis();
    }
  }
  if (btnState == LOW && !longFired && millis() - pressStart > LONG_PRESS_MS) {
    longFired = true;
    pendingClick = false;
    return 2;
  }
  if (pendingClick && btnState == HIGH && millis() - clickTime >= DOUBLE_MS) {
    pendingClick = false;
    return 1;                                       // no second press came = single
  }
  return 0;
}

// Move a highlight through a scrolling list
void listMove(int &sel, int &top, int total, int m) {
  if (total <= 0) return;
  sel = constrain(sel + m, 0, total - 1);
  if (sel < top) top = sel;
  if (sel >= top + LIST_ROWS) top = sel - LIST_ROWS + 1;
}

// ================= ICONS (20x20, drawn with shapes) =================

void iconRadio(int x, int y, uint16_t c) {
  gfx->drawLine(x + 4, y + 7, x + 15, y + 1, c);
  gfx->drawRoundRect(x, y + 7, 20, 13, 3, c);
  gfx->fillCircle(x + 6, y + 13, 3, c);
  for (int i = 0; i < 3; i++)
    gfx->drawFastHLine(x + 11, y + 10 + i * 3, 6, c);
}

void iconWifi(int x, int y, uint16_t c) {
  int cx = x + 10, cy = y + 18;
  int radii[] = {16, 15, 11, 10, 6, 5};
  for (int r : radii) {
    for (int deg = -45; deg <= 45; deg++) {
      float a = deg * PI / 180.0;
      gfx->drawPixel(cx + (int)roundf(r * sinf(a)), cy - (int)roundf(r * cosf(a)), c);
    }
  }
  gfx->fillCircle(cx, cy - 1, 2, c);
}

void iconBluetooth(int x, int y, uint16_t c) {
  for (int o = 0; o < 2; o++) {
    int cx = x + 10 + o;
    gfx->drawLine(cx, y + 1, cx, y + 19, c);
    gfx->drawLine(cx, y + 1, cx + 5, y + 6, c);
    gfx->drawLine(cx + 5, y + 6, cx - 5, y + 14, c);
    gfx->drawLine(cx, y + 19, cx + 5, y + 14, c);
    gfx->drawLine(cx + 5, y + 14, cx - 5, y + 6, c);
  }
}

void iconGlobe(int x, int y, uint16_t c) {
  int cx = x + 10, cy = y + 10;
  gfx->drawCircle(cx, cy, 9, c);
  gfx->drawEllipse(cx, cy, 4, 9, c);
  gfx->drawFastHLine(cx - 9, cy, 19, c);
  gfx->drawFastHLine(cx - 7, cy - 5, 15, c);
  gfx->drawFastHLine(cx - 7, cy + 5, 15, c);
}

void iconInfo(int x, int y, uint16_t c) {
  int cx = x + 10, cy = y + 10;
  gfx->drawCircle(cx, cy, 9, c);
  gfx->drawCircle(cx, cy, 8, c);
  gfx->fillRect(cx - 1, cy - 1, 3, 7, c);
  gfx->fillRect(cx - 1, cy - 5, 3, 2, c);
}

void iconPower(int x, int y, uint16_t c) {
  int cx = x + 10, cy = y + 11;
  for (int r = 7; r <= 8; r++) {
    for (int deg = 40; deg <= 320; deg++) {               // ring with a gap at the top
      float a = deg * PI / 180.0;
      gfx->drawPixel(cx + (int)roundf(r * sinf(a)), cy - (int)roundf(r * cosf(a)), c);
    }
  }
  gfx->drawLine(cx, y + 1, cx, y + 10, c);                // the bar
  gfx->drawLine(cx + 1, y + 1, cx + 1, y + 10, c);
}

void drawIcon(int i, int x, int y, uint16_t c) {
  switch (i) {
    case 0: iconRadio(x, y, c); break;
    case 1: iconWifi(x, y, c); break;
    case 2: iconBluetooth(x, y, c); break;
    case 3: iconGlobe(x, y, c); break;
    case 4: iconInfo(x, y, c); break;
    case 5: iconPower(x, y, c); break;
  }
}

// ================= COMMON DRAWING =================

void bootSplash() {
  gfx->fillScreen(C_BLACK);
  gfx->draw16bitRGBBitmap(85, 2, rootfox_logo, ROOTFOX_LOGO_W, ROOTFOX_LOGO_H);
  gfx->setTextSize(3);
  gfx->setTextColor(C_RED);
  gfx->setCursor(97, 118);
  gfx->print("ROOTFOX");
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(40, 148);
  gfx->print("Tested, not trusted.");
  delay(SPLASH_MS);
}

void drawHeader(const char *title) {
  gfx->fillScreen(C_BLACK);
  gfx->draw16bitRGBBitmap(3, 3, rootfox_head, ROOTFOX_HEAD_W, ROOTFOX_HEAD_H);
  gfx->setTextSize(2);
  gfx->setTextColor(C_RED);
  gfx->setCursor(34, 8);
  gfx->print(title);
  gfx->drawFastHLine(0, 30, 320, C_RED);
}

// Small text at the top right of the header
void headerNoteC(const char *txt, uint16_t col) {
  gfx->setTextSize(2);
  gfx->setTextColor(col);
  gfx->setCursor(320 - 12 * strlen(txt) - 6, 8);
  gfx->print(txt);
}

void headerNote(const char *txt) {
  headerNoteC(txt, C_CREAM);
}

void backHint() {
  gfx->setTextSize(1);
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 160);
  gfx->print("Press or hold to go back");
}

void drawMenu() {
  drawHeader("ROOTFOX");
  for (int i = 0; i < itemCount; i++) {
    int y = 35 + i * 22;                            // 6 rows fit below the header
    bool sel = (i == selected);
    if (sel) gfx->fillRect(0, y - 2, 320, 22, C_RED);
    drawIcon(i, 10, y - 1, C_CREAM);
    gfx->setTextSize(2);
    gfx->setTextColor(sel ? C_CREAM : C_WHITE);
    gfx->setCursor(40, y + 2);
    gfx->print(items[i]);
  }
}

// ================= ABOUT =================

void drawAbout() {
  drawHeader("ABOUT");
  gfx->setTextSize(2);
  gfx->setTextColor(C_RED);
  gfx->setCursor(8, 38);  gfx->print("ROOTFOX");
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 58);  gfx->print("rootfox.dev");

  gfx->setTextSize(1);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 82);  gfx->print("IG  " OWNER_INSTAGRAM);
  gfx->setCursor(8, 94);  gfx->print(OWNER_EMAIL);

  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 112); gfx->print("Firmware " FW_VERSION);
  gfx->setCursor(8, 124); gfx->print("T-Embed  ESP32-S3 + Si4732");
  gfx->setCursor(8, 136); gfx->print("Open source firmware");
  gfx->setCursor(8, 156); gfx->print("Press to go back");

  drawQRText(REPO_URL, 196, 34, 120);              // generated on the device
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(212, 140);
  gfx->print("GitHub repo");
}

void drawOtherApp() {
  if (selected == 4) { drawAbout(); return; }
  drawHeader(items[selected]);
  gfx->setTextColor(C_WHITE);
  gfx->setTextSize(2);
  gfx->setCursor(10, 50);
  gfx->print("Coming soon");
  backHint();
}

// ================= FM RADIO =================
// Screen layout: header (title + station) | frequency | mode + volume | signal

// Station name in the header, or a status while RDS hasn't locked yet
void drawStation() {
  gfx->fillRect(150, 0, 170, 28, C_BLACK);
  gfx->setTextSize(2);
  gfx->setCursor(150, 8);
  if (stationName[0]) {
    gfx->setTextColor(C_CREAM);
    gfx->print(stationName);
  } else {
    gfx->setTextColor(C_GREY);
    gfx->print(snr >= 12 ? "RDS..." : "weak sig");   // RDS needs a clean signal
  }
}

void drawFreq() {
  uint16_t f = rx.getCurrentFrequency();
  gfx->fillRect(0, 34, 320, 56, C_BLACK);
  gfx->setTextSize(5);
  gfx->setTextColor(C_RED);
  gfx->setCursor(20, 44);
  gfx->printf("%d.%d", f / 100, (f % 100) / 10);
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);
  gfx->print(" MHz");
}

// TUNE / VOL tags (active one filled red) and the volume bar
void drawMode() {
  gfx->fillRect(0, 92, 320, 24, C_BLACK);
  gfx->setTextSize(2);

  bool t = (fmMode == TUNE);
  if (t) gfx->fillRoundRect(8, 94, 60, 20, 4, C_RED);
  else   gfx->drawRoundRect(8, 94, 60, 20, 4, C_GREY);
  gfx->setTextColor(t ? C_CREAM : C_GREY);
  gfx->setCursor(14, 97);
  gfx->print("TUNE");

  if (!t) gfx->fillRoundRect(74, 94, 48, 20, 4, C_RED);
  else    gfx->drawRoundRect(74, 94, 48, 20, 4, C_GREY);
  gfx->setTextColor(!t ? C_CREAM : C_GREY);
  gfx->setCursor(80, 97);
  gfx->print("VOL");

  int w = fmVolume * 150 / 63;
  gfx->drawRect(132, 98, 150, 12, C_GREY);
  gfx->fillRect(132, 98, w, 12, C_CREAM);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(288, 97);
  gfx->print(fmVolume);
}

void drawSignal() {
  rx.getCurrentReceivedSignalQuality();
  int rssi = rx.getCurrentRSSI();
  snr = rx.getCurrentSNR();
  gfx->fillRect(0, 118, 320, 52, C_BLACK);
  gfx->setTextSize(2);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 122);
  gfx->printf("RSSI %d dBuV  SNR %d dB", rssi, snr);
  int bar = constrain(rssi * 4, 0, 300);
  gfx->drawRect(8, 146, 300, 10, C_GREY);
  gfx->fillRect(8, 146, bar, 10, rssi > 25 ? C_GREEN : C_RED);
  if (!stationName[0]) drawStation();               // keep the RDS status current
}

void checkRDS() {
  rx.getRdsStatus();
  if (rx.getRdsReceived() && rx.getRdsSync() && rx.getRdsSyncFound()) {
    char *name = rx.getRdsText0A();
    if (name != NULL && strcmp(name, stationName) != 0) {
      strncpy(stationName, name, sizeof(stationName) - 1);
      stationName[sizeof(stationName) - 1] = '\0';
      drawStation();
    }
  }
}

// Mark settings as changed; they get written to flash a few seconds later
void markDirty() {
  settingsDirty = true;
  lastEdit = millis();
}

// Writing flash wears it out slowly, so only save after changes settle
void saveSettings() {
  prefs.putUShort("freq", rx.getCurrentFrequency());
  prefs.putUChar("vol", fmVolume);
  prefs.putUChar("nvol", netVolume);
  settingsDirty = false;
}

void tuned() {
  stationName[0] = '\0';
  drawStation();
  drawFreq();
  markDirty();
}

void setVolume(int v) {
  fmVolume = constrain(v, 0, 63);
  rx.setVolume(fmVolume);
  drawMode();
  markDirty();
}

void enterFm() {
  screen = FM_APP;
  fmMode = TUNE;
  drawHeader("FM RADIO");
  stationName[0] = '\0';
  drawFreq();
  drawMode();
  drawSignal();
  rx.setAudioMute(false);
}

void leaveFm() {
  if (settingsDirty) saveSettings();
  rx.setAudioMute(true);
  screen = MENU;
  drawMenu();
}

// ================= WIFI =================

const char *authShort(wifi_auth_mode_t a) {
  switch (a) {
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "ENT";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "W2/3";
    default:                        return "?";
  }
}

const char *authLong(wifi_auth_mode_t a) {
  switch (a) {
    case WIFI_AUTH_OPEN:            return "Open (none)";
    case WIFI_AUTH_WEP:             return "WEP (broken)";
    case WIFI_AUTH_WPA_PSK:         return "WPA-PSK";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2-PSK";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2-PSK";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-Enterprise";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3-SAE";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    default:                        return "Other";
  }
}

uint16_t authColour(wifi_auth_mode_t a) {
  switch (a) {
    case WIFI_AUTH_OPEN:
    case WIFI_AUTH_WEP:           return C_ALERT;
    case WIFI_AUTH_WPA_PSK:       return C_AMBER;
    case WIFI_AUTH_WPA3_PSK:
    case WIFI_AUTH_WPA2_WPA3_PSK: return C_GREEN;
    default:                      return C_WHITE;
  }
}

const char *signalWord(int rssi) {
  if (rssi >= -50) return "Excellent";
  if (rssi >= -60) return "Good";
  if (rssi >= -70) return "Fair";
  return "Weak";
}

void drawWifiList() {
  drawHeader("WIFI SCAN");
  char note[12];
  snprintf(note, sizeof(note), "%d nets", wifiCount);
  headerNote(note);

  int total = WIFI_ACTIONS + wifiCount;
  for (int r = 0; r < LIST_ROWS; r++) {
    int i = wifiTop + r;
    if (i >= total) break;
    int y = 36 + r * 26;
    bool sel = (i == wifiSel);
    if (sel) gfx->fillRect(0, y - 3, 320, 24, C_RED);
    gfx->setTextSize(2);
    gfx->setCursor(6, y + 2);

    if (i < WIFI_ACTIONS) {                         // action rows at the top
      gfx->setTextColor(C_CREAM);
      gfx->print("> ");
      gfx->print(wifiActions[i]);
      continue;
    }

    int n = i - WIFI_ACTIONS;                       // a network row
    String ssid = WiFi.SSID(n);
    if (ssid.length() == 0) ssid = "<hidden>";
    char line[24];
    snprintf(line, sizeof(line), "%-12.12s %4d %2d",
             ssid.c_str(), (int)WiFi.RSSI(n), (int)WiFi.channel(n));
    gfx->setTextColor(sel ? C_CREAM : C_WHITE);
    gfx->print(line);
    wifi_auth_mode_t auth = WiFi.encryptionType(n);
    gfx->setTextColor(sel ? C_CREAM : authColour(auth));
    gfx->print(" ");
    gfx->print(authShort(auth));
  }
}

void wifiScan() {
  drawHeader("WIFI SCAN");
  gfx->setTextSize(2);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(10, 60);
  gfx->print("Scanning 2.4 GHz...");

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  wifiCount = WiFi.scanNetworks(false, true);       // include hidden networks
  if (wifiCount < 0) wifiCount = 0;

  wifiSel = 0;
  wifiTop = 0;
  screen = WIFI_APP;
  drawWifiList();
}

// Detail view for one network
void drawWifiDetail(int n) {
  drawHeader("NETWORK");
  String ssid = WiFi.SSID(n);
  if (ssid.length() == 0) ssid = "<hidden>";
  int rssi = WiFi.RSSI(n);
  wifi_auth_mode_t auth = WiFi.encryptionType(n);

  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 38);   gfx->print(ssid.substring(0, 25));
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 62);   gfx->print("MAC "); gfx->print(WiFi.BSSIDstr(n));
  gfx->setCursor(8, 84);   gfx->printf("CH  %d  (2.4 GHz)", (int)WiFi.channel(n));
  gfx->setCursor(8, 106);  gfx->printf("RSSI %d dBm %s", rssi, signalWord(rssi));
  gfx->setCursor(8, 128);  gfx->print("SEC ");
  gfx->setTextColor(authColour(auth));
  gfx->print(authLong(auth));
  backHint();
}

// Bar chart: how many networks sit on each 2.4 GHz channel
void drawChannels() {
  drawHeader("CHANNELS");
  int counts[14] = {0};
  for (int i = 0; i < wifiCount; i++) {
    int ch = WiFi.channel(i);
    if (ch >= 1 && ch <= 13) counts[ch]++;
  }
  int maxc = 1;
  for (int ch = 1; ch <= 13; ch++) maxc = max(maxc, counts[ch]);

  // Only 1, 6 and 11 don't overlap each other, so pick the quietest of those
  int best = 1;
  if (counts[6] < counts[best]) best = 6;
  if (counts[11] < counts[best]) best = 11;
  char note[10];
  snprintf(note, sizeof(note), "Best %d", best);
  headerNote(note);

  const int base = 146;
  gfx->drawFastHLine(16, base + 1, 290, C_GREY);
  gfx->setTextSize(1);
  for (int ch = 1; ch <= 13; ch++) {
    int x = 20 + (ch - 1) * 22;
    int h = counts[ch] * 96 / maxc;
    if (h > 0) {
      gfx->fillRect(x, base - h, 18, h, ch == best ? C_GREEN : C_RED);
      gfx->setTextColor(C_WHITE);
      gfx->setCursor(x + 6, base - h - 10);
      gfx->print(counts[ch]);
    }
    bool main3 = (ch == 1 || ch == 6 || ch == 11);
    gfx->setTextColor(main3 ? C_CREAM : C_GREY);
    gfx->setCursor(x + (ch < 10 ? 6 : 3), 152);
    gfx->print(ch);
  }
}

// Evil-twin check: same network name broadcast by more than one access point
void drawTwins() {
  drawHeader("TWIN CHECK");
  const int n = min(wifiCount, 64);
  bool done[64] = {false};
  int shown = 0, found = 0;

  for (int i = 0; i < n; i++) {
    if (done[i]) continue;
    done[i] = true;
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;                  // skip hidden networks

    int count = 1;
    bool secDiff = false;
    wifi_auth_mode_t a = WiFi.encryptionType(i);
    for (int j = i + 1; j < n; j++) {
      if (!done[j] && WiFi.SSID(j) == s) {          // same name, different AP
        done[j] = true;
        count++;
        if (WiFi.encryptionType(j) != a) secDiff = true;
      }
    }
    if (count > 1) {
      found++;
      if (shown < 5) {
        int y = 40 + shown * 22;
        char line[26];
        snprintf(line, sizeof(line), "%-12.12s x%d %s",
                 s.c_str(), count, secDiff ? "ALERT" : "check");
        gfx->setTextSize(2);
        gfx->setTextColor(secDiff ? C_ALERT : C_AMBER);
        gfx->setCursor(8, y);
        gfx->print(line);
        shown++;
      }
    }
  }

  gfx->setTextSize(1);
  if (found == 0) {
    gfx->setTextSize(2);
    gfx->setTextColor(C_GREEN);
    gfx->setCursor(8, 50);
    gfx->print("No twins found");
    gfx->setTextSize(1);
    gfx->setTextColor(C_WHITE);
    gfx->setCursor(8, 80);
    gfx->print("Every network name comes from");
    gfx->setCursor(8, 92);
    gfx->print("a single access point.");
  } else {
    gfx->setTextColor(C_GREY);
    gfx->setCursor(8, 150);
    gfx->print("ALERT = same name, different security");
  }
  backHint();
}

void enterWifi() {
  wifiScan();
}

void leaveWifi() {
  WiFi.scanDelete();
  WiFi.mode(WIFI_OFF);
  screen = MENU;
  drawMenu();
}

void wifiSelect() {
  if (wifiSel == 0)      { wifiScan(); }
  else if (wifiSel == 1) { screen = WIFI_CHAN; drawChannels(); }
  else if (wifiSel == 2) { screen = WIFI_TWIN; drawTwins(); }
  else { screen = WIFI_DETAIL; drawWifiDetail(wifiSel - WIFI_ACTIONS); }
}

// ================= BLE =================

// ---- Identification tables ----

const char *mfrName(int id) {               // Bluetooth SIG company IDs
  switch (id) {
    case 0x004C: return "Apple";
    case 0x0006: return "Microsoft";
    case 0x0075: return "Samsung";
    case 0x00E0: return "Google";
    case 0x0087: return "Garmin";
    case 0x0059: return "Nordic";
    case 0x02E5: return "Espressif";
    case 0x0171: return "Amazon";
    case 0x012D: return "Sony";
    case 0x00C4: return "LG";
    case 0x009E: return "Bose";
    case 0x0157: return "Huami";
    case 0x038F: return "Xiaomi";
    case 0x0002: return "Intel";
    default:     return "";
  }
}

bool hasSvc(const BleDev &b, uint16_t u) {
  for (int k = 0; k < b.svcCount; k++) if (b.svc[k] == u) return true;
  return false;
}

void addSvc(BleDev &b, uint16_t u) {
  if (hasSvc(b, u) || b.svcCount >= 6) return;
  b.svc[b.svcCount++] = u;
}

// Vendor from company ID, or from a vendor-owned service UUID
const char *vendorOf(const BleDev &b) {
  const char *v = mfrName(b.mfr);
  if (v[0]) return v;
  if (hasSvc(b, 0xFEED) || hasSvc(b, 0xFEEC)) return "Tile";
  if (hasSvc(b, 0xFD5A)) return "Samsung";
  if (hasSvc(b, 0xFE2C) || hasSvc(b, 0xFE9F)) return "Google";
  return "";
}

// What kind of device it is, best guess from what it advertises
const char *typeOf(const BleDev &b) {
  switch (b.tracker) {
    case TRK_FINDMY:   return "Find My";
    case TRK_SMARTTAG: return "SmartTag";
    case TRK_TILE:     return "Tile tag";
  }
  switch (b.appleType) {                      // Apple Continuity message types
    case 0x02: return "iBeacon";
    case 0x05: return "AirDrop";
    case 0x07: return "AirPods";
    case 0x09: return "AirPlay";
    case 0x0C: return "Handoff";
    case 0x0D:
    case 0x0E: return "Hotspot";
    case 0x0F: return "Nearby";
    case 0x10: return "iPhone/Mac";
  }
  if (hasSvc(b, 0x180D)) return "Heart rate";  // standard GATT services
  if (hasSvc(b, 0x1812)) return "Keyboard/mouse";
  if (hasSvc(b, 0x1809)) return "Thermometer";
  if (hasSvc(b, 0x1810)) return "Blood pressure";
  if (hasSvc(b, 0x1816) || hasSvc(b, 0x1818)) return "Bike sensor";
  if (hasSvc(b, 0x181A)) return "Env sensor";
  if (hasSvc(b, 0xFEAA)) return "Beacon";
  if (hasSvc(b, 0xFE2C)) return "Fast Pair";
  if (b.mfr == 0x0006) return "Windows PC";
  switch (b.appearance >> 6) {                 // appearance category
    case 1:  return "Phone";
    case 2:  return "Computer";
    case 3:  return "Watch";
    case 5:  return "Display";
    case 6:  return "Remote";
    case 8:  return "Tag";
    case 10: return "Media player";
    case 13: return "Heart rate";
    case 15: return "Keyboard/mouse";
    case 33:
    case 34: return "Audio";
  }
  return "";
}

const char *trackerLabel(uint8_t t) {
  switch (t) {
    case TRK_FINDMY:   return "Find My tracker";
    case TRK_SMARTTAG: return "Samsung SmartTag";
    case TRK_TILE:     return "Tile tracker";
    default:           return "";
  }
}

// Rough distance: compare received signal with the expected signal at 1 m.
// Path-loss exponent 2.5 suits a typical room. Very approximate.
float estDistance(const BleDev &b, float rssi) {
  float at1m = b.hasTx ? (b.tx - 41) : -59;
  float d = powf(10.0f, (at1m - rssi) / 25.0f);
  return constrain(d, 0.1f, 50.0f);
}

// Short label for list rows: name > tracker > vendor + type > MAC
void bleLabel(const BleDev &b, char *out, size_t n) {
  const char *v = vendorOf(b);
  const char *t = typeOf(b);
  if (b.name[0])            snprintf(out, n, "%s", b.name);
  else if (b.tracker)       snprintf(out, n, "%s", trackerLabel(b.tracker));
  else if (v[0] && t[0])    snprintf(out, n, "%s %s", v, t);
  else if (v[0])            snprintf(out, n, "%s", v);
  else if (t[0])            snprintf(out, n, "%s", t);
  else                      snprintf(out, n, "%s", b.mac);
}

// ---- Raw advertisement parser ----
// An advert is a chain of [length][type][data...] blocks.
// Radio data is untrusted, so every read is bounds-checked.
void parsePayload(BleDev &b, const uint8_t *p, size_t len) {
  size_t i = 0;
  while (i + 1 < len) {
    uint8_t l = p[i];                         // bytes in this block (type + data)
    if (l == 0 || i + 1 + l > len) break;     // end of data, or malformed: stop
    uint8_t type = p[i + 1];
    const uint8_t *d = &p[i + 2];
    uint8_t dl = l - 1;                       // data length
    switch (type) {
      case 0x02: case 0x03:                   // list of 16-bit service UUIDs
        for (int k = 0; k + 1 < dl; k += 2) addSvc(b, d[k] | (d[k + 1] << 8));
        break;
      case 0x16:                              // service data (starts with a UUID)
        if (dl >= 2) addSvc(b, d[0] | (d[1] << 8));
        break;
      case 0x19:                              // appearance
        if (dl >= 2) b.appearance = d[0] | (d[1] << 8);
        break;
      case 0xFF:                              // manufacturer data
        if (dl >= 2) {
          b.mfr = d[0] | (d[1] << 8);         // company ID, little-endian
          if (b.mfr == 0x004C && dl >= 3) b.appleType = d[2];
        }
        break;
    }
    i += 1 + l;
  }

  // Tracker signatures
  if (b.appleType == 0x12)                         b.tracker = TRK_FINDMY;   // Find My "offline finding"
  else if (hasSvc(b, 0xFD5A))                      b.tracker = TRK_SMARTTAG;
  else if (hasSvc(b, 0xFEED) || hasSvc(b, 0xFEEC)) b.tracker = TRK_TILE;
}

// ---- List ----

void drawBleList() {
  drawHeader("BLE SCAN");
  char note[12];
  if (bleTrackers > 0) {
    snprintf(note, sizeof(note), "%d TRK", bleTrackers);
    headerNoteC(note, C_ALERT);
  } else {
    snprintf(note, sizeof(note), "%d devs", bleCount);
    headerNote(note);
  }

  int total = 1 + bleCount;                         // row 0 = Rescan
  for (int r = 0; r < LIST_ROWS; r++) {
    int i = bleTop + r;
    if (i >= total) break;
    int y = 36 + r * 26;
    bool sel = (i == bleSel);
    if (sel) gfx->fillRect(0, y - 3, 320, 24, C_RED);
    gfx->setTextSize(2);
    gfx->setCursor(6, y + 2);

    if (i == 0) {
      gfx->setTextColor(C_CREAM);
      gfx->print("> Rescan");
      continue;
    }
    BleDev &b = bleDevs[i - 1];
    char label[24];
    bleLabel(b, label, sizeof(label));
    char line[26];
    snprintf(line, sizeof(line), "%-16.16s %4d", label, b.rssi);

    uint16_t col = C_WHITE;
    if (b.tracker)                                     col = C_ALERT;
    else if (!b.name[0] && !vendorOf(b)[0] && !typeOf(b)[0]) col = C_GREY;
    gfx->setTextColor(sel ? C_CREAM : col);
    gfx->print(line);
  }
}

void bleScan() {
  drawHeader("BLE SCAN");
  gfx->setTextSize(2);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(10, 60);
  gfx->printf("Listening %ds...", BLE_SCAN_SECS);

  if (!BLEDevice::getInitialized()) BLEDevice::init("");
  BLEScan *scan = BLEDevice::getScan();
  scan->setActiveScan(true);                        // ask devices for extra info
  scan->setInterval(100);
  scan->setWindow(99);
  BLEScanResults *res = scan->start(BLE_SCAN_SECS, false);

  bleCount = 0;
  bleTrackers = 0;
  int n = res ? res->getCount() : 0;
  for (int i = 0; i < n && bleCount < BLE_MAX; i++) {
    BLEAdvertisedDevice d = res->getDevice(i);
    BleDev &b = bleDevs[bleCount++];
    memset(&b, 0, sizeof(b));
    b.mfr = -1;

    String nm = d.haveName() ? d.getName() : String("");
    strncpy(b.name, nm.c_str(), sizeof(b.name) - 1);

    String mac = d.getAddress().toString();
    strncpy(b.mac, mac.c_str(), sizeof(b.mac) - 1);

    b.rssi = d.getRSSI();
    b.hasTx = d.haveTXPower();
    b.tx = b.hasTx ? d.getTXPower() : 0;
    b.addrType = d.getAddressType();
    parsePayload(b, d.getPayload(), d.getPayloadLength());
    if (b.tracker) bleTrackers++;
  }
  scan->clearResults();

  // Sort: trackers first, then strongest signal (closest)
  for (int i = 1; i < bleCount; i++) {
    BleDev tmp = bleDevs[i];
    int j = i - 1;
    while (j >= 0 && ((bleDevs[j].tracker == 0 && tmp.tracker != 0) ||
                      ((bleDevs[j].tracker != 0) == (tmp.tracker != 0) && bleDevs[j].rssi < tmp.rssi))) {
      bleDevs[j + 1] = bleDevs[j];
      j--;
    }
    bleDevs[j + 1] = tmp;
  }

  bleSel = 0;
  bleTop = 0;
  screen = BLE_APP;
  drawBleList();
}

// ---- Detail ----

void drawBleDetail(int k) {
  BleDev &b = bleDevs[k];
  drawHeader("BLE DEVICE");
  char label[24];
  bleLabel(b, label, sizeof(label));

  gfx->setTextSize(2);
  gfx->setTextColor(b.tracker ? C_ALERT : C_CREAM);
  gfx->setCursor(8, 38);   gfx->print(label);

  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 60);   gfx->print("MAC "); gfx->print(b.mac);

  const char *v = vendorOf(b);
  const char *t = typeOf(b);
  gfx->setCursor(8, 82);
  gfx->printf("%s %s", v[0] ? v : "Unknown", t[0] ? t : "");

  gfx->setCursor(8, 104);
  gfx->printf("RSSI %d  ~%.1f m", b.rssi, estDistance(b, b.rssi));

  gfx->setCursor(8, 126);
  if (b.tracker) {
    gfx->setTextColor(C_ALERT);
    gfx->print("! Possible tracker");
  } else {
    gfx->print(b.addrType == 0 ? "Addr public" : "Addr random");
    if (b.hasTx) gfx->printf("  TX %d", b.tx);
  }

  gfx->setTextSize(1);
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 150);
  if (b.mfr >= 0) gfx->printf("Company ID 0x%04X", b.mfr);
  gfx->setCursor(8, 160);
  gfx->print("Press: hunt   Hold: back");
}

// ---- Hunt mode: live signal meter for one device ----

void drawHunt(bool justSeen) {
  gfx->fillRect(0, 32, 320, 138, C_BLACK);
  char label[24];
  bleLabel(huntDev, label, sizeof(label));
  gfx->setTextSize(2);
  gfx->setTextColor(huntDev.tracker ? C_ALERT : C_CREAM);
  gfx->setCursor(8, 38);
  gfx->print(label);

  unsigned long ago = (millis() - huntSeen) / 1000;
  if (!huntHave || ago > 8) {                       // not heard for a while
    gfx->setTextSize(3);
    gfx->setTextColor(C_GREY);
    gfx->setCursor(8, 74);
    gfx->print(huntHave ? "LOST" : "SEARCHING");
    gfx->setTextSize(1);
    gfx->setCursor(8, 112);
    gfx->print("May have moved away or changed its MAC.");
  } else {
    int r = (int)roundf(huntRssi);
    uint16_t col = r > -60 ? C_GREEN : (r > -75 ? C_AMBER : C_RED);

    gfx->setTextSize(5);                            // big signal number
    gfx->setTextColor(col);
    gfx->setCursor(8, 62);
    gfx->print(r);
    gfx->setTextSize(2);
    gfx->setTextColor(C_WHITE);
    gfx->print(" dBm");

    int w = constrain((r + 100) * 300 / 70, 0, 300); // -100 dBm..-30 dBm -> 0..300 px
    gfx->drawRect(8, 108, 300, 16, C_GREY);
    gfx->fillRect(8, 108, w, 16, col);

    gfx->setCursor(8, 132);
    gfx->printf("~%.1f m  ", estDistance(huntDev, huntRssi));
    float diff = huntRssi - huntPrev;
    if (diff > 2)       { gfx->setTextColor(C_GREEN); gfx->print("CLOSER"); }
    else if (diff < -2) { gfx->setTextColor(C_RED);   gfx->print("FURTHER"); }
    else                { gfx->setTextColor(C_GREY);  gfx->print("STEADY"); }
  }

  gfx->setTextSize(1);
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 160);
  if (huntHave) gfx->printf("Seen %lus ago   Press/hold: back", ago);
  else          gfx->print("Press/hold: back");
}

// Hunt scans run in the background so the button stays responsive.
// The BLE stack calls huntScanDone() when each 1 s listen finishes.
volatile bool huntResultReady = false;
bool huntScanning = false;
bool huntFound = false;
int huntFoundRssi = 0;

void huntScanDone(BLEScanResults res) {             // runs in the BLE task
  huntFound = false;
  for (int i = 0; i < res.getCount(); i++) {
    BLEAdvertisedDevice d = res.getDevice(i);
    if (d.getAddress().toString().equalsIgnoreCase(huntDev.mac)) {
      huntFoundRssi = d.getRSSI();
      huntFound = true;
      break;
    }
  }
  huntResultReady = true;                           // hand over to loop()
}

void huntStep() {
  BLEScan *scan = BLEDevice::getScan();
  if (!huntScanning) {
    huntResultReady = false;
    scan->start(1, huntScanDone, false);            // returns straight away
    huntScanning = true;
    return;
  }
  if (!huntResultReady) return;                     // still listening

  huntScanning = false;
  scan->clearResults();
  if (huntFound) {
    float r = huntFoundRssi;
    huntPrev = huntHave ? huntRssi : r;
    huntRssi = huntHave ? (0.6f * huntRssi + 0.4f * r) : r;   // smooth out jitter
    huntHave = true;
    huntSeen = millis();
  }
  drawHunt(huntFound);
}

void stopHunt() {
  if (huntScanning) {
    BLEDevice::getScan()->stop();
    huntScanning = false;
  }
  BLEDevice::getScan()->clearResults();
}

void enterHunt(int k) {
  huntDev = bleDevs[k];
  huntHave = false;
  huntSeen = 0;
  huntScanning = false;
  screen = BLE_HUNT;
  drawHeader("HUNT");
  drawHunt(false);
}

void enterBle() {
  bleScan();
}

void leaveBle() {
  screen = MENU;
  drawMenu();
}

// ================= NET RADIO =================
// WiFi + stations are entered on a phone, never hard-coded.
// First run: the T-Embed makes its own hotspot and shows a QR code to join it;
// a setup page then opens on the phone (captive portal). Settings live in flash.

const char *DEFAULT_STATIONS =
  "DEF CON Radio|http://ice1.somafm.com/defcon-256-mp3\n"
  "Groove Salad|http://ice1.somafm.com/groovesalad-128-mp3\n"
  "Drone Zone|http://ice1.somafm.com/dronezone-128-mp3\n"
  "Secret Agent|http://ice1.somafm.com/secretagent-128-mp3\n";

#define MAX_STATIONS 16
char stName[MAX_STATIONS][28];
char stUrl[MAX_STATIONS][192];
int stCount = 0;

String savedSsid, savedPass, stationsText;
String apSsid, apPass;
String seenNets[12];
int seenCount = 0;

bool netSetupMode = false;      // true while our own hotspot is running
bool routesReady = false;
bool needConnect = false;       // set by the web page after a save
bool stationsChanged = false;

const char *netActions[] = {"Edit stations (QR)", "Forget WiFi"};
#define NET_ACTIONS 2
int netSel = 0, netTop = 0;
int nowPlaying = -1;
unsigned long playStart = 0;
bool netPaused = false;
unsigned long lastNetStatus = 0;
int lastStatusShown = -1;

// ---- Audio runs in its own task; the UI sends it commands through a queue ----
enum { CMD_PLAY = 1, CMD_STOP, CMD_VOL, CMD_PAUSE };
struct AudioCmd {
  uint8_t type;
  uint8_t vol;
  char url[192];
};
QueueHandle_t audioQ = nullptr;
volatile bool audioRunning = false;
char streamTitle[96] = "";
volatile bool titleChanged = false;

void onAudioInfo(Audio::msg_t m) {                 // called by the audio library
  if (m.e == Audio::evt_streamtitle && m.msg) {
    strncpy(streamTitle, m.msg, sizeof(streamTitle) - 1);
    streamTitle[sizeof(streamTitle) - 1] = '\0';
    titleChanged = true;
  }
}

void audioTask(void *param) {
  audio.setPinout(SPK_BCLK, SPK_LRC, SPK_DOUT);
  audio.setVolume(netVolume);
  AudioCmd c;
  for (;;) {
    while (xQueueReceive(audioQ, &c, 0) == pdTRUE) {
      if (c.type == CMD_PLAY)      { audio.stopSong(); audio.connecttohost(c.url); }
      else if (c.type == CMD_STOP) { audio.stopSong(); }
      else if (c.type == CMD_VOL)  { audio.setVolume(c.vol); }
      else if (c.type == CMD_PAUSE) { audio.pauseResume(); }
    }
    audio.loop();                                  // fetch + decode + play
    audioRunning = audio.isRunning();
    vTaskDelay(1);
  }
}

void startAudioTask() {
  if (audioQ) return;                              // already running
  audioQ = xQueueCreate(4, sizeof(AudioCmd));
  Audio::audio_info_callback = onAudioInfo;
  xTaskCreatePinnedToCore(audioTask, "audio", 10240, NULL, 2, NULL, 1);
}

void audioSend(uint8_t type, const char *url, uint8_t vol) {
  if (!audioQ) return;
  AudioCmd c;
  memset(&c, 0, sizeof(c));
  c.type = type;
  c.vol = vol;
  if (url) strncpy(c.url, url, sizeof(c.url) - 1);
  xQueueSend(audioQ, &c, pdMS_TO_TICKS(100));
}

void audioStop() {
  audioSend(CMD_STOP, nullptr, 0);
  nowPlaying = -1;
}

// ---- Settings ----

void parseStations() {
  stCount = 0;
  int start = 0;
  while (start < (int)stationsText.length() && stCount < MAX_STATIONS) {
    int end = stationsText.indexOf('\n', start);
    if (end < 0) end = stationsText.length();
    String line = stationsText.substring(start, end);
    start = end + 1;
    line.trim();
    if (line.length() == 0 || line[0] == '#') continue;
    int bar = line.indexOf('|');
    String nm  = bar > 0 ? line.substring(0, bar) : line;
    String url = bar > 0 ? line.substring(bar + 1) : line;
    nm.trim();
    url.trim();
    if (!url.startsWith("http://") && !url.startsWith("https://")) continue;
    strncpy(stName[stCount], nm.c_str(), sizeof(stName[0]) - 1);
    stName[stCount][sizeof(stName[0]) - 1] = '\0';
    strncpy(stUrl[stCount], url.c_str(), sizeof(stUrl[0]) - 1);
    stUrl[stCount][sizeof(stUrl[0]) - 1] = '\0';
    stCount++;
  }
}

void loadNetSettings() {
  savedSsid = prefs.getString("wssid", "");
  savedPass = prefs.getString("wpass", "");
  stationsText = prefs.getString("stations", DEFAULT_STATIONS);
  netVolume = constrain(prefs.getUChar("nvol", 12), 0, 21);
  parseStations();
}

// ---- Web page (setup + edit) ----

String htmlEscape(const String &s) {               // stops injected HTML/JS (XSS)
  String o;
  o.reserve(s.length() + 16);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '&':  o += "&amp;";  break;
      case '<':  o += "&lt;";   break;
      case '>':  o += "&gt;";   break;
      case '"':  o += "&quot;"; break;
      case '\'': o += "&#39;";  break;
      default:   o += c;
    }
  }
  return o;
}

String pageHead() {
  return F("<!DOCTYPE html><html><head><meta charset=utf-8>"
           "<meta name=viewport content='width=device-width,initial-scale=1'>"
           "<title>Rootfox Net Radio</title><style>"
           "body{background:#0b0d12;color:#e8e2d4;font-family:system-ui,sans-serif;margin:0 auto;padding:20px;max-width:520px}"
           "h1{color:#c9222a;margin:0 0 2px;letter-spacing:2px}p{color:#9a958a;margin:0 0 16px}"
           "label{display:block;margin:16px 0 6px;font-weight:600}"
           "input,textarea{width:100%;box-sizing:border-box;background:#151820;color:#e8e2d4;"
           "border:1px solid #333;border-radius:8px;padding:10px;font-size:16px}"
           "textarea{height:190px;font-family:monospace;font-size:13px}"
           "button{margin-top:20px;width:100%;padding:14px;background:#c9222a;color:#fff;border:0;"
           "border-radius:8px;font-size:17px;font-weight:700}small{color:#9a958a}"
           "</style></head><body><h1>ROOTFOX</h1><p>Net Radio &middot; Tested, not trusted.</p>");
}

void handleRoot() {
  String h = pageHead();
  h.reserve(4096);
  h += F("<form method=POST action=/save><label>WiFi network</label>"
         "<input name=ssid list=nets maxlength=32 required value='");
  h += htmlEscape(savedSsid);
  h += F("'><datalist id=nets>");
  for (int i = 0; i < seenCount; i++) h += "<option value='" + htmlEscape(seenNets[i]) + "'>";
  h += F("</datalist><label>WiFi password</label><input name=pass type=password maxlength=63 placeholder='");
  h += savedPass.length() ? F("Leave blank to keep current") : F("8-63 characters, blank if open");
  h += F("'><label>Stations</label><textarea name=stations>");
  h += htmlEscape(stationsText);
  h += F("</textarea><small>One per line: <b>Name|http://stream-url</b> (MP3 or AAC). "
         "Max 16.</small><button>Save</button></form>"
         "<p style='margin-top:18px'>Your WiFi password is never shown on this page.</p></body></html>");
  server.send(200, "text/html", h);
}

void handleSave() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  String st   = server.arg("stations");
  ssid.trim();
  bool badPass = pass.length() > 0 && (pass.length() < 8 || pass.length() > 63);
  if (ssid.length() < 1 || ssid.length() > 32 || badPass || st.length() > 3500) {
    server.send(400, "text/html", pageHead() + F("<p>Check the fields: WiFi name 1-32 chars, "
                "password 8-63 chars (or blank). <a href=/ style='color:#c9222a'>Back</a></p></body></html>"));
    return;
  }

  bool ssidChanged = (ssid != savedSsid);
  bool wifiChanged = ssidChanged || pass.length() > 0;
  prefs.putString("wssid", ssid);
  if (pass.length() > 0 || ssidChanged) prefs.putString("wpass", pass);  // blank + same name = keep
  prefs.putString("stations", st);
  savedSsid = ssid;
  if (pass.length() > 0 || ssidChanged) savedPass = pass;
  stationsText = st;
  parseStations();

  String msg = wifiChanged || netSetupMode
    ? "Saved. Rootfox is joining <b>" + htmlEscape(ssid) + "</b>. You can close this page."
    : String("Saved. Your stations are updated on the device.");
  server.send(200, "text/html", pageHead() + "<p>" + msg + "</p></body></html>");

  if (wifiChanged || netSetupMode) needConnect = true;
  else stationsChanged = true;
}

void handleNotFound() {
  if (netSetupMode) {                              // captive portal: send everything to setup
    server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

void startWebServer() {
  if (!routesReady) {
    server.on("/", HTTP_GET, handleRoot);
    server.on("/save", HTTP_POST, handleSave);
    server.onNotFound(handleNotFound);
    routesReady = true;
  }
  server.begin();
}

void stopNetServices() {
  audioStop();
  server.stop();
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  netSetupMode = false;
}

// ---- QR codes made on the device ----

void drawQRText(const char *text, int x, int y, int maxPx) {
  static uint8_t qr[rfqr_BUFFER_LEN_FOR_VERSION(10)];
  static uint8_t tmp[rfqr_BUFFER_LEN_FOR_VERSION(10)];
  if (!rfqr_encodeText(text, tmp, qr, rfqr_Ecc_LOW, 1, 10, rfqr_Mask_AUTO, true)) return;
  int n = rfqr_getSize(qr);
  int s = maxPx / (n + 4);                         // biggest module size that fits
  if (s < 1) s = 1;
  gfx->fillRect(x, y, (n + 4) * s, (n + 4) * s, C_WHITE);
  for (int r = 0; r < n; r++)
    for (int c = 0; c < n; c++)
      if (rfqr_getModule(qr, c, r))
        gfx->fillRect(x + (c + 2) * s, y + (r + 2) * s, s, s, C_BLACK);
}

// ---- Setup hotspot ----

void makeApCredentials() {
  char s[20];
  snprintf(s, sizeof(s), "Rootfox-%04X", (unsigned)((ESP.getEfuseMac() >> 32) & 0xFFFF));
  apSsid = s;
  const char *abc = "abcdefghjkmnpqrstuvwxyz23456789";  // no look-alikes (l/1, o/0)
  apPass = "";
  for (int i = 0; i < 10; i++) apPass += abc[esp_random() % strlen(abc)];  // hardware RNG
}

void drawNetSetup() {
  drawHeader("NET SETUP");
  String join = "WIFI:T:WPA;S:" + apSsid + ";P:" + apPass + ";;";
  drawQRText(join.c_str(), 4, 34, 134);

  int x = 146;
  gfx->setTextSize(1);
  gfx->setTextColor(C_CREAM);  gfx->setCursor(x, 38);  gfx->print("1. Scan with phone camera");
  gfx->setTextColor(C_WHITE);  gfx->setCursor(x, 50);  gfx->print("   to join:");
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);  gfx->setCursor(x, 62);  gfx->print(apSsid);
  gfx->setTextSize(1);
  gfx->setTextColor(C_WHITE);  gfx->setCursor(x, 84);  gfx->print("Password:");
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);  gfx->setCursor(x, 96);  gfx->print(apPass);
  gfx->setTextSize(1);
  gfx->setTextColor(C_CREAM);  gfx->setCursor(x, 120); gfx->print("2. Setup page opens itself");
  gfx->setTextColor(C_WHITE);  gfx->setCursor(x, 132); gfx->print("   or browse to");
  gfx->setCursor(x, 144);      gfx->print("   ");      gfx->print(WiFi.softAPIP().toString());
  gfx->setTextColor(C_GREY);   gfx->setCursor(x, 160); gfx->print("Hold: cancel");
}

void startSetup() {
  stopNetServices();
  drawHeader("NET SETUP");
  gfx->setTextSize(2);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(10, 60);
  gfx->print("Preparing...");

  WiFi.mode(WIFI_AP_STA);
  int n = WiFi.scanNetworks();                     // nearby names for the drop-down
  seenCount = 0;
  for (int i = 0; i < n && seenCount < 12; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    bool dup = false;
    for (int k = 0; k < seenCount; k++) if (seenNets[k] == s) dup = true;
    if (!dup) seenNets[seenCount++] = s;
  }
  WiFi.scanDelete();

  makeApCredentials();
  WiFi.softAP(apSsid.c_str(), apPass.c_str());     // WPA2 hotspot, random password
  delay(200);
  dns.start(53, "*", WiFi.softAPIP());             // every name -> us (captive portal)
  netSetupMode = true;
  startWebServer();
  screen = NET_SETUP;
  drawNetSetup();
}

// ---- Joining home WiFi ----

bool connectHome() {
  drawHeader("NET RADIO");
  gfx->setTextSize(2);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 50);
  gfx->print("Joining");
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 72);
  gfx->print(savedSsid.substring(0, 25));
  gfx->setTextSize(1);
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 160);
  gfx->print("Hold: cancel");

  WiFi.disconnect();
  WiFi.mode(WIFI_STA);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  unsigned long t0 = millis();
  gfx->drawRect(8, 104, 300, 10, C_GREY);
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
    gfx->fillRect(8, 104, (millis() - t0) * 300 / 15000, 10, C_RED);
    if (readButton(false) == 2) break;
    delay(50);
  }
  return WiFi.status() == WL_CONNECTED;
}

int failSel = 0;                // 0 = Retry, 1 = Setup again

void drawFailOptions() {
  const char *opt[] = {"Retry", "Setup"};
  gfx->fillRect(0, 122, 320, 28, C_BLACK);
  gfx->setTextSize(2);
  for (int i = 0; i < 2; i++) {
    int x = 8 + i * 124;
    if (i == failSel) gfx->fillRoundRect(x, 124, 112, 24, 4, C_RED);
    else              gfx->drawRoundRect(x, 124, 112, 24, 4, C_GREY);
    gfx->setTextColor(i == failSel ? C_CREAM : C_GREY);
    gfx->setCursor(x + 26, 129);
    gfx->print(opt[i]);
  }
}

void drawNetFail() {
  drawHeader("NET RADIO");
  gfx->setTextSize(2);
  gfx->setTextColor(C_ALERT);
  gfx->setCursor(8, 40);
  gfx->print("Couldn't join");
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 62);
  gfx->print(savedSsid.substring(0, 25));
  gfx->setTextSize(1);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 90);
  gfx->print("Wrong password, out of range, or a 5 GHz-only");
  gfx->setCursor(8, 102);
  gfx->print("network (the ESP32 only does 2.4 GHz).");
  drawFailOptions();
  gfx->setTextSize(1);
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 160);
  gfx->print("Turn: choose   Press: OK   Hold: menu");
}

void drawNetList();

void goOnline() {
  netSetupMode = false;
  if (connectHome()) {
    startWebServer();
    netSel = 0;
    netTop = 0;
    screen = NET_LIST;
    drawNetList();
  } else {
    WiFi.disconnect(true);
    failSel = 0;
    screen = NET_FAIL;
    drawNetFail();
  }
}

// ---- Station list ----

void drawNetList() {
  drawHeader("NET RADIO");
  headerNoteC("online", C_GREEN);
  int total = NET_ACTIONS + stCount;
  for (int r = 0; r < LIST_ROWS; r++) {
    int i = netTop + r;
    if (i >= total) break;
    int y = 36 + r * 26;
    bool sel = (i == netSel);
    if (sel) gfx->fillRect(0, y - 3, 320, 24, C_RED);
    gfx->setTextSize(2);
    gfx->setCursor(6, y + 2);
    if (i < NET_ACTIONS) {
      gfx->setTextColor(C_CREAM);
      gfx->print("> ");
      gfx->print(netActions[i]);
    } else {
      gfx->setTextColor(sel ? C_CREAM : C_WHITE);
      gfx->print(String(stName[i - NET_ACTIONS]).substring(0, 25));
    }
  }
  if (stCount == 0) {
    gfx->setTextSize(1);
    gfx->setTextColor(C_GREY);
    gfx->setCursor(8, 100);
    gfx->print("No stations yet - use Edit stations.");
  }
}

void drawNetEditQR() {
  drawHeader("EDIT");
  String url = "http://" + WiFi.localIP().toString() + "/";
  drawQRText(url.c_str(), 4, 34, 134);
  int x = 146;
  gfx->setTextSize(1);
  gfx->setTextColor(C_CREAM);  gfx->setCursor(x, 40);  gfx->print("Scan to edit stations");
  gfx->setTextColor(C_WHITE);  gfx->setCursor(x, 56);  gfx->print("or browse to:");
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);  gfx->setCursor(x, 70);  gfx->print(WiFi.localIP().toString());
  gfx->setTextSize(1);
  gfx->setTextColor(C_WHITE);  gfx->setCursor(x, 98);  gfx->print("Phone must be on the");
  gfx->setCursor(x, 110);      gfx->print("same WiFi network.");
  gfx->setTextColor(C_GREY);   gfx->setCursor(x, 160); gfx->print("Press: back");
}

void drawNetForget() {
  drawHeader("FORGET WIFI");
  gfx->setTextSize(2);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 44);
  gfx->print("Forget saved WiFi");
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 66);
  gfx->print(savedSsid.substring(0, 25));
  gfx->setTextSize(1);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 96);
  gfx->print("Your stations are kept. Setup starts again.");
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 160);
  gfx->print("Press: forget   Hold: cancel");
}

void forgetWifi() {
  prefs.remove("wssid");
  prefs.remove("wpass");
  savedSsid = "";
  savedPass = "";
  startSetup();
}

// ---- Now playing ----

void drawNetTitle() {
  gfx->fillRect(0, 58, 320, 30, C_BLACK);
  gfx->setTextSize(1);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 62);
  gfx->print(String(streamTitle).substring(0, 100));
}

// 0 = connecting, 1 = playing, 2 = no stream, 3 = paused
void drawNetStatus() {
  int st = netPaused ? 3 : (audioRunning ? 1 : (millis() - playStart < 10000 ? 0 : 2));
  if (st == lastStatusShown) return;
  lastStatusShown = st;
  gfx->fillRect(0, 90, 320, 22, C_BLACK);
  gfx->setTextSize(2);
  gfx->setCursor(8, 92);
  if (st == 1)      { gfx->setTextColor(C_GREEN); gfx->print("Playing"); }
  else if (st == 0) { gfx->setTextColor(C_AMBER); gfx->print("Connecting..."); }
  else if (st == 3) { gfx->setTextColor(C_AMBER); gfx->print("Paused"); }
  else              { gfx->setTextColor(C_GREY);  gfx->print("No stream - check URL"); }
}

void drawNetVol() {
  gfx->fillRect(0, 114, 320, 24, C_BLACK);
  gfx->fillRoundRect(8, 116, 48, 20, 4, C_RED);
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(14, 119);
  gfx->print("VOL");
  gfx->drawRect(64, 120, 200, 12, C_GREY);
  gfx->fillRect(64, 120, netVolume * 200 / 21, 12, C_CREAM);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(272, 119);
  gfx->print(netVolume);
}

void drawNetPlay() {
  drawHeader("NET RADIO");
  headerNoteC("LIVE", C_RED);
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 38);
  gfx->print(String(stName[nowPlaying]).substring(0, 25));
  drawNetTitle();
  lastStatusShown = -1;
  drawNetStatus();
  drawNetVol();
  gfx->setTextSize(1);
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 160);
  gfx->print("Turn: volume   Press: pause   Hold: back");
}

void playStation(int i) {
  nowPlaying = i;
  netPaused = false;
  playStart = millis();
  streamTitle[0] = '\0';
  titleChanged = false;
  audioRunning = false;
  audioSend(CMD_VOL, nullptr, netVolume);
  audioSend(CMD_PLAY, stUrl[i], 0);
  screen = NET_PLAY;
  drawNetPlay();
}

void setNetVolume(int v) {
  netVolume = constrain(v, 0, 21);
  audioSend(CMD_VOL, nullptr, netVolume);
  drawNetVol();
  markDirty();
}

// ---- Called every loop while in Net Radio ----
void netService() {
  server.handleClient();
  if (needConnect) {                               // a save asked us to (re)join WiFi
    needConnect = false;
    delay(300);                                    // let the "Saved" page reach the phone
    audioStop();
    if (netSetupMode) {
      dns.stop();
      WiFi.softAPdisconnect(true);
    }
    goOnline();
  }
  if (stationsChanged) {                           // edited from the phone
    stationsChanged = false;
    if (screen == NET_LIST || screen == NET_EDITQR) {
      netSel = 0;
      netTop = 0;
      screen = NET_LIST;
      drawNetList();
    }
  }
}

void enterNet() {
  loadNetSettings();
  startAudioTask();
  if (savedSsid.length() == 0) startSetup();      // first time: phone setup
  else goOnline();
}

void leaveNet() {
  if (settingsDirty) saveSettings();
  stopNetServices();
  screen = MENU;
  drawMenu();
}

// ================= POWER =================
// The T-Embed has no power switch, so "off" = peripherals unpowered + ESP32 deep sleep.
// Pressing the knob (GPIO 0) wakes it, which reboots into the splash screen.

void drawPowerConfirm() {
  drawHeader("POWER OFF");
  gfx->setTextSize(2);
  gfx->setTextColor(C_WHITE);
  gfx->setCursor(8, 48);
  gfx->print("Power off Rootfox?");
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 80);
  gfx->print("Press knob to wake");
  gfx->setTextSize(1);
  gfx->setTextColor(C_GREY);
  gfx->setCursor(8, 112);
  gfx->print("Deep sleep still uses a little battery.");
  gfx->setCursor(8, 160);
  gfx->print("Press: power off   Hold: cancel");
}

void powerOff() {
  if (settingsDirty) saveSettings();
  rx.setAudioMute(true);                           // radio amp off
  audioStop();
  WiFi.mode(WIFI_OFF);

  drawHeader("POWER OFF");
  gfx->setTextSize(2);
  gfx->setTextColor(C_CREAM);
  gfx->setCursor(8, 70);
  gfx->print("Goodbye.");
  delay(800);

  digitalWrite(PIN_LCD_BL, LOW);                   // backlight off
  digitalWrite(PIN_POWER_ON, LOW);                 // cut power to screen, radio, amps

  while (digitalRead(ENC_BTN) == LOW) delay(10);   // wait for release, or it wakes at once
  delay(200);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)ENC_BTN, 0);  // wake when the knob is pressed (LOW)
  esp_deep_sleep_start();                          // never returns; wake = reboot
}

// ================= SETUP / LOOP =================

void setup() {
  Serial.begin(115200);
  pinMode(PIN_POWER_ON, OUTPUT);
  digitalWrite(PIN_POWER_ON, HIGH);
  gfx->begin();
  pinMode(PIN_LCD_BL, OUTPUT);
  digitalWrite(PIN_LCD_BL, HIGH);

  bootSplash();

  pinMode(ENC_A, INPUT_PULLUP);
  pinMode(ENC_B, INPUT_PULLUP);
  pinMode(ENC_BTN, INPUT_PULLUP);
  lastA = digitalRead(ENC_A);

  WiFi.mode(WIFI_OFF);

  // Load last station and volume from flash (defaults on first boot)
  prefs.begin("rootfox", false);
  fmFreq = prefs.getUShort("freq", DEFAULT_FREQ);
  if (fmFreq < 8750 || fmFreq > 10800) fmFreq = DEFAULT_FREQ;   // sanity check
  fmVolume = constrain(prefs.getUChar("vol", DEFAULT_VOLUME), 0, 63);

  Wire.begin(I2C_SDA, I2C_SCL);
  rx.setDeviceI2CAddress(1);
  rx.setup(SI_RESET, FM_FUNCTION);
  rx.setAudioMuteMcuPin(AUDIO_MUTE);
  delay(300);
  rx.setFM(8750, 10800, fmFreq, 10);
  rx.setFMDeEmphasis(1);
  rx.RdsInit();
  rx.setRdsConfig(1, 2, 2, 2, 2);
  rx.setVolume(fmVolume);
  rx.setAudioMute(true);

  drawMenu();
}

void loop() {
  int move = readKnob();
  int btn = readButton(screen == FM_APP);           // double-press only on FM

  switch (screen) {
    case MENU:
      if (move != 0) {
        selected = (selected + move + itemCount) % itemCount;
        drawMenu();
      }
      if (btn == 1) {
        if (selected == 0)      enterFm();
        else if (selected == 1) enterWifi();
        else if (selected == 2) enterBle();
        else if (selected == 3) enterNet();
        else if (selected == 5) { screen = POWER_CONFIRM; drawPowerConfirm(); }
        else { screen = OTHER_APP; drawOtherApp(); }
      }
      break;

    case FM_APP:
      if (btn == 2) { leaveFm(); break; }                         // hold = menu
      if (btn == 1) {                                             // press = TUNE <-> VOL
        fmMode = (fmMode == TUNE) ? VOL : TUNE;
        drawMode();
      }
      if (btn == 3) { rx.seekStationUp(); tuned(); }              // double = seek
      if (move != 0) {
        if (fmMode == TUNE) {
          if (move == 1) rx.frequencyUp();
          else           rx.frequencyDown();
          tuned();
        } else {
          setVolume(fmVolume + move * VOLUME_STEP);
        }
      }
      if (settingsDirty && millis() - lastEdit > SAVE_DELAY_MS) saveSettings();
      if (millis() - lastSignal > 500) { drawSignal(); lastSignal = millis(); }
      if (millis() - lastRDS > 90) {
        if (snr >= 12) checkRDS();
        lastRDS = millis();
      }
      break;

    case WIFI_APP:
      if (btn == 2) { leaveWifi(); break; }                       // hold = menu
      if (move != 0) {
        listMove(wifiSel, wifiTop, WIFI_ACTIONS + wifiCount, move);
        drawWifiList();
      }
      if (btn == 1) wifiSelect();                                 // press = open row
      break;

    case WIFI_DETAIL:
    case WIFI_CHAN:
    case WIFI_TWIN:
      if (btn != 0) { screen = WIFI_APP; drawWifiList(); }        // back to list
      break;

    case BLE_APP:
      if (btn == 2) { leaveBle(); break; }
      if (move != 0) {
        listMove(bleSel, bleTop, 1 + bleCount, move);
        drawBleList();
      }
      if (btn == 1) {
        if (bleSel == 0) bleScan();
        else { screen = BLE_DETAIL; drawBleDetail(bleSel - 1); }
      }
      break;

    case BLE_DETAIL:
      if (btn == 1) enterHunt(bleSel - 1);                        // press = hunt
      if (btn == 2) { screen = BLE_APP; drawBleList(); }          // hold = list
      break;

    case BLE_HUNT:
      if (btn != 0) { stopHunt(); screen = BLE_DETAIL; drawBleDetail(bleSel - 1); break; }
      huntStep();                                                 // updates about once a second
      break;

    case NET_SETUP:
      netService();
      if (screen != NET_SETUP) break;
      if (btn == 2) leaveNet();                                   // hold = cancel
      break;

    case NET_FAIL:
      if (move != 0) { failSel ^= 1; drawFailOptions(); }        // turn = choose
      if (btn == 1) { if (failSel == 0) goOnline(); else startSetup(); }
      if (btn == 2) leaveNet();
      break;

    case NET_LIST:
      netService();
      if (screen != NET_LIST) break;
      if (btn == 2) { leaveNet(); break; }
      if (move != 0) {
        listMove(netSel, netTop, NET_ACTIONS + stCount, move);
        drawNetList();
      }
      if (btn == 1) {
        if (netSel == 0)      { screen = NET_EDITQR; drawNetEditQR(); }
        else if (netSel == 1) { screen = NET_FORGET; drawNetForget(); }
        else playStation(netSel - NET_ACTIONS);
      }
      break;

    case NET_PLAY:
      netService();
      if (screen != NET_PLAY) break;
      if (btn == 2) { audioStop(); screen = NET_LIST; drawNetList(); break; }  // hold = back to list
      if (btn == 1) {                                             // press = pause / resume
        netPaused = !netPaused;
        audioSend(CMD_PAUSE, nullptr, 0);
        drawNetStatus();
      }
      if (move != 0) setNetVolume(netVolume + move);              // turn = volume
      if (titleChanged) { titleChanged = false; drawNetTitle(); }
      if (millis() - lastNetStatus > 500) { drawNetStatus(); lastNetStatus = millis(); }
      if (settingsDirty && millis() - lastEdit > SAVE_DELAY_MS) saveSettings();
      break;

    case NET_EDITQR:
      netService();
      if (screen != NET_EDITQR) break;
      if (btn != 0) { screen = NET_LIST; drawNetList(); }
      break;

    case NET_FORGET:
      if (btn == 1) forgetWifi();
      if (btn == 2) { screen = NET_LIST; drawNetList(); }
      break;

    case POWER_CONFIRM:
      if (btn == 1) powerOff();
      if (btn == 2) { screen = MENU; drawMenu(); }
      break;

    case OTHER_APP:
      if (btn != 0) { screen = MENU; drawMenu(); }
      break;
  }
}
