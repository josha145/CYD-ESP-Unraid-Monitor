// Unraid Panel — monitor & control an Unraid 7.2+ server from a 2.8" ESP32-32E touch display.
// Talks to the built-in Unraid GraphQL API (http(s)://<server>/graphql) with an API key.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <time.h>
#include <math.h>
#include <vector>
#include <algorithm>
#include <esp_attr.h>
#include <esp_system.h>

// Anti-aliased Inter fonts (generated with tools/make_vlw_font.py)
#include "fonts/InterMed12.h"
#include "fonts/InterSemi15.h"
#include "fonts/InterBold20.h"
#include "fonts/InterBold28.h"

// ---------- Hardware ----------
#define XPT_IRQ  36
#define XPT_MOSI 32
#define XPT_MISO 39
#define XPT_CLK  25
#define XPT_CS   33

TFT_eSPI tft;
TFT_eSprite spr(&tft);
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(XPT_CS, XPT_IRQ);
Preferences prefs;

// ---------- Layout ----------
const int SCR_W = 320, SCR_H = 240;
const int HEADER_H = 26;
const int TABS_H = 38;
const int CONTENT_Y = HEADER_H;                      // 26
const int CONTENT_B = SCR_H - TABS_H;                // 202 (first row of the tab bar)
const char* AP_NAME = "UnraidPanel-Setup";

// Fonts
#define F_S  InterMed12     // labels, captions
#define F_M  InterSemi15    // body text, buttons
#define F_L  InterBold20    // values, dialog titles
#define F_XL InterBold28    // splash

// Palette (set in initColors)
uint16_t C_BG, C_CARD, C_CARD2, C_LINE, C_TEXT, C_DIM, C_MUTED,
         C_ACC, C_OK, C_BAD, C_WARN,
         C_ACC_BG, C_OK_BG, C_BAD_BG, C_WARN_BG;

// ---------- Config ----------
String cfgUrl, cfgKey, gqlUrl;
bool cfgInvert = false;
struct Cal { bool valid = false; bool swap = false; int x1, x2, y1, y2; } cal;

// ---------- Data ----------
struct Item { String id; String name; String state; bool running; };
struct Disk { String name; String status; int temp; bool hasTemp; bool spinning; };

struct State {
  bool ok = false; String err;
  String hostname = "Unraid";
  String arrayState = "?";
  float cpu = -1, mem = -1;
  double usedKB = 0, totalKB = 0;
  long uptimeSecs = -1;
  std::vector<Disk> disks;
  bool dockerOk = false; String dockerErr; std::vector<Item> containers;
  bool vmsOk = false; String vmsErr; std::vector<Item> vms;
  bool parityOk = false; String parityStatus; float parityProgress = -1;
} S;

enum ActKind { A_NONE, A_DOCKER_START, A_DOCKER_STOP, A_VM_START, A_VM_STOP,
               A_ARRAY_START, A_ARRAY_STOP, A_PARITY_START, A_PARITY_CANCEL };
struct Action { ActKind kind = A_NONE; String id; String label; };

SemaphoreHandle_t mtx;
Action pending;
volatile bool dataDirty = true;
volatile bool forceAll = true;
enum ToastKind { TK_INFO, TK_OK, TK_BAD };
String toastMsg; uint32_t toastUntil = 0; ToastKind toastKind = TK_INFO;

void lock()   { xSemaphoreTake(mtx, portMAX_DELAY); }
void unlock() { xSemaphoreGive(mtx); }

// ---------- UI state ----------
enum Tab { T_OVERVIEW, T_DOCKER, T_VMS, T_ARRAY };
enum Modal { M_NONE, M_CONFIRM, M_SETTINGS };
enum BtnType { B_TAB, B_HEADER, B_ITEM, B_PREV, B_NEXT, B_ARRAY, B_PARITY,
               B_OK, B_CANCEL, B_SET_PORTAL, B_SET_CAL, B_SET_INVERT };
struct Btn { int16_t x, y, w, h; BtnType t; int16_t idx; };
std::vector<Btn> btns;
bool collectBtns = true;          // only register buttons on the first render strip
Tab tab = T_OVERVIEW;
Modal modal = M_NONE;
Action confirmAct; String confirmText, confirmSub; uint16_t confirmTone;
int pageDocker = 0, pageVms = 0, pageDisks = 0;
bool uiDirty = true;
bool wantCalibrate = false;
const int ROWS_PER_PAGE = 5;
const int DISK_ROWS = 7;

// ---------- Rendering target ----------
// The screen is rendered in horizontal strips through one 16-bit sprite (full colour,
// no flicker, ~51 KB RAM). If that can't be allocated we draw straight to the panel.
TFT_eSPI* G = &tft;
int stripH = 0;                   // 0 = drawing directly to the display
const uint8_t* loadedFont[2] = {nullptr, nullptr};

// ---------- Crash diagnostics ----------
// Kept in RTC memory, which survives a crash reboot, so the next boot can say what was going on.
RTC_NOINIT_ATTR uint32_t rtcMagic, rtcDrawStage, rtcFetchStage, rtcMinHeap, rtcCrashes;
const uint32_t RTC_MAGIC = 0x55504E31;
enum { ST_IDLE, ST_DRAW, ST_PUSH, ST_CORE, ST_DOCKER, ST_VMS, ST_PARITY, ST_ACTION };
const char* stageName(uint32_t s) {
  switch (s) {
    case ST_DRAW: return "drawing"; case ST_PUSH: return "sending to screen";
    case ST_CORE: return "fetching status"; case ST_DOCKER: return "fetching Docker";
    case ST_VMS: return "fetching VMs"; case ST_PARITY: return "fetching parity";
    case ST_ACTION: return "running an action"; default: return "idle";
  }
}

// =====================================================================
// Helpers
// =====================================================================
uint16_t rgb(uint32_t hex) { return tft.color565((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF); }
uint16_t tint(uint16_t c, uint8_t amount = 46) { return tft.alphaBlend(amount, c, C_CARD); }

void initColors() {
  C_BG    = rgb(0x0B0D12);
  C_CARD  = rgb(0x171A22);
  C_CARD2 = rgb(0x232733);
  C_LINE  = rgb(0x2E3341);
  C_TEXT  = rgb(0xECEEF3);
  C_DIM   = rgb(0x8C93A3);
  C_MUTED = rgb(0x5A6170);
  C_ACC   = rgb(0xFF6A2B);   // Unraid orange
  C_OK    = rgb(0x34D399);
  C_BAD   = rgb(0xF87171);
  C_WARN  = rgb(0xFBBF24);
  C_ACC_BG = tint(C_ACC); C_OK_BG = tint(C_OK); C_BAD_BG = tint(C_BAD); C_WARN_BG = tint(C_WARN);
}

// TFT_eSPI's loadFont() mallocs and parses a font's glyph table on every call. Parse each font
// once at boot and afterwards just point the drawing object at the cached tables, so drawing
// never touches the heap (the fetch task may be using most of it for an HTTPS handshake).
struct FontCache {
  const uint8_t* src = nullptr;
  TFT_eSPI::fontMetrics m;
  uint16_t* uni; uint8_t *h, *w, *adv; int16_t* dy; int8_t* dx; uint32_t* bmp;
} fontCache[4];

void cacheFont(int i, const uint8_t* f) {
  FontCache& c = fontCache[i];
  tft.loadFont(f);
  c.src = f; c.m = tft.gFont;
  c.uni = tft.gUnicode; c.h = tft.gHeight; c.w = tft.gWidth; c.adv = tft.gxAdvance;
  c.dy = tft.gdY; c.dx = tft.gdX; c.bmp = tft.gBitmap;
  // detach the tables so TFT_eSPI never frees them
  tft.gUnicode = nullptr; tft.gHeight = nullptr; tft.gWidth = nullptr; tft.gxAdvance = nullptr;
  tft.gdY = nullptr; tft.gdX = nullptr; tft.gBitmap = nullptr; tft.fontLoaded = false;
}

void initFonts() { cacheFont(0, F_S); cacheFont(1, F_M); cacheFont(2, F_L); cacheFont(3, F_XL); }

void useFont(const uint8_t* f) {
  int i = G == &tft ? 0 : 1;
  if (loadedFont[i] == f) return;
  for (FontCache& c : fontCache) {
    if (c.src != f) continue;
    G->gFont = c.m;
    G->gUnicode = c.uni; G->gHeight = c.h; G->gWidth = c.w; G->gxAdvance = c.adv;
    G->gdY = c.dy; G->gdX = c.dx; G->gBitmap = c.bmp; G->fontLoaded = true;
    loadedFont[i] = f;
    return;
  }
}

int textW(const String& s, const uint8_t* f) { useFont(f); return G->textWidth(s); }

String fitText(String s, int maxW, const uint8_t* f) {
  useFont(f);
  if (G->textWidth(s) <= maxW) return s;
  while (s.length() > 1 && G->textWidth(s + "…") > maxW) s.remove(s.length() - 1);
  return s + "…";
}

// Draw text with its cap height centred on y. align: 0 = left, 1 = centre, 2 = right.
// bg is only used when drawing straight to the panel; sprites blend with what's underneath.
void txt(const String& s, int x, int y, int align, const uint8_t* f, uint16_t fg, uint16_t bg) {
  useFont(f);
  G->setTextDatum(align == 0 ? L_BASELINE : align == 1 ? C_BASELINE : R_BASELINE);
  if (G == &tft) G->setTextColor(fg, bg); else G->setTextColor(fg);
  G->drawString(s, x, y + G->gFont.ascent / 2);
}

void rrect(int x, int y, int w, int h, int r, uint16_t c, uint16_t bg) {
  G->fillSmoothRoundRect(x, y, w, h, r, c, bg);
}

void dot(int x, int y, int r, uint16_t c, uint16_t bg) { G->fillSmoothCircle(x, y, r, c, bg); }

// Anti-aliased line with round ends, drawn pixel by pixel so it works with strip rendering.
void aaLine(float ax, float ay, float bx, float by, float wd, uint16_t c, uint16_t bg) {
  float r = wd / 2, dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
  int x0 = floor(min(ax, bx) - r - 1), x1 = ceil(max(ax, bx) + r + 1);
  int y0 = floor(min(ay, by) - r - 1), y1 = ceil(max(ay, by) + r + 1);
  for (int y = y0; y <= y1; y++) {
    for (int x = x0; x <= x1; x++) {
      float t = l2 > 0 ? ((x - ax) * dx + (y - ay) * dy) / l2 : 0;
      t = constrain(t, 0.0f, 1.0f);
      float ex = x - (ax + t * dx), ey = y - (ay + t * dy);
      float a = r + 0.5f - sqrtf(ex * ex + ey * ey);
      if (a <= 0) continue;
      if (a >= 1) { G->drawPixel(x, y, c); continue; }
      uint16_t under = G == &tft ? bg : G->readPixel(x, y);
      G->drawPixel(x, y, G->alphaBlend((uint8_t)(a * 255), c, under));
    }
  }
}

double toNum(JsonVariantConst v) {
  if (v.is<const char*>()) return atof(v.as<const char*>());
  return v.as<double>();
}

String fmtUptime(long s) {
  if (s < 0) return "--";
  long d = s / 86400, h = (s % 86400) / 3600, m = (s % 3600) / 60;
  char b[24];
  if (d > 0) snprintf(b, sizeof(b), "%ldd %ldh", d, h);
  else       snprintf(b, sizeof(b), "%ldh %ldm", h, m);
  return String(b);
}

// "NEVER_RUN" -> "Never run"
String pretty(String s) {
  s.replace("_", " ");
  s.toLowerCase();
  if (s.length()) s.setCharAt(0, toupper(s[0]));
  return s;
}

uint16_t pctColor(float p) { return p < 70 ? C_OK : (p < 90 ? C_WARN : C_BAD); }
uint16_t tempColor(int t)  { return t >= 50 ? C_BAD : (t >= 45 ? C_WARN : C_OK); }

void setToast(const String& m, uint32_t ms = 3500, ToastKind k = TK_INFO) {
  toastMsg = m; toastUntil = millis() + ms; toastKind = k;
}

void addBtn(int x, int y, int w, int h, BtnType t, int idx = 0) {
  if (collectBtns) btns.push_back({(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h, t, (int16_t)idx});
}

// Pill button with a text label
void pillBtn(int x, int y, int w, int h, const String& label, uint16_t bg, uint16_t fg, uint16_t under,
             BtnType t, int idx = 0) {
  rrect(x, y, w, h, h / 2 > 12 ? 12 : h / 2, bg, under);
  txt(fitText(label, w - 12, F_M), x + w / 2, y + h / 2, 1, F_M, fg, bg);
  addBtn(x, y, w, h, t, idx);
}

// ---------- Icons ----------
void iconGrid(int cx, int cy, uint16_t c, uint16_t bg) {
  for (int i = 0; i < 4; i++) rrect(cx - 7 + (i % 2) * 8, cy - 7 + (i / 2) * 8, 6, 6, 2, c, bg);
}
void iconDocker(int cx, int cy, uint16_t c, uint16_t bg) {   // stacked containers
  for (int i = 0; i < 3; i++) rrect(cx - 8 + i * 6, cy + 1, 5, 5, 1, c, bg);
  for (int i = 0; i < 2; i++) rrect(cx - 5 + i * 6, cy - 5, 5, 5, 1, c, bg);
  rrect(cx - 2, cy - 11, 5, 5, 1, c, bg);
}
void iconVm(int cx, int cy, uint16_t c, uint16_t bg) {       // monitor
  rrect(cx - 9, cy - 8, 18, 13, 3, c, bg);
  G->fillRect(cx - 7, cy - 6, 14, 9, bg);
  G->fillRect(cx - 1, cy + 5, 2, 3, c);
  rrect(cx - 5, cy + 7, 10, 2, 1, c, bg);
}
void iconDisk(int cx, int cy, uint16_t c, uint16_t bg) {     // two drive bays
  for (int i = 0; i < 2; i++) {
    int y = cy - 8 + i * 9;
    rrect(cx - 9, y, 18, 7, 2, c, bg);
    G->fillCircle(cx + 5, y + 3, 1, bg);
  }
}
void iconGear(int cx, int cy, uint16_t c, uint16_t bg) {
  for (int i = 0; i < 4; i++) {
    float a = i * PI / 4;
    aaLine(cx - cos(a) * 7, cy - sin(a) * 7, cx + cos(a) * 7, cy + sin(a) * 7, 3, c, bg);
  }
  dot(cx, cy, 5, c, bg);
  dot(cx, cy, 2, bg, c);
}
void iconWifi(int x, int y, int rssi, uint16_t on, uint16_t off) {  // x,y = bottom-left of bars
  int bars = rssi == 0 ? 0 : rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : 1;
  for (int i = 0; i < 4; i++) {
    int h = 3 + i * 3;
    G->fillRoundRect(x + i * 4, y - h, 3, h, 1, i < bars ? on : off);
  }
}
void iconPlay(int cx, int cy, uint16_t c) { G->fillTriangle(cx - 3, cy - 5, cx - 3, cy + 5, cx + 5, cy, c); }
void iconStop(int cx, int cy, uint16_t c, uint16_t bg) { rrect(cx - 4, cy - 4, 9, 9, 2, c, bg); }
void chevron(int cx, int cy, bool right, uint16_t c, uint16_t bg) {
  int d = right ? 1 : -1;
  aaLine(cx - 2 * d, cy - 5, cx + 2 * d, cy, 2, c, bg);
  aaLine(cx + 2 * d, cy, cx - 2 * d, cy + 5, 2, c, bg);
}

// Gauge ring: 270° sweep with the opening at the bottom.
void ring(int cx, int cy, int r, int th, float pct, uint16_t c, uint16_t bg) {
  G->drawSmoothArc(cx, cy, r, r - th, 45, 315, C_LINE, bg, true);
  if (pct <= 0) return;
  int end = 45 + (int)(270 * min(pct, 100.0f) / 100.0f);
  if (end <= 46) end = 46;
  G->drawArc(cx, cy, r, r - th, 45, end, c, bg, true);
  float rm = r - th / 2.0f;
  for (int a : {45, end}) {
    float rad = a * PI / 180.0f;
    G->fillSmoothCircle(cx - sin(rad) * rm, cy + cos(rad) * rm, th / 2, c);
  }
}

// =====================================================================
// Config / prefs
// =====================================================================
void loadConfig() {
  prefs.begin("upanel", true);
  cfgUrl = prefs.getString("url", "");
  cfgKey = prefs.getString("key", "");
  cfgInvert = prefs.getBool("inv", false);
  cal.valid = prefs.getBool("cal", false);
  cal.swap = prefs.getBool("cswap", false);
  cal.x1 = prefs.getInt("cx1", 0); cal.x2 = prefs.getInt("cx2", 1);
  cal.y1 = prefs.getInt("cy1", 0); cal.y2 = prefs.getInt("cy2", 1);
  prefs.end();
}

void computeGqlUrl() {
  String u = cfgUrl; u.trim();
  if (u.length() && !u.startsWith("http://") && !u.startsWith("https://")) u = "http://" + u;
  while (u.endsWith("/")) u.remove(u.length() - 1);
  if (!u.endsWith("/graphql")) u += "/graphql";
  gqlUrl = u;
}

// =====================================================================
// Full-screen messages (drawn straight to the panel)
// =====================================================================
void screenMsg(const String& title, const String& l1, const String& l2, uint16_t titleCol) {
  G = &tft;
  tft.fillScreen(C_BG);
  txt(title, SCR_W / 2, 96, 1, F_XL, titleCol, C_BG);
  if (l1.length()) txt(l1, SCR_W / 2, 134, 1, F_M, C_TEXT, C_BG);
  if (l2.length()) txt(l2, SCR_W / 2, 158, 1, F_S, C_DIM, C_BG);
}

// =====================================================================
// Touch
// =====================================================================
bool readRawAvg(int& rx, int& ry) {
  uint32_t t0 = millis();
  while (!ts.touched()) { if (millis() - t0 > 60000) return false; delay(10); }
  delay(60);
  long sx = 0, sy = 0; int n = 0;
  for (int i = 0; i < 20 && n < 12; i++) {
    if (ts.touched()) { TS_Point p = ts.getPoint(); if (p.z > 200) { sx += p.x; sy += p.y; n++; } }
    delay(10);
  }
  while (ts.touched()) delay(10);
  delay(150);
  if (n == 0) return false;
  rx = sx / n; ry = sy / n;
  return true;
}

void drawTarget(int x, int y) {
  G = &tft;
  tft.drawSmoothCircle(x, y, 9, C_ACC, C_BG);
  tft.drawWideLine(x - 14, y, x - 4, y, 2, C_ACC, C_BG);
  tft.drawWideLine(x + 4, y, x + 14, y, 2, C_ACC, C_BG);
  tft.drawWideLine(x, y - 14, x, y - 4, 2, C_ACC, C_BG);
  tft.drawWideLine(x, y + 4, x, y + 14, 2, C_ACC, C_BG);
  tft.fillSmoothCircle(x, y, 2, C_TEXT, C_BG);
}

void calibrate() {
  const int px[3] = {20, 300, 20}, py[3] = {20, 20, 220};
  int rx[3], ry[3];
  for (;;) {
    bool good = true;
    for (int i = 0; i < 3 && good; i++) {
      screenMsg("Calibrate touch", "Tap the centre of the target", "A stylus works best  ·  " + String(i + 1) + " of 3", C_TEXT);
      drawTarget(px[i], py[i]);
      good = readRawAvg(rx[i], ry[i]);
    }
    if (!good) continue;
    int dxx = abs(rx[1] - rx[0]), dxy = abs(ry[1] - ry[0]);
    cal.swap = dxy > dxx;
    if (!cal.swap) { cal.x1 = rx[0]; cal.x2 = rx[1]; cal.y1 = ry[0]; cal.y2 = ry[2]; }
    else           { cal.x1 = ry[0]; cal.x2 = ry[1]; cal.y1 = rx[0]; cal.y2 = rx[2]; }
    if (abs(cal.x2 - cal.x1) < 400 || abs(cal.y2 - cal.y1) < 400) {
      screenMsg("Let's try again", "That tap didn't line up", "", C_BAD);
      delay(1500);
      continue;
    }
    break;
  }
  cal.valid = true;
  prefs.begin("upanel", false);
  prefs.putBool("cal", true); prefs.putBool("cswap", cal.swap);
  prefs.putInt("cx1", cal.x1); prefs.putInt("cx2", cal.x2);
  prefs.putInt("cy1", cal.y1); prefs.putInt("cy2", cal.y2);
  prefs.end();
}

bool getTouch(int& x, int& y) {
  if (!ts.touched()) return false;
  TS_Point p = ts.getPoint();
  if (p.z < 200) return false;
  int rx = cal.swap ? p.y : p.x;
  int ry = cal.swap ? p.x : p.y;
  x = 20 + (long)(rx - cal.x1) * 280 / (cal.x2 - cal.x1);
  y = 20 + (long)(ry - cal.y1) * 200 / (cal.y2 - cal.y1);
  x = constrain(x, 0, SCR_W - 1);
  y = constrain(y, 0, SCR_H - 1);
  return true;
}

// =====================================================================
// Unraid GraphQL
// =====================================================================
WiFiClient plainClient;
WiFiClientSecure secureClient;

bool gql(const char* query, const String& id, JsonDocument& out, String& err, uint32_t timeoutMs) {
  String body;
  {
    JsonDocument req;
    req["query"] = query;
    if (id.length()) req["variables"]["id"] = id;
    serializeJson(req, body);
  }
  HTTPClient http;
  bool okBegin = gqlUrl.startsWith("https://") ? http.begin(secureClient, gqlUrl)
                                               : http.begin(plainClient, gqlUrl);
  if (!okBegin) { err = "Bad URL"; return false; }
  http.setTimeout(timeoutMs);
  http.setConnectTimeout(5000);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-api-key", cfgKey);
  int code = http.POST(body);
  if (code <= 0) { err = http.errorToString(code); http.end(); return false; }
  String payload = http.getString();
  http.end();
  if (code == 301 || code == 302 || code == 307 || code == 308) {
    err = "Redirected - try https:// URL"; return false;
  }
  DeserializationError de = deserializeJson(out, payload);
  if (de) { err = "HTTP " + String(code) + " / bad JSON"; return false; }
  if (out["data"].isNull()) {
    const char* m = out["errors"][0]["message"] | (const char*)nullptr;
    if (!m) m = out["message"] | (const char*)nullptr;
    err = m ? String(m) : ("HTTP " + String(code));
    return false;
  }
  return true;
}

long parseUptime(const char* up) {
  if (!up || !*up) return -1;
  if (strchr(up, 'T')) {  // ISO boot time
    struct tm t = {};
    if (sscanf(up, "%d-%d-%dT%d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday,
               &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return -1;
    t.tm_year -= 1900; t.tm_mon -= 1;
    time_t boot = mktime(&t);   // TZ is UTC
    time_t now = time(nullptr);
    if (now < 1700000000) return -1;  // NTP not synced yet
    return (long)(now - boot);
  }
  return atol(up);
}

void addDisks(std::vector<Disk>& v, JsonVariantConst arr) {
  for (JsonVariantConst d : arr.as<JsonArrayConst>()) {
    Disk k;
    k.name = d["name"] | "?";
    String st = d["status"] | "";
    if (st.startsWith("DISK_")) st = st.substring(5);
    k.status = st;
    k.hasTemp = !d["temp"].isNull();
    k.temp = d["temp"] | 0;
    k.spinning = d["isSpinning"] | true;
    v.push_back(k);
  }
}

const char* Q_CORE =
  "query{info{os{hostname uptime}}metrics{cpu{percentTotal}memory{percentTotal}}"
  "array{state capacity{kilobytes{used total}}"
  "parities{name status temp isSpinning}disks{name status temp isSpinning}"
  "caches{name status temp isSpinning}}}";
const char* Q_DOCKER = "query{docker{containers(skipCache:true){id names state}}}";
const char* Q_VMS    = "query{vms{domains{id name state}}}";
const char* Q_PARITY = "query{array{parityCheckStatus{status progress}}}";

void fetchCore() {
  JsonDocument d; String err;
  bool ok = gql(Q_CORE, "", d, err, 10000);
  lock();
  S.ok = ok; S.err = err;
  if (ok) {
    JsonVariantConst data = d["data"].as<JsonVariantConst>();
    S.hostname = data["info"]["os"]["hostname"] | "Unraid";
    S.uptimeSecs = parseUptime(data["info"]["os"]["uptime"] | "");
    S.cpu = data["metrics"]["cpu"]["percentTotal"] | -1.0f;
    S.mem = data["metrics"]["memory"]["percentTotal"] | -1.0f;
    S.arrayState = data["array"]["state"] | "?";
    S.usedKB = toNum(data["array"]["capacity"]["kilobytes"]["used"]);
    S.totalKB = toNum(data["array"]["capacity"]["kilobytes"]["total"]);
    S.disks.clear();
    addDisks(S.disks, data["array"]["parities"]);
    addDisks(S.disks, data["array"]["disks"]);
    addDisks(S.disks, data["array"]["caches"]);
  }
  dataDirty = true;
  unlock();
}

bool byName(const Item& a, const Item& b) {
  String x = a.name, y = b.name; x.toLowerCase(); y.toLowerCase();
  return x < y;
}

void fetchDocker() {
  JsonDocument d; String err;
  bool ok = gql(Q_DOCKER, "", d, err, 10000);
  std::vector<Item> v;
  if (ok) {
    for (JsonVariantConst c : d["data"]["docker"]["containers"].as<JsonArrayConst>()) {
      Item it;
      it.id = c["id"] | "";
      String n = c["names"][0] | "?";
      if (n.startsWith("/")) n = n.substring(1);
      it.name = n;
      it.state = c["state"] | "?";
      it.running = it.state == "RUNNING";
      v.push_back(it);
    }
    std::sort(v.begin(), v.end(), byName);
  }
  lock();
  S.dockerOk = ok; S.dockerErr = err;
  if (ok) S.containers = v;
  dataDirty = true;
  unlock();
}

void fetchVms() {
  JsonDocument d; String err;
  bool ok = gql(Q_VMS, "", d, err, 10000);
  std::vector<Item> v;
  if (ok) {
    for (JsonVariantConst c : d["data"]["vms"]["domains"].as<JsonArrayConst>()) {
      Item it;
      it.id = c["id"] | "";
      it.name = c["name"] | "?";
      it.state = c["state"] | "?";
      it.running = it.state == "RUNNING" || it.state == "PAUSED" || it.state == "IDLE";
      v.push_back(it);
    }
    std::sort(v.begin(), v.end(), byName);
  }
  lock();
  S.vmsOk = ok; S.vmsErr = err;
  if (ok) S.vms = v;
  dataDirty = true;
  unlock();
}

void fetchParity() {
  JsonDocument d; String err;
  bool ok = gql(Q_PARITY, "", d, err, 10000);
  lock();
  S.parityOk = ok;
  if (ok) {
    S.parityStatus = d["data"]["array"]["parityCheckStatus"]["status"] | "?";
    S.parityProgress = d["data"]["array"]["parityCheckStatus"]["progress"] | -1.0f;
  }
  dataDirty = true;
  unlock();
}

void runAction(const Action& a) {
  const char* q = nullptr;
  switch (a.kind) {
    case A_DOCKER_START: q = "mutation($id:PrefixedID!){docker{start(id:$id){id state}}}"; break;
    case A_DOCKER_STOP:  q = "mutation($id:PrefixedID!){docker{stop(id:$id){id state}}}"; break;
    case A_VM_START:     q = "mutation($id:PrefixedID!){vm{start(id:$id)}}"; break;
    case A_VM_STOP:      q = "mutation($id:PrefixedID!){vm{stop(id:$id)}}"; break;
    case A_ARRAY_START:  q = "mutation{array{setState(input:{desiredState:START}){state}}}"; break;
    case A_ARRAY_STOP:   q = "mutation{array{setState(input:{desiredState:STOP}){state}}}"; break;
    case A_PARITY_START: q = "mutation{parityCheck{start(correct:false)}}"; break;
    case A_PARITY_CANCEL:q = "mutation{parityCheck{cancel}}"; break;
    default: return;
  }
  JsonDocument d; String err;
  bool ok = gql(q, a.id, d, err, 60000);
  lock();
  if (ok) setToast("Done: " + a.label, 3000, TK_OK);
  else    setToast("Failed: " + err, 6000, TK_BAD);
  dataDirty = true;
  unlock();
}

void fetcherTask(void*) {
  uint32_t lastCore = 0, lastSlow = 0;
  bool first = true;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      lock(); S.ok = false; S.err = "WiFi disconnected"; dataDirty = true; unlock();
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    Action a; bool has = false;
    lock();
    if (pending.kind != A_NONE) { a = pending; pending = Action(); has = true; }
    unlock();
    if (has) { rtcFetchStage = ST_ACTION; runAction(a); forceAll = true; }

    uint32_t now = millis();
    bool all = forceAll; forceAll = false;
    if (first || all || now - lastCore >= 5000) { rtcFetchStage = ST_CORE; fetchCore(); lastCore = millis(); }
    if (first || all || now - lastSlow >= 15000) {
      rtcFetchStage = ST_DOCKER; fetchDocker();
      rtcFetchStage = ST_VMS;    fetchVms();
      rtcFetchStage = ST_PARITY; fetchParity();
      lastSlow = millis();
    }
    first = false;
    rtcFetchStage = ST_IDLE;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// =====================================================================
// Drawing
// =====================================================================
uint16_t arrayStateColor() {
  return S.arrayState == "STARTED" ? C_OK : (S.arrayState == "STOPPED" ? C_BAD : C_WARN);
}

void drawHeader() {
  // hostname
  String host = fitText(S.hostname, 130, F_M);
  txt(host, 10, HEADER_H / 2, 0, F_M, C_TEXT, C_BG);
  int x = 10 + textW(host, F_M) + 8;

  // array state chip
  uint16_t ac = arrayStateColor();
  String as = pretty(S.arrayState);
  int cw = textW(as, F_S) + 22;
  rrect(x, 5, cw, 17, 8, tint(ac, 60), C_BG);
  dot(x + 8, 13, 3, ac, tint(ac, 60));
  txt(as, x + 14, 13, 0, F_S, ac, tint(ac, 60));

  // connection: wifi bars (red when Unraid can't be reached) + settings gear
  bool wifi = WiFi.status() == WL_CONNECTED;
  iconWifi(SCR_W - 52, 19, wifi ? WiFi.RSSI() : 0, S.ok ? C_DIM : C_BAD, C_LINE);
  if (!S.ok) dot(SCR_W - 56, 7, 3, C_BAD, C_BG);
  iconGear(SCR_W - 16, 13, C_DIM, C_BG);
  addBtn(0, 0, SCR_W, HEADER_H, B_HEADER);
}

void drawTabs() {
  const char* names[4] = {"Overview", "Docker", "VMs", "Array"};
  int y = CONTENT_B;
  G->fillRect(0, y, SCR_W, TABS_H, C_CARD);
  G->drawFastHLine(0, y, SCR_W, C_LINE);
  for (int i = 0; i < 4; i++) {
    int x = i * 80, cx = x + 40;
    bool sel = i == (int)tab;
    uint16_t bg = C_CARD;
    if (sel) { rrect(x + 6, y + 4, 68, 31, 10, C_ACC_BG, C_CARD); bg = C_ACC_BG; }
    uint16_t c = sel ? C_ACC : C_DIM;
    int iy = y + 13;
    switch (i) {
      case 0: iconGrid(cx, iy, c, bg); break;
      case 1: iconDocker(cx, iy + 2, c, bg); break;
      case 2: iconVm(cx, iy, c, bg); break;
      case 3: iconDisk(cx, iy, c, bg); break;
    }
    txt(names[i], cx, y + 29, 1, F_S, sel ? C_TEXT : C_DIM, bg);
    addBtn(x, y, 80, TABS_H, B_TAB, i);
  }
}

// Card with an icon bubble, a title and a detail line, centred in the content area
void drawCenteredMsg(const String& title, const String& detail, const String& foot, uint16_t c) {
  int cy = CONTENT_Y + (CONTENT_B - CONTENT_Y) / 2;
  dot(SCR_W / 2, cy - 38, 18, tint(c, 70), C_BG);
  txt("!", SCR_W / 2, cy - 38, 1, F_L, c, tint(c, 70));
  txt(fitText(title, 300, F_L), SCR_W / 2, cy + 2, 1, F_L, C_TEXT, C_BG);
  if (detail.length()) txt(fitText(detail, 300, F_M), SCR_W / 2, cy + 28, 1, F_M, C_DIM, C_BG);
  if (foot.length())   txt(fitText(foot, 300, F_S), SCR_W / 2, cy + 50, 1, F_S, C_MUTED, C_BG);
}

void gaugeCard(int x, int y, const char* label, float pct) {
  const int w = 100, h = 84;
  rrect(x, y, w, h, 12, C_CARD, C_BG);
  int cx = x + w / 2, cy = y + 37;
  uint16_t c = pct >= 0 ? pctColor(pct) : C_MUTED;
  ring(cx, cy, 32, 6, pct, c, C_CARD);
  if (pct >= 0) {
    String num = String((int)round(pct));
    int w1 = textW(num, F_L), w2 = textW("%", F_S);
    int sx = cx - (w1 + w2 + 1) / 2;
    txt(num, sx, cy, 0, F_L, C_TEXT, C_CARD);
    txt("%", sx + w1 + 1, cy + 3, 0, F_S, C_DIM, C_CARD);
  } else {
    txt("--", cx, cy, 1, F_L, C_MUTED, C_CARD);
  }
  txt(label, cx, y + 74, 1, F_S, C_DIM, C_CARD);
}

void statTile(int x, int y, const char* label, const String& val, uint16_t vc) {
  const int w = 100, h = 38;
  rrect(x, y, w, h, 10, C_CARD, C_BG);
  txt(label, x + 10, y + 11, 0, F_S, C_MUTED, C_CARD);
  txt(fitText(val, w - 18, F_M), x + 10, y + 27, 0, F_M, vc, C_CARD);
}

void drawOverview() {
  if (!S.ok) {
    drawCenteredMsg("Can't reach Unraid", S.err.length() ? S.err : String("Connecting…"), gqlUrl, C_BAD);
    return;
  }
  int y = CONTENT_Y + 4;
  float ap = S.totalKB > 0 ? (float)(S.usedKB * 100.0 / S.totalKB) : -1;
  gaugeCard(6,   y, "CPU", S.cpu);
  gaugeCard(110, y, "Memory", S.mem);
  gaugeCard(214, y, "Array", ap);

  // hottest disk
  String hot = "--"; uint16_t hc = C_TEXT; int maxT = -1;
  for (auto& d : S.disks) if (d.hasTemp && d.temp > maxT) { maxT = d.temp; hot = d.name + "  " + String(d.temp) + "°"; }
  if (maxT >= 0) hc = tempColor(maxT);

  int dr = 0; for (auto& c : S.containers) if (c.running) dr++;
  int vr = 0; for (auto& v : S.vms) if (v.running) vr++;

  String par = "n/a";
  uint16_t pc = C_TEXT;
  if (S.parityOk) {
    par = pretty(S.parityStatus);
    if (S.parityStatus == "RUNNING" && S.parityProgress >= 0) { par = "Running " + String((int)S.parityProgress) + "%"; pc = C_WARN; }
    else if (S.parityStatus == "PAUSED") pc = C_WARN;
    else if (S.parityStatus == "FAILED") pc = C_BAD;
    else if (S.parityStatus == "COMPLETED") pc = C_OK;
  }

  // free space (the Array ring already shows % used)
  char cap[24];
  double freeKB = max(0.0, S.totalKB - S.usedKB);
  const double GB = 1024.0 * 1024.0, TB = GB * 1024.0;
  if (freeKB >= TB) snprintf(cap, sizeof(cap), "%.1f TB", freeKB / TB);
  else              snprintf(cap, sizeof(cap), "%.0f GB", freeKB / GB);

  int r1 = y + 88, r2 = r1 + 42;
  statTile(6,   r1, "UPTIME", fmtUptime(S.uptimeSecs), C_TEXT);
  statTile(110, r1, "HOTTEST DISK", hot, hc);
  statTile(214, r1, "PARITY", par, pc);
  statTile(6,   r2, "DOCKER", S.dockerOk ? String(dr) + " / " + String(S.containers.size()) + " up" : String("n/a"), C_TEXT);
  statTile(110, r2, "VMS", S.vmsOk ? String(vr) + " / " + String(S.vms.size()) + " up" : String("n/a"), C_TEXT);
  statTile(214, r2, "FREE SPACE", S.totalKB > 0 ? String(cap) : String("--"), C_TEXT);
}

// Page indicator: dots for a few pages, "n / N" beyond that
void pageDots(int cx, int cy, int page, int pages) {
  if (pages > 8) {
    txt(String(page + 1) + " / " + String(pages), cx, cy, 1, F_S, C_DIM, C_BG);
    return;
  }
  int total = (pages - 1) * 10 + 14, x = cx - total / 2;
  for (int i = 0; i < pages; i++) {
    if (i == page) { rrect(x, cy - 3, 14, 6, 3, C_ACC, C_BG); x += 20; }
    else           { dot(x + 3, cy, 3, C_LINE, C_BG); x += 10; }
  }
}

void pagerBtn(int x, int y, bool right) {
  rrect(x, y, 52, 24, 12, C_CARD, C_BG);
  chevron(x + 26, y + 12, right, C_TEXT, C_CARD);
  addBtn(x, y - 2, 52, 28, right ? B_NEXT : B_PREV);
}

void drawItemList(const std::vector<Item>& items, bool ok, const String& err,
                  int& page, const char* emptyMsg, const char* noun) {
  if (!ok) { drawCenteredMsg("Unavailable", err, "", C_WARN); return; }
  if (items.empty()) { drawCenteredMsg(emptyMsg, "", "", C_MUTED); return; }
  int pages = (items.size() + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE;
  page = constrain(page, 0, pages - 1);
  for (int r = 0; r < ROWS_PER_PAGE; r++) {
    int i = page * ROWS_PER_PAGE + r;
    if (i >= (int)items.size()) break;
    const Item& it = items[i];
    int y = CONTENT_Y + 4 + r * 29;
    rrect(6, y, 308, 26, 9, C_CARD, C_BG);
    bool paused = it.state == "PAUSED";
    uint16_t sc = it.running ? (paused ? C_WARN : C_OK) : C_MUTED;
    dot(20, y + 13, 6, tint(sc, 70), C_CARD);
    dot(20, y + 13, 3, sc, tint(sc, 70));

    // action button: soft tinted pill with play / stop glyph
    int bx = 262, bw = 46, by = y + 3, bh = 20;
    uint16_t bc = it.running ? C_BAD : C_OK, bbg = it.running ? C_BAD_BG : C_OK_BG;
    rrect(bx, by, bw, bh, 10, bbg, C_CARD);
    if (it.running) iconStop(bx + bw / 2, by + bh / 2, bc, bbg);
    else            iconPlay(bx + bw / 2, by + bh / 2, bc);
    addBtn(bx - 6, y - 1, bw + 12, 28, B_ITEM, i);

    String st = pretty(it.state);
    int sw = textW(st, F_S);
    txt(st, bx - 8, y + 13, 2, F_S, it.running ? C_DIM : C_MUTED, C_CARD);
    txt(fitText(it.name, bx - 16 - sw - 34, F_M), 34, y + 13, 0, F_M, it.running ? C_TEXT : C_DIM, C_CARD);
  }
  int ny = CONTENT_B - 28;
  if (page > 0)         pagerBtn(6, ny, false);
  if (page < pages - 1) pagerBtn(262, ny, true);
  if (pages > 1) pageDots(SCR_W / 2, ny + 12, page, pages);
  else {
    int run = 0; for (auto& it : items) if (it.running) run++;
    txt(String(run) + " of " + String(items.size()) + " " + noun + " running", SCR_W / 2, ny + 12, 1, F_S, C_MUTED, C_BG);
  }
}

void drawArray() {
  int pages = max(1, (int)((S.disks.size() + DISK_ROWS - 1) / DISK_ROWS));
  pageDisks = constrain(pageDisks, 0, pages - 1);
  int top = CONTENT_Y + 4;
  rrect(6, top, 308, 140, 12, C_CARD, C_BG);
  if (S.disks.empty()) {
    txt(S.ok ? "No disks reported" : "No data", SCR_W / 2, top + 70, 1, F_M, C_DIM, C_CARD);
  }
  for (int r = 0; r < DISK_ROWS; r++) {
    int i = pageDisks * DISK_ROWS + r;
    if (i >= (int)S.disks.size()) break;
    const Disk& d = S.disks[i];
    int y = top + 4 + r * 19, my = y + 9;
    if (r > 0) G->drawFastHLine(16, y, 288, C_CARD2);
    bool ok = d.status == "OK";
    dot(20, my, 3, ok ? C_OK : C_WARN, C_CARD);
    txt(fitText(d.name, 90, F_M), 30, my, 0, F_M, C_TEXT, C_CARD);
    if (!ok) txt(fitText(pretty(d.status), 80, F_S), 124, my, 0, F_S, C_WARN, C_CARD);

    if (!d.spinning) {
      txt("standby", 300, my, 2, F_S, C_MUTED, C_CARD);
    } else if (d.hasTemp && d.temp > 0) {
      uint16_t tc = tempColor(d.temp);
      int bx = 206, bw = 52;
      G->fillRoundRect(bx, my - 2, bw, 4, 2, C_CARD2);
      int fw = constrain((d.temp - 20) * bw / 40, 4, bw);
      G->fillRoundRect(bx, my - 2, fw, 4, 2, tc);
      txt(String(d.temp) + "°", 300, my, 2, F_M, tc, C_CARD);
    } else {
      txt("--", 300, my, 2, F_M, C_MUTED, C_CARD);
    }
  }

  int by = CONTENT_B - 28;
  if (pages > 1) {
    rrect(6, by, 30, 24, 12, pageDisks > 0 ? C_CARD2 : C_CARD, C_BG);
    chevron(21, by + 12, false, pageDisks > 0 ? C_TEXT : C_MUTED, pageDisks > 0 ? C_CARD2 : C_CARD);
    if (pageDisks > 0) addBtn(4, by - 2, 34, 28, B_PREV);
    rrect(40, by, 30, 24, 12, pageDisks < pages - 1 ? C_CARD2 : C_CARD, C_BG);
    chevron(55, by + 12, true, pageDisks < pages - 1 ? C_TEXT : C_MUTED, pageDisks < pages - 1 ? C_CARD2 : C_CARD);
    if (pageDisks < pages - 1) addBtn(38, by - 2, 34, 28, B_NEXT);
  }
  bool started = S.arrayState == "STARTED";
  pillBtn(78, by, 116, 24, started ? "Stop array" : "Start array",
          started ? C_BAD_BG : C_OK_BG, started ? C_BAD : C_OK, C_BG, B_ARRAY);
  bool parRun = S.parityStatus == "RUNNING" || S.parityStatus == "PAUSED";
  String pl = parRun ? (S.parityProgress >= 0 ? "Cancel " + String((int)S.parityProgress) + "%" : String("Cancel check"))
                     : String("Parity check");
  pillBtn(198, by, 116, 24, pl, parRun ? C_WARN_BG : C_CARD2, parRun ? C_WARN : C_TEXT, C_BG, B_PARITY);
}

void drawToast() {
  if (!toastUntil || millis() > toastUntil) return;
  uint16_t kc = toastKind == TK_OK ? C_OK : toastKind == TK_BAD ? C_BAD : C_ACC;
  String m = fitText(toastMsg, 260, F_M);
  int w = textW(m, F_M) + 40, h = 28;
  int x = (SCR_W - w) / 2, y = CONTENT_B - h - 6;
  rrect(x - 1, y - 1, w + 2, h + 2, 14, C_LINE, C_BG);
  rrect(x, y, w, h, 13, C_CARD2, C_LINE);
  dot(x + 16, y + h / 2, 4, kc, C_CARD2);
  txt(m, x + 28, y + h / 2, 0, F_M, C_TEXT, C_CARD2);
}

// Darken what's already in the strip so the dialog stands out (sprite mode only).
void scrim() {
  if (G != &spr) return;
  uint16_t* p = (uint16_t*)spr.getPointer();
  for (int i = 0, n = SCR_W * stripH; i < n; i++) {
    uint16_t v = (p[i] >> 8) | (p[i] << 8);
    v = ((v >> 2) & 0x39E7) + ((v >> 3) & 0x18E3);   // ~37% brightness
    p[i] = (v >> 8) | (v << 8);
  }
}

void settingsRow(int y, const char* label, BtnType t, int icon, bool toggle = false, bool on = false) {
  const int x = 32, w = 256, h = 32;
  rrect(x, y, w, h, 10, C_CARD2, C_CARD);
  int ix = x + 18, iy = y + h / 2;
  if (icon == 0) {                                   // wifi
    iconWifi(ix - 7, iy + 6, -50, C_ACC, C_ACC);
  } else if (icon == 1) {                            // target
    G->drawSmoothCircle(ix, iy, 6, C_ACC, C_CARD2);
    dot(ix, iy, 2, C_ACC, C_CARD2);
  } else {                                           // contrast
    dot(ix, iy, 5, C_ACC, C_CARD2);
    G->fillRect(ix + 1, iy - 6, 7, 13, C_CARD2);
    G->drawSmoothCircle(ix, iy, 6, C_ACC, C_CARD2);
  }
  txt(label, x + 36, iy, 0, F_M, C_TEXT, C_CARD2);
  if (toggle) {
    int tx = x + w - 46, ty = iy - 9;
    rrect(tx, ty, 34, 18, 9, on ? C_ACC : C_LINE, C_CARD2);
    dot(on ? tx + 25 : tx + 9, iy, 6, C_TEXT, on ? C_ACC : C_LINE);
  } else {
    chevron(x + w - 18, iy, true, C_DIM, C_CARD2);
  }
  addBtn(x, y, w, h, t);
}

void drawModal() {
  if (modal == M_NONE) return;
  if (collectBtns) btns.clear();   // only modal buttons are active
  scrim();
  if (modal == M_CONFIRM) {
    const int x = 28, y = 36, w = 264, h = 168;
    rrect(x, y, w, h, 16, C_CARD, C_BG);
    G->drawSmoothRoundRect(x, y, 16, 16, w - 1, h - 1, C_LINE);
    int cx = SCR_W / 2;
    dot(cx, y + 30, 17, tint(confirmTone, 70), C_CARD);
    txt("!", cx, y + 30, 1, F_L, confirmTone, tint(confirmTone, 70));
    txt(fitText(confirmText, w - 24, F_L), cx, y + 66, 1, F_L, C_TEXT, C_CARD);
    txt(fitText(confirmSub, w - 24, F_S), cx, y + 88, 1, F_S, C_DIM, C_CARD);
    pillBtn(x + 14, y + 112, 112, 40, "Cancel", C_CARD2, C_TEXT, C_CARD, B_CANCEL);
    pillBtn(x + 138, y + 112, 112, 40, "Confirm", confirmTone, C_BG, C_CARD, B_OK);
  } else {
    const int x = 20, y = 14, w = 280, h = 212;
    rrect(x, y, w, h, 16, C_CARD, C_BG);
    G->drawSmoothRoundRect(x, y, 16, 16, w - 1, h - 1, C_LINE);
    txt("Settings", x + 14, y + 22, 0, F_L, C_TEXT, C_CARD);
    // close button
    dot(x + w - 24, y + 22, 13, C_CARD2, C_CARD);
    aaLine(x + w - 29, y + 17, x + w - 19, y + 27, 2, C_DIM, C_CARD2);
    aaLine(x + w - 19, y + 17, x + w - 29, y + 27, 2, C_DIM, C_CARD2);
    addBtn(x + w - 44, y, 44, 44, B_CANCEL);

    settingsRow(y + 46, "WiFi & server setup", B_SET_PORTAL, 0);
    settingsRow(y + 84, "Recalibrate touch", B_SET_CAL, 1);
    settingsRow(y + 122, "Invert colours", B_SET_INVERT, 2, true, cfgInvert);

    String info = WiFi.localIP().toString() + "  ·  " + String(WiFi.RSSI()) + " dBm  ·  heap " +
                  String(ESP.getFreeHeap() / 1024) + "k";
    txt(info, SCR_W / 2, y + 176, 1, F_S, C_DIM, C_CARD);
    txt(fitText(gqlUrl, w - 24, F_S), SCR_W / 2, y + 194, 1, F_S, C_MUTED, C_CARD);
  }
}

void drawScreen() {
  G->fillRect(0, 0, SCR_W, SCR_H, C_BG);
  drawHeader();
  drawTabs();
  switch (tab) {
    case T_OVERVIEW: drawOverview(); break;
    case T_DOCKER:   drawItemList(S.containers, S.dockerOk, S.dockerErr, pageDocker, "No containers", "containers"); break;
    case T_VMS:      drawItemList(S.vms, S.vmsOk, S.vmsErr, pageVms, "No VMs", "VMs"); break;
    case T_ARRAY:    drawArray(); break;
  }
  drawToast();
  drawModal();
}

void redraw() {
  btns.clear();
  lock();
  if (stripH) {
    G = &spr;
    for (int sy = 0; sy < SCR_H; sy += stripH) {
      collectBtns = sy == 0;
      spr.resetViewport();
      spr.setViewport(0, -sy, SCR_W, SCR_H);   // draw in screen coordinates, clipped to this strip
      rtcDrawStage = ST_DRAW;
      drawScreen();
      spr.resetViewport();
      rtcDrawStage = ST_PUSH;
      spr.pushSprite(0, sy);
    }
    collectBtns = true;
  } else {
    G = &tft;
    rtcDrawStage = ST_DRAW;
    drawScreen();
  }
  rtcDrawStage = ST_IDLE;
  unlock();
}

// =====================================================================
// Input handling
// =====================================================================
void askConfirm(ActKind k, const String& id, const String& label, const String& text, const String& sub,
                uint16_t tone) {
  confirmAct.kind = k; confirmAct.id = id; confirmAct.label = label;
  confirmText = text; confirmSub = sub; confirmTone = tone;
  modal = M_CONFIRM;
}

void onTap(int x, int y) {
  for (int i = btns.size() - 1; i >= 0; i--) {
    const Btn& b = btns[i];
    if (x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
    lock();
    switch (b.t) {
      case B_TAB:    tab = (Tab)b.idx; break;
      case B_HEADER: modal = M_SETTINGS; break;
      case B_PREV:
        if (tab == T_DOCKER) pageDocker--; else if (tab == T_VMS) pageVms--; else pageDisks--;
        break;
      case B_NEXT:
        if (tab == T_DOCKER) pageDocker++; else if (tab == T_VMS) pageVms++; else pageDisks++;
        break;
      case B_ITEM: {
        const std::vector<Item>& v = tab == T_DOCKER ? S.containers : S.vms;
        if (b.idx < (int)v.size()) {
          const Item& it = v[b.idx];
          bool dock = tab == T_DOCKER;
          ActKind k = dock ? (it.running ? A_DOCKER_STOP : A_DOCKER_START)
                           : (it.running ? A_VM_STOP : A_VM_START);
          String verb = it.running ? "Stop" : "Start";
          askConfirm(k, it.id, verb + " " + it.name, verb + " " + it.name + "?",
                     dock ? "Docker container" : "Virtual machine", it.running ? C_BAD : C_OK);
        }
        break;
      }
      case B_ARRAY:
        if (S.arrayState == "STARTED")
          askConfirm(A_ARRAY_STOP, "", "stop array", "Stop the array?", "Stops ALL Docker containers & VMs", C_BAD);
        else
          askConfirm(A_ARRAY_START, "", "start array", "Start the array?", "Docker & VMs will autostart", C_OK);
        break;
      case B_PARITY:
        if (S.parityStatus == "RUNNING" || S.parityStatus == "PAUSED")
          askConfirm(A_PARITY_CANCEL, "", "cancel parity", "Cancel parity check?", "Progress will be lost", C_WARN);
        else
          askConfirm(A_PARITY_START, "", "parity check", "Start parity check?", "Read-only check (no corrections)", C_ACC);
        break;
      case B_OK:
        pending = confirmAct;
        setToast("Working: " + confirmAct.label + "…", 60000, TK_INFO);
        modal = M_NONE;
        break;
      case B_CANCEL: modal = M_NONE; break;
      case B_SET_PORTAL:
        prefs.begin("upanel", false); prefs.putBool("portal", true); prefs.end();
        unlock();
        screenMsg("Restarting", "Opening WiFi & server setup", "", C_ACC);
        ESP.restart();
        return;
      case B_SET_CAL: modal = M_NONE; wantCalibrate = true; break;
      case B_SET_INVERT:
        cfgInvert = !cfgInvert;
        tft.invertDisplay(cfgInvert);
        prefs.begin("upanel", false); prefs.putBool("inv", cfgInvert); prefs.end();
        break;
    }
    unlock();
    uiDirty = true;
    return;
  }
}

void handleTouch() {
  static bool wasDown = false;
  static uint32_t lastTap = 0;
  int x, y;
  bool down = getTouch(x, y);
  if (down && !wasDown && millis() - lastTap > 250) {
    lastTap = millis();
    onTap(x, y);
  }
  wasDown = down;
}

// =====================================================================
// WiFi / setup portal
// =====================================================================
bool paramsSaved = false;
void onSaveParams() { paramsSaved = true; }

void onPortalStart(WiFiManager*) {
  G = &tft;
  tft.fillScreen(C_BG);
  txt("Setup mode", SCR_W / 2, 30, 1, F_XL, C_ACC, C_BG);
  const char* steps[3] = {"On your phone, join WiFi", "Open 192.168.4.1 if no page pops up",
                          "Pick your WiFi, add Unraid URL + API key"};
  for (int i = 0; i < 3; i++) {
    int y = 70 + i * 50;
    rrect(16, y - 18, 288, 42, 12, C_CARD, C_BG);
    dot(38, y + 3, 11, C_ACC_BG, C_CARD);
    txt(String(i + 1), 38, y + 3, 1, F_M, C_ACC, C_ACC_BG);
    if (i == 0) {
      txt(steps[i], 58, y - 4, 0, F_S, C_DIM, C_CARD);
      txt(AP_NAME, 58, y + 12, 0, F_M, C_TEXT, C_CARD);
    } else {
      txt(steps[i], 58, y + 3, 0, F_S, C_TEXT, C_CARD);
    }
  }
  txt("URL example: http://192.168.1.10", SCR_W / 2, 226, 1, F_S, C_MUTED, C_BG);
}

void connectWiFi(bool forcePortal) {
  WiFiManager wm;
  WiFiManagerParameter pUrl("url", "Unraid URL (e.g. http://192.168.1.10 or https://tower.local)",
                            cfgUrl.c_str(), 120);
  WiFiManagerParameter pKey("key", "Unraid API key", cfgKey.c_str(), 200);
  wm.addParameter(&pUrl);
  wm.addParameter(&pKey);
  wm.setTitle("Unraid Panel");
  wm.setSaveParamsCallback(onSaveParams);
  wm.setAPCallback(onPortalStart);
  wm.setConnectTimeout(20);

  bool ok;
  if (forcePortal || cfgUrl.isEmpty() || cfgKey.isEmpty()) {
    wm.setConfigPortalTimeout(0);
    ok = wm.startConfigPortal(AP_NAME);
  } else {
    wm.setConfigPortalTimeout(180);
    ok = wm.autoConnect(AP_NAME);
  }

  String nu = pUrl.getValue(), nk = pKey.getValue();
  nu.trim(); nk.trim();
  if ((nu.length() && nu != cfgUrl) || (nk.length() && nk != cfgKey)) {
    if (nu.length()) cfgUrl = nu;
    if (nk.length()) cfgKey = nk;
    prefs.begin("upanel", false);
    prefs.putString("url", cfgUrl);
    prefs.putString("key", cfgKey);
    prefs.end();
  }
  if (!ok || WiFi.status() != WL_CONNECTED) {
    screenMsg("WiFi failed", "Restarting…", "", C_BAD);
    delay(2000);
    ESP.restart();
  }
  if (cfgUrl.isEmpty() || cfgKey.isEmpty()) {   // connected but never filled in server details
    prefs.begin("upanel", false); prefs.putBool("portal", true); prefs.end();
    ESP.restart();
  }
}

// =====================================================================
// Setup / loop
// =====================================================================
// After a crash, show what happened before the normal splash (and log it to serial).
void showLastRestart() {
  esp_reset_reason_t r = esp_reset_reason();
  bool fresh = rtcMagic != RTC_MAGIC || r == ESP_RST_POWERON;
  if (fresh) { rtcMagic = RTC_MAGIC; rtcCrashes = 0; rtcDrawStage = rtcFetchStage = ST_IDLE; rtcMinHeap = 0; return; }
  const char* why = nullptr;
  switch (r) {
    case ESP_RST_PANIC:    why = "Crash (panic)"; break;
    case ESP_RST_INT_WDT:  why = "Crash (interrupt watchdog)"; break;
    case ESP_RST_TASK_WDT: why = "Crash (task watchdog)"; break;
    case ESP_RST_WDT:      why = "Crash (watchdog)"; break;
    case ESP_RST_BROWNOUT: why = "Power dip (brownout)"; break;
    default: break;
  }
  if (!why) { rtcDrawStage = rtcFetchStage = ST_IDLE; return; }
  rtcCrashes++;
  String l1 = String("Screen: ") + stageName(rtcDrawStage) + "  ·  Network: " + stageName(rtcFetchStage);
  String l2 = "Lowest free memory " + String(rtcMinHeap / 1024) + " KB  ·  restart #" + String(rtcCrashes);
  Serial.printf("LAST RESTART: %s | %s | %s\n", why, l1.c_str(), l2.c_str());
  screenMsg(why, l1, l2, C_BAD);
  rtcDrawStage = rtcFetchStage = ST_IDLE;
  delay(4000);
}

void setup() {
  Serial.begin(115200);
  mtx = xSemaphoreCreateMutex();
  loadConfig();

  tft.init();
  tft.setRotation(1);
  tft.invertDisplay(cfgInvert);
  initColors();
  tft.fillScreen(C_BG);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);

  touchSPI.begin(XPT_CLK, XPT_MISO, XPT_MOSI, XPT_CS);
  ts.begin(touchSPI);

  initFonts();
  if (!cal.valid) calibrate();
  showLastRestart();

  // splash — hold the screen to force setup mode
  screenMsg("Unraid Panel", "", "Hold the screen now to enter setup", C_ACC);
  bool force = false;
  uint32_t t0 = millis();
  while (millis() - t0 < 1500) { if (ts.touched()) { force = true; break; } delay(20); }

  prefs.begin("upanel", false);
  if (prefs.getBool("portal", false)) { force = true; prefs.putBool("portal", false); }
  prefs.end();

  screenMsg("Unraid Panel", "Connecting to WiFi…", "", C_ACC);
  connectWiFi(force);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  computeGqlUrl();
  secureClient.setInsecure();   // Unraid normally uses a self-signed / myunraid.net cert

  configTime(0, 0, "pool.ntp.org", "time.google.com");
  setenv("TZ", "UTC0", 1); tzset();

  spr.setColorDepth(16);
  for (int h : {60, 40, 30}) {
    if (spr.createSprite(SCR_W, h) != nullptr) { stripH = h; break; }
  }
  Serial.printf("strip=%d heap=%u url=%s\n", stripH, ESP.getFreeHeap(), gqlUrl.c_str());

  tft.fillScreen(C_BG);
  xTaskCreatePinnedToCore(fetcherTask, "fetch", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
  if (wantCalibrate) {
    wantCalibrate = false;
    calibrate();
    tft.fillScreen(C_BG);
    uiDirty = true;
  }
  handleTouch();

  static uint32_t lastHeapLog = 0;
  rtcMinHeap = ESP.getMinFreeHeap();
  if (millis() - lastHeapLog > 10000) {
    lastHeapLog = millis();
    Serial.printf("heap free=%u min=%u maxblock=%u\n", ESP.getFreeHeap(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap());
  }

  static uint32_t lastToastCheck = 0;
  bool toastExpired = false;
  if (toastUntil && millis() > toastUntil && millis() - lastToastCheck > 200) {
    lastToastCheck = millis();
    toastUntil = 0;
    toastExpired = true;
  }
  if (dataDirty || uiDirty || toastExpired) {
    dataDirty = false; uiDirty = false;
    redraw();
  }
  delay(15);
}
